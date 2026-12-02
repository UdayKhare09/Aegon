#pragma once

#include "core/engine/IoEngine.h"
#include "net/tls/TlsStream.h"
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/params.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace aegon::net::tls {

inline constexpr size_t TLS13_CACHE_SLOTS = 512;
inline constexpr size_t TLS13_MAX_PLAINTEXT_RECORD = 16384;

struct Tls13CipherSlot {
    uint64_t conn_id{0};
    uint8_t key_len{0};
    EVP_CIPHER_CTX* rx{nullptr};
    EVP_CIPHER_CTX* tx{nullptr};
};

class Tls13WorkerCache {
public:
    ~Tls13WorkerCache() {
        for (auto& s : slots_) {
            if (s.rx) EVP_CIPHER_CTX_free(s.rx);
            if (s.tx) EVP_CIPHER_CTX_free(s.tx);
        }
        if (aes128_) EVP_CIPHER_free(aes128_);
        if (aes256_) EVP_CIPHER_free(aes256_);
    }

    EVP_CIPHER* get_cipher(uint8_t key_len) noexcept {
        if (key_len == 16) {
            if (!aes128_) aes128_ = EVP_CIPHER_fetch(nullptr, "AES-128-GCM", nullptr);
            return aes128_;
        }
        if (!aes256_) aes256_ = EVP_CIPHER_fetch(nullptr, "AES-256-GCM", nullptr);
        return aes256_;
    }

    Tls13CipherSlot* acquire(uint64_t conn_id, const Tls13FastKeys& k) noexcept {
        auto& slot = slots_[conn_id & (TLS13_CACHE_SLOTS - 1)];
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
        auto& slot = slots_[conn_id & (TLS13_CACHE_SLOTS - 1)];
        if (slot.conn_id == conn_id) {
            slot.conn_id = 0;
        }
    }

private:
    EVP_CIPHER* aes128_{nullptr};
    EVP_CIPHER* aes256_{nullptr};
    std::array<Tls13CipherSlot, TLS13_CACHE_SLOTS> slots_{};
};

inline Tls13WorkerCache& tls13_worker_cache() noexcept {
    static thread_local Tls13WorkerCache cache;
    return cache;
}

inline uint64_t next_tls13_conn_id() noexcept {
    static thread_local uint64_t next_id = 0;
    return ++next_id;
}

inline void build_tls13_nonce(const uint8_t iv[12], uint64_t seq, uint8_t out[12]) noexcept {
    std::memcpy(out, iv, 12);
    for (int i = 0; i < 8; ++i) {
        out[11 - i] ^= static_cast<uint8_t>((seq >> (i * 8)) & 0xFFU);
    }
}

inline void rotate_tls13_secret(const EVP_MD* md, uint8_t* secret, size_t secret_len,
                                uint8_t* key, uint8_t key_len, uint8_t* iv, uint64_t& seq) noexcept {
    uint8_t next_sec[48];
    hkdf_expand_label(md, secret, secret_len, "traffic upd", 11,
                      static_cast<uint16_t>(secret_len), next_sec);
    std::memcpy(secret, next_sec, secret_len);
    hkdf_expand_label(md, secret, secret_len, "key", 3, key_len, key);
    hkdf_expand_label(md, secret, secret_len, "iv", 2, 12, iv);
    seq = 0;
}

/**
 * @brief Encrypts one or two contiguous plaintext spans as TLS 1.3 application-data records into `out`.
 */
inline bool encrypt_tls13_parts(uint64_t conn_id, Tls13FastKeys& tls,
                                std::string_view part1, std::string_view part2,
                                std::string& out, uint8_t record_type = 0x17) noexcept {
    Tls13CipherSlot* slot = tls13_worker_cache().acquire(conn_id, tls);
    if (!slot) return false;

    const size_t orig_out_size = out.size();
    const uint64_t orig_tx_seq = tls.tx_seq;
    auto fail = [&]() noexcept {
        out.resize(orig_out_size);
        tls.tx_seq = orig_tx_seq;
        return false;
    };

    const size_t total_plain = part1.size() + part2.size();
    size_t off = 0;
    while (off < total_plain || (total_plain == 0 && off == 0)) {
        const size_t chunk = std::min(total_plain - off, TLS13_MAX_PLAINTEXT_RECORD);
        const size_t ct_len = chunk + 1;
        const size_t rec_payload_len = ct_len + 16;

        const size_t out_off = out.size();
        out.resize_and_overwrite(out_off + 5 + rec_payload_len, [](char*, size_t n) { return n; });
        auto* rec = reinterpret_cast<uint8_t*>(out.data() + out_off);
        rec[0] = 0x17;
        rec[1] = 0x03;
        rec[2] = 0x03;
        rec[3] = static_cast<uint8_t>((rec_payload_len >> 8) & 0xFFU);
        rec[4] = static_cast<uint8_t>(rec_payload_len & 0xFFU);

        uint8_t nonce[12];
        build_tls13_nonce(tls.tx_iv, tls.tx_seq++, nonce);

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

inline bool apply_tls13_key_update(uint64_t conn_id, core::os_socket_t fd, Tls13FastKeys& tls,
                                   uint8_t update_req, std::string& tx_tmp) noexcept {
    if (update_req > 1) return false;
    const EVP_MD* md = (tls.secret_len == 48) ? EVP_sha384() : EVP_sha256();
    rotate_tls13_secret(md, tls.rx_secret, tls.secret_len, tls.rx_key, tls.key_len, tls.rx_iv, tls.rx_seq);
    auto& cache = tls13_worker_cache();
    cache.invalidate(conn_id);
    if (!cache.acquire(conn_id, tls)) return false;

    if (update_req == 1 && !tls.ktls_tx) {
        uint8_t ku_msg[5] = {24, 0, 0, 1, 0};
        tx_tmp.clear();
        if (!encrypt_tls13_parts(conn_id, tls, std::string_view(reinterpret_cast<const char*>(ku_msg), 5),
                                 {}, tx_tmp, 0x16)) {
            return false;
        }
        size_t pos = 0;
        while (pos < tx_tmp.size()) {
            int sent = core::IoEngine::send_now(fd, tx_tmp.data() + pos, tx_tmp.size() - pos);
            if (sent > 0) {
                pos += static_cast<size_t>(sent);
                continue;
            }
            if (sent == -EINTR) continue;
            return false;
        }
        rotate_tls13_secret(md, tls.tx_secret, tls.secret_len, tls.tx_key, tls.key_len, tls.tx_iv, tls.tx_seq);
        cache.invalidate(conn_id);
        if (!cache.acquire(conn_id, tls)) return false;
    }
    return true;
}

/**
 * @brief Decrypts complete TLS 1.3 records from `wire`, appending plaintext to `pt_out` and
 * returning consumed wire bytes (or SIZE_MAX on fatal protocol/decrypt error).
 */
inline size_t decrypt_tls13_wire(uint64_t conn_id, core::os_socket_t fd, Tls13FastKeys& tls,
                                 std::string_view wire, std::string& pt_out, std::string& tx_tmp,
                                 bool& close_requested) noexcept {
    close_requested = false;
    Tls13CipherSlot* slot = tls13_worker_cache().acquire(conn_id, tls);
    if (!slot) return SIZE_MAX;

    size_t pos = 0;
    while (pos + 5 <= wire.size()) {
        const auto* hdr = reinterpret_cast<const uint8_t*>(wire.data() + pos);
        const uint8_t rec_type = hdr[0];
        const uint16_t rlen = static_cast<uint16_t>((static_cast<uint16_t>(hdr[3]) << 8) | hdr[4]);

        if (rlen > TLS13_MAX_PLAINTEXT_RECORD + 256) {
            return SIZE_MAX;
        }
        if (pos + 5 + rlen > wire.size()) {
            break;
        }
        if (rec_type == 0x14) {
            pos += 5 + rlen;
            continue;
        }
        if (rec_type == 0x15) {
            close_requested = true;
            break;
        }
        if (rec_type != 0x17 || rlen < 17) {
            return SIZE_MAX;
        }

        const size_t ct_len = rlen - 16;
        const size_t pt_old = pt_out.size();
        pt_out.resize_and_overwrite(pt_old + ct_len, [](char*, size_t n) { return n; });
        auto* pt_dst = reinterpret_cast<uint8_t*>(pt_out.data() + pt_old);

        uint8_t nonce[12];
        build_tls13_nonce(tls.rx_iv, tls.rx_seq++, nonce);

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
            pt_out.resize(pt_old);
            return SIZE_MAX;
        }

        size_t total_pt = static_cast<size_t>(outl + finl);
        size_t idx = total_pt;
        while (idx > 0 && pt_dst[idx - 1] == 0) {
            --idx;
        }
        if (idx == 0) {
            pt_out.resize(pt_old);
            return SIZE_MAX;
        }
        const uint8_t inner_type = pt_dst[idx - 1];
        const size_t content_len = idx - 1;

        if (inner_type == 0x17) {
            pt_out.resize(pt_old + content_len);
        } else if (inner_type == 0x15) {
            pt_out.resize(pt_old);
            close_requested = true;
            pos += 5 + rlen;
            break;
        } else if (inner_type == 0x16) {
            const bool is_key_update =
                (content_len == 5 && pt_dst[0] == 24 && pt_dst[1] == 0 && pt_dst[2] == 0 && pt_dst[3] == 1);
            const uint8_t update_req = is_key_update ? pt_dst[4] : 0;
            pt_out.resize(pt_old);
            if (!is_key_update || !apply_tls13_key_update(conn_id, fd, tls, update_req, tx_tmp)) {
                return SIZE_MAX;
            }
            slot = tls13_worker_cache().acquire(conn_id, tls);
            if (!slot) return SIZE_MAX;
        } else {
            pt_out.resize(pt_old);
            return SIZE_MAX;
        }

        pos += 5 + rlen;
    }
    return pos;
}

} // namespace aegon::net::tls
