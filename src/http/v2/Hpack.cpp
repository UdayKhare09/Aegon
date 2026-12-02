#include "http/v2/Hpack.h"
#include "core/simd/SimdString.h"
#include <array>
#include <charconv>

namespace aegon::http::v2 {

namespace {

struct StaticPair {
    std::string_view name;
    std::string_view value;
};

// RFC 7541 Appendix A: 1-based static table (index 0 unused)
inline constexpr StaticPair kStaticTable[62] = {
    {"", ""},
    {":authority", ""},
    {":method", "GET"},
    {":method", "POST"},
    {":path", "/"},
    {":path", "/index.html"},
    {":scheme", "http"},
    {":scheme", "https"},
    {":status", "200"},
    {":status", "204"},
    {":status", "206"},
    {":status", "304"},
    {":status", "400"},
    {":status", "404"},
    {":status", "500"},
    {"accept-charset", ""},
    {"accept-encoding", "gzip, deflate"},
    {"accept-language", ""},
    {"accept-ranges", ""},
    {"accept", ""},
    {"access-control-allow-origin", ""},
    {"age", ""},
    {"allow", ""},
    {"authorization", ""},
    {"cache-control", ""},
    {"content-disposition", ""},
    {"content-encoding", ""},
    {"content-language", ""},
    {"content-length", ""},
    {"content-location", ""},
    {"content-range", ""},
    {"content-type", ""},
    {"cookie", ""},
    {"date", ""},
    {"etag", ""},
    {"expect", ""},
    {"expires", ""},
    {"from", ""},
    {"host", ""},
    {"if-match", ""},
    {"if-modified-since", ""},
    {"if-none-match", ""},
    {"if-range", ""},
    {"if-unmodified-since", ""},
    {"last-modified", ""},
    {"link", ""},
    {"location", ""},
    {"max-forwards", ""},
    {"proxy-authenticate", ""},
    {"proxy-authorization", ""},
    {"range", ""},
    {"referer", ""},
    {"refresh", ""},
    {"retry-after", ""},
    {"server", ""},
    {"set-cookie", ""},
    {"strict-transport-security", ""},
    {"transfer-encoding", ""},
    {"user-agent", ""},
    {"vary", ""},
    {"via", ""},
    {"www-authenticate", ""},
};

struct HuffCode {
    uint32_t code;
    uint8_t bits;
};

// RFC 7541 Appendix B canonical Huffman codes (0..255 + 256=EOS)
inline constexpr HuffCode kHuffTable[257] = {
    {0x1ff8, 13}, {0x7fffd8, 23}, {0xfffffe2, 28}, {0xfffffe3, 28}, {0xfffffe4, 28}, {0xfffffe5, 28}, {0xfffffe6, 28}, {0xfffffe7, 28},
    {0xfffffe8, 28}, {0xffffea, 24}, {0x3ffffffc, 30}, {0xfffffe9, 28}, {0xfffffea, 28}, {0x3ffffffd, 30}, {0xfffffeb, 28}, {0xfffffec, 28},
    {0xfffffed, 28}, {0xfffffee, 28}, {0xfffffef, 28}, {0xffffff0, 28}, {0xffffff1, 28}, {0xffffff2, 28}, {0x3ffffffe, 30}, {0xffffff3, 28},
    {0xffffff4, 28}, {0xffffff5, 28}, {0xffffff6, 28}, {0xffffff7, 28}, {0xffffff8, 28}, {0xffffff9, 28}, {0xffffffa, 28}, {0xffffffb, 28},
    {0x14, 6}, {0x3f8, 10}, {0x3f9, 10}, {0xffa, 12}, {0x1ff9, 13}, {0x15, 6}, {0xf8, 8}, {0x7fa, 11},
    {0x3fa, 10}, {0x3fb, 10}, {0xf9, 8}, {0x7fb, 11}, {0xfa, 8}, {0x16, 6}, {0x17, 6}, {0x18, 6},
    {0x0, 5}, {0x1, 5}, {0x2, 5}, {0x19, 6}, {0x1a, 6}, {0x1b, 6}, {0x1c, 6}, {0x1d, 6},
    {0x1e, 6}, {0x1f, 6}, {0x5c, 7}, {0xfb, 8}, {0x7ffc, 15}, {0x20, 6}, {0xffb, 12}, {0x3fc, 10},
    {0x1ffa, 13}, {0x21, 6}, {0x5d, 7}, {0x5e, 7}, {0x5f, 7}, {0x60, 7}, {0x61, 7}, {0x62, 7},
    {0x63, 7}, {0x64, 7}, {0x65, 7}, {0x66, 7}, {0x67, 7}, {0x68, 7}, {0x69, 7}, {0x6a, 7},
    {0x6b, 7}, {0x6c, 7}, {0x6d, 7}, {0x6e, 7}, {0x6f, 7}, {0x70, 7}, {0x71, 7}, {0x72, 7},
    {0xfc, 8}, {0x73, 7}, {0xfd, 8}, {0x1ffb, 13}, {0x7fff0, 19}, {0x1ffc, 13}, {0x3ffc, 14}, {0x22, 6},
    {0x7ffd, 15}, {0x3, 5}, {0x23, 6}, {0x4, 5}, {0x24, 6}, {0x5, 5}, {0x25, 6}, {0x26, 6},
    {0x27, 6}, {0x6, 5}, {0x74, 7}, {0x75, 7}, {0x28, 6}, {0x29, 6}, {0x2a, 6}, {0x7, 5},
    {0x2b, 6}, {0x76, 7}, {0x2c, 6}, {0x8, 5}, {0x9, 5}, {0x2d, 6}, {0x77, 7}, {0x78, 7},
    {0x79, 7}, {0x7a, 7}, {0x7b, 7}, {0x7ffe, 15}, {0x7fc, 11}, {0x3ffd, 14}, {0x1ffd, 13}, {0xffffffc, 28},
    {0xfffe6, 20}, {0x3fffd2, 22}, {0xfffe7, 20}, {0xfffe8, 20}, {0x3fffd3, 22}, {0x3fffd4, 22}, {0x3fffd5, 22}, {0x7fffd9, 23},
    {0x3fffd6, 22}, {0x7fffda, 23}, {0x7fffdb, 23}, {0x7fffdc, 23}, {0x7fffdd, 23}, {0x7fffde, 23}, {0xffffeb, 24}, {0x7fffdf, 23},
    {0xffffec, 24}, {0xffffed, 24}, {0x3fffd7, 22}, {0x7fffe0, 23}, {0xffffee, 24}, {0x7fffe1, 23}, {0x7fffe2, 23}, {0x7fffe3, 23},
    {0x7fffe4, 23}, {0x1fffdc, 21}, {0x3fffd8, 22}, {0x7fffe5, 23}, {0x3fffd9, 22}, {0x7fffe6, 23}, {0x7fffe7, 23}, {0xffffef, 24},
    {0x3fffda, 22}, {0x1fffdd, 21}, {0xfffe9, 20}, {0x3fffdb, 22}, {0x3fffdc, 22}, {0x7fffe8, 23}, {0x7fffe9, 23}, {0x1fffde, 21},
    {0x7fffea, 23}, {0x3fffdd, 22}, {0x3fffde, 22}, {0xfffff0, 24}, {0x1fffdf, 21}, {0x3fffdf, 22}, {0x7fffeb, 23}, {0x7fffec, 23},
    {0x1fffe0, 21}, {0x1fffe1, 21}, {0x3fffe0, 22}, {0x1fffe2, 21}, {0x7fffed, 23}, {0x3fffe1, 22}, {0x7fffee, 23}, {0x7fffef, 23},
    {0xfffea, 20}, {0x3fffe2, 22}, {0x3fffe3, 22}, {0x3fffe4, 22}, {0x7ffff0, 23}, {0x3fffe5, 22}, {0x3fffe6, 22}, {0x7ffff1, 23},
    {0x3ffffe0, 26}, {0x3ffffe1, 26}, {0xfffeb, 20}, {0x7fff1, 19}, {0x3fffe7, 22}, {0x7ffff2, 23}, {0x3fffe8, 22}, {0x1ffffec, 25},
    {0x3ffffe2, 26}, {0x3ffffe3, 26}, {0x3ffffe4, 26}, {0x7ffffde, 27}, {0x7ffffdf, 27}, {0x3ffffe5, 26}, {0xfffff1, 24}, {0x1ffffed, 25},
    {0x7fff2, 19}, {0x1fffe3, 21}, {0x3ffffe6, 26}, {0x7ffffe0, 27}, {0x7ffffe1, 27}, {0x3ffffe7, 26}, {0x7ffffe2, 27}, {0xfffff2, 24},
    {0x1fffe4, 21}, {0x1fffe5, 21}, {0x3ffffe8, 26}, {0x3ffffe9, 26}, {0xffffffd, 28}, {0x7ffffe3, 27}, {0x7ffffe4, 27}, {0x7ffffe5, 27},
    {0xfffec, 20}, {0xfffff3, 24}, {0xfffed, 20}, {0x1fffe6, 21}, {0x3fffe9, 22}, {0x1fffe7, 21}, {0x1fffe8, 21}, {0x7ffff3, 23},
    {0x3fffea, 22}, {0x3fffeb, 22}, {0x1ffffee, 25}, {0x1ffffef, 25}, {0xfffff4, 24}, {0xfffff5, 24}, {0x3ffffea, 26}, {0x7ffff4, 23},
    {0x3ffffeb, 26}, {0x7ffffe6, 27}, {0x3ffffec, 26}, {0x3ffffed, 26}, {0x7ffffe7, 27}, {0x7ffffe8, 27}, {0x7ffffe9, 27}, {0x7ffffea, 27},
    {0x7ffffeb, 27}, {0xffffffe, 28}, {0x7ffffec, 27}, {0x7ffffed, 27}, {0x7ffffee, 27}, {0x7ffffef, 27}, {0x7fffff0, 27}, {0x3ffffee, 26},
    {0x3fffffff, 30}
};

struct HuffDfa {
    struct Entry {
        uint8_t next{0};
        uint8_t sym{0};
        uint8_t flags{0}; // bit 0: has sym, bit 1: error
    };
    static constexpr uint8_t kFlagSym = 1;
    static constexpr uint8_t kFlagErr = 2;

