#include "http/v2/FastH2Conn.h"
#include "core/simd/SimdString.h"
#include "http/SseStream.h"
#include "http/grpc/GrpcStreamChannel.h"
#include "net/tls/Tls13RecordCrypto.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <coroutine>
#include <cstring>
#include <exception>
#include <fstream>
#include <utility>

namespace aegon::http::v2 {

namespace {

constexpr uint32_t CQE_F_BUFFER = 0x01U;
constexpr uint32_t CQE_F_MORE   = 0x02U;
constexpr size_t   MAX_FREE_H2_CONNS = 512;
constexpr size_t   MAX_FREE_H2_STREAMS = 1024;
constexpr size_t   MAX_FREE_HPACK_CACHES = 256;
constexpr size_t   H2_MAX_FRAME_SIZE_LOCAL = 16384;
constexpr size_t   H2_TX_FLUSH_THRESHOLD = 262144;

// RFC 9113 error codes
constexpr uint32_t H2_ERR_NO_ERROR            = 0x0;
constexpr uint32_t H2_ERR_PROTOCOL_ERROR      = 0x1;
constexpr uint32_t H2_ERR_INTERNAL_ERROR      = 0x2;
constexpr uint32_t H2_ERR_FLOW_CONTROL_ERROR  = 0x3;
constexpr uint32_t H2_ERR_STREAM_CLOSED       = 0x5;
constexpr uint32_t H2_ERR_FRAME_SIZE_ERROR    = 0x6;
constexpr uint32_t H2_ERR_REFUSED_STREAM      = 0x7;
constexpr uint32_t H2_ERR_CANCEL              = 0x8;
constexpr uint32_t H2_ERR_COMPRESSION_ERROR   = 0x9;
constexpr uint32_t H2_ERR_ENHANCE_YOUR_CALM   = 0xb;

struct H2WorkerScratch {
    Request req;
    Response res;
    Context ctx;
    std::string path_storage;
    std::string query_storage;
    std::vector<std::unique_ptr<std::string>> header_overflow;
    static constexpr size_t kArenaCap = 2048;
    char arena[kArenaCap];
    size_t arena_used{0};

    std::string tx_plain;
    std::string tx_wire;
    std::string tls_pt;
    std::string tls_tx_tmp;

    H2WorkerScratch() : ctx(req, res, nullptr) {
        tx_plain.reserve(65536);
        tx_wire.reserve(65536);
    }

    void reset_req_res(const ServiceRegistry* services) noexcept {
        req.reset();
        req.set_version(HttpVersion::Http2);
        res.reset();
        if (res.body_storage().capacity() > 65536) std::string{}.swap(res.body_storage());
        ctx.reset();
        ctx.set_services(services);
        path_storage.clear();
        query_storage.clear();
        if (!header_overflow.empty()) header_overflow.clear();
        arena_used = 0;
    }
};

template <typename T>
struct TlsOwnedPool : std::vector<T*> {
    bool destroyed{false};
    ~TlsOwnedPool() {
        destroyed = true;
        for (T* p : *this) {
            if constexpr (requires(T* x) { x->force_close_on_shutdown(); }) {
                p->force_close_on_shutdown();
            } else {
                delete p;
            }
        }
        this->clear();
    }
};

thread_local H2WorkerScratch g_h2_scratch;
thread_local TlsOwnedPool<FastH2Conn> g_free_h2_conns;
thread_local TlsOwnedPool<ActiveH2Stream> g_free_h2_streams;
thread_local TlsOwnedPool<HpackBlockCache> g_free_hpack_caches;

inline void trim_scratch(std::string& s, size_t max_cap = 393216) noexcept {
    s.clear();
    if (s.capacity() > max_cap) std::string{}.swap(s);
}

inline bool is_transient_send_error(int err) noexcept {
    return err == -EAGAIN || err == -EWOULDBLOCK || err == -EINTR;
}

inline void append_frame_hdr(std::string& out, uint32_t len, uint8_t type, uint8_t flags, uint32_t sid) {
    char hdr[9];
    hdr[0] = static_cast<char>((len >> 16) & 0xFFU);
    hdr[1] = static_cast<char>((len >> 8) & 0xFFU);
    hdr[2] = static_cast<char>(len & 0xFFU);
    hdr[3] = static_cast<char>(type);
    hdr[4] = static_cast<char>(flags);
    uint32_t net_sid = htonl(sid & 0x7FFFFFFFU);
    std::memcpy(hdr + 5, &net_sid, 4);
    out.append(hdr, 9);
}

inline void patch_frame_hdr_len(std::string& out, size_t hdr_off, uint32_t len, uint8_t flags) noexcept {
    out[hdr_off]     = static_cast<char>((len >> 16) & 0xFFU);
    out[hdr_off + 1] = static_cast<char>((len >> 8) & 0xFFU);
    out[hdr_off + 2] = static_cast<char>(len & 0xFFU);
    out[hdr_off + 4] = static_cast<char>(flags);
}

} // namespace

struct HpackBlockCache {
    static constexpr size_t kSets = 64;
    static constexpr size_t kWays = 2;
    static constexpr size_t kMaxRaw = 160;
    static constexpr size_t kMaxHeaders = 12;
    static constexpr size_t kSlotArena = 384;

    struct HdrDesc {
        uint16_t n_off{0};
        uint16_t n_len{0};
        uint16_t v_off{0};
        uint16_t v_len{0};
    };

    struct Slot {
        uint64_t dyn_gen{0};
        uint64_t raw_hash{0};
        const Router* cached_router{nullptr};
        const Handler* cached_handler{nullptr};
        uint16_t raw_len{0};
        Method method{Method::UNKNOWN};
        StatusCode http_error{StatusCode::Ok};
        bool is_connect{false};
        bool has_cl{false};
        uint8_t hdr_flags{0};
        uint64_t content_length{0};
        uint16_t path_off{0};
        uint16_t path_len{0};
        uint16_t query_off{0};
        uint16_t query_len{0};
        uint16_t hdr_count{0};
        HdrDesc hdrs[kMaxHeaders]{};
        uint8_t raw[kMaxRaw]{};
        char arena[kSlotArena]{};
    };

    Slot slots[kSets][kWays]{};
    uint8_t rr[kSets]{};

    void clear() noexcept {
        for (size_t i = 0; i < kSets; ++i) {
            for (size_t w = 0; w < kWays; ++w) {
                slots[i][w].dyn_gen = 0;
                slots[i][w].cached_router = nullptr;
                slots[i][w].cached_handler = nullptr;
            }
            rr[i] = 0;
        }
    }

    static uint64_t hash_bytes(const uint8_t* p, size_t n) noexcept {
        uint64_t h = 0x9e3779b97f4a7c15ULL ^ (n * 0xbf58476d1ce4e5b9ULL);
        size_t i = 0;
        while (i + 8 <= n) {
            uint64_t w;
            std::memcpy(&w, p + i, 8);
            h = (h ^ w) * 0x94d049bb133111ebULL;
            h ^= (h >> 31);
            i += 8;
        }
        while (i < n) {
            h = (h ^ p[i++]) * 1099511628211ULL;
        }
        return h ^ (h >> 27);
    }

    Slot* lookup(uint64_t dyn_gen,
                 const uint8_t* block,
                 size_t block_len,
                 Request& req,
                 HpackDecodedMeta& meta) noexcept {
        if (block_len > kMaxRaw) return nullptr;
        const uint64_t h = hash_bytes(block, block_len);
        Slot* set = slots[h & (kSets - 1)];
        Slot* hit = nullptr;
        for (size_t w = 0; w < kWays; ++w) {
            Slot& s = set[w];
            if (s.dyn_gen == dyn_gen && s.raw_hash == h && s.raw_len == block_len &&
                (block_len == 0 || std::memcmp(s.raw, block, block_len) == 0)) {
                hit = &s;
                break;
            }
        }
        if (!hit) return nullptr;
        const Slot& s = *hit;
        req.set_method(s.method);
        req.set_path(s.path_len ? std::string_view(s.arena + s.path_off, s.path_len) : std::string_view{});
        req.set_query(s.query_len ? std::string_view(s.arena + s.query_off, s.query_len) : std::string_view{});
        auto& hm = req.headers();
        for (uint16_t i = 0; i < s.hdr_count; ++i) {
            const auto& d = s.hdrs[i];
            hm.add_raw(std::string_view(s.arena + d.n_off, d.n_len),
                       std::string_view(s.arena + d.v_off, d.v_len));
        }
        if (s.hdr_flags) hm.mark_flag(static_cast<HeaderMap::Flags>(s.hdr_flags));
        meta.has_method = true;
        meta.has_scheme = true;
        meta.has_path = true;
        meta.has_content_length = s.has_cl;
        meta.content_length = s.content_length;
        meta.is_connect = s.is_connect;
        meta.http_error = s.http_error;
        return hit;
    }

    Slot* store(uint64_t dyn_gen,
                const uint8_t* block,
                size_t block_len,
                const Request& req,
                const HpackDecodedMeta& meta) noexcept {
        if (block_len > kMaxRaw || meta.is_connect || meta.http_error != StatusCode::Ok) return nullptr;
        const auto& hm = req.headers();
        if (hm.size() > kMaxHeaders) return nullptr;
        const std::string_view p = req.path();
        const std::string_view q = req.query();
        size_t need = p.size() + q.size();
        for (const auto& h : hm) need += h.name.size() + h.value.size();
        if (need > kSlotArena) return nullptr;

        const uint64_t h = hash_bytes(block, block_len);
        const size_t set_idx = h & (kSets - 1);
        size_t way = 0;
        if (slots[set_idx][0].dyn_gen != 0) {
            if (slots[set_idx][1].dyn_gen == 0) {
                way = 1;
            } else {
                way = (rr[set_idx] ^= 1U);
            }
        }
        Slot& s = slots[set_idx][way];
        s.dyn_gen = dyn_gen;
        s.raw_hash = h;
        s.cached_router = nullptr;
        s.cached_handler = nullptr;
        s.raw_len = static_cast<uint16_t>(block_len);
        if (block_len > 0) std::memcpy(s.raw, block, block_len);
        s.method = req.method();
        s.http_error = meta.http_error;
        s.is_connect = meta.is_connect;
        s.has_cl = meta.has_content_length;
        s.hdr_flags = hm.flags();
        s.content_length = meta.content_length;

        size_t off = 0;
        s.path_off = static_cast<uint16_t>(off);
        s.path_len = static_cast<uint16_t>(p.size());
        if (!p.empty()) { std::memcpy(s.arena + off, p.data(), p.size()); off += p.size(); }
        s.query_off = static_cast<uint16_t>(off);
        s.query_len = static_cast<uint16_t>(q.size());
        if (!q.empty()) { std::memcpy(s.arena + off, q.data(), q.size()); off += q.size(); }

        uint16_t hi = 0;
        for (const auto& hdr : hm) {
            auto& d = s.hdrs[hi++];
            d.n_off = static_cast<uint16_t>(off);
            d.n_len = static_cast<uint16_t>(hdr.name.size());
            if (!hdr.name.empty()) { std::memcpy(s.arena + off, hdr.name.data(), hdr.name.size()); off += hdr.name.size(); }
            d.v_off = static_cast<uint16_t>(off);
            d.v_len = static_cast<uint16_t>(hdr.value.size());
            if (!hdr.value.empty()) { std::memcpy(s.arena + off, hdr.value.data(), hdr.value.size()); off += hdr.value.size(); }
        }
        s.hdr_count = hi;
        return &s;
    }
};

namespace {

inline HpackBlockCache* acquire_hpack_cache() {
    if (!g_free_hpack_caches.empty()) {
        HpackBlockCache* c = g_free_hpack_caches.back();
        g_free_hpack_caches.pop_back();
        c->clear();
        return c;
    }
    return new HpackBlockCache();
}

inline void release_hpack_cache(HpackBlockCache* c) noexcept {
    if (!c) return;
    if (!g_free_hpack_caches.destroyed && g_free_hpack_caches.size() < MAX_FREE_HPACK_CACHES) {
        g_free_hpack_caches.push_back(c);
    } else {
        delete c;
    }
}

} // namespace

struct ActiveH2Stream {
    int32_t sid{0};
    int64_t tx_window{65535};
    int64_t rx_window{1048576};
    Request req;
    Response res;
    std::string path_storage;
    std::string query_storage;
    static constexpr size_t kArenaCap = 2048;
    char arena[kArenaCap];
    size_t arena_used{0};
    std::vector<std::unique_ptr<std::string>> header_overflow;
    std::string body_accum;
    std::string tx_body_buf;
    size_t tx_body_off{0};
    bool tx_headers_sent{false};
    bool has_cl{false};
    size_t expected_cl{0};
    size_t rx_data_bytes{0};
    StatusCode http_error{StatusCode::Ok};
    bool req_complete{false};
    bool res_submitted{false};
    bool reset{false};
    bool is_async{false};
    bool is_sse{false};
    bool sse_eof{false};
    bool is_grpc_stream{false};
    bool grpc_eof{false};
    bool trailers_sent{false};
    const Handler* matched{nullptr};
    std::shared_ptr<grpc::GrpcInboundChannel> grpc_inbound{};
    std::coroutine_handle<> tx_window_waiter{nullptr};
    std::exception_ptr thrown_ex{nullptr};
    std::unique_ptr<Context::LocalStore> saved_locals{nullptr};
    std::vector<std::string> stream_frames;

