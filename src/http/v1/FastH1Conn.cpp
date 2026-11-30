#include "http/v1/FastH1Conn.h"
#include "http/v1/Http1Connection.h"
#include "http/v1/Http1Parser.h"
#include "http/v1/Http1Serializer.h"
#include "http/v2/Http2Frame.h"
#include "http/websocket/WebSocketHandshake.h"
#include <fcntl.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/params.h>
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
        // Clear owner before mutating keys so partial init failure cannot poison the previous slot owner.
        slot.conn_id = 0;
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
    FastH1Conn* conn{nullptr};
    bool sse_headers_sent{false};

    AsyncReqSlot() : ctx(req, res, nullptr) {}

    void reset() noexcept {
        req.reset();
        res.reset();
        ctx.reset();
        trim_scratch_strings(owned_buf, 8192);
        conn = nullptr;
        sse_headers_sent = false;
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

inline void rotate_tls13_secret(const EVP_MD* md, uint8_t* secret, size_t secret_len,
                                uint8_t* key, uint8_t key_len, uint8_t* iv, uint64_t& seq) noexcept {
    uint8_t next_sec[48];
    net::tls::hkdf_expand_label(md, secret, secret_len, "traffic upd", 11,
                                static_cast<uint16_t>(secret_len), next_sec);
    std::memcpy(secret, next_sec, secret_len);
    net::tls::hkdf_expand_label(md, secret, secret_len, "key", 3, key_len, key);
    net::tls::hkdf_expand_label(md, secret, secret_len, "iv", 2, 12, iv);
    seq = 0;
}

inline bool is_transient_send_error(int err) noexcept {
    return err == -EAGAIN || err == -EWOULDBLOCK || err == -EINTR;
}

} // namespace

struct FastH1Conn::PendingHandoff {
    enum class Kind : uint8_t { H2Direct, H2Upgrade, WebSocket };
    Kind kind{Kind::H2Direct};
    Request req{};
    std::string raw_req{};
    std::string str1{}; // h2 settings OR ws path
    std::string trailing{};
    std::string pending_101{};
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
    // Safe after loop.run() exits: ~EventLoop destroys suspended coroutines without resuming them,
    // and async tasks hold no RAII destructors that dereference `this`.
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
    return encrypt_tls_payload_parts(plain, {}, out, record_type);
}

bool FastH1Conn::encrypt_tls_payload_parts(std::string_view part1, std::string_view part2,
                                             std::string& out, uint8_t record_type) noexcept {
    if (!tls_) return false;
    TlsCacheSlot* slot = g_tls_cache.acquire(conn_id_, *tls_);
    if (!slot) return false;

    const size_t orig_out_size = out.size();
    const uint64_t orig_tx_seq = tls_->tx_seq;
    auto fail = [&]() noexcept {
        out.resize(orig_out_size);
        tls_->tx_seq = orig_tx_seq;
        return false;
    };

    const size_t total_plain = part1.size() + part2.size();
    size_t off = 0;
    while (off < total_plain || (total_plain == 0 && off == 0)) {
        const size_t chunk = std::min(total_plain - off, TLS_MAX_PLAINTEXT_RECORD);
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
            return fail();
        }
        size_t written = 0;
        if (off < part1.size()) {
            const size_t n1 = std::min(chunk, part1.size() - off);
            l1 = 0;
            if (n1 > 0 && EVP_EncryptUpdate(slot->tx, rec + 5, &l1,
                                            reinterpret_cast<const uint8_t*>(part1.data() + off),
                                            static_cast<int>(n1)) != 1) {
                return fail();
            }
            written += static_cast<size_t>(l1);
        }
        if (written < chunk) {
            const size_t p2_off = (off > part1.size()) ? (off - part1.size()) : 0;
            const size_t n2 = chunk - written;
            l1 = 0;
            if (n2 > 0 && EVP_EncryptUpdate(slot->tx, rec + 5 + written, &l1,
                                            reinterpret_cast<const uint8_t*>(part2.data() + p2_off),
                                            static_cast<int>(n2)) != 1) {
                return fail();
            }
            written += static_cast<size_t>(l1);
        }
        if (EVP_EncryptUpdate(slot->tx, rec + 5 + written, &l2, &record_type, 1) != 1 ||
            EVP_EncryptFinal_ex(slot->tx, rec + 5 + written + l2, &l3) != 1 ||
            EVP_CIPHER_CTX_ctrl(slot->tx, EVP_CTRL_AEAD_GET_TAG, 16, rec + 5 + ct_len) != 1) {
            return fail();
        }

        off += chunk;
        if (total_plain == 0) break;
    }
    return true;
}

