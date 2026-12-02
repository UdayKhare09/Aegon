#pragma once

#include "http/HeaderMap.h"
#include "http/Protocol.h"
#include "http/Request.h"
#include "http/Response.h"
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace aegon::http::v2 {

struct HpackEntry {
    std::string name;
    std::string value;
    uint32_t byte_size{0};
    bool name_valid{true};
    bool value_valid{true};
};

class HpackDynTable {
public:
    HpackDynTable() = default;

    void reset(uint32_t max_bytes = 4096) noexcept {
        entries_.clear();
        head_ = 0;
        count_ = 0;
        bytes_ = 0;
        max_bytes_ = max_bytes;
        protocol_max_bytes_ = max_bytes;
        ++generation_;
    }

    void set_protocol_max(uint32_t max_bytes) noexcept {
        protocol_max_bytes_ = max_bytes;
        if (max_bytes_ > max_bytes) {
            (void)set_max_size(max_bytes);
        }
    }

    [[nodiscard]] bool set_max_size(uint32_t new_max) noexcept {
        if (new_max > protocol_max_bytes_) return false;
        max_bytes_ = new_max;
        while (bytes_ > max_bytes_ && count_ > 0) {
            evict_oldest();
        }
        ++generation_;
        return true;
    }

    void insert(std::string_view name, std::string_view value,
                bool name_valid = true, bool value_valid = true) {
        ++generation_;
        const size_t entry_sz = 32 + name.size() + value.size();
        while (count_ > 0 && bytes_ + entry_sz > max_bytes_) {
            evict_oldest();
        }
        if (entry_sz > max_bytes_) {
            return;
        }
        if (entries_.size() == count_) {
            grow();
        }
        const size_t mask = entries_.size() - 1;
        head_ = (head_ - 1) & mask;
        auto& slot = entries_[head_];
        slot.name.assign(name.data(), name.size());
        slot.value.assign(value.data(), value.size());
        slot.byte_size = static_cast<uint32_t>(entry_sz);
        slot.name_valid = name_valid;
        slot.value_valid = value_valid;
        bytes_ += entry_sz;
        ++count_;
    }

    [[nodiscard]] bool get(size_t dyn_idx, std::string_view& name_out, std::string_view& val_out,
                           bool& name_valid_out, bool& value_valid_out) const noexcept {
        if (dyn_idx >= count_) return false;
        const size_t pos = (head_ + dyn_idx) & (entries_.size() - 1);
        name_out = entries_[pos].name;
        val_out = entries_[pos].value;
        name_valid_out = entries_[pos].name_valid;
        value_valid_out = entries_[pos].value_valid;
        return true;
    }

    [[nodiscard]] bool get(size_t dyn_idx, std::string_view& name_out, std::string_view& val_out) const noexcept {
        bool nv = true, vv = true;
        return get(dyn_idx, name_out, val_out, nv, vv);
    }

    [[nodiscard]] size_t size() const noexcept { return count_; }
    [[nodiscard]] uint64_t generation() const noexcept { return generation_; }

private:
    void evict_oldest() noexcept {
        const size_t mask = entries_.size() - 1;
        const size_t tail = (head_ + count_ - 1) & mask;
        bytes_ -= entries_[tail].byte_size;
        --count_;
    }

    void grow() {
        const size_t old_cap = entries_.size();
        const size_t new_cap = old_cap == 0 ? 32 : old_cap * 2;
        std::vector<HpackEntry> next(new_cap);
        const size_t old_mask = old_cap ? (old_cap - 1) : 0;
        for (size_t i = 0; i < count_; ++i) {
            next[i] = std::move(entries_[(head_ + i) & old_mask]);
        }
        entries_.swap(next);
        head_ = 0;
    }

    std::vector<HpackEntry> entries_;
    size_t head_{0};
    size_t count_{0};
    size_t bytes_{0};
    uint32_t max_bytes_{4096};
    uint32_t protocol_max_bytes_{4096};
    uint64_t generation_{1};
};

struct HpackDecodedMeta {
    bool has_method{false};
    bool has_scheme{false};
    bool has_path{false};
    bool has_authority{false};
    bool has_content_length{false};
    size_t content_length{0};
    bool is_connect{false};
    StatusCode http_error{StatusCode::Ok};
};

enum class HpackStatus : uint8_t {
    Ok = 0,
    CompressionError = 1,
    ProtocolError = 2,
};

/**
 * @brief Decode RFC 7541 Huffman-encoded bytes directly into `dst` (at most `dst_cap`).
 * Returns decoded length on success or -1 on invalid/overflow/EOS input.
 */
ptrdiff_t hpack_huffman_decode_to(const uint8_t* src, size_t len, char* dst, size_t dst_cap) noexcept;

/**
 * @brief Decode RFC 7541 Huffman-encoded bytes into `out` (appends to `out`).
 * Enforces padding <= 7 all-ones bits and rejects explicit EOS symbols.
 */
bool hpack_huffman_decode(const uint8_t* src, size_t len, std::string& out) noexcept;

/**
 * @brief Lookup entry in the RFC 7541 61-entry static table (1-based index).
 */
bool hpack_static_get(size_t index, std::string_view& name_out, std::string_view& val_out) noexcept;

/**
 * @brief Decode an HPACK header block into `req`, storing temporary views in `arena`/`overflow`
 * and path/query slices in `path_storage`/`query_storage`.
 */
HpackStatus hpack_decode_request(const uint8_t* block,
                                 size_t block_len,
                                 HpackDynTable& dyn,
                                 Request& req,
                                 char* arena,
                                 size_t arena_cap,
                                 size_t& arena_used,
                                 std::string& path_storage,
                                 std::string& query_storage,
                                 std::vector<std::unique_ptr<std::string>>& overflow,
                                 HpackDecodedMeta& meta,
                                 size_t max_header_list_size,
                                 size_t max_header_count,
                                 size_t max_uri_length,
                                 size_t max_body_size,
                                 bool trailers_only = false) noexcept;

/**
 * @brief Encode HTTP/2 response HEADERS payload (no 9-byte frame header) directly into `out`.
 */
void hpack_encode_response(const Response& res,
                           bool include_content_length,
                           bool include_trailers,
                           std::string_view alt_svc,
                           std::string& out);

/**
 * @brief Encode HTTP/2 trailing HEADERS payload directly into `out`.
 */
void hpack_encode_trailers(const HeaderMap& trailers, std::string& out);

} // namespace aegon::http::v2