    // Uncached file streaming
    const char* file_data{nullptr};
    size_t file_size{0};
    size_t file_offset{0};
    void* mmap_base{nullptr};
    size_t mmap_size{0};
    bool is_file{false};

    ~ActiveH2Stream() { cleanup_mmap(); }

    void cleanup_mmap() noexcept {
        if (mmap_base && mmap_base != MAP_FAILED) {
            ::munmap(mmap_base, mmap_size);
            mmap_base = nullptr;
            file_data = nullptr;
            mmap_size = 0;
        }
    }

    void reset_for_pool(int32_t new_sid, int64_t init_tx_win, int64_t init_rx_win) noexcept {
        cleanup_mmap();
        sid = new_sid;
        tx_window = init_tx_win;
        rx_window = init_rx_win;
        req.reset();
        req.set_version(HttpVersion::Http2);
        res.reset();
        if (res.body_storage().capacity() > 65536) std::string{}.swap(res.body_storage());
        if (path_storage.capacity() > 4096) std::string{}.swap(path_storage);
        else path_storage.clear();
        if (query_storage.capacity() > 4096) std::string{}.swap(query_storage);
        else query_storage.clear();
        arena_used = 0;
        header_overflow.clear();
        if (body_accum.capacity() > 65536) std::string{}.swap(body_accum);
        else body_accum.clear();
        if (tx_body_buf.capacity() > 65536) std::string{}.swap(tx_body_buf);
        else tx_body_buf.clear();
        tx_body_off = 0;
        tx_headers_sent = false;
        has_cl = false;
        expected_cl = 0;
        rx_data_bytes = 0;
        http_error = StatusCode::Ok;
        req_complete = false;
        res_submitted = false;
        reset = false;
        is_async = false;
        is_sse = false;
        sse_eof = false;
        is_grpc_stream = false;
        grpc_eof = false;
        trailers_sent = false;
        matched = nullptr;
        grpc_inbound.reset();
        tx_window_waiter = nullptr;
        thrown_ex = nullptr;
        saved_locals.reset();
        stream_frames.clear();
        file_data = nullptr;
        file_size = 0;
        file_offset = 0;
        is_file = false;
    }

    void adopt_from_scratch(const H2WorkerScratch& sc, const HpackDecodedMeta& meta) {
        req.set_method(sc.req.method());
        const std::string_view src_path = sc.req.path();
        std::string_view dst_path;
        if (src_path.empty()) {
            path_storage.clear();
            req.set_path({});
        } else {
            dst_path = stash(src_path);
            req.set_path(dst_path);
        }
        if (sc.req.query().empty()) {
            query_storage.clear();
            req.set_query({});
        } else {
            req.set_query(stash(sc.req.query()));
        }
        for (const auto& h : sc.req.headers()) {
            std::string_view n = stash(h.name);
            std::string_view v = stash(h.value);
            req.headers().add(n, v);
        }
        for (const auto& p : sc.req.params()) {
            std::string_view pv = p.value;
            if (!src_path.empty() && !dst_path.empty() &&
                pv.data() >= src_path.data() && pv.data() + pv.size() <= src_path.data() + src_path.size()) {
                pv = dst_path.substr(static_cast<size_t>(pv.data() - src_path.data()), pv.size());
            } else {
                pv = stash(pv);
            }
            req.add_param(p.key, pv);
        }
        has_cl = meta.has_content_length;
        expected_cl = meta.content_length;
        http_error = meta.http_error;
    }