    std::array<std::array<Entry, 16>, 256> trans{};
    std::array<bool, 256> accept{};

    HuffDfa() noexcept {
        struct Node {
            int16_t ch[2]{-1, -1};
            int16_t sym{-1};
            int16_t internal_idx{-1};
        };
        std::array<Node, 513> nodes{};
        int next_node = 1;
        for (int sym = 0; sym < 257; ++sym) {
            uint32_t code = kHuffTable[sym].code;
            int bits = kHuffTable[sym].bits;
            int cur = 0;
            for (int i = bits - 1; i >= 0; --i) {
                int b = static_cast<int>((code >> i) & 1U);
                if (nodes[cur].ch[b] < 0) {
                    nodes[cur].ch[b] = static_cast<int16_t>(next_node++);
                }
                cur = nodes[cur].ch[b];
            }
            nodes[cur].sym = static_cast<int16_t>(sym);
        }

        int n_internal = 0;
        for (int i = 0; i < next_node; ++i) {
            if (nodes[i].sym < 0) {
                nodes[i].internal_idx = static_cast<int16_t>(n_internal++);
            }
        }

        // Accepting EOF states: root + 1..7 consecutive all-ones edges (EOS prefix <= 7 bits)
        int acc = 0;
        accept[0] = true;
        for (int d = 1; d <= 7; ++d) {
            acc = nodes[acc].ch[1];
            if (acc >= 0 && nodes[acc].internal_idx >= 0) {
                accept[static_cast<size_t>(nodes[acc].internal_idx)] = true;
            }
        }

        for (int i = 0; i < next_node; ++i) {
            if (nodes[i].internal_idx < 0) continue;
            const size_t s = static_cast<size_t>(nodes[i].internal_idx);
            for (int nib = 0; nib < 16; ++nib) {
                int cur = i;
                Entry e{};
                for (int k = 3; k >= 0; --k) {
                    int b = (nib >> k) & 1;
                    cur = nodes[cur].ch[b];
                    if (cur < 0) {
                        e.flags = kFlagErr;
                        break;
                    }
                    if (nodes[cur].sym >= 0) {
                        if (nodes[cur].sym == 256) {
                            e.flags = kFlagErr;
                            break;
                        }
                        e.sym = static_cast<uint8_t>(nodes[cur].sym);
                        e.flags |= kFlagSym;
                        cur = 0;
                    }
                }
                if (!(e.flags & kFlagErr)) {
                    e.next = static_cast<uint8_t>(nodes[cur].internal_idx);
                }
                trans[s][static_cast<size_t>(nib)] = e;
            }
        }
    }
};

const HuffDfa& get_huff_dfa() noexcept {
    static const HuffDfa dfa;
    return dfa;
}

inline bool decode_int(const uint8_t*& p, const uint8_t* end, uint8_t prefix_bits, uint64_t& val_out) noexcept {
    if (p >= end) return false;
    const uint64_t mask = (uint64_t{1} << prefix_bits) - 1;
    uint64_t val = static_cast<uint64_t>(*p++) & mask;
    if (val < mask) {
        val_out = val;
        return true;
    }
    uint32_t m = 0;
    while (p < end) {
        uint8_t b = *p++;
        if (m >= 56) return false;
        val += static_cast<uint64_t>(b & 0x7FU) << m;
        if ((b & 0x80U) == 0) {
            val_out = val;
            return true;
        }
        m += 7;
    }
    return false;
}

inline char* write_int(char* w, uint64_t val, uint8_t prefix_bits, uint8_t prefix_mask) noexcept {
    const uint64_t max_prefix = (uint64_t{1} << prefix_bits) - 1;
    if (val < max_prefix) {
        *w++ = static_cast<char>(prefix_mask | static_cast<uint8_t>(val));
        return w;
    }
    *w++ = static_cast<char>(prefix_mask | static_cast<uint8_t>(max_prefix));
    val -= max_prefix;
    while (val >= 128) {
        *w++ = static_cast<char>((val & 0x7FU) | 0x80U);
        val >>= 7;
    }
    *w++ = static_cast<char>(val);
    return w;
}

inline char* write_str(char* w, std::string_view sv) noexcept {
    w = write_int(w, sv.size(), 7, 0x00);
    if (!sv.empty()) {
        std::memcpy(w, sv.data(), sv.size());
        w += sv.size();
    }
    return w;
}

inline void encode_int(uint64_t val, uint8_t prefix_bits, uint8_t prefix_mask, std::string& out) {
    char tmp[16];
    char* end = write_int(tmp, val, prefix_bits, prefix_mask);
    out.append(tmp, static_cast<size_t>(end - tmp));
}

inline void encode_str(std::string_view sv, std::string& out) {
    encode_int(sv.size(), 7, 0x00, out);
    out.append(sv.data(), sv.size());
}

inline uint8_t static_header_name_index(std::string_view name) noexcept {
    switch (name.size()) {
        case 4:
            if (name == "ETag" || name == "etag") return 34;
            if (name == "Vary" || name == "vary") return 59;
            if (name == "Date" || name == "date") return 33;
            if (name == "Link" || name == "link") return 45;
            break;
        case 5:
            if (name == "Allow" || name == "allow") return 22;
            break;
        case 6:
            if (name == "Server" || name == "server") return 54;
            break;
        case 8:
            if (name == "Location" || name == "location") return 46;
            break;
        case 12:
            if (name == "Content-Type" || name == "content-type") return 31;
            break;
        case 13:
            if (name == "Cache-Control" || name == "cache-control") return 24;
            if (name == "Last-Modified" || name == "last-modified") return 44;
            if (name == "Accept-Ranges" || name == "accept-ranges") return 18;
            break;
        case 14:
            if (name == "Content-Length" || name == "content-length") return 28;
            break;
        case 16:
            if (name == "Content-Encoding" || name == "content-encoding") return 26;
            break;
        default:
            break;
    }
    return 0;
}

inline bool is_valid_h2_field_name(std::string_view name) noexcept {
    if (name.empty()) return false;
    for (unsigned char c : name) {
        if ((c >= 'A' && c <= 'Z') || c <= 0x20 || c >= 0x7f || c == ':') return false;
    }
    return true;
}

inline bool is_forbidden_h2_header(std::string_view name) noexcept {
    switch (name.size()) {
        case 7: return name == "upgrade";
        case 10: return name == "connection" || name == "keep-alive";
        case 16: return name == "proxy-connection";
        case 17: return name == "transfer-encoding";
        default: return false;
    }
}

inline char* write_lower_header_kv(char* w, std::string_view name, std::string_view val) noexcept {
    if (uint8_t idx = static_header_name_index(name); idx != 0) {
        w = write_int(w, idx, 4, 0x00);
        return write_str(w, val);
    }
    *w++ = 0x00;
    w = write_int(w, name.size(), 7, 0x00);
    if (is_all_lower_ascii(name)) {
        std::memcpy(w, name.data(), name.size());
    } else {
        for (size_t i = 0; i < name.size(); ++i) {
            unsigned char c = static_cast<unsigned char>(name[i]);
            w[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : static_cast<char>(c);
        }
    }
    w += name.size();
    return write_str(w, val);
}

inline void append_lower_header_kv(std::string_view name, std::string_view val, std::string& out) {
    if (name.size() + val.size() <= 512) {
        char buf[544];
        char* end = write_lower_header_kv(buf, name, val);
        out.append(buf, static_cast<size_t>(end - buf));
        return;
    }
    if (uint8_t idx = static_header_name_index(name); idx != 0) {
        encode_int(idx, 4, 0x00, out);
        encode_str(val, out);
        return;
    }
    out.push_back(0x00);
    encode_int(name.size(), 7, 0x00, out);
    if (is_all_lower_ascii(name)) {
        out.append(name.data(), name.size());
    } else {
        const size_t off = out.size();
        out.resize_and_overwrite(off + name.size(), [&](char* dst, size_t n) noexcept {
            for (size_t i = off; i < n; ++i) {
                unsigned char c = static_cast<unsigned char>(name[i - off]);
                dst[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : static_cast<char>(c);
            }
            return n;
        });
    }
    encode_str(val, out);
}

inline std::string_view get_cached_date_hpack_bytes() noexcept {
    static thread_local char cached_buf[40];
    static thread_local size_t cached_len = 0;
    static thread_local char last_first[32]{};
    static thread_local size_t last_dlen = 0;

    std::string_view d = get_http_date();
    if (cached_len == 0 || d.size() != last_dlen || std::memcmp(d.data(), last_first, d.size()) != 0) [[unlikely]] {
        last_dlen = d.size();
        if (last_dlen <= sizeof(last_first)) std::memcpy(last_first, d.data(), last_dlen);
        // Header name index 33 = "date": 4-bit prefix (0x0f, 33 - 15 = 18 = 0x12)
        cached_buf[0] = 0x0f;
        cached_buf[1] = 0x12;
        cached_buf[2] = static_cast<char>(d.size() & 0x7fU);
        std::memcpy(cached_buf + 3, d.data(), d.size());
        cached_len = 3 + d.size();
    }
    return {cached_buf, cached_len};
}

inline std::string_view get_cached_alt_svc_hpack(std::string_view alt_svc) noexcept {
    static thread_local std::string cached_val;
    static thread_local char cached_wire[160];
    static thread_local size_t cached_len = 0;
    if (cached_len == 0 || cached_val != alt_svc) [[unlikely]] {
        if (alt_svc.size() <= 127) {
            cached_val.assign(alt_svc.data(), alt_svc.size());
            char* w = cached_wire;
            *w++ = 0x00;
            w = write_str(w, "alt-svc");
            w = write_str(w, alt_svc);
            cached_len = static_cast<size_t>(w - cached_wire);
        } else {
            return {};
        }
    }
    return {cached_wire, cached_len};
}

inline void append_cached_date_hpack(std::string& out) {
    std::string_view b = get_cached_date_hpack_bytes();
    out.append(b.data(), b.size());
}

} // namespace

ptrdiff_t hpack_huffman_decode_to(const uint8_t* src, size_t len, char* dst, size_t dst_cap) noexcept {
    const auto& dfa = get_huff_dfa();
    const auto* trans = dfa.trans.data();
    char* w = dst;
    char* const w_end = dst + dst_cap;
    uint8_t st = 0;

    for (size_t i = 0; i < len; ++i) {
        const uint8_t b = src[i];
        const auto& e1 = trans[st][b >> 4];
        if (e1.flags & HuffDfa::kFlagErr) [[unlikely]] return -1;
        if (e1.flags & HuffDfa::kFlagSym) {
            if (w >= w_end) [[unlikely]] return -1;
            *w++ = static_cast<char>(e1.sym);
        }
        const auto& e2 = trans[e1.next][b & 0x0FU];
        if (e2.flags & HuffDfa::kFlagErr) [[unlikely]] return -1;
        if (e2.flags & HuffDfa::kFlagSym) {
            if (w >= w_end) [[unlikely]] return -1;
            *w++ = static_cast<char>(e2.sym);
        }
        st = e2.next;
    }
    if (!dfa.accept[st]) [[unlikely]] return -1;
    return w - dst;
}

bool hpack_huffman_decode(const uint8_t* src, size_t len, std::string& out) noexcept {
    const size_t base = out.size();
    const size_t max_out = (len * 8) / 5 + 2;
    bool ok = true;
    out.resize_and_overwrite(base + max_out, [&](char* buf, size_t cap) noexcept -> size_t {
        ptrdiff_t n = hpack_huffman_decode_to(src, len, buf + base, cap - base);
        if (n < 0) {
            ok = false;
            return base;
        }
        return base + static_cast<size_t>(n);
    });
    return ok;
}

bool hpack_static_get(size_t index, std::string_view& name_out, std::string_view& val_out) noexcept {
    if (index == 0 || index >= 62) return false;
    name_out = kStaticTable[index].name;
    val_out = kStaticTable[index].value;
    return true;
}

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
                                 bool trailers_only) noexcept {
    const uint8_t* p = block;
    const uint8_t* end = block + block_len;
    bool allow_table_size_update = true;
    bool saw_regular_header = false;
    size_t headers_total_size = 0;

    thread_local std::string tmp_name;
    thread_local std::string tmp_val;

    auto read_str = [&](std::string& scratch, std::string_view& out_sv, bool allow_arena, bool& in_arena) noexcept -> bool {
        in_arena = false;
        if (p >= end) return false;
        const bool huff = (*p & 0x80U) != 0;
        uint64_t slen = 0;
        if (!decode_int(p, end, 7, slen) || slen > static_cast<uint64_t>(end - p)) return false;
        if (huff) {
            const size_t nlen = static_cast<size_t>(slen);
            const size_t max_out = (nlen * 8) / 5 + 2;
            if (allow_arena && arena_used + max_out <= arena_cap) {
                char* dst = arena + arena_used;
                ptrdiff_t n = hpack_huffman_decode_to(p, nlen, dst, max_out);
                if (n < 0) return false;
                arena_used += static_cast<size_t>(n);
                p += nlen;
                out_sv = std::string_view(dst, static_cast<size_t>(n));
                in_arena = true;
                return true;
            }
            scratch.clear();
            if (!hpack_huffman_decode(p, nlen, scratch)) return false;
            p += nlen;
            out_sv = scratch;
        } else {
            out_sv = std::string_view(reinterpret_cast<const char*>(p), static_cast<size_t>(slen));
            p += slen;
        }
        return true;
    };

    auto stash_sv = [&](std::string_view sv) -> std::string_view {
        if (arena_used + sv.size() <= arena_cap) {
            char* dst = arena + arena_used;
            if (!sv.empty()) std::memcpy(dst, sv.data(), sv.size());
            arena_used += sv.size();
            return {dst, sv.size()};
        }
        overflow.push_back(std::make_unique<std::string>(sv));
        return *overflow.back();
    };

    auto lookup_idx = [&](uint64_t idx,
                          std::string_view& n_out,
                          std::string_view& v_out,
                          bool& nv_out,
                          bool& vv_out) noexcept -> bool {
        if (idx == 0) return false;
        if (idx <= 61) {
            n_out = kStaticTable[idx].name;
            v_out = kStaticTable[idx].value;
            nv_out = true;
            vv_out = true;
            return true;
        }
        return dyn.get(static_cast<size_t>(idx - 62), n_out, v_out, nv_out, vv_out);
    };

    bool malformed_stream = false;

    while (p < end) {
        const uint8_t first = *p;
        std::string_view name;
        std::string_view value;
        bool add_to_dyn = false;
        bool name_validated = false;
        bool field_name_valid = true;
        bool name_stable = false; // true ONLY if pointing into kStaticTable or request arena
        bool value_already_safe = false;
        bool value_in_arena = false;
        bool value_eternal = false;
        size_t static_idx = 0;

        if (first & 0x80U) {
            // Indexed Header Field (RFC 7541 §6.1)
            allow_table_size_update = false;
            const uint8_t low7 = first & 0x7FU;
            if (low7 >= 2 && low7 <= 7) {
                ++p;
                if (trailers_only || saw_regular_header) {
                    malformed_stream = true;
                }
                const auto& sp = kStaticTable[low7];
                headers_total_size += sp.name.size() + sp.value.size();
                if ((headers_total_size > max_header_list_size || req.headers().size() >= max_header_count) &&
                    meta.http_error == StatusCode::Ok) {
                    meta.http_error = StatusCode::RequestHeaderFieldsTooLarge;
                }
                switch (low7) {
                    case 2:
                        if (meta.has_method) malformed_stream = true;
                        else { meta.has_method = true; req.set_method(Method::GET); }
                        break;
                    case 3:
                        if (meta.has_method) malformed_stream = true;
                        else { meta.has_method = true; req.set_method(Method::POST); }
                        break;
                    case 4:
                        if (meta.has_path) malformed_stream = true;
                        else { meta.has_path = true; req.set_path("/"); req.set_query({}); }
                        break;
                    case 5:
                        if (meta.has_path) malformed_stream = true;
                        else { meta.has_path = true; req.set_path("/index.html"); req.set_query({}); }
                        break;
                    case 6:
                    case 7:
                        if (meta.has_scheme) malformed_stream = true;
                        else meta.has_scheme = true;
                        break;
                }
                continue;
            }
            uint64_t idx = 0;
            bool nv = true, vv = true;
            if (!decode_int(p, end, 7, idx) || !lookup_idx(idx, name, value, nv, vv)) {
                return HpackStatus::CompressionError;
            }
            if (!nv || !vv) malformed_stream = true;
            name_validated = true;
            field_name_valid = nv;
            name_stable = (idx <= 61);
            value_already_safe = vv;
            value_eternal = (idx <= 61);
            if (idx <= 61) static_idx = static_cast<size_t>(idx);
        } else if ((first & 0xE0U) == 0x20U) {
            // Dynamic Table Size Update (RFC 7541 §6.3)
            if (!allow_table_size_update) {
                return HpackStatus::CompressionError;
            }
            uint64_t new_max = 0;
            if (!decode_int(p, end, 5, new_max) || new_max > UINT32_MAX ||
                !dyn.set_max_size(static_cast<uint32_t>(new_max))) {
                return HpackStatus::CompressionError;
            }
            continue;
        } else {
            allow_table_size_update = false;
            uint8_t prefix_bits = 4;
            if ((first & 0xC0U) == 0x40U) {
                add_to_dyn = true;
                prefix_bits = 6;
            }
            uint64_t name_idx = 0;
            if (!decode_int(p, end, prefix_bits, name_idx)) {
                return HpackStatus::CompressionError;
            }
            bool name_in_arena = false;
            if (name_idx > 0) {
                std::string_view ignored_val;
                bool nv = true, vv_ignored = true;
                if (!lookup_idx(name_idx, name, ignored_val, nv, vv_ignored)) {
                    return HpackStatus::CompressionError;
                }
                if (!nv) malformed_stream = true;
                name_validated = true;
                field_name_valid = nv;
                name_stable = (name_idx <= 61);
                if (name_idx <= 61) static_idx = static_cast<size_t>(name_idx);
            } else {
                if (!read_str(tmp_name, name, !add_to_dyn, name_in_arena)) {
                    return HpackStatus::CompressionError;
                }
            }
            if (!read_str(tmp_val, value, !add_to_dyn, value_in_arena)) {
                return HpackStatus::CompressionError;
            }
            if (name_in_arena && !add_to_dyn) {
                field_name_valid = is_valid_h2_field_name(name) || (!name.empty() && name[0] == ':');
                if (!field_name_valid) malformed_stream = true;
                name_validated = true;
                name_stable = field_name_valid; // valid AND already lives in request arena
            }
        }

        if (add_to_dyn) {
            const bool vv = core::simd::SimdString::validate_h2_h3_header_value(value);
            if (!name_validated) {
                field_name_valid = !name.empty() && (name[0] == ':' || is_valid_h2_field_name(name));
                name_validated = true;
            }
            if (!field_name_valid || !vv) {
                malformed_stream = true;
            }
            value_already_safe = true; // already validated (or malformed_stream flagged)
            // Copy if pointing into dyn before mutating dyn table
            if (static_idx == 0 && name.data() != tmp_name.data()) {
                tmp_name.assign(name.data(), name.size());
                name = tmp_name;
                name_stable = false;
            }
            if (value.data() != tmp_val.data()) {
                tmp_val.assign(value.data(), value.size());
                value = tmp_val;
            }
            // Always insert so encoder/decoder dynamic tables stay synchronized across streams.
            dyn.insert(name, value, field_name_valid, vv);
        }

        headers_total_size += name.size() + value.size();
        if ((headers_total_size > max_header_list_size || req.headers().size() >= max_header_count) &&
            meta.http_error == StatusCode::Ok) {
            meta.http_error = StatusCode::RequestHeaderFieldsTooLarge;
        }

        if (!value_already_safe && !core::simd::SimdString::validate_h2_h3_header_value(value)) {
            malformed_stream = true;
        }

        if (!name.empty() && name[0] == ':') {
            if (trailers_only || saw_regular_header) {
                malformed_stream = true; // RFC 9113 §8.3
            }
            if (static_idx == 4 || static_idx == 5 || (static_idx == 0 && name == ":path")) {
                if (meta.has_path || value.empty()) {
                    malformed_stream = true;
                } else {
                    meta.has_path = true;
                    std::string_view p_sv, q_sv;
                    if (!parse_path_header(value, Method::UNKNOWN, p_sv, q_sv, meta.http_error, max_uri_length)) {
                        malformed_stream = true;
                    } else if (!malformed_stream) {
                        if (value_in_arena &&
                            p_sv.data() >= value.data() && p_sv.data() + p_sv.size() <= value.data() + value.size() &&
                            (q_sv.empty() || (q_sv.data() >= value.data() && q_sv.data() + q_sv.size() <= value.data() + value.size()))) {
                            req.set_path(p_sv);
                            req.set_query(q_sv);
                        } else if (arena_used + p_sv.size() + q_sv.size() <= arena_cap) {
                            req.set_path(stash_sv(p_sv));
                            req.set_query(q_sv.empty() ? std::string_view{} : stash_sv(q_sv));
                        } else {
                            path_storage.assign(p_sv.data(), p_sv.size());
                            query_storage.assign(q_sv.data(), q_sv.size());
                            req.set_path(path_storage);
                            req.set_query(query_storage);
                        }
                    }
                }
            } else if (static_idx == 2 || static_idx == 3 || (static_idx == 0 && name == ":method")) {
                if (meta.has_method || value.empty()) {
                    malformed_stream = true;
                } else {
                    meta.has_method = true;
                    if (value == "GET") {
                        req.set_method(Method::GET);
                    } else if (value == "POST") {
                        req.set_method(Method::POST);
                    } else {
                        req.set_method(string_to_method(value));
                        if (value == "CONNECT") meta.is_connect = true;
                    }
                }
            } else if (static_idx == 6 || static_idx == 7 || (static_idx == 0 && name == ":scheme")) {
                if (meta.has_scheme || value.empty()) malformed_stream = true;
                else meta.has_scheme = true;
            } else if (static_idx == 1 || (static_idx == 0 && name == ":authority")) {
                if (meta.has_authority || value.find('@') != std::string_view::npos) {
                    malformed_stream = true;
                } else {
                    meta.has_authority = true;
                    if (!malformed_stream) {
                        req.headers().add_raw("host", value_in_arena ? value : stash_sv(value));
                    }
                }
            } else {
                malformed_stream = true; // Unknown or invalid pseudo-header (e.g. :status)
            }
        } else {
            saw_regular_header = true;
            if (!name_validated) {
                field_name_valid = is_valid_h2_field_name(name);
                name_validated = true;
            }
            if (!field_name_valid || is_forbidden_h2_header(name)) {
                malformed_stream = true;
            }
            if (static_idx == 0 || static_idx == 28 || static_idx == 35) {
                if (name == "te" && value != "trailers") {
                    malformed_stream = true;
                }
                if (static_idx == 28 || (static_idx == 0 && name == "content-length")) {
                    auto cl_opt = parse_valid_content_length(value);
                    if (!cl_opt || (meta.has_content_length && meta.content_length != *cl_opt)) {
                        malformed_stream = true;
                    } else {
                        meta.has_content_length = true;
                        meta.content_length = *cl_opt;
                        if (*cl_opt > max_body_size && meta.http_error == StatusCode::Ok) {
                            meta.http_error = StatusCode::PayloadTooLarge;
                        }
                        req.headers().mark_flag(HeaderMap::FLAG_CONTENT_LENGTH);
                    }
                } else if (static_idx == 35 || (static_idx == 0 && name == "expect")) {
                    if (!core::simd::SimdString::iequals(value, "100-continue") && meta.http_error == StatusCode::Ok) {
                        meta.http_error = StatusCode::ExpectationFailed;
                    }
                }
            }
            if (!malformed_stream) {
                std::string_view n_view = name_stable ? name : stash_sv(name);
                std::string_view v_view = (value_in_arena || value_eternal) ? value : stash_sv(value);
                req.headers().add_raw(n_view, v_view);
                if (static_idx == 31 || (static_idx == 0 && n_view.size() == 12 && n_view == "content-type")) {
                    req.headers().mark_flag(HeaderMap::FLAG_CONTENT_TYPE);
                } else if (static_idx == 33 || (static_idx == 0 && n_view.size() == 4 && n_view == "date")) {
                    req.headers().mark_flag(HeaderMap::FLAG_DATE);
                }
            }
        }
    }

    if (malformed_stream) {
        return HpackStatus::ProtocolError;
    }
    if (trailers_only) {
        return HpackStatus::Ok;
    }
    if (meta.is_connect) {
        if (!meta.has_method || !meta.has_authority || meta.has_scheme || meta.has_path) {
            return HpackStatus::ProtocolError;
        }
    } else if (!meta.has_method || !meta.has_scheme || !meta.has_path) {
        return HpackStatus::ProtocolError;
    }
    return HpackStatus::Ok;
}

void hpack_encode_response(const Response& res,
                           bool include_content_length,
                           bool include_trailers,
                           std::string_view alt_svc,
                           std::string& out) {
    const auto& hdrs = res.headers();
    const bool write_cl = include_content_length && !include_trailers &&
                          !should_suppress_content_length(res.status()) && !hdrs.has_content_length();
    const bool write_date = !hdrs.has_date() && !(include_content_length && res.has_trailers()) &&
                            static_cast<uint16_t>(res.status()) >= 200;

    if (hdrs.size() <= 16 && (!include_trailers || res.trailers().size() <= 8) && alt_svc.size() <= 128) {
        size_t est = 64 + alt_svc.size();
        bool fits_stack = true;
        for (const auto& h : hdrs) {
            est += h.name.size() + h.value.size() + 8;
            if (est > 960) { fits_stack = false; break; }
        }
        if (fits_stack && include_trailers) {
            for (const auto& t : res.trailers()) {
                est += t.name.size() + t.value.size() + 8;
                if (est > 960) { fits_stack = false; break; }
            }
        }
        if (fits_stack) {
            char buf[1024];
            char* w = buf;
            switch (res.status()) {
                case StatusCode::Ok: *w++ = static_cast<char>(0x88); break;
                case StatusCode::NoContent: *w++ = static_cast<char>(0x89); break;
                case StatusCode::NotModified: *w++ = static_cast<char>(0x8b); break;
                case StatusCode::BadRequest: *w++ = static_cast<char>(0x8c); break;
                case StatusCode::NotFound: *w++ = static_cast<char>(0x8d); break;
                case StatusCode::InternalServerError: *w++ = static_cast<char>(0x8e); break;
                default: {
                    char sb[8];
                    auto [p, _] = std::to_chars(sb, sb + sizeof(sb), static_cast<uint16_t>(res.status()));
                    *w++ = 0x08;
                    w = write_str(w, std::string_view(sb, static_cast<size_t>(p - sb)));
                    break;
                }
            }
            if (write_cl) {
                const size_t cl = res.has_file() ? res.file_size() : res.body().size();
                *w++ = 0x0f;
                *w++ = 0x0d; // static index 28 (content-length)
                char cb[24];
                auto [p, _] = std::to_chars(cb, cb + sizeof(cb), cl);
                const size_t clen = static_cast<size_t>(p - cb);
                *w++ = static_cast<char>(clen);
                std::memcpy(w, cb, clen);
                w += clen;
            }
            if (write_date) {
                std::string_view d = get_cached_date_hpack_bytes();
                std::memcpy(w, d.data(), d.size());
                w += d.size();
            }
            bool saw_alt_svc = false;
            if (hdrs.size() == 1 && hdrs.has_content_type()) {
                const auto& h0 = *hdrs.begin();
                if (h0.name.size() == 12 && (h0.name == "Content-Type" || h0.name == "content-type") && h0.value.size() < 128) {
                    *w++ = 0x0f;
                    *w++ = 0x10; // static index 31 (content-type)
                    w = write_str(w, h0.value);
                } else {
                    if (!is_hop_by_hop_header(h0.name)) {
                        w = write_lower_header_kv(w, h0.name, h0.value);
                    }
                }
            } else {
                for (const auto& h : hdrs) {
                    if (is_hop_by_hop_header(h.name)) continue;
                    if (!alt_svc.empty() && h.name.size() == 7 && iequals(h.name, "alt-svc")) {
                        saw_alt_svc = true;
                    }
                    w = write_lower_header_kv(w, h.name, h.value);
                }
            }
            if (include_trailers) {
                for (const auto& t : res.trailers()) {
                    w = write_lower_header_kv(w, t.name, t.value);
                }
            }
            if (!include_trailers && !alt_svc.empty() && !saw_alt_svc) {
                std::string_view as_wire = get_cached_alt_svc_hpack(alt_svc);
                if (!as_wire.empty()) {
                    std::memcpy(w, as_wire.data(), as_wire.size());
                    w += as_wire.size();
                } else {
                    *w++ = 0x00;
                    w = write_str(w, "alt-svc");
                    w = write_str(w, alt_svc);
                }
            }
            out.append(buf, static_cast<size_t>(w - buf));
            return;
        }
    }

    switch (res.status()) {
        case StatusCode::Ok: out.push_back(static_cast<char>(0x88)); break;
        case StatusCode::NoContent: out.push_back(static_cast<char>(0x89)); break;
        case StatusCode::NotModified: out.push_back(static_cast<char>(0x8b)); break;
        case StatusCode::BadRequest: out.push_back(static_cast<char>(0x8c)); break;
        case StatusCode::NotFound: out.push_back(static_cast<char>(0x8d)); break;
        case StatusCode::InternalServerError: out.push_back(static_cast<char>(0x8e)); break;
        default: {
            char sb[8];
            auto [p, _] = std::to_chars(sb, sb + sizeof(sb), static_cast<uint16_t>(res.status()));
            out.push_back(0x08); // :status static index 8, literal without indexing
            encode_str(std::string_view(sb, static_cast<size_t>(p - sb)), out);
            break;
        }
    }

    if (write_cl) {
        const size_t cl = res.has_file() ? res.file_size() : res.body().size();
        char cb[24];
        auto [p, _] = std::to_chars(cb, cb + sizeof(cb), cl);
        const size_t clen = static_cast<size_t>(p - cb);
        out.push_back(0x0f);
        out.push_back(0x0d); // static index 28 (content-length)
        out.push_back(static_cast<char>(clen));
        out.append(cb, clen);
    }

    if (write_date) {
        append_cached_date_hpack(out);
    }

    bool saw_alt_svc = false;
    for (const auto& h : hdrs) {
        if (is_hop_by_hop_header(h.name)) continue;
        if (!alt_svc.empty() && h.name.size() == 7 && iequals(h.name, "alt-svc")) {
            saw_alt_svc = true;
        }
        append_lower_header_kv(h.name, h.value, out);
    }

    if (include_trailers) {
        for (const auto& t : res.trailers()) {
            append_lower_header_kv(t.name, t.value, out);
        }
    }

    if (!include_trailers && !alt_svc.empty() && !saw_alt_svc) {
        out.push_back(0x00);
        encode_str("alt-svc", out);
        encode_str(alt_svc, out);
    }
}

void hpack_encode_trailers(const HeaderMap& trailers, std::string& out) {
    for (const auto& t : trailers) {
        append_lower_header_kv(t.name, t.value, out);
    }
}

} // namespace aegon::http::v2
