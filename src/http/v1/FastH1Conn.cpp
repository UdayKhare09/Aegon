#include "http/v1/FastH1Conn.h"
#include "http/v1/Http1Connection.h"
#include "http/v1/Http1Parser.h"
#include "http/v1/Http1Serializer.h"
#include "http/v2/Http2Frame.h"
#include "http/websocket/WebSocketHandshake.h"
#include <fcntl.h>
#include <openssl/evp.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>

namespace aegon::http::v1 {

namespace {

constexpr uint32_t CQE_F_BUFFER = 0x01U;
constexpr uint32_t CQE_F_MORE   = 0x02U;
constexpr size_t   MAX_FREE_CONNS = 512;
constexpr size_t   TLS_CACHE_SLOTS = 512;
constexpr size_t   TLS_MAX_PLAINTEXT_RECORD = 16384;

struct TlsCacheSlot {
    uint64_t conn_id{0};
    uint8_t key_len{0};
    EVP_CIPHER_CTX* rx{nullptr};
    EVP_CIPHER_CTX* tx{nullptr};
};

struct TlsWorkerCache {
    EVP_CIPHER* aes128{nullptr};
    EVP_CIPHER* aes256{nullptr};
    std::array<TlsCacheSlot, TLS_CACHE_SLOTS> slots{};

    ~TlsWorkerCache() {
        for (auto& s : slots) {
            if (s.rx) EVP_CIPHER_CTX_free(s.rx);
            if (s.tx) EVP_CIPHER_CTX_free(s.tx);
        }
        if (aes128) EVP_CIPHER_free(aes128);
        if (aes256) EVP_CIPHER_free(aes256);
    }

    EVP_CIPHER* get_cipher(uint8_t key_len) noexcept {
        if (key_len == 16) {
            if (!aes128) aes128 = EVP_CIPHER_fetch(nullptr, "AES-128-GCM", nullptr);
            return aes128;
        }
        if (!aes256) aes256 = EVP_CIPHER_fetch(nullptr, "AES-256-GCM", nullptr);
        return aes256;
    }

    TlsCacheSlot* acquire(uint64_t conn_id, const net::tls::Tls13FastKeys& k) noexcept {
        auto& slot = slots[conn_id & (TLS_CACHE_SLOTS - 1)];
        if (slot.conn_id == conn_id && slot.key_len == k.key_len && slot.rx && slot.tx) [[likely]] {
            return &slot;
        }
        EVP_CIPHER* c = get_cipher(k.key_len);
        if (!c) return nullptr;
        if (!slot.rx) slot.rx = EVP_CIPHER_CTX_new();
        if (!slot.tx) slot.tx = EVP_CIPHER_CTX_new();
        if (!slot.rx || !slot.tx) return nullptr;
        if (EVP_DecryptInit_ex2(slot.rx, c, k.rx_key, nullptr, nullptr) != 1) return nullptr;
        if (!k.ktls_tx && EVP_EncryptInit_ex2(slot.tx, c, k.tx_key, nullptr, nullptr) != 1) return nullptr;
        slot.conn_id = conn_id;
        slot.key_len = k.key_len;
        return &slot;
    }

    void invalidate(uint64_t conn_id) noexcept {
        auto& slot = slots[conn_id & (TLS_CACHE_SLOTS - 1)];
        if (slot.conn_id == conn_id) {
            slot.conn_id = 0;
        }
    }
};

struct WorkerScratch {
    Request req;
    Response res;
    Context ctx;
    std::string resp_batch;
    std::string tls_pt_scratch;
    std::string tls_tx_scratch;

    WorkerScratch() : ctx(req, res, nullptr) {}

    void reset(const ServiceRegistry* services) noexcept {
        req.reset();
        res.reset();
        ctx.reset();
        ctx.set_services(services);
    }
};

inline void trim_scratch_strings(std::string& s, size_t max_cap = 131072) noexcept {
    s.clear();
    if (s.capacity() > max_cap) {
        std::string{}.swap(s);
    }
}

struct AsyncSlotPool;

} // namespace

struct AsyncReqSlot {
    Request req;
    Response res;
    Context ctx;
    std::string owned_buf;

    AsyncReqSlot() : ctx(req, res, nullptr) {}

    void reset() noexcept {
        req.reset();
        res.reset();
        ctx.reset();
        trim_scratch_strings(owned_buf, 8192);
    }
};

namespace {

constexpr size_t MAX_FREE_ASYNC_SLOTS = 4096;

struct AsyncSlotPool {
    std::vector<AsyncReqSlot*> free_slots;

    ~AsyncSlotPool() {
        for (AsyncReqSlot* s : free_slots) {
            delete s;
        }
    }

    AsyncReqSlot* acquire(const ServiceRegistry* services) {
        AsyncReqSlot* s = nullptr;
        if (!free_slots.empty()) {
            s = free_slots.back();
            free_slots.pop_back();
        } else {
            s = new AsyncReqSlot();
        }
        s->ctx.set_services(services);
        return s;
    }