bool FastH1Conn::apply_tls_key_update(uint8_t update_req) noexcept {
    // RFC 8446 §4.6.3 allows only update_not_requested (0) or update_requested (1).
    if (!tls_ || update_req > 1) return false;

    const EVP_MD* md = (tls_->secret_len == 48) ? EVP_sha384() : EVP_sha256();
    rotate_tls13_secret(md, tls_->rx_secret, tls_->secret_len, tls_->rx_key, tls_->key_len, tls_->rx_iv, tls_->rx_seq);
    g_tls_cache.invalidate(conn_id_);
    if (!g_tls_cache.acquire(conn_id_, *tls_)) return false;

    if (update_req == 1 && !tls_->ktls_tx) {
        uint8_t ku_msg[5] = {24, 0, 0, 1, 0};
        auto& tx_tmp = g_scratch.tls_tx_scratch;
        tx_tmp.clear();
        if (!encrypt_tls_payload(std::string_view(reinterpret_cast<const char*>(ku_msg), 5), tx_tmp, 0x16)) {
            trim_scratch_strings(tx_tmp);
            return false;
        }
        size_t pos = 0;
        while (pos < tx_tmp.size()) {
            int sent = core::IoEngine::send_now(fd_, tx_tmp.data() + pos, tx_tmp.size() - pos);
            if (sent > 0) {
                pos += static_cast<size_t>(sent);
                continue;
            }
            if (sent == -EINTR) continue;
            trim_scratch_strings(tx_tmp);
            return false;
        }
        trim_scratch_strings(tx_tmp);
        rotate_tls13_secret(md, tls_->tx_secret, tls_->secret_len, tls_->tx_key, tls_->key_len, tls_->tx_iv, tls_->tx_seq);
        g_tls_cache.invalidate(conn_id_);
        if (!g_tls_cache.acquire(conn_id_, *tls_)) return false;
    }
    return true;
}