    std::string_view stash(std::string_view sv) {
        if (arena_used + sv.size() <= kArenaCap) {
            char* dst = arena + arena_used;
            if (!sv.empty()) std::memcpy(dst, sv.data(), sv.size());
            arena_used += sv.size();
            return {dst, sv.size()};
        }
        header_overflow.push_back(std::make_unique<std::string>(sv));
        return *header_overflow.back();
    }
};

namespace {

inline ActiveH2Stream* acquire_active_stream(int32_t sid, int64_t tx_win, int64_t rx_win) {
    ActiveH2Stream* s = nullptr;
    if (!g_free_h2_streams.empty()) {
        s = g_free_h2_streams.back();
        g_free_h2_streams.pop_back();
        s->reset_for_pool(sid, tx_win, rx_win);
    } else {
        s = new ActiveH2Stream();
        s->sid = sid;
        s->tx_window = tx_win;
        s->rx_window = rx_win;
        s->req.set_version(HttpVersion::Http2);
    }
    return s;
}

inline void release_active_stream(ActiveH2Stream* s) noexcept {
    if (!s) return;
    s->cleanup_mmap();
    s->res.reset();
    s->grpc_inbound.reset();
    s->thrown_ex = nullptr;
    s->saved_locals.reset();
    if (!g_free_h2_streams.destroyed && g_free_h2_streams.size() < MAX_FREE_H2_STREAMS) {
        g_free_h2_streams.push_back(s);
    } else {
        delete s;
    }
}

inline size_t hash_active_sid(int32_t sid) noexcept {
    return (static_cast<uint32_t>(sid) >> 1) * 2654435761U;
}

} // namespace

void FastH2ConnList::link(FastH2Conn* c) noexcept {
    c->prev_ = nullptr;
    c->next_ = head;
    if (head) head->prev_ = c;
    head = c;
}

void FastH2ConnList::unlink(FastH2Conn* c) noexcept {
    if (!c->list_) return;
    if (c->prev_) {
        c->prev_->next_ = c->next_;
    } else if (head == c) {
        head = c->next_;
    }
    if (c->next_) {
        c->next_->prev_ = c->prev_;
    }
    c->prev_ = nullptr;
    c->next_ = nullptr;
    c->list_ = nullptr;
}

void FastH2ConnList::begin_close_all() noexcept {
    for (FastH2Conn* c = head; c;) {
        FastH2Conn* nxt = c->next_;
        c->begin_close_on_shutdown();
        c = nxt;
    }
}

void FastH2ConnList::close_all() noexcept {
    while (head) {
        FastH2Conn* c = head;
        unlink(c);
        c->force_close_on_shutdown();
    }
}

FastH2Conn::~FastH2Conn() {
    clear_all_active();
    if (hpack_cache_) {
        release_hpack_cache(hpack_cache_);
        hpack_cache_ = nullptr;
    }
}

ActiveH2Stream* FastH2Conn::find_active(int32_t sid) const noexcept {
    if (sid <= 0 || active_count_ == 0) return nullptr;
    const size_t mask = active_cap_ - 1;
    size_t idx = hash_active_sid(sid) & mask;
    while (true) {
        const int32_t k = active_slots_[idx].sid;
        if (k == sid) [[likely]] return active_slots_[idx].val;
        if (k == 0) return nullptr;
        idx = (idx + 1) & mask;
    }
}

void FastH2Conn::insert_active(int32_t sid, ActiveH2Stream* s) {
    if ((active_count_ + active_tombstones_ + 1) * 4 >= active_cap_ * 3) {
        const size_t new_cap = (active_count_ * 2 >= active_cap_ / 2) ? active_cap_ * 2 : active_cap_;
        std::vector<ActiveSlot> next_vec;
        std::array<ActiveSlot, 32> inline_tmp{};
        ActiveSlot* dst = nullptr;
        if (new_cap == 32) {
            dst = inline_tmp.data();
        } else {
            next_vec.resize(new_cap);
            dst = next_vec.data();
        }
        const size_t mask = new_cap - 1;
        for (size_t i = 0; i < active_cap_; ++i) {
            if (active_slots_[i].sid > 0) {
                size_t j = hash_active_sid(active_slots_[i].sid) & mask;
                while (dst[j].sid != 0) j = (j + 1) & mask;
                dst[j] = active_slots_[i];
            }
        }
        if (new_cap == 32) {
            active_inline_ = inline_tmp;
            active_heap_.clear();
            active_slots_ = active_inline_.data();
        } else {
            active_inline_.fill({0, nullptr});
            active_heap_.swap(next_vec);
            active_slots_ = active_heap_.data();
        }
        active_cap_ = new_cap;
        active_tombstones_ = 0;
    }
    const size_t mask = active_cap_ - 1;
    size_t idx = hash_active_sid(sid) & mask;
    size_t first_tomb = SIZE_MAX;
    while (true) {
        const int32_t k = active_slots_[idx].sid;
        if (k == 0) {
            size_t dst = (first_tomb != SIZE_MAX) ? first_tomb : idx;
            if (first_tomb != SIZE_MAX) --active_tombstones_;
            active_slots_[dst] = {sid, s};
            ++active_count_;
            return;
        }
        if (k == -1 && first_tomb == SIZE_MAX) {
            first_tomb = idx;
        } else if (k == sid) {
            active_slots_[idx].val = s;
            return;
        }
        idx = (idx + 1) & mask;
    }
}

ActiveH2Stream* FastH2Conn::erase_active(int32_t sid) noexcept {
    if (sid <= 0 || active_count_ == 0) return nullptr;
    const size_t mask = active_cap_ - 1;
    size_t idx = hash_active_sid(sid) & mask;
    while (true) {
        const int32_t k = active_slots_[idx].sid;
        if (k == sid) [[likely]] {
            ActiveH2Stream* s = active_slots_[idx].val;
            active_slots_[idx] = {-1, nullptr};
            --active_count_;
            ++active_tombstones_;
            return s;
        }
        if (k == 0) return nullptr;
        idx = (idx + 1) & mask;
    }
}

void FastH2Conn::clear_all_active() noexcept {
    for (size_t i = 0; i < active_cap_; ++i) {
        if (active_slots_[i].sid > 0) {
            release_active_stream(active_slots_[i].val);
        }
        active_slots_[i] = {0, nullptr};
    }
    active_heap_.clear();
    active_slots_ = active_inline_.data();
    active_cap_ = 32;
    active_count_ = 0;
    active_tombstones_ = 0;
}

FastH2Conn* FastH2Conn::create(core::EventLoop& loop,
                               core::os_socket_t fd,
                               const Router& router,
                               const ServiceRegistry* services,
                               const ServerConfig& config,
                               std::string_view alt_svc_hdr,
                               FastH2ConnList& list) noexcept {
    FastH2Conn* c = nullptr;
    if (!g_free_h2_conns.empty()) {
        c = g_free_h2_conns.back();
        g_free_h2_conns.pop_back();
    } else {
        c = new FastH2Conn();
    }
    c->init(loop, fd, router, services, config, alt_svc_hdr, nullptr, list);
    return c;
}

FastH2Conn* FastH2Conn::create_tls(core::EventLoop& loop,
                                   core::os_socket_t fd,
                                   const Router& router,
                                   const ServiceRegistry* services,
                                   const ServerConfig& config,
                                   std::string_view alt_svc_hdr,
                                   std::unique_ptr<net::tls::Tls13FastKeys> tls_keys,
                                   FastH2ConnList& list) noexcept {
    FastH2Conn* c = nullptr;
    if (!g_free_h2_conns.empty()) {
        c = g_free_h2_conns.back();
        g_free_h2_conns.pop_back();
    } else {
        c = new FastH2Conn();
    }
    c->init(loop, fd, router, services, config, alt_svc_hdr, std::move(tls_keys), list);
    return c;
}

void FastH2Conn::init(core::EventLoop& loop,
                      core::os_socket_t fd,
                      const Router& router,
                      const ServiceRegistry* services,
                      const ServerConfig& config,
                      std::string_view alt_svc_hdr,
                      std::unique_ptr<net::tls::Tls13FastKeys> tls_keys,
                      FastH2ConnList& list) noexcept {
    loop_ = &loop;
    router_ = &router;
    services_ = services;
    config_ = &config;
    alt_svc_hdr_ = alt_svc_hdr;
    fd_ = fd;
    tls_ = std::move(tls_keys);
    conn_id_ = tls_ ? net::tls::next_tls13_conn_id() : 0;
    flags_ = 0;
    inflight_ = 0;
    tx_waiter_count_ = 0;
    cont_count_ = 0;
    cont_end_stream_ = false;
    cont_stream_err_ = false;
    cont_sid_ = 0;
    max_remote_stream_id_ = 0;
    peer_initial_window_ = 65535;
    peer_max_frame_size_ = 16384;
    conn_tx_window_ = 65535;
    conn_rx_window_ = 65535;
    rst_count_ = 0;
    dyn_table_.reset(4096);
    closed_ids_.clear();
    rx_accum_.clear();
    cont_buf_.clear();
    tx_pending_.clear();
    clear_all_active();
    list_ = &list;
    list.link(this);
}

void FastH2Conn::reset_for_recycle() noexcept {
    if (list_) list_->unlink(this);
    clear_all_active();
    if (hpack_cache_) {
        release_hpack_cache(hpack_cache_);
        hpack_cache_ = nullptr;
    }
    if (tls_) {
        net::tls::tls13_worker_cache().invalidate(conn_id_);
        tls_.reset();
    }
    trim_scratch(rx_accum_, 65536);
    trim_scratch(cont_buf_, 16384);
    trim_scratch(tx_pending_, 65536);
    loop_ = nullptr;
    router_ = nullptr;
    services_ = nullptr;
    config_ = nullptr;
    alt_svc_hdr_ = {};
    conn_id_ = 0;
    fd_ = core::INVALID_OS_SOCKET;
    flags_ = 0;
    inflight_ = 0;
    tx_waiter_count_ = 0;
}

void FastH2Conn::recycle_or_delete() noexcept {
    reset_for_recycle();
    if (!g_free_h2_conns.destroyed && g_free_h2_conns.size() < MAX_FREE_H2_CONNS) {
        g_free_h2_conns.push_back(this);
    } else {
        delete this;
    }
}

void FastH2Conn::maybe_destroy() noexcept {
    if ((flags_ & FLAG_CLOSING) && !(flags_ & FLAG_ARMED) && inflight_ == 0) {
        recycle_or_delete();
    }
}

void FastH2Conn::rearm_recv() noexcept {
    if (flags_ & (FLAG_ARMED | FLAG_CLOSING | FLAG_CANCEL_RECV)) return;
    flags_ |= FLAG_ARMED;
    loop_->engine().submit_raw_multishot_recv(*this, fd_, loop_->buffer_pool().bgid());
}

void FastH2Conn::begin_close() noexcept {
    if (flags_ & FLAG_CLOSING) return;
    flags_ |= FLAG_CLOSING;
    ++inflight_;
    if ((flags_ & FLAG_ARMED) && !(flags_ & FLAG_CANCEL_RECV)) {
        flags_ |= FLAG_CANCEL_RECV;
        loop_->engine().cancel_raw_multishot_recv(*this);
    }
    if (active_count_ > 0) {
        std::vector<std::shared_ptr<grpc::GrpcInboundChannel>> inbounds;
        std::vector<std::coroutine_handle<>> tx_waiters;
        for (size_t i = 0; i < active_cap_; ++i) {
            if (active_slots_[i].sid > 0 && active_slots_[i].val) {
                ActiveH2Stream* s = active_slots_[i].val;
                s->reset = true;
                if (s->grpc_inbound) {
                    inbounds.push_back(s->grpc_inbound);
                }
                if (s->tx_window_waiter) {
                    tx_waiters.push_back(std::exchange(s->tx_window_waiter, nullptr));
                    if (tx_waiter_count_ > 0) --tx_waiter_count_;
                }
            }
        }
        for (auto& in : inbounds) {
            in->set_eof();
        }
        for (auto h : tx_waiters) {
            if (h) h.resume();
        }
    }
    if (!(flags_ & FLAG_CLOSE_SENT) && fd_ != core::INVALID_OS_SOCKET && fd_ >= 0) {
        flags_ |= FLAG_CLOSE_SENT;
        if (flags_ & (FLAG_GOAWAY_SENT | FLAG_GOAWAY_RECV)) {
            ::shutdown(fd_, SHUT_WR);
        }
        loop_->engine().submit_close_fd(fd_);
        fd_ = core::INVALID_OS_SOCKET;
    }
    --inflight_;
    maybe_destroy();
}

void FastH2Conn::begin_close_on_shutdown() noexcept {
    if (fd_ != core::INVALID_OS_SOCKET && fd_ >= 0) {
        flags_ |= FLAG_CLOSE_SENT;
        core::close_socket(fd_);
        fd_ = core::INVALID_OS_SOCKET;
    }
    begin_close();
}

void FastH2Conn::force_close_on_shutdown() noexcept {
    if (fd_ != core::INVALID_OS_SOCKET && fd_ >= 0) {
        core::close_socket(fd_);
        fd_ = core::INVALID_OS_SOCKET;
    }
    flags_ &= ~FLAG_ARMED;
    inflight_ = 0;
    flags_ |= FLAG_CLOSING;
    delete this;
}

void FastH2Conn::append_goaway(uint32_t error_code, std::string& tx_plain) noexcept {
    if (flags_ & FLAG_GOAWAY_SENT) return;
    flags_ |= FLAG_GOAWAY_SENT;
    auto frame = make_goaway_frame(static_cast<uint32_t>(max_remote_stream_id_), error_code);
    tx_plain.append(reinterpret_cast<const char*>(frame.data()), frame.size());
}

void FastH2Conn::append_rst_stream(int32_t sid, uint32_t error_code, std::string& tx_plain) noexcept {
    auto frame = make_rst_frame(static_cast<uint32_t>(sid), error_code);
    tx_plain.append(reinterpret_cast<const char*>(frame.data()), frame.size());
}

void FastH2Conn::append_settings_ack(std::string& tx_plain) noexcept {
    static constexpr uint8_t kAck[9] = {0, 0, 0, 0x4, 0x1, 0, 0, 0, 0};
    tx_plain.append(reinterpret_cast<const char*>(kAck), 9);
}

void FastH2Conn::append_ping_ack(const uint8_t* opaque8, std::string& tx_plain) noexcept {
    append_frame_hdr(tx_plain, 8, static_cast<uint8_t>(FrameType::PING), Flags::ACK, 0);
    tx_plain.append(reinterpret_cast<const char*>(opaque8), 8);
}

void FastH2Conn::append_window_update(int32_t sid, uint32_t inc, std::string& tx_plain) noexcept {
    append_frame_hdr(tx_plain, 4, static_cast<uint8_t>(FrameType::WINDOW_UPDATE), Flags::NONE, static_cast<uint32_t>(sid));
    uint32_t net_inc = htonl(inc & 0x7FFFFFFFU);
    tx_plain.append(reinterpret_cast<const char*>(&net_inc), 4);
}

void FastH2Conn::send_initial_settings() noexcept {
    auto& tx_plain = g_h2_scratch.tx_plain;
    auto& tx_wire = g_h2_scratch.tx_wire;
    tx_plain.clear();
    tx_wire.clear();

    // Server SETTINGS: MAX_CONCURRENT_STREAMS (3), INITIAL_WINDOW_SIZE (4) -> 12 bytes payload
    append_frame_hdr(tx_plain, 12, static_cast<uint8_t>(FrameType::SETTINGS), Flags::NONE, 0);
    uint8_t entries[12];
    const uint16_t id1 = htons(SettingsId::MAX_CONCURRENT_STREAMS);
    const uint32_t v1 = htonl(config_->h2_max_concurrent_streams);
    const uint16_t id2 = htons(SettingsId::INITIAL_WINDOW_SIZE);
    const uint32_t v2 = htonl(config_->h2_initial_window_size);
    std::memcpy(entries + 0, &id1, 2);
    std::memcpy(entries + 2, &v1, 4);
    std::memcpy(entries + 6, &id2, 2);
    std::memcpy(entries + 8, &v2, 4);
    tx_plain.append(reinterpret_cast<const char*>(entries), 12);

    if (!flush_tx(tx_plain, tx_wire)) {
        begin_close();
    }
    trim_scratch(tx_plain);
    trim_scratch(tx_wire);
}

void FastH2Conn::start(std::string initial_data) noexcept {
    ++inflight_;
    send_initial_settings();
    if (!(flags_ & FLAG_CLOSING) && !initial_data.empty()) {
        process_plain_bytes(initial_data, -1);
    }
    --inflight_;
    if (!(flags_ & (FLAG_CLOSING | FLAG_PAUSED_RECV | FLAG_ARMED))) {
        rearm_recv();
    } else {
        maybe_destroy();
    }
}

void FastH2Conn::start_tls(std::string initial_ciphertext) noexcept {
    ++inflight_;
    // Queue initial server SETTINGS before processing client ciphertext (coalesced into first flush!)
    auto& tx_plain = g_h2_scratch.tx_plain;
    tx_plain.clear();
    append_frame_hdr(tx_plain, 12, static_cast<uint8_t>(FrameType::SETTINGS), Flags::NONE, 0);
    uint8_t entries[12];
    const uint16_t id1 = htons(SettingsId::MAX_CONCURRENT_STREAMS);
    const uint32_t v1 = htonl(config_->h2_max_concurrent_streams);
    const uint16_t id2 = htons(SettingsId::INITIAL_WINDOW_SIZE);
    const uint32_t v2 = htonl(config_->h2_initial_window_size);
    std::memcpy(entries + 0, &id1, 2);
    std::memcpy(entries + 2, &v1, 4);
    std::memcpy(entries + 6, &id2, 2);
    std::memcpy(entries + 8, &v2, 4);
    tx_plain.append(reinterpret_cast<const char*>(entries), 12);

    auto& tx_wire = g_h2_scratch.tx_wire;
    tx_wire.clear();
    bool ok = flush_tx(tx_plain, tx_wire);
    trim_scratch(tx_plain);
    trim_scratch(tx_wire);
    if (!ok) {
        begin_close();
    } else if (!initial_ciphertext.empty()) {
        process_tls_bytes(initial_ciphertext, -1);
    }

    --inflight_;
    if (!(flags_ & (FLAG_CLOSING | FLAG_PAUSED_RECV | FLAG_ARMED))) {
        rearm_recv();
    } else {
        maybe_destroy();
    }
}

bool FastH2Conn::flush_tx(std::string& tx_plain, std::string& tx_wire) noexcept {
    std::string_view wire;
    if (tls_ && !tls_->ktls_tx) {
        if (!tx_plain.empty()) {
            if (!net::tls::encrypt_tls13_parts(conn_id_, *tls_, tx_plain, {}, tx_wire)) {
                tx_plain.clear();
                tx_wire.clear();
                return false;
            }
            tx_plain.clear();
        }
        wire = tx_wire;
    } else {
        wire = tx_plain;
    }
    if (wire.empty()) return true;

    if ((flags_ & FLAG_PAUSED_RECV) || !tx_pending_.empty()) {
        tx_pending_.append(wire);
        tx_plain.clear();
        tx_wire.clear();
        return true;
    }

    int sent = core::IoEngine::send_now(fd_, wire.data(), wire.size());
    if (sent == static_cast<int>(wire.size())) [[likely]] {
        tx_plain.clear();
        tx_wire.clear();
        return true;
    }
    if (sent < 0 && !is_transient_send_error(sent)) {
        tx_plain.clear();
        tx_wire.clear();
        return false;
    }

    size_t done = sent > 0 ? static_cast<size_t>(sent) : 0;
    tx_pending_.append(wire.data() + done, wire.size() - done);
    tx_plain.clear();
    tx_wire.clear();

    if (!(flags_ & FLAG_PAUSED_RECV)) {
        flags_ |= FLAG_PAUSED_RECV;
        if ((flags_ & FLAG_ARMED) && !(flags_ & FLAG_CANCEL_RECV)) {
            flags_ |= FLAG_CANCEL_RECV;
            loop_->engine().cancel_raw_multishot_recv(*this);
        }
        ++inflight_;
        std::string pending;
        pending.swap(tx_pending_);
        loop_->spawn(run_async_flush(this, std::move(pending), false));
    }
    return true;
}

template <typename EncodeFn>
void FastH2Conn::append_headers_or_continuation(int32_t sid,
                                                uint8_t base_flags,
                                                std::string& tx_plain,
                                                EncodeFn&& encode_fn) const noexcept {
    const size_t hdr_off = tx_plain.size();
    append_frame_hdr(tx_plain, 0, static_cast<uint8_t>(FrameType::HEADERS), Flags::NONE, static_cast<uint32_t>(sid));
    encode_fn(tx_plain);
    const uint32_t hlen = static_cast<uint32_t>(tx_plain.size() - hdr_off - 9);
    const size_t max_frame = peer_max_frame_size_;
    if (hlen <= max_frame) [[likely]] {
        patch_frame_hdr_len(tx_plain, hdr_off, hlen, static_cast<uint8_t>(Flags::END_HEADERS | base_flags));
        return;
    }

    // Header block exceeds peer MAX_FRAME_SIZE: split into HEADERS + CONTINUATION frames.
    std::string block(tx_plain.data() + hdr_off + 9, hlen);
    tx_plain.resize(hdr_off);
    const size_t first_chunk = std::min(block.size(), max_frame);
    append_frame_hdr(
        tx_plain, static_cast<uint32_t>(first_chunk), static_cast<uint8_t>(FrameType::HEADERS), base_flags, static_cast<uint32_t>(sid));
    tx_plain.append(block.data(), first_chunk);

    size_t off = first_chunk;
    while (off < block.size()) {
        const size_t chunk = std::min(block.size() - off, max_frame);
        const bool is_last = (off + chunk == block.size());
        append_frame_hdr(tx_plain,
                         static_cast<uint32_t>(chunk),
                         static_cast<uint8_t>(FrameType::CONTINUATION),
                         is_last ? Flags::END_HEADERS : Flags::NONE,
                         static_cast<uint32_t>(sid));
        tx_plain.append(block.data() + off, chunk);
        off += chunk;
    }
}

void FastH2Conn::cancel_active_stream(ActiveH2Stream* s) noexcept {
    if (!s) return;
    s->reset = true;
    auto inbound = s->grpc_inbound;
    auto waiter = std::exchange(s->tx_window_waiter, nullptr);
    if (waiter && tx_waiter_count_ > 0) --tx_waiter_count_;
    if (inbound) inbound->set_eof();
    if (waiter) waiter.resume();
}

bool FastH2Conn::cancel_and_maybe_retire_stream(int32_t sid,
                                                ActiveH2Stream* s,
                                                std::string& tx_plain,
                                                std::string& tx_wire) noexcept {
    closed_ids_.insert(sid);
    if (!s) return true;
    const bool was_async = s->is_async;
    if (was_async && (!tx_plain.empty() || !tx_wire.empty())) {
        if (!flush_tx(tx_plain, tx_wire)) {
            return false;
        }
    }
    cancel_active_stream(s);
    if (!was_async) release_active_stream(erase_active(sid));
    return true;
}

void FastH2Conn::wake_tx_window_waiters(std::string& tx_plain, std::string& tx_wire) noexcept {
    if (tx_waiter_count_ == 0 || conn_tx_window_ <= 0 || (flags_ & FLAG_CLOSING)) return;
    std::vector<std::coroutine_handle<>> ready;
    for (size_t i = 0; i < active_cap_; ++i) {
        if (active_slots_[i].sid > 0 && active_slots_[i].val) {
            ActiveH2Stream* s = active_slots_[i].val;
            if (s->tx_window_waiter && (s->reset || s->tx_window > 0)) {
                ready.push_back(std::exchange(s->tx_window_waiter, nullptr));
                if (tx_waiter_count_ > 0) --tx_waiter_count_;
            }
        }
    }
    if (ready.empty()) return;
    ++inflight_;
    if (!tx_plain.empty() || !tx_wire.empty()) {
        if (!flush_tx(tx_plain, tx_wire)) {
            begin_close();
            for (auto h : ready) {
                if (h) h.resume();
            }
            --inflight_;
            maybe_destroy();
            return;
        }
    }
    for (auto h : ready) {
        if (h) h.resume();
    }
    --inflight_;
    maybe_destroy();
}

void FastH2Conn::emit_sync_response(int32_t sid,
                                    const Request& req,
                                    Response& res,
                                    std::string& tx_plain,
                                    std::string& tx_wire) noexcept {
    const std::string_view body = (req.method() == Method::HEAD || res.is_trailers_only())
                                      ? std::string_view{}
                                      : res.body();
    const bool has_trailers = res.has_trailers();
    const bool trailers_only = res.is_trailers_only();
    const bool immediate_end_stream = (body.empty() && (!has_trailers || trailers_only));

    append_headers_or_continuation(
        sid, immediate_end_stream ? Flags::END_STREAM : Flags::NONE, tx_plain, [&](std::string& dst) {
            hpack_encode_response(res, !has_trailers && !trailers_only, trailers_only, alt_svc_hdr_, dst);
        });

    if (immediate_end_stream) {
        closed_ids_.insert(sid);
        if (tx_plain.size() >= H2_TX_FLUSH_THRESHOLD || tx_wire.size() >= H2_TX_FLUSH_THRESHOLD) {
            if (!flush_tx(tx_plain, tx_wire)) begin_close();
        }
        return;
    }

    const int64_t stream_win = static_cast<int64_t>(peer_initial_window_);
    const int64_t avail = std::min(conn_tx_window_, stream_win);
    const bool fits_window = (static_cast<int64_t>(body.size()) <= avail);

    if (fits_window) {
        conn_tx_window_ -= static_cast<int64_t>(body.size());
        size_t off = 0;
        const size_t max_frame = peer_max_frame_size_;
        const bool scatter_tls = (tls_ && !tls_->ktls_tx && body.size() >= 1024);

        while (off < body.size()) {
            size_t chunk = std::min(body.size() - off, max_frame);
            if (scatter_tls) {
                const size_t rem_in_rec = net::tls::TLS13_MAX_PLAINTEXT_RECORD - (tx_plain.size() % net::tls::TLS13_MAX_PLAINTEXT_RECORD);
                if (rem_in_rec > 9) {
                    chunk = std::min(chunk, rem_in_rec - 9);
                } else {
                    chunk = std::min(chunk, net::tls::TLS13_MAX_PLAINTEXT_RECORD - 9);
                }
            }
            const bool is_last = (off + chunk == body.size());
            const uint8_t dflags = (is_last && !has_trailers) ? Flags::END_STREAM : Flags::NONE;

            if (scatter_tls) {
                append_frame_hdr(tx_plain, static_cast<uint32_t>(chunk), static_cast<uint8_t>(FrameType::DATA), dflags, static_cast<uint32_t>(sid));
                if (!net::tls::encrypt_tls13_parts(conn_id_, *tls_, tx_plain, body.substr(off, chunk), tx_wire)) {
                    tx_plain.clear();
                    tx_wire.clear();
                    begin_close();
                    return;
                }
                tx_plain.clear();
                if (tx_wire.size() >= H2_TX_FLUSH_THRESHOLD) {
                    if (!flush_tx(tx_plain, tx_wire)) {
                        begin_close();
                        return;
                    }
                }
            } else {
                const size_t old_sz = tx_plain.size();
                const uint32_t uchunk = static_cast<uint32_t>(chunk);
                const uint32_t usid = static_cast<uint32_t>(sid) & 0x7FFFFFFFU;
                tx_plain.resize_and_overwrite(old_sz + 9 + chunk, [&](char* dst, size_t n) noexcept -> size_t {
                    char* w = dst + old_sz;
                    w[0] = static_cast<char>((uchunk >> 16) & 0xFFU);
                    w[1] = static_cast<char>((uchunk >> 8) & 0xFFU);
                    w[2] = static_cast<char>(uchunk & 0xFFU);
                    w[3] = static_cast<char>(FrameType::DATA);
                    w[4] = static_cast<char>(dflags);
                    uint32_t net_sid = htonl(usid);
                    std::memcpy(w + 5, &net_sid, 4);
                    if (chunk > 0) std::memcpy(w + 9, body.data() + off, chunk);
                    return n;
                });
                if (tx_plain.size() >= H2_TX_FLUSH_THRESHOLD) {
                    if (!flush_tx(tx_plain, tx_wire)) {
                        begin_close();
                        return;
                    }
                }
            }
            off += chunk;
        }

        if (has_trailers) {
            append_headers_or_continuation(sid, Flags::END_STREAM, tx_plain, [&](std::string& dst) {
                hpack_encode_trailers(res.trailers(), dst);
            });
        }
        closed_ids_.insert(sid);
        if (tx_plain.size() >= H2_TX_FLUSH_THRESHOLD || tx_wire.size() >= H2_TX_FLUSH_THRESHOLD) {
            if (!flush_tx(tx_plain, tx_wire)) begin_close();
        }
        return;
    }

    // Window smaller than body: enqueue on an ActiveH2Stream and send what fits
    ActiveH2Stream* s = acquire_active_stream(sid, stream_win, static_cast<int64_t>(config_->h2_initial_window_size));
    s->res = std::move(res);
    s->req.set_method(req.method());
    s->req_complete = true;
    s->tx_headers_sent = true;
    s->res_submitted = true;
    const std::string_view moved_body =
        (req.method() == Method::HEAD || s->res.is_trailers_only()) ? std::string_view{} : s->res.body();
    s->tx_body_buf.assign(moved_body.data(), moved_body.size());
    s->tx_body_off = 0;
    insert_active(sid, s);
    drain_tx_windows(tx_plain, tx_wire);
}

void FastH2Conn::drain_tx_windows(std::string& tx_plain, std::string& tx_wire) noexcept {
    if (active_count_ == 0 || conn_tx_window_ <= 0) return;

    std::array<int32_t, 32> finished_stack;
    size_t finished_n = 0;
    std::vector<int32_t> finished_heap;

    for (size_t i = 0; i < active_cap_ && conn_tx_window_ > 0; ++i) {
        if (active_slots_[i].sid <= 0) continue;
        ActiveH2Stream* s = active_slots_[i].val;
        if (!s || s->is_async || !s->tx_headers_sent || s->reset) continue;

        const char* data_ptr = nullptr;
        size_t total_len = 0;
        if (s->is_file) {
            data_ptr = s->file_data;
            total_len = s->file_size;
        } else {
            data_ptr = s->tx_body_buf.data();
            total_len = s->tx_body_buf.size();
        }

        size_t& off = s->is_file ? s->file_offset : s->tx_body_off;
        while (off < total_len && conn_tx_window_ > 0 && s->tx_window > 0) {
            const int64_t allow = std::min(conn_tx_window_, s->tx_window);
            const size_t chunk = std::min({total_len - off, static_cast<size_t>(peer_max_frame_size_), static_cast<size_t>(allow)});
            const bool is_last = (off + chunk == total_len);
            const uint8_t dflags = (is_last && !s->res.has_trailers()) ? Flags::END_STREAM : Flags::NONE;
            append_frame_hdr(tx_plain, static_cast<uint32_t>(chunk), static_cast<uint8_t>(FrameType::DATA), dflags, static_cast<uint32_t>(s->sid));
            tx_plain.append(data_ptr + off, chunk);
            off += chunk;
            conn_tx_window_ -= static_cast<int64_t>(chunk);
            s->tx_window -= static_cast<int64_t>(chunk);

            if (tx_plain.size() >= H2_TX_FLUSH_THRESHOLD) {
                if (!flush_tx(tx_plain, tx_wire)) {
                    begin_close();
                    return;
                }
            }
        }

        if (off >= total_len) {
            if (s->res.has_trailers() && !s->trailers_sent) {
                append_headers_or_continuation(s->sid, Flags::END_STREAM, tx_plain, [&](std::string& dst) {
                    hpack_encode_trailers(s->res.trailers(), dst);
                });
                s->trailers_sent = true;
            }
            if (!s->is_async) {
                if (finished_n < finished_stack.size() && finished_heap.empty()) {
                    finished_stack[finished_n++] = s->sid;
                } else {
                    if (finished_heap.empty()) {
                        finished_heap.assign(finished_stack.begin(), finished_stack.begin() + finished_n);
                    }
                    finished_heap.push_back(s->sid);
                }
            }
        }
    }

    auto retire = [&](int32_t fsid) {
        closed_ids_.insert(fsid);
        release_active_stream(erase_active(fsid));
    };
    if (!finished_heap.empty()) {
        for (int32_t fsid : finished_heap) retire(fsid);
    } else {
        for (size_t i = 0; i < finished_n; ++i) retire(finished_stack[i]);
    }
}

bool FastH2Conn::submit_active_response(ActiveH2Stream* s,
                                        std::string& tx_plain,
                                        std::string& tx_wire) noexcept {
    if (s->res.has_file() && s->req.method() != Method::HEAD && s->res.file_size() > 0) {
        size_t fsize = s->res.file_size();
        int ffd = -1;
        bool close_fd = false;
        if (s->res.file_handle() && s->res.file_handle()->is_valid()) {
            ffd = s->res.file_handle()->fd();
        } else if (!s->res.file_path().empty()) {
            ffd = ::open(s->res.file_path().c_str(), O_RDONLY | O_CLOEXEC);
            if (ffd >= 0) close_fd = true;
        }
        if (ffd >= 0) {
            void* mapped = ::mmap(nullptr, fsize, PROT_READ, MAP_SHARED, ffd, 0);
            if (close_fd) ::close(ffd);
            if (mapped != MAP_FAILED) {
                s->mmap_base = mapped;
                s->mmap_size = fsize;
                s->file_data = static_cast<const char*>(mapped);
                s->file_size = fsize;
                s->file_offset = 0;
                s->is_file = true;
                ::madvise(mapped, fsize, MADV_SEQUENTIAL | MADV_WILLNEED);
            }
        }
        if (!s->is_file) {
            if (!s->res.file_path().empty()) {
                std::ifstream ifs(s->res.file_path(), std::ios::binary);
                if (ifs) {
                    std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
                    s->res.body(std::move(content));
                } else {
                    s->res.status(StatusCode::NotFound).text("Not Found");
                }
            } else {
                s->res.status(StatusCode::NotFound).text("Not Found");
            }
        }
    }

    const bool has_trailers = s->res.has_trailers();
    const bool trailers_only = s->res.is_trailers_only();
    const bool suppress_body = (s->req.method() == Method::HEAD || trailers_only);
    const std::string_view body = (!s->is_file && !suppress_body) ? s->res.body() : std::string_view{};
    const bool has_body = s->is_file ? (!suppress_body && s->file_size > 0) : !body.empty();
    const bool immediate_end_stream = (!has_body && (!has_trailers || trailers_only));

    append_headers_or_continuation(
        s->sid, immediate_end_stream ? Flags::END_STREAM : Flags::NONE, tx_plain, [&](std::string& dst) {
            hpack_encode_response(s->res, !has_trailers && !trailers_only, trailers_only, alt_svc_hdr_, dst);
        });
    s->tx_headers_sent = true;

    if (immediate_end_stream) {
        closed_ids_.insert(s->sid);
        release_active_stream(erase_active(s->sid));
        return true;
    }
    if (!has_body && has_trailers) {
        append_headers_or_continuation(s->sid, Flags::END_STREAM, tx_plain, [&](std::string& dst) {
            hpack_encode_trailers(s->res.trailers(), dst);
        });
        s->trailers_sent = true;
        closed_ids_.insert(s->sid);
        release_active_stream(erase_active(s->sid));
        return true;
    }
    if (!s->is_file) {
        s->tx_body_buf.assign(body.data(), body.size());
        s->tx_body_off = 0;
    }
    const int32_t sid = s->sid;
    drain_tx_windows(tx_plain, tx_wire);
    return find_active(sid) == nullptr;
}

void FastH2Conn::dispatch_active_stream(ActiveH2Stream* s,
                                        std::string& tx_plain,
                                        std::string& tx_wire) noexcept {
    if (s->reset || s->res_submitted) return;
    s->res_submitted = true;

    if (s->http_error != StatusCode::Ok) {
        s->res.status(s->http_error).text(status_phrase(s->http_error));
        (void)submit_active_response(s, tx_plain, tx_wire);
        return;
    }

    if (!s->body_accum.empty()) {
        s->req.set_body(s->body_accum);
    }
    Context ctx(s->req, s->res, services_);
    Router::MatchResult match_res;
    const bool sync_ok = router_->dispatch_sync_or_match(s->req, s->res, ctx, match_res, &s->thrown_ex);
    s->matched = match_res.route_found ? match_res.handler : nullptr;
    if (sync_ok && (!s->matched || !s->matched->is_streaming())) {
        (void)submit_active_response(s, tx_plain, tx_wire);
        return;
    }

    s->is_async = true;
    if (s->thrown_ex) {
        s->saved_locals = ctx.take_locals();
    } else if (s->http_error == StatusCode::Ok && s->matched && s->matched->is_streaming()) {
        s->grpc_inbound = std::make_shared<grpc::GrpcInboundChannel>();
        s->grpc_inbound->set_eof();
        s->is_grpc_stream = true;
    }
    // Flush queued batch output before spawning so an inline completion cannot reorder wire frames.
    if (!flush_tx(tx_plain, tx_wire)) {
        begin_close();
        return;
    }
    ++inflight_;
    loop_->spawn(run_async_stream(this, s));
}

bool FastH2Conn::handle_headers_block(int32_t sid,
                                      const uint8_t* block,
                                      size_t block_len,
                                      bool end_stream,
                                      std::string& tx_plain,
                                      std::string& tx_wire,
                                      bool force_rst) noexcept {
    ActiveH2Stream* existing = find_active(sid);
    if (existing) {
        // Trailing HEADERS on open POST/gRPC stream
        if (existing->req_complete) {
            append_goaway(H2_ERR_STREAM_CLOSED, tx_plain);
            (void)flush_tx(tx_plain, tx_wire);
            begin_close();
            return false;
        }
        if (!end_stream) {
            append_goaway(H2_ERR_PROTOCOL_ERROR, tx_plain);
            (void)flush_tx(tx_plain, tx_wire);
            begin_close();
            return false;
        }
        auto& sc = g_h2_scratch;
        sc.reset_req_res(services_);
        HpackDecodedMeta meta;
        HpackStatus st = hpack_decode_request(
            block, block_len, dyn_table_, sc.req, sc.arena, sc.kArenaCap, sc.arena_used,
            sc.path_storage, sc.query_storage, sc.header_overflow, meta,
            config_->limits.max_headers_size, config_->limits.max_header_count,
            config_->limits.max_uri_length, config_->limits.max_body_size, /*trailers_only=*/true);
        if (st != HpackStatus::Ok || force_rst) {
            if (st == HpackStatus::CompressionError) {
                append_goaway(H2_ERR_COMPRESSION_ERROR, tx_plain);
                (void)flush_tx(tx_plain, tx_wire);
                begin_close();
                return false;
            }
            append_rst_stream(sid, H2_ERR_PROTOCOL_ERROR, tx_plain);
            if (!cancel_and_maybe_retire_stream(sid, existing, tx_plain, tx_wire)) {
                begin_close();
                return false;
            }
            return !(flags_ & FLAG_CLOSING);
        }
        if (existing->has_cl && existing->rx_data_bytes != existing->expected_cl) {
            append_rst_stream(sid, H2_ERR_PROTOCOL_ERROR, tx_plain);
            if (!cancel_and_maybe_retire_stream(sid, existing, tx_plain, tx_wire)) {
                begin_close();
                return false;
            }
            return !(flags_ & FLAG_CLOSING);
        }
        if (existing->grpc_inbound) {
            if (!flush_tx(tx_plain, tx_wire)) {
                begin_close();
                return false;
            }
            existing->grpc_inbound->set_eof();
            return !(flags_ & FLAG_CLOSING);
        } else {
            existing->req_complete = true;
            dispatch_active_stream(existing, tx_plain, tx_wire);
        }
        return true;
    }

    // New stream
    max_remote_stream_id_ = sid;
    auto& sc = g_h2_scratch;
    sc.reset_req_res(services_);
    HpackDecodedMeta meta;
    const uint64_t dyn_before = dyn_table_.generation();
    const bool can_cache = (!force_rst && block_len <= HpackBlockCache::kMaxRaw);
    HpackBlockCache::Slot* cache_slot = nullptr;
    bool from_cache = false;
    if (can_cache && hpack_cache_) {
        cache_slot = hpack_cache_->lookup(dyn_before, block, block_len, sc.req, meta);
        from_cache = (cache_slot != nullptr);
    }
    if (!from_cache) {
        HpackStatus st = hpack_decode_request(
            block, block_len, dyn_table_, sc.req, sc.arena, sc.kArenaCap, sc.arena_used,
            sc.path_storage, sc.query_storage, sc.header_overflow, meta,
            config_->limits.max_headers_size, config_->limits.max_header_count,
            config_->limits.max_uri_length, config_->limits.max_body_size);

        if (st != HpackStatus::Ok || force_rst) {
            if (st == HpackStatus::CompressionError) {
                append_goaway(H2_ERR_COMPRESSION_ERROR, tx_plain);
                (void)flush_tx(tx_plain, tx_wire);
                begin_close();
                return false;
            }
            append_rst_stream(sid, H2_ERR_PROTOCOL_ERROR, tx_plain);
            closed_ids_.insert(sid);
            return true;
        }
        if (can_cache && dyn_table_.generation() == dyn_before) {
            if (!hpack_cache_) hpack_cache_ = acquire_hpack_cache();
            cache_slot = hpack_cache_->store(dyn_before, block, block_len, sc.req, meta);
        }
    }

    if (!meta.is_connect && sc.req.path() == "*" && sc.req.method() != Method::OPTIONS) {
        append_rst_stream(sid, H2_ERR_PROTOCOL_ERROR, tx_plain);
        closed_ids_.insert(sid);
        return true;
    }

    if (active_count_ >= config_->h2_max_concurrent_streams) {
        append_rst_stream(sid, H2_ERR_REFUSED_STREAM, tx_plain);
        closed_ids_.insert(sid);
        return true;
    }

    if (end_stream) {
        if (meta.has_content_length && meta.content_length != 0) {
            append_rst_stream(sid, H2_ERR_PROTOCOL_ERROR, tx_plain);
            closed_ids_.insert(sid);
            return true;
        }
        if (meta.http_error != StatusCode::Ok) {
            sc.res.status(meta.http_error).text(status_phrase(meta.http_error));
            emit_sync_response(sid, sc.req, sc.res, tx_plain, tx_wire);
            return !(flags_ & FLAG_CLOSING);
        }

        std::exception_ptr sync_ex{nullptr};
        if (from_cache && cache_slot->cached_handler && cache_slot->cached_router == router_) [[likely]] {
            if (router_->dispatch_sync(sc.req, sc.res, services_, sc.ctx, cache_slot->cached_handler, &sync_ex)) [[likely]] {
                if (!sc.res.has_file()) {
                    emit_sync_response(sid, sc.req, sc.res, tx_plain, tx_wire);
                    return !(flags_ & FLAG_CLOSING);
                }
                ActiveH2Stream* s = acquire_active_stream(
                    sid, static_cast<int64_t>(peer_initial_window_), static_cast<int64_t>(config_->h2_initial_window_size));
                s->adopt_from_scratch(sc, meta);
                s->res = std::move(sc.res);
                s->req_complete = true;
                s->res_submitted = true;
                s->matched = cache_slot->cached_handler;
                insert_active(sid, s);
                (void)submit_active_response(s, tx_plain, tx_wire);
                return !(flags_ & FLAG_CLOSING);
            }
            if (sync_ex) {
                ActiveH2Stream* s = acquire_active_stream(
                    sid, static_cast<int64_t>(peer_initial_window_), static_cast<int64_t>(config_->h2_initial_window_size));
                s->adopt_from_scratch(sc, meta);
                s->res = std::move(sc.res);
                s->saved_locals = sc.ctx.take_locals();
                s->req_complete = true;
                s->res_submitted = true;
                s->is_async = true;
                s->matched = cache_slot->cached_handler;
                s->thrown_ex = std::move(sync_ex);
                insert_active(sid, s);
                if (!flush_tx(tx_plain, tx_wire)) {
                    begin_close();
                    return false;
                }
                ++inflight_;
                loop_->spawn(run_async_stream(this, s));
                return !(flags_ & FLAG_CLOSING);
            }
        }

        Router::MatchResult match_res;
        const bool sync_ok = router_->dispatch_sync_or_match(sc.req, sc.res, sc.ctx, match_res, &sync_ex);
        const Handler* h = match_res.route_found ? match_res.handler : nullptr;
        if (sync_ok && (!h || !h->is_streaming())) [[likely]] {
            if (cache_slot && h && !h->is_streaming() && h->is_sync() && sc.req.param_count() == 0) {
                cache_slot->cached_router = router_;
                cache_slot->cached_handler = h;
            }
            if (!sc.res.has_file()) {
                emit_sync_response(sid, sc.req, sc.res, tx_plain, tx_wire);
                return !(flags_ & FLAG_CLOSING);
            }
            ActiveH2Stream* s = acquire_active_stream(
                sid, static_cast<int64_t>(peer_initial_window_), static_cast<int64_t>(config_->h2_initial_window_size));
            s->adopt_from_scratch(sc, meta);
            s->res = std::move(sc.res);
            s->req_complete = true;
            s->res_submitted = true;
            s->matched = h;
            insert_active(sid, s);
            (void)submit_active_response(s, tx_plain, tx_wire);
            return !(flags_ & FLAG_CLOSING);
        }

        // Async / SSE / streaming / throwing-sync fallback on HEADERS+END_STREAM
        ActiveH2Stream* s = acquire_active_stream(
            sid, static_cast<int64_t>(peer_initial_window_), static_cast<int64_t>(config_->h2_initial_window_size));
        s->adopt_from_scratch(sc, meta);
        s->req_complete = true;
        s->matched = h;
        if (sync_ex) {
            s->res = std::move(sc.res);
            s->saved_locals = sc.ctx.take_locals();
            s->res_submitted = true;
            s->is_async = true;
            s->thrown_ex = std::move(sync_ex);
            insert_active(sid, s);
            if (!flush_tx(tx_plain, tx_wire)) {
                begin_close();
                return false;
            }
            ++inflight_;
            loop_->spawn(run_async_stream(this, s));
            return !(flags_ & FLAG_CLOSING);
        }
        if (h && h->is_streaming()) {
            s->grpc_inbound = std::make_shared<grpc::GrpcInboundChannel>();
            s->grpc_inbound->set_eof();
            s->is_grpc_stream = true;
        }
        insert_active(sid, s);
        dispatch_active_stream(s, tx_plain, tx_wire);
        return !(flags_ & FLAG_CLOSING);
    }

    // Stream expects DATA frames (POST, gRPC, etc.)
    ActiveH2Stream* s = acquire_active_stream(
        sid, static_cast<int64_t>(peer_initial_window_), static_cast<int64_t>(config_->h2_initial_window_size));
    s->adopt_from_scratch(sc, meta);
    auto match_res = router_->match(s->req);
    s->matched = match_res.route_found ? match_res.handler : nullptr;
    if (s->http_error == StatusCode::Ok && s->matched && s->matched->is_streaming()) {
        s->grpc_inbound = std::make_shared<grpc::GrpcInboundChannel>();
        s->is_grpc_stream = true;
        s->is_async = true;
        insert_active(sid, s);
        if (!flush_tx(tx_plain, tx_wire)) {
            begin_close();
            return false;
        }
        ++inflight_;
        loop_->spawn(run_async_stream(this, s));
    } else {
        insert_active(sid, s);
    }
    return true;
}

void FastH2Conn::on_completion(int res, uint32_t cqe_flags) noexcept {
    const bool has_buf = (cqe_flags & CQE_F_BUFFER) != 0;
    const bool more = (cqe_flags & CQE_F_MORE) != 0;
    const int bid = has_buf ? static_cast<int>(cqe_flags >> 16) : -1;

    const bool was_cancelling = (flags_ & FLAG_CANCEL_RECV) != 0;
    if (!more) {
        flags_ &= ~(FLAG_ARMED | FLAG_CANCEL_RECV);
    }

    if (flags_ & FLAG_CLOSING) {
        if (has_buf && bid >= 0) loop_->buffer_pool().return_buffer(static_cast<uint16_t>(bid));
        maybe_destroy();
        return;
    }

    if (res <= 0) {
        if (has_buf && bid >= 0) loop_->buffer_pool().return_buffer(static_cast<uint16_t>(bid));
        if (res == -ENOBUFS) {
            if (!more) {
                ++inflight_;
                loop_->spawn(run_enobufs_rearm(this));
            }
            return;
        }
        if (res == -ECANCELED && (was_cancelling || (flags_ & FLAG_PAUSED_RECV))) {
            if (!(flags_ & (FLAG_CLOSING | FLAG_PAUSED_RECV | FLAG_ARMED))) {
                rearm_recv();
            } else {
                maybe_destroy();
            }
            return;
        }
        begin_close();
        return;
    }

    if (!has_buf || bid < 0) {
        begin_close();
        return;
    }

    ++inflight_;
    auto slice_span = loop_->buffer_pool().get_buffer(static_cast<uint16_t>(bid), res);
    std::string_view slice(reinterpret_cast<const char*>(slice_span.data()), slice_span.size());

    if (tls_) {
        process_tls_bytes(slice, bid);
    } else {
        process_plain_bytes(slice, bid);
    }

    --inflight_;
    if (!(flags_ & (FLAG_CLOSING | FLAG_PAUSED_RECV | FLAG_ARMED))) {
        rearm_recv();
    } else {
        maybe_destroy();
    }
}

void FastH2Conn::process_tls_bytes(std::string_view slice, int bid) noexcept {
    if (!tls_) return;
    bool using_accum = !tls_->rx_cipher_accum.empty();
    bool buffer_held = (bid >= 0);

    auto& pool = loop_->buffer_pool();
    auto release_bid = [&pool, &buffer_held, bid]() noexcept {
        if (buffer_held) {
            pool.return_buffer(static_cast<uint16_t>(bid));
            buffer_held = false;
        }
    };

    if (using_accum) {
        if (!slice.empty()) tls_->rx_cipher_accum.append(slice);
        release_bid();
    }

    std::string_view wire = using_accum ? std::string_view(tls_->rx_cipher_accum) : slice;
    auto& pt_buf = g_h2_scratch.tls_pt;
    auto& tx_tmp = g_h2_scratch.tls_tx_tmp;
    pt_buf.clear();
    tx_tmp.clear();

    bool close_req = false;
    size_t pos = net::tls::decrypt_tls13_wire(conn_id_, fd_, *tls_, wire, pt_buf, tx_tmp, close_req);
    trim_scratch(tx_tmp, 8192);

    if (pos == SIZE_MAX) {
        trim_scratch(pt_buf);
        release_bid();
        begin_close();
        return;
    }

    if (!using_accum) {
        if (pos < wire.size() && !close_req) {
            if (wire.size() - pos >= 5) {
                const auto* rem = reinterpret_cast<const uint8_t*>(wire.data() + pos);
                const size_t expected = 5 + ((static_cast<size_t>(rem[3]) << 8) | rem[4]);
                if (expected <= net::tls::TLS13_MAX_PLAINTEXT_RECORD + 261 && tls_->rx_cipher_accum.capacity() < expected) {
                    tls_->rx_cipher_accum.reserve(expected);
                }
            }
            tls_->rx_cipher_accum.assign(wire.substr(pos));
        }
    } else if (close_req || pos >= tls_->rx_cipher_accum.size()) {
        if (close_req || tls_->rx_cipher_accum.capacity() > 65536) std::string{}.swap(tls_->rx_cipher_accum);
        else tls_->rx_cipher_accum.clear();
    } else if (pos > 0) {
        tls_->rx_cipher_accum.erase(0, pos);
    }
    release_bid();

    if (!pt_buf.empty()) {
        process_plain_bytes(pt_buf, -1);
    }
    trim_scratch(pt_buf);

    if (close_req && !(flags_ & FLAG_CLOSING)) {
        begin_close();
    }
}

void FastH2Conn::process_plain_bytes(std::string_view slice, int bid) noexcept {
    bool using_accum = !rx_accum_.empty();
    bool buffer_held = (bid >= 0);

    auto& pool = loop_->buffer_pool();
    auto release_bid = [&pool, &buffer_held, bid]() noexcept {
        if (buffer_held) {
            pool.return_buffer(static_cast<uint16_t>(bid));
            buffer_held = false;
        }
    };

    if (using_accum) {
        if (!slice.empty()) rx_accum_.append(slice);
        release_bid();
    }

    std::string_view data = using_accum ? std::string_view(rx_accum_) : slice;
    const uint8_t* ptr = reinterpret_cast<const uint8_t*>(data.data());
    size_t len = data.size();
    size_t pos = 0;

    auto& tx_plain = g_h2_scratch.tx_plain;
    auto& tx_wire = g_h2_scratch.tx_wire;
    tx_plain.clear();
    tx_wire.clear();

    if (!(flags_ & FLAG_PREFACE_DONE)) {
        const size_t avail = len - pos;
        if (avail < CLIENT_PREFACE.size()) {
            if (std::memcmp(ptr + pos, CLIENT_PREFACE.data(), avail) != 0) {
                append_goaway(H2_ERR_PROTOCOL_ERROR, tx_plain);
                (void)flush_tx(tx_plain, tx_wire);
                trim_scratch(tx_plain);
                trim_scratch(tx_wire);
                release_bid();
                begin_close();
                return;
            }
            if (!using_accum) rx_accum_.assign(data.substr(pos));
            release_bid();
            return;
        }
        if (std::memcmp(ptr + pos, CLIENT_PREFACE.data(), CLIENT_PREFACE.size()) != 0) {
            append_goaway(H2_ERR_PROTOCOL_ERROR, tx_plain);
            (void)flush_tx(tx_plain, tx_wire);
            trim_scratch(tx_plain);
            trim_scratch(tx_wire);
            release_bid();
            begin_close();
            return;
        }
        pos += CLIENT_PREFACE.size();
        flags_ |= (FLAG_PREFACE_DONE | FLAG_EXPECT_SETTINGS);
    }

    while (pos + 9 <= len) {
        const uint8_t* fp = ptr + pos;
        const uint32_t flen = (static_cast<uint32_t>(fp[0]) << 16) |
                              (static_cast<uint32_t>(fp[1]) << 8) |
                              static_cast<uint32_t>(fp[2]);
        const FrameType ftype = static_cast<FrameType>(fp[3]);
        const uint8_t fflags = fp[4];
        uint32_t raw_sid;
        std::memcpy(&raw_sid, fp + 5, 4);
        const int32_t sid = static_cast<int32_t>(ntohl(raw_sid) & 0x7FFFFFFFU);

        if (flen > H2_MAX_FRAME_SIZE_LOCAL) {
            append_goaway(H2_ERR_FRAME_SIZE_ERROR, tx_plain);
            (void)flush_tx(tx_plain, tx_wire);
            trim_scratch(tx_plain);
            trim_scratch(tx_wire);
            release_bid();
            begin_close();
            return;
        }

        if (pos + 9 + flen > len) {
            break;
        }

        const uint8_t* payload = fp + 9;
        pos += 9 + flen;

        if (flags_ & FLAG_EXPECT_SETTINGS) {
            if (ftype != FrameType::SETTINGS || (fflags & Flags::ACK) != 0 || sid != 0) {
                append_goaway(H2_ERR_PROTOCOL_ERROR, tx_plain);
                (void)flush_tx(tx_plain, tx_wire);
                trim_scratch(tx_plain);
                trim_scratch(tx_wire);
                release_bid();
                begin_close();
                return;
            }
            flags_ &= ~FLAG_EXPECT_SETTINGS;
        }

        if (cont_sid_ != 0 && (ftype != FrameType::CONTINUATION || sid != cont_sid_)) {
            append_goaway(H2_ERR_PROTOCOL_ERROR, tx_plain);
            (void)flush_tx(tx_plain, tx_wire);
            trim_scratch(tx_plain);
            trim_scratch(tx_wire);
            release_bid();
            begin_close();
            return;
        }

        switch (ftype) {
            case FrameType::HEADERS: {
                if (sid == 0 || (sid & 1) == 0) {
                    append_goaway(H2_ERR_PROTOCOL_ERROR, tx_plain);
                    (void)flush_tx(tx_plain, tx_wire);
                    trim_scratch(tx_plain);
                    trim_scratch(tx_wire);
                    release_bid();
                    begin_close();
                    return;
                }
                if (closed_ids_.contains(sid)) {
                    append_goaway(H2_ERR_STREAM_CLOSED, tx_plain);
                    (void)flush_tx(tx_plain, tx_wire);
                    trim_scratch(tx_plain);
                    trim_scratch(tx_wire);
                    release_bid();
                    begin_close();
                    return;
                }
                if (!find_active(sid) && sid <= max_remote_stream_id_) {
                    append_goaway(H2_ERR_PROTOCOL_ERROR, tx_plain);
                    (void)flush_tx(tx_plain, tx_wire);
                    trim_scratch(tx_plain);
                    trim_scratch(tx_wire);
                    release_bid();
                    begin_close();
                    return;
                }

                size_t off = 0;
                size_t pad_len = 0;
                if (fflags & Flags::PADDED) {
                    if (off >= flen) {
                        append_goaway(H2_ERR_PROTOCOL_ERROR, tx_plain);
                        (void)flush_tx(tx_plain, tx_wire);
                        trim_scratch(tx_plain);
                        trim_scratch(tx_wire);
                        release_bid();
                        begin_close();
                        return;
                    }
                    pad_len = payload[off++];
                }
                bool header_stream_err = false;
                if (fflags & Flags::PRIORITY) {
                    if (off + 5 > flen) {
                        append_goaway(H2_ERR_FRAME_SIZE_ERROR, tx_plain);
                        (void)flush_tx(tx_plain, tx_wire);
                        trim_scratch(tx_plain);
                        trim_scratch(tx_wire);
                        release_bid();
                        begin_close();
                        return;
                    }
                    uint32_t dep_raw;
                    std::memcpy(&dep_raw, payload + off, 4);
                    const int32_t dep = static_cast<int32_t>(ntohl(dep_raw) & 0x7FFFFFFFU);
                    off += 5;
                    if (dep == sid) {
                        header_stream_err = true;
                    }
                }
                if (off + pad_len > flen) {
                    append_goaway(H2_ERR_PROTOCOL_ERROR, tx_plain);
                    (void)flush_tx(tx_plain, tx_wire);
                    trim_scratch(tx_plain);
                    trim_scratch(tx_wire);
                    release_bid();
                    begin_close();
                    return;
                }
                const uint8_t* frag = payload + off;
                const size_t frag_len = flen - off - pad_len;

                if (!(fflags & Flags::END_HEADERS)) {
                    cont_sid_ = sid;
                    cont_end_stream_ = (fflags & Flags::END_STREAM) != 0;
                    cont_stream_err_ = header_stream_err;
                    cont_count_ = 1;
                    cont_buf_.assign(reinterpret_cast<const char*>(frag), frag_len);
                    if (sid > max_remote_stream_id_) max_remote_stream_id_ = sid;
                } else {
                    if (!handle_headers_block(sid, frag, frag_len, (fflags & Flags::END_STREAM) != 0,
                                              tx_plain, tx_wire, header_stream_err)) {
                        trim_scratch(tx_plain);
                        trim_scratch(tx_wire);
                        release_bid();
                        return;
                    }
                }
                break;
            }

            case FrameType::CONTINUATION: {
                if (cont_sid_ == 0 || sid != cont_sid_) {
                    append_goaway(H2_ERR_PROTOCOL_ERROR, tx_plain);
                    (void)flush_tx(tx_plain, tx_wire);
                    trim_scratch(tx_plain);
                    trim_scratch(tx_wire);
                    release_bid();
                    begin_close();
                    return;
                }
                if (++cont_count_ > 8) {
                    append_goaway(H2_ERR_ENHANCE_YOUR_CALM, tx_plain);
                    (void)flush_tx(tx_plain, tx_wire);
                    trim_scratch(tx_plain);
                    trim_scratch(tx_wire);
                    release_bid();
                    begin_close();
                    return;
                }
                if (cont_buf_.size() + flen > config_->limits.max_headers_size + 4096) {
                    append_goaway(H2_ERR_ENHANCE_YOUR_CALM, tx_plain);
                    (void)flush_tx(tx_plain, tx_wire);
                    trim_scratch(tx_plain);
                    trim_scratch(tx_wire);
                    release_bid();
                    begin_close();
                    return;
                }
                cont_buf_.append(reinterpret_cast<const char*>(payload), flen);
                if (fflags & Flags::END_HEADERS) {
                    const int32_t csid = cont_sid_;
                    const bool cend = cont_end_stream_;
                    const bool cforce_rst = cont_stream_err_;
                    cont_sid_ = 0;
                    cont_stream_err_ = false;
                    bool ok = handle_headers_block(csid,
                                                   reinterpret_cast<const uint8_t*>(cont_buf_.data()),
                                                   cont_buf_.size(), cend, tx_plain, tx_wire, cforce_rst);
                    trim_scratch(cont_buf_, 16384);
                    if (!ok) {
                        trim_scratch(tx_plain);
                        trim_scratch(tx_wire);
                        release_bid();
                        return;
                    }
                }
                break;
            }

            case FrameType::DATA: {
                if (sid == 0) {
                    append_goaway(H2_ERR_PROTOCOL_ERROR, tx_plain);
                    (void)flush_tx(tx_plain, tx_wire);
                    trim_scratch(tx_plain);
                    trim_scratch(tx_wire);
                    release_bid();
                    begin_close();
                    return;
                }
                size_t off = 0;
                size_t pad_len = 0;
                if (fflags & Flags::PADDED) {
                    if (flen == 0) {
                        append_goaway(H2_ERR_PROTOCOL_ERROR, tx_plain);
                        (void)flush_tx(tx_plain, tx_wire);
                        trim_scratch(tx_plain);
                        trim_scratch(tx_wire);
                        release_bid();
                        begin_close();
                        return;
                    }
                    pad_len = payload[0];
                    off = 1;
                    if (off + pad_len > flen) {
                        append_goaway(H2_ERR_PROTOCOL_ERROR, tx_plain);
                        (void)flush_tx(tx_plain, tx_wire);
                        trim_scratch(tx_plain);
                        trim_scratch(tx_wire);
                        release_bid();
                        begin_close();
                        return;
                    }
                }
                conn_rx_window_ -= static_cast<int64_t>(flen);
                if (conn_rx_window_ < 0) {
                    append_goaway(H2_ERR_FLOW_CONTROL_ERROR, tx_plain);
                    (void)flush_tx(tx_plain, tx_wire);
                    trim_scratch(tx_plain);
                    trim_scratch(tx_wire);
                    release_bid();
                    begin_close();
                    return;
                }
                if (conn_rx_window_ <= 32768) {
                    const uint32_t inc = static_cast<uint32_t>(65535 - conn_rx_window_);
                    if (inc > 0) {
                        append_window_update(0, inc, tx_plain);
                        conn_rx_window_ += inc;
                    }
                }

                ActiveH2Stream* s = find_active(sid);
                if (!s) {
                    if (sid > max_remote_stream_id_ && !closed_ids_.contains(sid)) {
                        append_goaway(H2_ERR_PROTOCOL_ERROR, tx_plain);
                        (void)flush_tx(tx_plain, tx_wire);
                        trim_scratch(tx_plain);
                        trim_scratch(tx_wire);
                        release_bid();
                        begin_close();
                        return;
                    }
                    append_rst_stream(sid, H2_ERR_STREAM_CLOSED, tx_plain);
                    break;
                }
                if (s->req_complete && !s->grpc_inbound) {
                    append_rst_stream(sid, H2_ERR_STREAM_CLOSED, tx_plain);
                    if (!cancel_and_maybe_retire_stream(sid, s, tx_plain, tx_wire)) {
                        trim_scratch(tx_plain);
                        trim_scratch(tx_wire);
                        release_bid();
                        begin_close();
                        return;
                    }
                    break;
                }

                s->rx_window -= static_cast<int64_t>(flen);
                if (s->rx_window < 0) {
                    append_rst_stream(sid, H2_ERR_FLOW_CONTROL_ERROR, tx_plain);
                    if (!cancel_and_maybe_retire_stream(sid, s, tx_plain, tx_wire)) {
                        trim_scratch(tx_plain);
                        trim_scratch(tx_wire);
                        release_bid();
                        begin_close();
                        return;
                    }
                    break;
                }

                const uint8_t* data_bytes = payload + off;
                const size_t data_len = flen - off - pad_len;
                s->rx_data_bytes += data_len;

                if (s->grpc_inbound) {
                    if ((fflags & Flags::END_STREAM) && s->has_cl && s->rx_data_bytes != s->expected_cl) {
                        append_rst_stream(sid, H2_ERR_PROTOCOL_ERROR, tx_plain);
                        if (!cancel_and_maybe_retire_stream(sid, s, tx_plain, tx_wire)) {
                            trim_scratch(tx_plain);
                            trim_scratch(tx_wire);
                            release_bid();
                            begin_close();
                            return;
                        }
                        break;
                    }
                    if (!(fflags & Flags::END_STREAM) &&
                        s->rx_window <= static_cast<int64_t>(config_->h2_initial_window_size / 2)) {
                        const uint32_t inc = static_cast<uint32_t>(config_->h2_initial_window_size - s->rx_window);
                        if (inc > 0) {
                            append_window_update(sid, inc, tx_plain);
                            s->rx_window += inc;
                        }
                    }
                    if (!flush_tx(tx_plain, tx_wire)) {
                        trim_scratch(tx_plain);
                        trim_scratch(tx_wire);
                        release_bid();
                        begin_close();
                        return;
                    }
                    auto inbound = s->grpc_inbound;
                    if (data_len > 0) {
                        inbound->push_data(data_bytes, data_len);
                    }
                    if ((fflags & Flags::END_STREAM) && !(flags_ & FLAG_CLOSING)) {
                        inbound->set_eof();
                    }
                    break;
                }

                if (s->body_accum.size() + data_len > config_->limits.max_body_size) {
                    if (s->http_error == StatusCode::Ok) s->http_error = StatusCode::PayloadTooLarge;
                } else if (data_len > 0) {
                    s->body_accum.append(reinterpret_cast<const char*>(data_bytes), data_len);
                }

                if (!(fflags & Flags::END_STREAM) && s->rx_window <= static_cast<int64_t>(config_->h2_initial_window_size / 2)) {
                    const uint32_t inc = static_cast<uint32_t>(config_->h2_initial_window_size - s->rx_window);
                    if (inc > 0) {
                        append_window_update(sid, inc, tx_plain);
                        s->rx_window += inc;
                    }
                }

                if (fflags & Flags::END_STREAM) {
                    if (s->has_cl && s->rx_data_bytes != s->expected_cl) {
                        append_rst_stream(sid, H2_ERR_PROTOCOL_ERROR, tx_plain);
                        if (!cancel_and_maybe_retire_stream(sid, s, tx_plain, tx_wire)) {
                            trim_scratch(tx_plain);
                            trim_scratch(tx_wire);
                            release_bid();
                            begin_close();
                            return;
                        }
                        break;
                    }
                    s->req_complete = true;
                    dispatch_active_stream(s, tx_plain, tx_wire);
                }
                break;
            }

            case FrameType::PRIORITY: {
                if (sid == 0) {
                    append_goaway(H2_ERR_PROTOCOL_ERROR, tx_plain);
                    (void)flush_tx(tx_plain, tx_wire);
                    trim_scratch(tx_plain);
                    trim_scratch(tx_wire);
                    release_bid();
                    begin_close();
                    return;
                }
                if (flen != 5) {
                    append_goaway(H2_ERR_FRAME_SIZE_ERROR, tx_plain);
                    (void)flush_tx(tx_plain, tx_wire);
                    trim_scratch(tx_plain);
                    trim_scratch(tx_wire);
                    release_bid();
                    begin_close();
                    return;
                }
                uint32_t dep_raw;
                std::memcpy(&dep_raw, payload, 4);
                const int32_t dep = static_cast<int32_t>(ntohl(dep_raw) & 0x7FFFFFFFU);
                if (dep == sid) {
                    append_rst_stream(sid, H2_ERR_PROTOCOL_ERROR, tx_plain);
                    if (!cancel_and_maybe_retire_stream(sid, find_active(sid), tx_plain, tx_wire)) {
                        trim_scratch(tx_plain);
                        trim_scratch(tx_wire);
                        release_bid();
                        begin_close();
                        return;
                    }
                }
                break;
            }

            case FrameType::RST_STREAM: {
                if (sid == 0) {
                    append_goaway(H2_ERR_PROTOCOL_ERROR, tx_plain);
                    (void)flush_tx(tx_plain, tx_wire);
                    trim_scratch(tx_plain);
                    trim_scratch(tx_wire);
                    release_bid();
                    begin_close();
                    return;
                }
                if (flen != 4) {
                    append_goaway(H2_ERR_FRAME_SIZE_ERROR, tx_plain);
                    (void)flush_tx(tx_plain, tx_wire);
                    trim_scratch(tx_plain);
                    trim_scratch(tx_wire);
                    release_bid();
                    begin_close();
                    return;
                }
                if (sid > max_remote_stream_id_ && !closed_ids_.contains(sid)) {
                    append_goaway(H2_ERR_PROTOCOL_ERROR, tx_plain);
                    (void)flush_tx(tx_plain, tx_wire);
                    trim_scratch(tx_plain);
                    trim_scratch(tx_wire);
                    release_bid();
                    begin_close();
                    return;
                }
                if (++rst_count_ > config_->rst_burst_limit) {
                    append_goaway(H2_ERR_ENHANCE_YOUR_CALM, tx_plain);
                    (void)flush_tx(tx_plain, tx_wire);
                    trim_scratch(tx_plain);
                    trim_scratch(tx_wire);
                    release_bid();
                    begin_close();
                    return;
                }
                if (!cancel_and_maybe_retire_stream(sid, find_active(sid), tx_plain, tx_wire)) {
                    trim_scratch(tx_plain);
                    trim_scratch(tx_wire);
                    release_bid();
                    begin_close();
                    return;
                }
                break;
            }

            case FrameType::SETTINGS: {
                if (sid != 0) {
                    append_goaway(H2_ERR_PROTOCOL_ERROR, tx_plain);
                    (void)flush_tx(tx_plain, tx_wire);
                    trim_scratch(tx_plain);
                    trim_scratch(tx_wire);
                    release_bid();
                    begin_close();
                    return;
                }
                if (fflags & Flags::ACK) {
                    if (flen != 0) {
                        append_goaway(H2_ERR_FRAME_SIZE_ERROR, tx_plain);
                        (void)flush_tx(tx_plain, tx_wire);
                        trim_scratch(tx_plain);
                        trim_scratch(tx_wire);
                        release_bid();
                        begin_close();
                        return;
                    }
                    break;
                }
                if ((flen % 6) != 0) {
                    append_goaway(H2_ERR_FRAME_SIZE_ERROR, tx_plain);
                    (void)flush_tx(tx_plain, tx_wire);
                    trim_scratch(tx_plain);
                    trim_scratch(tx_wire);
                    release_bid();
                    begin_close();
                    return;
                }
                for (size_t i = 0; i < flen; i += 6) {
                    uint16_t raw_id;
                    uint32_t raw_val;
                    std::memcpy(&raw_id, payload + i, 2);
                    std::memcpy(&raw_val, payload + i + 2, 4);
                    const uint16_t id = ntohs(raw_id);
                    const uint32_t val = ntohl(raw_val);
                    if (id == SettingsId::ENABLE_PUSH) {
                        if (val > 1) {
                            append_goaway(H2_ERR_PROTOCOL_ERROR, tx_plain);
                            (void)flush_tx(tx_plain, tx_wire);
                            trim_scratch(tx_plain);
                            trim_scratch(tx_wire);
                            release_bid();
                            begin_close();
                            return;
                        }
                    } else if (id == SettingsId::INITIAL_WINDOW_SIZE) {
                        if (val > 0x7FFFFFFFU) {
                            append_goaway(H2_ERR_FLOW_CONTROL_ERROR, tx_plain);
                            (void)flush_tx(tx_plain, tx_wire);
                            trim_scratch(tx_plain);
                            trim_scratch(tx_wire);
                            release_bid();
                            begin_close();
                            return;
                        }
                        const int64_t delta = static_cast<int64_t>(val) - static_cast<int64_t>(peer_initial_window_);
                        for (size_t j = 0; j < active_cap_; ++j) {
                            if (active_slots_[j].sid > 0 && active_slots_[j].val) {
                                active_slots_[j].val->tx_window += delta;
                                if (active_slots_[j].val->tx_window > 0x7FFFFFFFLL) {
                                    append_goaway(H2_ERR_FLOW_CONTROL_ERROR, tx_plain);
                                    (void)flush_tx(tx_plain, tx_wire);
                                    trim_scratch(tx_plain);
                                    trim_scratch(tx_wire);
                                    release_bid();
                                    begin_close();
                                    return;
                                }
                            }
                        }
                        peer_initial_window_ = val;
                    } else if (id == SettingsId::MAX_FRAME_SIZE) {
                        if (val < 16384 || val > 16777215) {
                            append_goaway(H2_ERR_PROTOCOL_ERROR, tx_plain);
                            (void)flush_tx(tx_plain, tx_wire);
                            trim_scratch(tx_plain);
                            trim_scratch(tx_wire);
                            release_bid();
                            begin_close();
                            return;
                        }
                        peer_max_frame_size_ = val;
                    }
                }
                append_settings_ack(tx_plain);
                drain_tx_windows(tx_plain, tx_wire);
                if (tx_waiter_count_ > 0) wake_tx_window_waiters(tx_plain, tx_wire);
                break;
            }

            case FrameType::PUSH_PROMISE: {
                append_goaway(H2_ERR_PROTOCOL_ERROR, tx_plain);
                (void)flush_tx(tx_plain, tx_wire);
                trim_scratch(tx_plain);
                trim_scratch(tx_wire);
                release_bid();
                begin_close();
                return;
            }

            case FrameType::PING: {
                if (sid != 0) {
                    append_goaway(H2_ERR_PROTOCOL_ERROR, tx_plain);
                    (void)flush_tx(tx_plain, tx_wire);
                    trim_scratch(tx_plain);
                    trim_scratch(tx_wire);
                    release_bid();
                    begin_close();
                    return;
                }
                if (flen != 8) {
                    append_goaway(H2_ERR_FRAME_SIZE_ERROR, tx_plain);
                    (void)flush_tx(tx_plain, tx_wire);
                    trim_scratch(tx_plain);
                    trim_scratch(tx_wire);
                    release_bid();
                    begin_close();
                    return;
                }
                if (!(fflags & Flags::ACK)) {
                    append_ping_ack(payload, tx_plain);
                }
                break;
            }

            case FrameType::GOAWAY: {
                if (sid != 0) {
                    append_goaway(H2_ERR_PROTOCOL_ERROR, tx_plain);
                    (void)flush_tx(tx_plain, tx_wire);
                    trim_scratch(tx_plain);
                    trim_scratch(tx_wire);
                    release_bid();
                    begin_close();
                    return;
                }
                if (flen < 8) {
                    append_goaway(H2_ERR_FRAME_SIZE_ERROR, tx_plain);
                    (void)flush_tx(tx_plain, tx_wire);
                    trim_scratch(tx_plain);
                    trim_scratch(tx_wire);
                    release_bid();
                    begin_close();
                    return;
                }
                flags_ |= FLAG_GOAWAY_RECV;
                break;
            }

            case FrameType::WINDOW_UPDATE: {
                if (flen != 4) {
                    append_goaway(H2_ERR_FRAME_SIZE_ERROR, tx_plain);
                    (void)flush_tx(tx_plain, tx_wire);
                    trim_scratch(tx_plain);
                    trim_scratch(tx_wire);
                    release_bid();
                    begin_close();
                    return;
                }
                uint32_t inc_raw;
                std::memcpy(&inc_raw, payload, 4);
                const uint32_t inc = ntohl(inc_raw) & 0x7FFFFFFFU;
                if (inc == 0) {
                    if (sid == 0) {
                        append_goaway(H2_ERR_PROTOCOL_ERROR, tx_plain);
                        (void)flush_tx(tx_plain, tx_wire);
                        trim_scratch(tx_plain);
                        trim_scratch(tx_wire);
                        release_bid();
                        begin_close();
                        return;
                    }
                    append_rst_stream(sid, H2_ERR_PROTOCOL_ERROR, tx_plain);
                    if (!cancel_and_maybe_retire_stream(sid, find_active(sid), tx_plain, tx_wire)) {
                        trim_scratch(tx_plain);
                        trim_scratch(tx_wire);
                        release_bid();
                        begin_close();
                        return;
                    }
                    break;
                }
                if (sid == 0) {
                    conn_tx_window_ += static_cast<int64_t>(inc);
                    if (conn_tx_window_ > 0x7FFFFFFFLL) {
                        append_goaway(H2_ERR_FLOW_CONTROL_ERROR, tx_plain);
                        (void)flush_tx(tx_plain, tx_wire);
                        trim_scratch(tx_plain);
                        trim_scratch(tx_wire);
                        release_bid();
                        begin_close();
                        return;
                    }
                    drain_tx_windows(tx_plain, tx_wire);
                    if (tx_waiter_count_ > 0) wake_tx_window_waiters(tx_plain, tx_wire);
                } else {
                    if (sid > max_remote_stream_id_ && !closed_ids_.contains(sid)) {
                        append_goaway(H2_ERR_PROTOCOL_ERROR, tx_plain);
                        (void)flush_tx(tx_plain, tx_wire);
                        trim_scratch(tx_plain);
                        trim_scratch(tx_wire);
                        release_bid();
                        begin_close();
                        return;
                    }
                    if (auto* s = find_active(sid)) {
                        s->tx_window += static_cast<int64_t>(inc);
                        if (s->tx_window > 0x7FFFFFFFLL) {
                            append_rst_stream(sid, H2_ERR_FLOW_CONTROL_ERROR, tx_plain);
                            if (!cancel_and_maybe_retire_stream(sid, s, tx_plain, tx_wire)) {
                                trim_scratch(tx_plain);
                                trim_scratch(tx_wire);
                                release_bid();
                                begin_close();
                                return;
                            }
                        } else {
                            drain_tx_windows(tx_plain, tx_wire);
                            if (tx_waiter_count_ > 0) wake_tx_window_waiters(tx_plain, tx_wire);
                        }
                    }
                }
                break;
            }

            default:
                // RFC 9113 §4.1: unknown frame types must be ignored
                break;
        }

        if (flags_ & FLAG_CLOSING) break;
    }

    if (!using_accum) {
        if (pos < len && !(flags_ & FLAG_CLOSING)) {
            rx_accum_.assign(data.substr(pos));
        }
    } else if ((flags_ & FLAG_CLOSING) || pos >= rx_accum_.size()) {
        if ((flags_ & FLAG_CLOSING) || rx_accum_.capacity() > 65536) std::string{}.swap(rx_accum_);
        else rx_accum_.clear();
    } else if (pos > 0) {
        rx_accum_.erase(0, pos);
    }
    release_bid();

    if (!(flags_ & FLAG_CLOSING) && (!tx_plain.empty() || !tx_wire.empty())) {
        if (!flush_tx(tx_plain, tx_wire)) {
            begin_close();
        }
    }
    trim_scratch(tx_plain);
    trim_scratch(tx_wire);
    if ((flags_ & FLAG_GOAWAY_RECV) && !(flags_ & FLAG_CLOSING)) {
        begin_close();
    }
}

core::Task<void> FastH2Conn::run_async_stream(FastH2Conn* conn, ActiveH2Stream* s) {
    const int32_t sid = s->sid;
    auto finish_async = [conn, sid](bool close_stream) {
        --conn->inflight_;
        if (close_stream) {
            conn->closed_ids_.insert(sid);
            release_active_stream(conn->erase_active(sid));
        }
        if (conn->flags_ & FLAG_CLOSING) {
            conn->maybe_destroy();
        }
    };

    struct TxWindowAwaiter {
        FastH2Conn* conn;
        ActiveH2Stream* s;
        bool await_ready() const noexcept {
            return (conn->flags_ & FLAG_CLOSING) || s->reset ||
                   (conn->conn_tx_window_ > 0 && s->tx_window > 0);
        }
        void await_suspend(std::coroutine_handle<> h) noexcept {
            s->tx_window_waiter = h;
            ++conn->tx_waiter_count_;
        }
        void await_resume() const noexcept {}
    };

    auto push_frame_and_flush = [conn, s, sid](std::string& frame, bool is_sse_flag) -> core::Task<bool> {
        if ((conn->flags_ & FLAG_CLOSING) || s->reset) co_return false;
        std::string local_plain;
        std::string local_wire;
        if (!s->tx_headers_sent) {
            if (is_sse_flag) s->is_sse = true;
            else s->is_grpc_stream = true;
            conn->append_headers_or_continuation(sid, Flags::NONE, local_plain, [&](std::string& dst) {
                hpack_encode_response(s->res, false, false, conn->alt_svc_hdr_, dst);
            });
            s->tx_headers_sent = true;
        }
        size_t off = 0;
        while (off < frame.size()) {
            if ((conn->flags_ & FLAG_CLOSING) || s->reset) co_return false;
            const int64_t allow = std::min(conn->conn_tx_window_, s->tx_window);
            if (allow <= 0) {
                if (!local_plain.empty() || !local_wire.empty()) {
                    if (!conn->flush_tx(local_plain, local_wire)) {
                        conn->begin_close();
                        co_return false;
                    }
                }
                co_await TxWindowAwaiter{conn, s};
                continue;
            }
            const size_t chunk = std::min({frame.size() - off,
                                           static_cast<size_t>(conn->peer_max_frame_size_),
                                           static_cast<size_t>(allow)});
            append_frame_hdr(local_plain,
                             static_cast<uint32_t>(chunk),
                             static_cast<uint8_t>(FrameType::DATA),
                             Flags::NONE,
                             static_cast<uint32_t>(sid));
            local_plain.append(frame.data() + off, chunk);
            conn->conn_tx_window_ -= static_cast<int64_t>(chunk);
            s->tx_window -= static_cast<int64_t>(chunk);
            off += chunk;
            if (local_plain.size() >= H2_TX_FLUSH_THRESHOLD) {
                if (!conn->flush_tx(local_plain, local_wire)) {
                    conn->begin_close();
                    co_return false;
                }
            }
        }
        if (!local_plain.empty() || !local_wire.empty()) {
            if (!conn->flush_tx(local_plain, local_wire)) {
                conn->begin_close();
                co_return false;
            }
        }
        co_return true;
    };

    struct H2AsyncSseCtx {
        FastH2Conn* conn;
        ActiveH2Stream* s;
        decltype(push_frame_and_flush)* fn;
    };

    auto grpc_fn = [&](std::string frame) -> core::Task<void> {
        (void)co_await push_frame_and_flush(frame, false);
    };

    H2AsyncSseCtx sse_ud{conn, s, &push_frame_and_flush};
    SseProvider sse_provider{
        .user_data = &sse_ud,
        .build = [](void* ud) -> SseWriteFn {
            auto* c = static_cast<H2AsyncSseCtx*>(ud);
            auto* fn_ptr = c->fn;
            return [fn_ptr](std::string frame) -> core::Task<void> {
                (void)co_await (*fn_ptr)(frame, true);
            };
        }
    };

    if (s->thrown_ex) {
        Context err_ctx(s->req, s->res, conn->services_);
        if (s->saved_locals) {
            err_ctx.set_locals(std::move(s->saved_locals));
        }
        co_await conn->router_->dispatch_error(err_ctx, std::move(s->thrown_ex));
    } else {
        co_await conn->router_->dispatch(s->req, s->res, conn->services_, nullptr, sse_provider, grpc_fn, s->grpc_inbound);
    }

    if ((conn->flags_ & FLAG_CLOSING) || s->reset) {
        finish_async(true);
        co_return;
    }

    std::string local_plain;
    std::string local_wire;
    if (s->res.is_trailers_only()) {
        if (!s->tx_headers_sent) {
            conn->append_headers_or_continuation(sid, Flags::END_STREAM, local_plain, [&](std::string& dst) {
                hpack_encode_response(s->res, false, true, conn->alt_svc_hdr_, dst);
            });
            s->tx_headers_sent = true;
        } else {
            if (!s->res.trailers().contains("grpc-status")) s->res.trailer("grpc-status", "13");
            conn->append_headers_or_continuation(sid, Flags::END_STREAM, local_plain, [&](std::string& dst) {
                hpack_encode_trailers(s->res.trailers(), dst);
            });
        }
    } else if (s->is_grpc_stream || s->is_sse || s->res.is_sse()) {
        if (!s->tx_headers_sent) {
            conn->append_headers_or_continuation(sid, Flags::NONE, local_plain, [&](std::string& dst) {
                hpack_encode_response(s->res, false, false, conn->alt_svc_hdr_, dst);
            });
            s->tx_headers_sent = true;
        }
        if (s->is_grpc_stream) {
            if (!s->res.trailers().contains("grpc-status")) s->res.trailer("grpc-status", "0");
            conn->append_headers_or_continuation(sid, Flags::END_STREAM, local_plain, [&](std::string& dst) {
                hpack_encode_trailers(s->res.trailers(), dst);
            });
        } else {
            append_frame_hdr(local_plain, 0, static_cast<uint8_t>(FrameType::DATA), Flags::END_STREAM, static_cast<uint32_t>(sid));
        }
    } else {
        // Normal async handler finished (e.g., /delay/:ms or async File::open + send_file)
        s->is_async = false;
        const bool retired = conn->submit_active_response(s, local_plain, local_wire);
        const bool flush_ok = !(conn->flags_ & FLAG_CLOSING) && conn->flush_tx(local_plain, local_wire);
        finish_async(!retired && !flush_ok);
        if (!flush_ok) conn->begin_close();
        co_return;
    }

    if (!local_plain.empty() || !local_wire.empty()) {
        if (!conn->flush_tx(local_plain, local_wire)) {
            finish_async(true);
            conn->begin_close();
            co_return;
        }
    }

    finish_async(true);
    co_return;
}

core::Task<void> FastH2Conn::run_async_flush(FastH2Conn* conn, std::string pending, bool close_after) {
    while (!pending.empty()) {
        int r = co_await conn->loop_->engine().send_all(conn->fd_, pending);
        if (r != static_cast<int>(pending.size()) || (conn->flags_ & FLAG_CLOSING)) {
            conn->flags_ &= ~FLAG_PAUSED_RECV;
            conn->begin_close();
            --conn->inflight_;
            conn->maybe_destroy();
            co_return;
        }
        pending.clear();
        if (!conn->tx_pending_.empty()) {
            pending.swap(conn->tx_pending_);
        }
    }
    conn->flags_ &= ~FLAG_PAUSED_RECV;
    if (close_after && !(conn->flags_ & FLAG_CLOSING)) {
        conn->begin_close();
        --conn->inflight_;
        conn->maybe_destroy();
        co_return;
    }
    --conn->inflight_;
    if (conn->flags_ & FLAG_CLOSING) {
        conn->maybe_destroy();
        co_return;
    }
    conn->rearm_recv();
}

core::Task<void> FastH2Conn::run_enobufs_rearm(FastH2Conn* conn) {
    (void)(co_await conn->loop_->engine().timeout(100'000ULL));
    --conn->inflight_;
    if (conn->flags_ & FLAG_CLOSING) {
        conn->maybe_destroy();
        co_return;
    }
    conn->rearm_recv();
}

} // namespace aegon::http::v2