    void release(AsyncReqSlot* s) noexcept {
        if (!s) return;
        s->reset();
        if (free_slots.size() < MAX_FREE_ASYNC_SLOTS) {
            free_slots.push_back(s);
        } else {
            delete s;
        }
    }
};

thread_local AsyncSlotPool g_async_slots;

struct AsyncSlotGuard {
    AsyncReqSlot* slot{nullptr};
    ~AsyncSlotGuard() {
        if (slot) g_async_slots.release(slot);
    }
    void release_now() noexcept {
        if (slot) {
            g_async_slots.release(slot);
            slot = nullptr;
        }
    }
};

thread_local WorkerScratch g_scratch;
thread_local TlsWorkerCache g_tls_cache;
thread_local std::vector<FastH1Conn*> g_free_conns;
thread_local uint64_t g_next_conn_id = 0;

inline void build_tls13_nonce(const uint8_t iv[12], uint64_t seq, uint8_t out[12]) noexcept {
    std::memcpy(out, iv, 12);
    for (int i = 0; i < 8; ++i) {
        out[11 - i] ^= static_cast<uint8_t>((seq >> (i * 8)) & 0xFFU);
    }
}

} // namespace

struct FastH1Conn::PendingHandoff {
    enum class Kind : uint8_t { H2Direct, H2Upgrade, WebSocket };
    Kind kind{Kind::H2Direct};
    Request req{};
    std::string raw_req{};
    std::string str1{}; // h2 settings OR ws path
    std::string trailing{};
    const Router::WebSocketRouteEntry* ws_entry{nullptr};
};

void FastH1ConnList::link(FastH1Conn* c) noexcept {
    c->prev_ = nullptr;
    c->next_ = head;
    if (head) head->prev_ = c;
    head = c;
}

void FastH1ConnList::unlink(FastH1Conn* c) noexcept {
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

void FastH1ConnList::close_all() noexcept {
    while (head) {
        FastH1Conn* c = head;
        unlink(c);
        c->force_close_on_shutdown();
    }
}

FastH1Conn* FastH1Conn::create(core::EventLoop& loop,
                               core::os_socket_t fd,
                               const Router& router,
                               const ServiceRegistry* services,
                               const ServerConfig& config,
                               const FastH1Callbacks* callbacks,
                               std::string_view alt_svc_hdr,
                               bool allow_h2c,
                               FastH1ConnList& list) noexcept {
    FastH1Conn* c = !g_free_conns.empty() ? g_free_conns.back() : new FastH1Conn();
    if (!g_free_conns.empty()) g_free_conns.pop_back();
    c->init(loop, fd, router, services, config, callbacks, alt_svc_hdr, allow_h2c, nullptr, list);
    return c;
}

FastH1Conn* FastH1Conn::create_tls(core::EventLoop& loop,
                                   core::os_socket_t fd,
                                   const Router& router,
                                   const ServiceRegistry* services,
                                   const ServerConfig& config,
                                   std::string_view alt_svc_hdr,
                                   std::unique_ptr<net::tls::Tls13FastKeys> tls_keys,
                                   FastH1ConnList& list) noexcept {
    FastH1Conn* c = !g_free_conns.empty() ? g_free_conns.back() : new FastH1Conn();
    if (!g_free_conns.empty()) g_free_conns.pop_back();
    c->init(loop, fd, router, services, config, nullptr, alt_svc_hdr, false, std::move(tls_keys), list);
    return c;
}

void FastH1Conn::init(core::EventLoop& loop,
                      core::os_socket_t fd,
                      const Router& router,
                      const ServiceRegistry* services,
                      const ServerConfig& config,
                      const FastH1Callbacks* callbacks,
                      std::string_view alt_svc_hdr,
                      bool allow_h2c,
                      std::unique_ptr<net::tls::Tls13FastKeys> tls_keys,
                      FastH1ConnList& list) noexcept {
    loop_ = &loop;
    router_ = &router;
    services_ = services;
    config_ = &config;
    callbacks_ = callbacks;
    alt_svc_hdr_ = alt_svc_hdr;
    fd_ = fd;
    tls_ = std::move(tls_keys);
    conn_id_ = ++g_next_conn_id;
    flags_ = static_cast<uint16_t>(
        (tls_ ? 0U : static_cast<uint16_t>(FLAG_FIRST_PKT)) |
        (allow_h2c ? static_cast<uint16_t>(FLAG_ALLOW_H2C) : uint16_t{0}));
    inflight_ = 0;
    req_accum_.reset();
    handoff_.reset();
    list_ = &list;
    list.link(this);
}

void FastH1Conn::reset_for_recycle() noexcept {
    if (list_) {
        list_->unlink(this);
    }
    if (tls_) {
        g_tls_cache.invalidate(conn_id_);
        tls_.reset();
    }
    req_accum_.reset();
    handoff_.reset();
    loop_ = nullptr;
    router_ = nullptr;
    services_ = nullptr;
    config_ = nullptr;
    callbacks_ = nullptr;
    alt_svc_hdr_ = {};
    conn_id_ = 0;
    fd_ = core::INVALID_OS_SOCKET;
    flags_ = 0;
    inflight_ = 0;
}

void FastH1Conn::recycle_or_delete() noexcept {
    reset_for_recycle();
    if (g_free_conns.size() < MAX_FREE_CONNS) {
        g_free_conns.push_back(this);
    } else {
        delete this;
    }
}

void FastH1Conn::maybe_destroy() noexcept {
    if ((flags_ & (FLAG_CLOSING | FLAG_HANDED_OFF)) &&
        !(flags_ & FLAG_ARMED) &&
        inflight_ == 0) {
        recycle_or_delete();
    }
}

void FastH1Conn::start() noexcept {
    rearm_recv();
}

void FastH1Conn::start_tls(std::string initial_ciphertext) noexcept {
    if (!initial_ciphertext.empty()) {
        process_tls_bytes(initial_ciphertext, -1);
    }
    if (!(flags_ & (FLAG_CLOSING | FLAG_HANDED_OFF | FLAG_PAUSED_RECV | FLAG_ARMED))) {
        rearm_recv();
    } else {
        maybe_destroy();
    }
}

void FastH1Conn::rearm_recv() noexcept {
    if (flags_ & (FLAG_ARMED | FLAG_CLOSING | FLAG_HANDED_OFF)) return;
    flags_ |= FLAG_ARMED;
    loop_->engine().submit_raw_multishot_recv(*this, fd_, loop_->buffer_pool().bgid());
}

void FastH1Conn::begin_close() noexcept {
    if (flags_ & (FLAG_CLOSING | FLAG_HANDED_OFF)) return;
    flags_ |= FLAG_CLOSING;
    if (flags_ & FLAG_ARMED) {
        loop_->engine().cancel_raw_multishot_recv(*this);
    }
    if (!(flags_ & FLAG_CLOSE_SENT) && fd_ != core::INVALID_OS_SOCKET && fd_ >= 0) {
        flags_ |= FLAG_CLOSE_SENT;
        loop_->engine().submit_close_fd(fd_);
        fd_ = core::INVALID_OS_SOCKET;
    }
    maybe_destroy();
}

void FastH1Conn::force_close_on_shutdown() noexcept {
    if (fd_ != core::INVALID_OS_SOCKET && fd_ >= 0) {
        core::close_socket(fd_);
        fd_ = core::INVALID_OS_SOCKET;
    }
    flags_ &= ~FLAG_ARMED;
    inflight_ = 0;
    flags_ |= FLAG_CLOSING;
    delete this;
}

std::string& FastH1Conn::ensure_accum() {
    if (!req_accum_) {
        req_accum_ = std::make_unique<std::string>();
    }
    return *req_accum_;
}

void FastH1Conn::trim_accum(size_t consumed) noexcept {
    if (!req_accum_) return;
    if (consumed >= req_accum_->size()) {
        req_accum_.reset();
    } else if (consumed > 0) {
        req_accum_->erase(0, consumed);
    }
}

bool FastH1Conn::encrypt_tls_payload(std::string_view plain, std::string& out, uint8_t record_type) noexcept {
    if (!tls_) return false;
    TlsCacheSlot* slot = g_tls_cache.acquire(conn_id_, *tls_);
    if (!slot) return false;

    size_t off = 0;
    while (off < plain.size() || (plain.empty() && off == 0)) {
        const size_t chunk = std::min(plain.size() - off, TLS_MAX_PLAINTEXT_RECORD);
        const size_t ct_len = chunk + 1; // payload + 1-byte inner content type
        const size_t rec_payload_len = ct_len + 16; // + 16B GCM tag

        const size_t out_off = out.size();
        out.resize_and_overwrite(out_off + 5 + rec_payload_len, [](char*, size_t n) { return n; });
        auto* rec = reinterpret_cast<uint8_t*>(out.data() + out_off);
        rec[0] = 0x17;
        rec[1] = 0x03;
        rec[2] = 0x03;
        rec[3] = static_cast<uint8_t>((rec_payload_len >> 8) & 0xFFU);
        rec[4] = static_cast<uint8_t>(rec_payload_len & 0xFFU);

        uint8_t nonce[12];
        build_tls13_nonce(tls_->tx_iv, tls_->tx_seq++, nonce);

        int l1 = 0, l2 = 0, l3 = 0;
        if (EVP_EncryptInit_ex(slot->tx, nullptr, nullptr, nullptr, nonce) != 1 ||
            EVP_EncryptUpdate(slot->tx, nullptr, &l1, rec, 5) != 1) {
            return false;
        }
        l1 = 0;
        if (chunk > 0 && EVP_EncryptUpdate(slot->tx, rec + 5, &l1,
                                           reinterpret_cast<const uint8_t*>(plain.data() + off),
                                           static_cast<int>(chunk)) != 1) {
            return false;
        }
        if (EVP_EncryptUpdate(slot->tx, rec + 5 + l1, &l2, &record_type, 1) != 1 ||
            EVP_EncryptFinal_ex(slot->tx, rec + 5 + l1 + l2, &l3) != 1 ||
            EVP_CIPHER_CTX_ctrl(slot->tx, EVP_CTRL_AEAD_GET_TAG, 16, rec + 5 + ct_len) != 1) {
            return false;
        }

        off += chunk;
        if (plain.empty()) break;
    }
    return true;
}

void FastH1Conn::process_tls_bytes(std::string_view slice, int bid) noexcept {
    if (!tls_) return;
    bool using_accum = !tls_->rx_cipher_accum.empty();
    bool buffer_held = (bid >= 0);

    auto release_bid = [&]() noexcept {
        if (buffer_held) {
            loop_->buffer_pool().return_buffer(static_cast<uint16_t>(bid));
            buffer_held = false;
        }
    };

    if (using_accum) {
        if (!slice.empty()) {
            tls_->rx_cipher_accum.append(slice);
        }
        release_bid();
    }

    std::string_view wire = using_accum ? std::string_view(tls_->rx_cipher_accum) : slice;
    TlsCacheSlot* slot = g_tls_cache.acquire(conn_id_, *tls_);
    if (!slot) {
        release_bid();
        begin_close();
        return;
    }

    auto& pt_buf = g_scratch.tls_pt_scratch;
    pt_buf.clear();

    size_t pos = 0;
    bool close_requested = false;
    bool fatal_error = false;

    while (pos + 5 <= wire.size()) {
        const auto* hdr = reinterpret_cast<const uint8_t*>(wire.data() + pos);
        const uint8_t rec_type = hdr[0];
        const uint16_t rlen = static_cast<uint16_t>((static_cast<uint16_t>(hdr[3]) << 8) | hdr[4]);

        if (rlen > TLS_MAX_PLAINTEXT_RECORD + 256) {
            fatal_error = true;
            break;
        }
        if (pos + 5 + rlen > wire.size()) {
            break;
        }
        if (rec_type == 0x14) { // middlebox ChangeCipherSpec compatibility
            pos += 5 + rlen;
            continue;
        }
        if (rec_type == 0x15) { // unencrypted alert
            close_requested = true;
            break;
        }
        if (rec_type != 0x17 || rlen < 17) {
            fatal_error = true;
            break;
        }

        const size_t ct_len = rlen - 16;
        const size_t pt_old = pt_buf.size();
        pt_buf.resize_and_overwrite(pt_old + ct_len, [](char*, size_t n) { return n; });
        auto* pt_dst = reinterpret_cast<uint8_t*>(pt_buf.data() + pt_old);

        uint8_t nonce[12];
        build_tls13_nonce(tls_->rx_iv, tls_->rx_seq++, nonce);

        int outl = 0, finl = 0;
        if (EVP_DecryptInit_ex(slot->rx, nullptr, nullptr, nullptr, nonce) != 1 ||
            EVP_DecryptUpdate(slot->rx, nullptr, &outl, hdr, 5) != 1 ||
            EVP_DecryptUpdate(slot->rx, pt_dst, &outl, hdr + 5, static_cast<int>(ct_len)) != 1 ||
            EVP_CIPHER_CTX_ctrl(slot->rx, EVP_CTRL_AEAD_SET_TAG, 16, const_cast<uint8_t*>(hdr + 5 + ct_len)) != 1 ||
            EVP_DecryptFinal_ex(slot->rx, pt_dst + outl, &finl) != 1) {
            fatal_error = true;
            break;
        }

        size_t total_pt = static_cast<size_t>(outl + finl);
        size_t idx = total_pt;
        while (idx > 0 && pt_dst[idx - 1] == 0) {
            --idx;
        }
        if (idx == 0) {
            fatal_error = true;
            break;
        }
        const uint8_t inner_type = pt_dst[idx - 1];
        const size_t content_len = idx - 1;

        if (inner_type == 0x17) {
            pt_buf.resize(pt_old + content_len);
        } else if (inner_type == 0x15) {
            pt_buf.resize(pt_old);
            close_requested = true;
            pos += 5 + rlen;
            break;
        } else if (inner_type == 0x16) {
            pt_buf.resize(pt_old);
            // Handle RFC 8446 §4.6.3 KeyUpdate (handshake message type 24, length 1, 1B update_request)
            if (content_len >= 5 && pt_dst[0] == 24 && pt_dst[1] == 0 && pt_dst[2] == 0 && pt_dst[3] == 1) {
                const uint8_t update_req = pt_dst[4];
                const EVP_MD* md = (tls_->secret_len == 48) ? EVP_sha384() : EVP_sha256();
                uint8_t next_sec[48];
                net::tls::hkdf_expand_label(md, tls_->rx_secret, tls_->secret_len, "traffic upd", 11, tls_->secret_len, next_sec);
                std::memcpy(tls_->rx_secret, next_sec, tls_->secret_len);
                net::tls::hkdf_expand_label(md, tls_->rx_secret, tls_->secret_len, "key", 3, tls_->key_len, tls_->rx_key);
                net::tls::hkdf_expand_label(md, tls_->rx_secret, tls_->secret_len, "iv", 2, 12, tls_->rx_iv);
                tls_->rx_seq = 0;
                g_tls_cache.invalidate(conn_id_);
                slot = g_tls_cache.acquire(conn_id_, *tls_);
                if (!slot) {
                    fatal_error = true;
                    break;
                }
                if (update_req == 1 && !tls_->ktls_tx) {
                    uint8_t ku_msg[5] = {24, 0, 0, 1, 0};
                    auto& tx_tmp = g_scratch.tls_tx_scratch;
                    tx_tmp.clear();
                    if (encrypt_tls_payload(std::string_view(reinterpret_cast<const char*>(ku_msg), 5), tx_tmp, 0x16)) {
                        (void)core::IoEngine::send_now(fd_, tx_tmp.data(), tx_tmp.size());
                    }
                    trim_scratch_strings(tx_tmp);
                    net::tls::hkdf_expand_label(md, tls_->tx_secret, tls_->secret_len, "traffic upd", 11, tls_->secret_len, next_sec);
                    std::memcpy(tls_->tx_secret, next_sec, tls_->secret_len);
                    net::tls::hkdf_expand_label(md, tls_->tx_secret, tls_->secret_len, "key", 3, tls_->key_len, tls_->tx_key);
                    net::tls::hkdf_expand_label(md, tls_->tx_secret, tls_->secret_len, "iv", 2, 12, tls_->tx_iv);
                    tls_->tx_seq = 0;
                    g_tls_cache.invalidate(conn_id_);
                    slot = g_tls_cache.acquire(conn_id_, *tls_);
                }
            }
        } else {
            pt_buf.resize(pt_old);
            fatal_error = true;
            break;
        }

        pos += 5 + rlen;
    }

    if (fatal_error) {
        trim_scratch_strings(pt_buf);
        release_bid();
        begin_close();
        return;
    }

    if (!using_accum) {
        if (pos < wire.size() && !close_requested) {
            tls_->rx_cipher_accum.assign(wire.substr(pos));
        }
    } else if (close_requested || pos >= tls_->rx_cipher_accum.size()) {
        std::string{}.swap(tls_->rx_cipher_accum);
    } else if (pos > 0) {
        tls_->rx_cipher_accum.erase(0, pos);
    }
    release_bid();

    if (!pt_buf.empty()) {
        // Move pt_buf into local stack string? process_buffer uses g_scratch.resp_batch & may consume pt_buf!
        // Keep pt_buf untouched during process_buffer (only g_scratch.resp_batch & req/res/ctx are mutated!).
        process_buffer(pt_buf, -1);
    }
    trim_scratch_strings(pt_buf);

    if (close_requested && !(flags_ & (FLAG_CLOSING | FLAG_HANDED_OFF))) {
        begin_close();
    }
}

void FastH1Conn::finish_handoff() noexcept {
    if (!handoff_ || !callbacks_ || !callbacks_->server) {
        maybe_destroy();
        return;
    }
    auto h = std::move(handoff_);
    auto* srv = callbacks_->server;
    auto* loop = loop_;
    auto fd = fd_;
    const auto* cbs = callbacks_;
    const auto* cfg = config_;

    switch (h->kind) {
        case PendingHandoff::Kind::H2Direct:
            if (cbs->on_h2_direct) {
                cbs->on_h2_direct(srv, *loop, fd, std::move(h->trailing));
            }
            break;
        case PendingHandoff::Kind::H2Upgrade:
            if (cbs->on_h2_upgrade) {
                cbs->on_h2_upgrade(srv, *loop, fd, std::move(h->req), std::move(h->raw_req),
                                   std::move(h->str1), std::move(h->trailing));
            }
            break;
        case PendingHandoff::Kind::WebSocket:
            if (cbs->on_websocket && h->ws_entry) {
                cbs->on_websocket(srv, *loop, fd, std::move(h->str1), h->ws_entry, std::move(h->trailing), cfg);
            }
            break;
    }
    maybe_destroy();
}

void FastH1Conn::on_completion(int res, uint32_t cqe_flags) noexcept {
    const bool has_more = (cqe_flags & CQE_F_MORE) != 0;
    const bool has_buf  = (cqe_flags & CQE_F_BUFFER) != 0;
    const uint16_t bid  = static_cast<uint16_t>(cqe_flags >> 16);

    if (!has_more) {
        flags_ &= ~FLAG_ARMED;
    }

    if (flags_ & FLAG_HANDED_OFF) {
        if (has_buf && res > 0) {
            auto s = loop_->buffer_pool().get_buffer(bid, res);
            if (handoff_) {
                handoff_->trailing.append(reinterpret_cast<const char*>(s.data()), s.size());
            }
            loop_->buffer_pool().return_buffer(bid);
        }
        if (!has_more) {
            finish_handoff();
        }
        return;
    }

    if (flags_ & FLAG_CLOSING) {
        if (has_buf && res > 0) {
            loop_->buffer_pool().return_buffer(bid);
        }
        maybe_destroy();
        return;
    }

    if (res <= 0) {
        if (res == -ENOBUFS) {
            if (!(flags_ & FLAG_ARMED)) {
                ++inflight_;
                loop_->spawn(run_enobufs_rearm(this));
            }
            return;
        }
        begin_close();
        return;
    }

    auto buf_slice = loop_->buffer_pool().get_buffer(bid, res);
    const std::string_view slice(reinterpret_cast<const char*>(buf_slice.data()), buf_slice.size());

    if (flags_ & FLAG_PAUSED_RECV) {
        if (tls_) {
            tls_->rx_cipher_accum.append(slice);
        } else {
            ensure_accum().append(slice);
        }
        loop_->buffer_pool().return_buffer(bid);
        if (!has_more) {
            rearm_recv();
        }
        return;
    }

    if (tls_) {
        process_tls_bytes(slice, static_cast<int>(bid));
        if (!(flags_ & (FLAG_CLOSING | FLAG_HANDED_OFF | FLAG_PAUSED_RECV | FLAG_ARMED))) {
            rearm_recv();
        }
        return;
    }

    process_buffer(slice, static_cast<int>(bid));
}

void FastH1Conn::process_accumulated() noexcept {
    flags_ &= ~FLAG_PAUSED_RECV;
    if (tls_ && !tls_->rx_cipher_accum.empty()) {
        process_tls_bytes({}, -1);
    } else if (req_accum_ && !req_accum_->empty()) {
        process_buffer(*req_accum_, -1);
    }
    if (!(flags_ & (FLAG_CLOSING | FLAG_HANDED_OFF | FLAG_PAUSED_RECV | FLAG_ARMED))) {
        rearm_recv();
    }
}

void FastH1Conn::process_buffer(std::string_view slice, int bid) noexcept {
    const bool using_accum = (req_accum_ && !req_accum_->empty());
    bool buffer_held = (bid >= 0);

    auto release_bid = [&]() noexcept {
        if (buffer_held) {
            loop_->buffer_pool().return_buffer(static_cast<uint16_t>(bid));
            buffer_held = false;
        }
    };

    if (using_accum) {
        if (!slice.empty()) {
            ensure_accum().append(slice);
        }
        release_bid();
    }

    std::string_view data = using_accum ? std::string_view(*req_accum_) : slice;

    size_t off = 0;

    if (flags_ & FLAG_FIRST_PKT) {
        if ((flags_ & FLAG_ALLOW_H2C) && callbacks_ && callbacks_->on_h2_direct) {
            if (data.size() >= v2::CLIENT_PREFACE.size()) {
                flags_ &= ~FLAG_FIRST_PKT;
                if (data.starts_with(v2::CLIENT_PREFACE)) {
                    auto h = std::make_unique<PendingHandoff>();
                    h->kind = PendingHandoff::Kind::H2Direct;
                    h->trailing.assign(data);
                    release_bid();
                    req_accum_.reset();
                    flags_ |= FLAG_HANDED_OFF;
                    handoff_ = std::move(h);
                    if (flags_ & FLAG_ARMED) {
                        loop_->engine().cancel_raw_multishot_recv(*this);
                    } else {
                        finish_handoff();
                    }
                    return;
                }
            } else if (!v2::CLIENT_PREFACE.starts_with(data)) {
                flags_ &= ~FLAG_FIRST_PKT;
            }
        } else {
            flags_ &= ~FLAG_FIRST_PKT;
        }
    }

    auto& scratch = g_scratch;
    scratch.resp_batch.clear();
    bool keep_alive = true;

    while (off < data.size()) {
        scratch.reset(services_);
        std::string_view unparsed = data.substr(off);
        size_t bytes_consumed = 0;
        ParseStatus status = Http1Parser::parse(unparsed, scratch.req, bytes_consumed, config_->limits);

        if (status == ParseStatus::NeedMoreData) {
            if (scratch.req.expect_continue()) {
                scratch.req.set_expect_continue(false);
                scratch.resp_batch.append("HTTP/1.1 100 Continue\r\n\r\n");
            }
            break;
        }

        if (status != ParseStatus::Complete) [[unlikely]] {
            if (auto err_res = Http1Connection::make_parse_error_response(status)) {
                Http1Serializer::append_response(*err_res, scratch.resp_batch);
            }
            keep_alive = false;
            break;
        }

        // RFC 9113 §3.2 HTTP/1.1 to h2c upgrade
        if ((flags_ & FLAG_ALLOW_H2C) && callbacks_ && callbacks_->on_h2_upgrade && scratch.req.is_upgrade_h2c()) [[unlikely]] {
            scratch.resp_batch.append("HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: h2c\r\n\r\n");
            int sent = core::IoEngine::send_now(fd_, scratch.resp_batch.data(), scratch.resp_batch.size());
            trim_scratch_strings(scratch.resp_batch);
            if (sent < 0 && sent != -EAGAIN) {
                release_bid();
                begin_close();
                return;
            }
            auto h = std::make_unique<PendingHandoff>();
            h->kind = PendingHandoff::Kind::H2Upgrade;
            h->trailing.assign(data.substr(off + bytes_consumed));
            h->raw_req.assign(unparsed.data(), bytes_consumed);
            h->req = std::move(scratch.req);
            h->req.rebase_views(unparsed.data(), bytes_consumed, h->raw_req.data());
            h->str1 = std::string(h->req.headers().get("HTTP2-Settings").value_or(""));
            release_bid();
            req_accum_.reset();
            flags_ |= FLAG_HANDED_OFF;
            handoff_ = std::move(h);
            if (flags_ & FLAG_ARMED) {
                loop_->engine().cancel_raw_multishot_recv(*this);
            } else {
                finish_handoff();
            }
            return;
        }

        // RFC 6455 WebSocket upgrade (plaintext)
        if (!tls_ && scratch.req.is_websocket_upgrade() && callbacks_ && callbacks_->on_websocket) [[unlikely]] {
            std::optional<Response> refuse;
            const Router::WebSocketRouteEntry* ws_entry = nullptr;
            std::string_view key;
            if (auto ver_res = Http1Connection::validate_websocket_upgrade(scratch.req)) {
                refuse = std::move(ver_res);
            } else if (!(ws_entry = router_->find_ws(scratch.req.path()))) {
                Response not_found;
                not_found.status(StatusCode::NotFound).text("WebSocket endpoint not found");
                refuse = std::move(not_found);
            } else {
                key = scratch.req.sec_websocket_key();
                if (key.empty()) {
                    if (auto k = scratch.req.headers().get("Sec-WebSocket-Key")) key = *k;
                }
                if (key.empty()) {
                    Response bad_res;
                    bad_res.status(StatusCode::BadRequest).text("Missing Sec-WebSocket-Key");
                    refuse = std::move(bad_res);
                }
            }
            if (refuse) {
                Http1Serializer::append_response(*refuse, scratch.resp_batch);
                keep_alive = false;
                break;
            }
            std::string accept_val = websocket::compute_accept_key(key);
            scratch.resp_batch.append(websocket::build_handshake_response(accept_val));
            int sent = core::IoEngine::send_now(fd_, scratch.resp_batch.data(), scratch.resp_batch.size());
            trim_scratch_strings(scratch.resp_batch);
            if (sent < 0 && sent != -EAGAIN) {
                release_bid();
                begin_close();
                return;
            }
            auto h = std::make_unique<PendingHandoff>();
            h->kind = PendingHandoff::Kind::WebSocket;
            h->str1 = std::string(scratch.req.path());
            h->ws_entry = ws_entry;
            h->trailing.assign(data.substr(off + bytes_consumed));
            release_bid();
            req_accum_.reset();
            flags_ |= FLAG_HANDED_OFF;
            handoff_ = std::move(h);
            if (flags_ & FLAG_ARMED) {
                loop_->engine().cancel_raw_multishot_recv(*this);
            } else {
                finish_handoff();
            }
            return;
        }

        if (tls_ && scratch.req.is_websocket_upgrade()) [[unlikely]] {
            if (auto ver_res = Http1Connection::validate_websocket_upgrade(scratch.req)) {
                Http1Serializer::append_response(*ver_res, scratch.resp_batch);
                keep_alive = false;
                break;
            }
        }

        Router::MatchResult match_res;
        if (router_->dispatch_sync_or_match(scratch.req, scratch.res, scratch.ctx, match_res)) [[likely]] {
            keep_alive = Http1Connection::evaluate_keep_alive(scratch.req, scratch.res);
            if (!alt_svc_hdr_.empty() && !scratch.res.headers().contains("alt-svc")) {
                scratch.res.header("Alt-Svc", alt_svc_hdr_);
            }
            if (scratch.res.has_file()) [[unlikely]] {
                Http1Serializer::append_headers(scratch.res, scratch.resp_batch);
                flush_or_schedule(true);
                if (flags_ & FLAG_CLOSING) {
                    release_bid();
                    return;
                }
                if (scratch.req.method() != Method::HEAD && scratch.res.file_size() > 0) {
                    std::string fpath(scratch.res.file_path());
                    size_t fsz = scratch.res.file_size();
                    auto fhandle = scratch.res.file_handle();
                    if (!using_accum) {
                        if (off + bytes_consumed < data.size() && keep_alive) {
                            ensure_accum().assign(data.substr(off + bytes_consumed));
                        }
                    } else {
                        trim_accum(off + bytes_consumed);
                    }
                    release_bid();
                    scratch.reset(nullptr);
                    flags_ |= FLAG_PAUSED_RECV;
                    ++inflight_;
                    loop_->spawn(run_async_file(this, std::move(fpath), fsz, std::move(fhandle), !keep_alive));
                    return;
                }
            } else if (scratch.req.method() == Method::HEAD) {
                Http1Serializer::append_headers(scratch.res, scratch.resp_batch);
            } else {
                Http1Serializer::append_response(scratch.res, scratch.resp_batch);
            }
            off += bytes_consumed;
            if (!keep_alive) {
                break;
            }
        } else {
            if (!scratch.resp_batch.empty()) {
                flush_or_schedule(true);
                if (flags_ & FLAG_CLOSING) {
                    scratch.reset(nullptr);
                    release_bid();
                    return;
                }
            }

            AsyncReqSlot* slot = g_async_slots.acquire(services_);
            slot->owned_buf.assign(unparsed.data(), bytes_consumed);
            slot->req = std::move(scratch.req);
            slot->req.rebase_views(unparsed.data(), bytes_consumed, slot->owned_buf.data());
            scratch.reset(nullptr);

            if (!using_accum) {
                if (off + bytes_consumed < data.size()) {
                    ensure_accum().assign(data.substr(off + bytes_consumed));
                }
            } else {
                trim_accum(off + bytes_consumed);
            }
            release_bid();

            flags_ |= FLAG_PAUSED_RECV;
            ++inflight_;
            loop_->spawn(run_async_request(this, match_res, slot));
            return;
        }
    }

    if (!keep_alive) {
        req_accum_.reset();
    } else if (!using_accum) {
        if (off < data.size()) {
            ensure_accum().assign(data.substr(off));
        }
    } else {
        trim_accum(off);
    }
    release_bid();
    scratch.reset(nullptr);

    flush_or_schedule(keep_alive);
}

void FastH1Conn::flush_or_schedule(bool keep_alive) noexcept {
    auto& batch = g_scratch.resp_batch;
    if (!batch.empty()) {
        std::string_view wire = batch;
        auto& tx_wire = g_scratch.tls_tx_scratch;
        if (tls_ && !tls_->ktls_tx) {
            tx_wire.clear();
            if (!encrypt_tls_payload(batch, tx_wire)) {
                trim_scratch_strings(batch);
                trim_scratch_strings(tx_wire);
                begin_close();
                return;
            }
            trim_scratch_strings(batch);
            wire = tx_wire;
        }

        int sent = core::IoEngine::send_now(fd_, wire.data(), wire.size());
        if (sent == static_cast<int>(wire.size())) [[likely]] {
            trim_scratch_strings(batch);
            trim_scratch_strings(tx_wire);
        } else if (sent >= 0 || sent == -EAGAIN || sent == -EWOULDBLOCK || sent == -EINTR) {
            size_t done = sent > 0 ? static_cast<size_t>(sent) : 0;
            std::string rest(wire.data() + done, wire.size() - done);
            trim_scratch_strings(batch);
            trim_scratch_strings(tx_wire);
            flags_ |= FLAG_PAUSED_RECV;
            ++inflight_;
            loop_->spawn(run_async_flush(this, std::move(rest), !keep_alive));
            return;
        } else {
            trim_scratch_strings(batch);
            trim_scratch_strings(tx_wire);
            begin_close();
            return;
        }
    }
    if (!keep_alive) {
        begin_close();
        return;
    }
    if (!tls_ && !(flags_ & FLAG_ARMED)) {
        rearm_recv();
    }
}

core::Task<bool> FastH1Conn::stream_tls_file(FastH1Conn* conn, std::string file_path, size_t file_size) {
    int ffd = ::open(file_path.c_str(), O_RDONLY);
    if (ffd < 0) co_return false;
    char fbuf[16384];
    size_t rem = file_size;
    off_t foff = 0;
    bool ok = true;
    while (rem > 0) {
        ssize_t nr = ::pread(ffd, fbuf, std::min(rem, sizeof(fbuf)), foff);
        if (nr <= 0) { ok = false; break; }
        if (!(co_await send_plain_or_tls_async(conn, std::string_view(fbuf, static_cast<size_t>(nr))))) {
            ok = false;
            break;
        }
        foff += nr;
        rem -= static_cast<size_t>(nr);
    }
    ::close(ffd);
    co_return ok;
}

core::Task<bool> FastH1Conn::send_plain_or_tls_async(FastH1Conn* conn, std::string_view plain) {
    if (plain.empty()) co_return true;
    std::string wire_owned;
    std::string_view wire = plain;
    if (conn->tls_ && !conn->tls_->ktls_tx) {
        if (!conn->encrypt_tls_payload(plain, wire_owned)) {
            co_return false;
        }
        wire = wire_owned;
    }
    int sent = core::IoEngine::send_now(conn->fd_, wire.data(), wire.size());
    if (sent == static_cast<int>(wire.size())) [[likely]] {
        co_return true;
    }
    if (sent < 0 && sent != -EAGAIN && sent != -EWOULDBLOCK && sent != -EINTR) {
        co_return false;
    }
    size_t done = sent > 0 ? static_cast<size_t>(sent) : 0;
    std::string rest(wire.data() + done, wire.size() - done);
    int r = co_await conn->loop_->engine().send_all(conn->fd_, rest);
    co_return r == static_cast<int>(rest.size());
}

core::Task<void> FastH1Conn::run_async_request(FastH1Conn* conn,
                                               Router::MatchResult match,
                                               AsyncReqSlot* slot) {
    AsyncSlotGuard slot_guard{slot};
    Request& req = slot->req;
    Response& res = slot->res;
    Context& ctx = slot->ctx;
    bool sse_headers_sent = false;
    struct SseCtx {
        FastH1Conn* conn;
        Response& res;
        bool& headers_sent;
    } sse_ctx{conn, res, sse_headers_sent};

    SseProvider sse_provider{
        .user_data = &sse_ctx,
        .build = [](void* ud) -> SseWriteFn {
            auto* c = static_cast<SseCtx*>(ud);
            auto batch = std::make_shared<std::string>();
            return [c, batch = std::move(batch)](std::string frame) -> core::Task<void> {
                if (!c->headers_sent) {
                    if (!c->conn->alt_svc_hdr_.empty() && !c->res.headers().contains("alt-svc")) {
                        c->res.header("Alt-Svc", c->conn->alt_svc_hdr_);
                    }
                    Http1Serializer::append_headers(c->res, *batch);
                    c->headers_sent = true;
                }
                Http1Serializer::serialize_chunk(frame, *batch);
                std::string to_send;
                to_send.swap(*batch);
                (void)(co_await send_plain_or_tls_async(c->conn, to_send));
            };
        }
    };
    ctx.set_sse_provider(sse_provider);

    if (match.route_found && match.handler != nullptr &&
        conn->router_->global_middleware().empty() && !conn->router_->error_handler()) [[likely]] {
        std::exception_ptr ex{nullptr};
        try {
            co_await (*match.handler)(ctx);
        } catch (...) {
            ex = std::current_exception();
        }
        if (ex) {
            std::string detail = "An internal server error occurred.";
            try {
                std::rethrow_exception(ex);
            } catch (const std::exception& e) {
                detail = e.what();
            } catch (...) {}
            ctx.problem(StatusCode::InternalServerError, "Internal Server Error", detail);
        }
    } else {
        co_await conn->router_->dispatch_matched(match, ctx);
    }

    if (conn->flags_ & (FLAG_CLOSING | FLAG_HANDED_OFF)) {
        slot_guard.release_now();
        --conn->inflight_;
        conn->maybe_destroy();
        co_return;
    }

    bool keep_alive = Http1Connection::evaluate_keep_alive(req, res);
    if (!conn->alt_svc_hdr_.empty() && !res.headers().contains("alt-svc")) {
        res.header("Alt-Svc", conn->alt_svc_hdr_);
    }

    if (!res.has_file() && !res.is_sse()) [[likely]] {
        auto& batch = g_scratch.resp_batch;
        batch.clear();
        if (req.method() == Method::HEAD) {
            Http1Serializer::append_headers(res, batch);
        } else {
            Http1Serializer::append_response(res, batch);
        }
        slot_guard.release_now();
        // Synchronous send attempt using shared scratch before any co_await
        std::string_view wire = batch;
        auto& tx_wire = g_scratch.tls_tx_scratch;
        if (conn->tls_ && !conn->tls_->ktls_tx) {
            tx_wire.clear();
            if (!conn->encrypt_tls_payload(batch, tx_wire)) {
                trim_scratch_strings(batch);
                trim_scratch_strings(tx_wire);
                --conn->inflight_;
                conn->begin_close();
                co_return;
            }
            trim_scratch_strings(batch);
            wire = tx_wire;
        }
        int sent = core::IoEngine::send_now(conn->fd_, wire.data(), wire.size());
        if (sent == static_cast<int>(wire.size())) [[likely]] {
            trim_scratch_strings(batch);
            trim_scratch_strings(tx_wire);
        } else if (sent >= 0 || sent == -EAGAIN || sent == -EWOULDBLOCK || sent == -EINTR) {
            size_t done = sent > 0 ? static_cast<size_t>(sent) : 0;
            std::string rest(wire.data() + done, wire.size() - done);
            trim_scratch_strings(batch);
            trim_scratch_strings(tx_wire);
            int r = co_await conn->loop_->engine().send_all(conn->fd_, rest);
            if (r != static_cast<int>(rest.size())) keep_alive = false;
        } else {
            trim_scratch_strings(batch);
            trim_scratch_strings(tx_wire);
            keep_alive = false;
        }
    } else {
        std::string batch;
        if (res.has_file()) {
            Http1Serializer::append_headers(res, batch);
            std::string fpath(res.file_path());
            size_t fsz = res.file_size();
            auto fhandle = res.file_handle();
            const bool send_file_body = (req.method() != Method::HEAD && fsz > 0);
            slot_guard.release_now();
            bool send_ok = co_await send_plain_or_tls_async(conn, batch);
            if (!send_ok) {
                keep_alive = false;
            } else if (send_file_body) {
                if (!conn->tls_) {
                    bool ok = co_await Http1Connection::stream_file(*conn->loop_, conn->fd_, fpath, fsz, std::move(fhandle));
                    if (!ok) keep_alive = false;
                } else {
                    bool ok = co_await stream_tls_file(conn, fpath, fsz);
                    if (!ok) keep_alive = false;
                }
            }
        } else { // is_sse
            if (!sse_headers_sent) {
                Http1Serializer::append_headers(res, batch);
            }
            slot_guard.release_now();
            batch.append("0\r\n\r\n");
            (void)(co_await send_plain_or_tls_async(conn, batch));
            keep_alive = false;
        }
    }

    --conn->inflight_;
    if (conn->flags_ & (FLAG_CLOSING | FLAG_HANDED_OFF)) {
        conn->maybe_destroy();
        co_return;
    }
    if (!keep_alive) {
        conn->begin_close();
        co_return;
    }
    conn->process_accumulated();
}

core::Task<void> FastH1Conn::run_async_flush(FastH1Conn* conn, std::string pending, bool close_after) {
    int r = co_await conn->loop_->engine().send_all(conn->fd_, pending);
    --conn->inflight_;
    if (conn->flags_ & (FLAG_CLOSING | FLAG_HANDED_OFF)) {
        conn->maybe_destroy();
        co_return;
    }
    if (r <= 0 || close_after) {
        conn->begin_close();
        co_return;
    }
    conn->process_accumulated();
}

core::Task<void> FastH1Conn::run_async_file(FastH1Conn* conn,
                                            std::string file_path,
                                            size_t file_size,
                                            std::shared_ptr<storage::File> file_handle,
                                            bool close_after) {
    bool ok = true;
    if (!conn->tls_) {
        ok = co_await Http1Connection::stream_file(*conn->loop_, conn->fd_, file_path, file_size, std::move(file_handle));
    } else {
        ok = co_await stream_tls_file(conn, file_path, file_size);
    }
    --conn->inflight_;
    if (conn->flags_ & (FLAG_CLOSING | FLAG_HANDED_OFF)) {
        conn->maybe_destroy();
        co_return;
    }
    if (!ok || close_after) {
        conn->begin_close();
        co_return;
    }
    conn->process_accumulated();
}

core::Task<void> FastH1Conn::run_enobufs_rearm(FastH1Conn* conn) {
    (void)(co_await conn->loop_->engine().timeout(100'000ULL));
    --conn->inflight_;
    if (conn->flags_ & (FLAG_CLOSING | FLAG_HANDED_OFF)) {
        conn->maybe_destroy();
        co_return;
    }
    conn->rearm_recv();
}

} // namespace aegon::http::v1