void FastH1Conn::process_tls_bytes(std::string_view slice, int bid) noexcept {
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
        OSSL_PARAM tag_params[2] = {
            OSSL_PARAM_construct_octet_string(OSSL_CIPHER_PARAM_AEAD_TAG,
                                              const_cast<uint8_t*>(hdr + 5 + ct_len), 16),
            OSSL_PARAM_construct_end()
        };
        if (EVP_DecryptInit_ex2(slot->rx, nullptr, nullptr, nonce, nullptr) != 1 ||
            EVP_DecryptUpdate(slot->rx, nullptr, &outl, hdr, 5) != 1 ||
            EVP_DecryptUpdate(slot->rx, pt_dst, &outl, hdr + 5, static_cast<int>(ct_len)) != 1 ||
            EVP_CIPHER_CTX_set_params(slot->rx, tag_params) != 1 ||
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
            // Inspect KeyUpdate before shrinking pt_buf, since resize(pt_old) writes a NUL at pt_dst[0].
            const bool is_key_update =
                (content_len == 5 && pt_dst[0] == 24 && pt_dst[1] == 0 && pt_dst[2] == 0 && pt_dst[3] == 1);
            const uint8_t update_req = is_key_update ? pt_dst[4] : 0;
            pt_buf.resize(pt_old);
            if (!is_key_update || !apply_tls_key_update(update_req)) {
                fatal_error = true;
                break;
            }
            slot = g_tls_cache.acquire(conn_id_, *tls_);
            if (!slot) {
                fatal_error = true;
                break;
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
            if (wire.size() - pos >= 5) {
                const auto* rem = reinterpret_cast<const uint8_t*>(wire.data() + pos);
                const uint16_t rlen = static_cast<uint16_t>((static_cast<uint16_t>(rem[3]) << 8) | rem[4]);
                const size_t expected = 5 + static_cast<size_t>(rlen);
                if (expected <= TLS_MAX_PLAINTEXT_RECORD + 261 && tls_->rx_cipher_accum.capacity() < expected) {
                    tls_->rx_cipher_accum.reserve(expected);
                }
            }
            tls_->rx_cipher_accum.assign(wire.substr(pos));
        }
    } else if (close_requested || pos >= tls_->rx_cipher_accum.size()) {
        if (close_requested || tls_->rx_cipher_accum.capacity() > 65536) {
            std::string{}.swap(tls_->rx_cipher_accum);
        } else {
            tls_->rx_cipher_accum.clear();
        }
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

void FastH1Conn::dispatch_handoff(PendingHandoff& h,
                                  const FastH1Callbacks* cbs,
                                  core::EventLoop* loop,
                                  core::os_socket_t fd,
                                  const ServerConfig* cfg) noexcept {
    if (!cbs || !cbs->server) return;
    switch (h.kind) {
        case PendingHandoff::Kind::H2Direct:
            if (cbs->on_h2_direct) {
                cbs->on_h2_direct(cbs->server, *loop, fd, std::move(h.trailing));
            }
            break;
        case PendingHandoff::Kind::H2Upgrade:
            if (cbs->on_h2_upgrade) {
                cbs->on_h2_upgrade(cbs->server, *loop, fd, std::move(h.req), std::move(h.raw_req),
                                   std::move(h.str1), std::move(h.trailing));
            }
            break;
        case PendingHandoff::Kind::WebSocket:
            if (cbs->on_websocket && h.ws_entry) {
                cbs->on_websocket(cbs->server, *loop, fd, std::move(h.str1), h.ws_entry,
                                  std::move(h.trailing), cfg);
            }
            break;
    }
}

core::Task<void> FastH1Conn::run_async_handoff_flush(std::unique_ptr<PendingHandoff> h,
                                                     const FastH1Callbacks* cbs,
                                                     core::EventLoop* loop,
                                                     core::os_socket_t fd,
                                                     const ServerConfig* cfg) {
    int r = co_await loop->engine().send_all(fd, h->pending_101);
    if (r != static_cast<int>(h->pending_101.size())) {
        (void)(co_await loop->engine().close(fd));
        co_return;
    }
    dispatch_handoff(*h, cbs, loop, fd, cfg);
}

void FastH1Conn::finish_handoff() noexcept {
    if (!handoff_ || !callbacks_ || !callbacks_->server) {
        maybe_destroy();
        return;
    }
    auto h = std::move(handoff_);
    auto* loop = loop_;
    auto fd = fd_;
    const auto* cbs = callbacks_;
    const auto* cfg = config_;

    if (!h->pending_101.empty()) {
        loop->spawn(run_async_handoff_flush(std::move(h), cbs, loop, fd, cfg));
        maybe_destroy();
        return;
    }
    dispatch_handoff(*h, cbs, loop, fd, cfg);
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

void FastH1Conn::retain_unparsed(bool using_accum, std::string_view data, size_t off) noexcept {
    if (!using_accum) {
        if (off < data.size()) {
            ensure_accum().assign(data.substr(off));
        }
    } else {
        trim_accum(off);
    }
}

void FastH1Conn::maybe_add_alt_svc(Response& res) const noexcept {
    if (!alt_svc_hdr_.empty() && !res.headers().contains("alt-svc")) {
        res.header("Alt-Svc", alt_svc_hdr_);
    }
}

void FastH1Conn::begin_handoff(std::unique_ptr<PendingHandoff> h,
                               std::string_view upgrade_resp) noexcept {
    if (!upgrade_resp.empty()) {
        int sent = core::IoEngine::send_now(fd_, upgrade_resp.data(), upgrade_resp.size());
        if (sent < 0 && !is_transient_send_error(sent)) {
            begin_close();
            return;
        }
        if (sent != static_cast<int>(upgrade_resp.size())) {
            size_t done = sent > 0 ? static_cast<size_t>(sent) : 0;
            h->pending_101.assign(upgrade_resp.data() + done, upgrade_resp.size() - done);
        }
    }
    req_accum_.reset();
    flags_ |= FLAG_HANDED_OFF;
    handoff_ = std::move(h);
    if (flags_ & FLAG_ARMED) {
        loop_->engine().cancel_raw_multishot_recv(*this);
    } else {
        finish_handoff();
    }
}

bool FastH1Conn::try_h2c_direct_handoff(std::string_view data, int bid, bool& buffer_held) noexcept {
    if ((flags_ & FLAG_ALLOW_H2C) && callbacks_ && callbacks_->on_h2_direct) {
        if (data.size() >= v2::CLIENT_PREFACE.size()) {
            flags_ &= ~FLAG_FIRST_PKT;
            if (data.starts_with(v2::CLIENT_PREFACE)) {
                auto h = std::make_unique<PendingHandoff>();
                h->kind = PendingHandoff::Kind::H2Direct;
                h->trailing.assign(data);
                if (buffer_held) {
                    loop_->buffer_pool().return_buffer(static_cast<uint16_t>(bid));
                    buffer_held = false;
                }
                begin_handoff(std::move(h), {});
                return true;
            }
        } else if (!v2::CLIENT_PREFACE.starts_with(data)) {
            flags_ &= ~FLAG_FIRST_PKT;
        }
    } else {
        flags_ &= ~FLAG_FIRST_PKT;
    }
    return false;
}

bool FastH1Conn::try_h2c_upgrade_handoff(std::string_view data, std::string_view unparsed,
                                         size_t off, size_t bytes_consumed,
                                         int bid, bool& buffer_held) noexcept {
    auto& scratch = g_scratch;
    scratch.resp_batch.append("HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: h2c\r\n\r\n");
    auto h = std::make_unique<PendingHandoff>();
    h->kind = PendingHandoff::Kind::H2Upgrade;
    h->trailing.assign(data.substr(off + bytes_consumed));
    h->raw_req.assign(unparsed.data(), bytes_consumed);
    h->req = std::move(scratch.req);
    h->req.rebase_views(unparsed.data(), bytes_consumed, h->raw_req.data());
    h->str1 = std::string(h->req.headers().get("HTTP2-Settings").value_or(""));

    if (buffer_held) {
        loop_->buffer_pool().return_buffer(static_cast<uint16_t>(bid));
        buffer_held = false;
    }
    std::string upgrade_wire;
    upgrade_wire.swap(scratch.resp_batch);
    trim_scratch_strings(scratch.resp_batch);
    begin_handoff(std::move(h), upgrade_wire);
    return true;
}

bool FastH1Conn::try_ws_upgrade_handoff(std::string_view data, size_t off, size_t bytes_consumed,
                                        int bid, bool& buffer_held, bool& keep_alive) noexcept {
    auto& scratch = g_scratch;
    std::optional<Response> refuse;
    const Router::WebSocketRouteEntry* ws_entry = nullptr;
    std::string_view key;
    if (!Http1Connection::prepare_websocket_upgrade(*router_, scratch.req, refuse, ws_entry, key)) {
        Http1Serializer::append_response(*refuse, scratch.resp_batch);
        keep_alive = false;
        return false;
    }
    std::string accept_val = websocket::compute_accept_key(key);
    scratch.resp_batch.append(websocket::build_handshake_response(accept_val));
    auto h = std::make_unique<PendingHandoff>();
    h->kind = PendingHandoff::Kind::WebSocket;
    h->str1 = std::string(scratch.req.path());
    h->ws_entry = ws_entry;
    h->trailing.assign(data.substr(off + bytes_consumed));

    std::string upgrade_wire;
    upgrade_wire.swap(scratch.resp_batch);
    trim_scratch_strings(scratch.resp_batch);
    if (buffer_held) {
        loop_->buffer_pool().return_buffer(static_cast<uint16_t>(bid));
        buffer_held = false;
    }
    begin_handoff(std::move(h), upgrade_wire);
    return true;
}

bool FastH1Conn::dispatch_sync_result(bool using_accum, std::string_view data,
                                      size_t& off, size_t bytes_consumed,
                                      int bid, bool& buffer_held, bool& keep_alive) noexcept {
    auto& scratch = g_scratch;
    keep_alive = Http1Connection::evaluate_keep_alive(scratch.req, scratch.res);
    maybe_add_alt_svc(scratch.res);
    if (scratch.res.has_file()) [[unlikely]] {
        Http1Serializer::append_headers(scratch.res, scratch.resp_batch);
        const bool send_file_body = (scratch.req.method() != Method::HEAD && scratch.res.file_size() > 0);
        std::string fpath;
        size_t fsz = 0;
        std::shared_ptr<storage::File> fhandle;
        if (send_file_body) {
            fpath.assign(scratch.res.file_path());
            fsz = scratch.res.file_size();
            fhandle = scratch.res.file_handle();
            if (keep_alive) {
                retain_unparsed(using_accum, data, off + bytes_consumed);
            } else {
                req_accum_.reset();
            }
            // Return buffer only when leaving process_buffer for async file streaming;
            // pipelined HEAD / 0-byte files still read subsequent requests from `data`.
            if (buffer_held) {
                loop_->buffer_pool().return_buffer(static_cast<uint16_t>(bid));
                buffer_held = false;
            }
            scratch.reset(nullptr);
            flush_or_schedule(true);
            if (flags_ & FLAG_CLOSING) {
                return false;
            }
            flags_ |= FLAG_PAUSED_RECV;
            ++inflight_;
            loop_->spawn(run_async_file(this, std::move(fpath), fsz, std::move(fhandle), !keep_alive));
            return false;
        }
        off += bytes_consumed;
        return true;
    } else if (scratch.req.method() == Method::HEAD) {
        Http1Serializer::append_headers(scratch.res, scratch.resp_batch);
    } else if (tls_ && !tls_->ktls_tx && !scratch.res.is_chunked() &&
               scratch.resp_batch.empty() && scratch.res.body().size() >= 1024 &&
               (!keep_alive || off + bytes_consumed == data.size())) {
        // Encrypt headers + large body directly into tls_tx_scratch without copying body into resp_batch.
        Http1Serializer::append_headers(scratch.res, scratch.resp_batch);
        auto& tx_wire = scratch.tls_tx_scratch;
        tx_wire.clear();
        const bool ok = encrypt_tls_payload_parts(scratch.resp_batch, scratch.res.body(), tx_wire);
        trim_scratch_strings(scratch.resp_batch);
        if (!ok) {
            trim_scratch_strings(tx_wire);
            if (buffer_held) {
                loop_->buffer_pool().return_buffer(static_cast<uint16_t>(bid));
                buffer_held = false;
            }
            scratch.reset(nullptr);
            begin_close();
            return false;
        }
        off += bytes_consumed;
        if (!keep_alive) {
            req_accum_.reset();
        } else {
            retain_unparsed(using_accum, data, off);
        }
        if (buffer_held) {
            loop_->buffer_pool().return_buffer(static_cast<uint16_t>(bid));
            buffer_held = false;
        }
        scratch.reset(nullptr);
        send_wire_and_finish(tx_wire, keep_alive);
        return false;
    } else {
        Http1Serializer::append_response(scratch.res, scratch.resp_batch);
    }
    off += bytes_consumed;
    return true;
}

void FastH1Conn::dispatch_async_request(const Router::MatchResult& match_res, bool using_accum,
                                        std::string_view data, std::string_view unparsed,
                                        size_t off, size_t bytes_consumed) noexcept {
    auto& scratch = g_scratch;
    if (!scratch.resp_batch.empty()) {
        flush_or_schedule(true);
        if (flags_ & FLAG_CLOSING) {
            scratch.reset(nullptr);
            return;
        }
    }

    AsyncReqSlot* slot = g_async_slots.acquire(services_);
    slot->conn = this;
    slot->sse_headers_sent = false;
    slot->owned_buf.assign(unparsed.data(), bytes_consumed);
    slot->req = std::move(scratch.req);
    slot->req.rebase_views(unparsed.data(), bytes_consumed, slot->owned_buf.data());
    scratch.reset(nullptr);

    retain_unparsed(using_accum, data, off + bytes_consumed);
    flags_ |= FLAG_PAUSED_RECV;
    ++inflight_;
    slot->ctx.set_sse_provider(SseProvider{
        .user_data = slot,
        .build = [](void* ud) -> SseWriteFn {
            auto* s = static_cast<AsyncReqSlot*>(ud);
            auto batch = std::make_shared<std::string>();
            return [s, batch = std::move(batch)](std::string frame) -> core::Task<void> {
                if (!s->sse_headers_sent) {
                    s->conn->maybe_add_alt_svc(s->res);
                    Http1Serializer::append_headers(s->res, *batch);
                    s->sse_headers_sent = true;
                }
                Http1Serializer::serialize_chunk(frame, *batch);
                std::string to_send;
                to_send.swap(*batch);
                (void)(co_await send_plain_or_tls_async(s->conn, to_send));
            };
        }
    });
    // spawn(..., &on_async_slot_done, slot) resumes immediately until first co_await and may
    // synchronously recycle or destroy `this`; do not access `this` after spawning.
    if (match_res.route_found && match_res.handler && match_res.handler->is_async() &&
        router_->global_middleware().empty() && !router_->error_handler()) [[likely]] {
        loop_->spawn(match_res.handler->invoke_async(slot->ctx), &FastH1Conn::on_async_slot_done, slot);
    } else {
        loop_->spawn(router_->dispatch_matched(match_res, slot->ctx), &FastH1Conn::on_async_slot_done, slot);
    }
}

void FastH1Conn::process_buffer(std::string_view slice, int bid) noexcept {
    const bool using_accum = (req_accum_ && !req_accum_->empty());
    bool buffer_held = (bid >= 0);

    auto& pool = loop_->buffer_pool();
    auto release_bid = [&pool, &buffer_held, bid]() noexcept {
        if (buffer_held) {
            pool.return_buffer(static_cast<uint16_t>(bid));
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

    if ((flags_ & FLAG_FIRST_PKT) && try_h2c_direct_handoff(data, bid, buffer_held)) {
        return;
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
        if ((flags_ & FLAG_ALLOW_H2C) && callbacks_ && callbacks_->on_h2_upgrade &&
            scratch.req.is_upgrade_h2c()) [[unlikely]] {
            (void)try_h2c_upgrade_handoff(data, unparsed, off, bytes_consumed, bid, buffer_held);
            return;
        }

        // RFC 6455 WebSocket upgrade (plaintext)
        if (!tls_ && scratch.req.is_websocket_upgrade() && callbacks_ && callbacks_->on_websocket) [[unlikely]] {
            if (try_ws_upgrade_handoff(data, off, bytes_consumed, bid, buffer_held, keep_alive)) {
                return;
            }
            break;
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
            if (!dispatch_sync_result(using_accum, data, off, bytes_consumed, bid, buffer_held, keep_alive)) {
                return;
            }
            if (!keep_alive) {
                break;
            }
        } else {
            release_bid();
            dispatch_async_request(match_res, using_accum, data, unparsed, off, bytes_consumed);
            return;
        }
    }

    if (!keep_alive) {
        req_accum_.reset();
    } else {
        retain_unparsed(using_accum, data, off);
    }
    release_bid();
    scratch.reset(nullptr);

    flush_or_schedule(keep_alive);
}

void FastH1Conn::send_wire_and_finish(std::string_view wire, bool keep_alive) noexcept {
    auto& batch = g_scratch.resp_batch;
    auto& tx_wire = g_scratch.tls_tx_scratch;
    if (!wire.empty()) {
        int sent = core::IoEngine::send_now(fd_, wire.data(), wire.size());
        if (sent == static_cast<int>(wire.size())) [[likely]] {
            trim_scratch_strings(batch);
            trim_scratch_strings(tx_wire);
        } else if (sent >= 0 || is_transient_send_error(sent)) {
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

void FastH1Conn::flush_or_schedule(bool keep_alive) noexcept {
    auto& batch = g_scratch.resp_batch;
    std::string_view wire = batch;
    if (!batch.empty() && tls_ && !tls_->ktls_tx) {
        auto& tx_wire = g_scratch.tls_tx_scratch;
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
    send_wire_and_finish(wire, keep_alive);
}

core::Task<bool> FastH1Conn::stream_tls_file(FastH1Conn* conn, std::string file_path, size_t file_size) {
    int ffd = ::open(file_path.c_str(), O_RDONLY | O_CLOEXEC);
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
    if (sent < 0 && !is_transient_send_error(sent)) {
        co_return false;
    }
    size_t done = sent > 0 ? static_cast<size_t>(sent) : 0;
    std::string rest(wire.data() + done, wire.size() - done);
    int r = co_await conn->loop_->engine().send_all(conn->fd_, rest);
    co_return r == static_cast<int>(rest.size());
}

void FastH1Conn::on_async_slot_done(void* slot_ptr, std::exception_ptr ex) noexcept {
    AsyncSlotGuard slot_guard{static_cast<AsyncReqSlot*>(slot_ptr)};
    AsyncReqSlot* slot = slot_guard.slot;
    FastH1Conn* conn = slot->conn;
    Request& req = slot->req;
    Response& res = slot->res;
    Context& ctx = slot->ctx;

    if (ex) [[unlikely]] {
        std::string detail = "An internal server error occurred.";
        try {
            std::rethrow_exception(ex);
        } catch (const std::exception& e) {
            detail = e.what();
        } catch (...) {}
        ctx.problem(StatusCode::InternalServerError, "Internal Server Error", detail);
    }

    if (conn->flags_ & (FLAG_CLOSING | FLAG_HANDED_OFF)) [[unlikely]] {
        slot_guard.release_now();
        --conn->inflight_;
        conn->maybe_destroy();
        return;
    }

    bool keep_alive = Http1Connection::evaluate_keep_alive(req, res);
    conn->maybe_add_alt_svc(res);

    if (res.has_file() || res.is_sse()) [[unlikely]] {
        slot_guard.slot = nullptr; // ownership transferred to run_async_special
        conn->loop_->spawn(run_async_special(conn, slot, keep_alive));
        return;
    }

    auto& batch = g_scratch.resp_batch;
    batch.clear();
    if (req.method() == Method::HEAD) {
        Http1Serializer::append_headers(res, batch);
    } else {
        Http1Serializer::append_response(res, batch);
    }
    slot_guard.release_now();

    std::string_view wire = batch;
    auto& tx_wire = g_scratch.tls_tx_scratch;
    if (conn->tls_ && !conn->tls_->ktls_tx) {
        tx_wire.clear();
        if (!conn->encrypt_tls_payload(batch, tx_wire)) {
            trim_scratch_strings(batch);
            trim_scratch_strings(tx_wire);
            --conn->inflight_;
            conn->begin_close();
            return;
        }
        trim_scratch_strings(batch);
        wire = tx_wire;
    }
    int sent = core::IoEngine::send_now(conn->fd_, wire.data(), wire.size());
    if (sent == static_cast<int>(wire.size())) [[likely]] {
        trim_scratch_strings(batch);
        trim_scratch_strings(tx_wire);
    } else if (sent >= 0 || is_transient_send_error(sent)) {
        size_t done = sent > 0 ? static_cast<size_t>(sent) : 0;
        std::string rest(wire.data() + done, wire.size() - done);
        trim_scratch_strings(batch);
        trim_scratch_strings(tx_wire);
        conn->loop_->spawn(run_async_flush(conn, std::move(rest), !keep_alive));
        return;
    } else {
        trim_scratch_strings(batch);
        trim_scratch_strings(tx_wire);
        keep_alive = false;
    }

    --conn->inflight_;
    if (conn->flags_ & (FLAG_CLOSING | FLAG_HANDED_OFF)) {
        conn->maybe_destroy();
        return;
    }
    if (!keep_alive) {
        conn->begin_close();
        return;
    }
    conn->process_accumulated();
}

core::Task<void> FastH1Conn::run_async_special(FastH1Conn* conn,
                                               AsyncReqSlot* slot,
                                               bool keep_alive) {
    AsyncSlotGuard slot_guard{slot};
    Request& req = slot->req;
    Response& res = slot->res;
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
        if (!slot->sse_headers_sent) {
            Http1Serializer::append_headers(res, batch);
        }
        slot_guard.release_now();
        batch.append("0\r\n\r\n");
        (void)(co_await send_plain_or_tls_async(conn, batch));
        keep_alive = false;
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
    int r = pending.empty() ? 0 : co_await conn->loop_->engine().send_all(conn->fd_, pending);
    --conn->inflight_;
    if (conn->flags_ & (FLAG_CLOSING | FLAG_HANDED_OFF)) {
        conn->maybe_destroy();
        co_return;
    }
    if (r != static_cast<int>(pending.size()) || close_after) {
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
