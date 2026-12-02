#pragma once

#include <cstdint>
#include <string_view>
#include <array>
#include <cstring>
#include "core/OsSocket.h"

namespace aegon::http::v2 {

// HTTP/2 Connection Preface (24 bytes): "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"
inline constexpr std::string_view CLIENT_PREFACE = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";

enum class FrameType : uint8_t {
    DATA          = 0x0,
    HEADERS       = 0x1,
    PRIORITY      = 0x2,
    RST_STREAM    = 0x3,
    SETTINGS      = 0x4,
    PUSH_PROMISE  = 0x5,
    PING          = 0x6,
    GOAWAY        = 0x7,
    WINDOW_UPDATE = 0x8,
    CONTINUATION  = 0x9
};

namespace Flags {
    inline constexpr uint8_t NONE        = 0x0;
    inline constexpr uint8_t END_STREAM  = 0x1;
    inline constexpr uint8_t ACK         = 0x1; // For SETTINGS / PING
    inline constexpr uint8_t END_HEADERS = 0x4;
    inline constexpr uint8_t PADDED      = 0x8;
    inline constexpr uint8_t PRIORITY    = 0x20;
}

namespace SettingsId {
    inline constexpr uint16_t HEADER_TABLE_SIZE      = 0x1;
    inline constexpr uint16_t ENABLE_PUSH            = 0x2;
    inline constexpr uint16_t MAX_CONCURRENT_STREAMS = 0x3;
    inline constexpr uint16_t INITIAL_WINDOW_SIZE    = 0x4;
    inline constexpr uint16_t MAX_FRAME_SIZE         = 0x5;
    inline constexpr uint16_t MAX_HEADER_LIST_SIZE   = 0x6;
}

#pragma pack(push, 1)
struct RawFrameHeader {
    uint8_t length[3];
    uint8_t type;
    uint8_t flags;
    uint32_t stream_id; // in network byte order; highest bit reserved
};
#pragma pack(pop)

static_assert(sizeof(RawFrameHeader) == 9, "HTTP/2 frame header must be exactly 9 bytes");

struct FrameHeader {
    uint32_t length{0};
    FrameType type{FrameType::DATA};
    uint8_t flags{0};
    uint32_t stream_id{0};

    [[nodiscard]] static FrameHeader decode(const uint8_t* data) noexcept {
        FrameHeader hdr;
        hdr.length = (static_cast<uint32_t>(data[0]) << 16) |
                     (static_cast<uint32_t>(data[1]) << 8) |
                     (static_cast<uint32_t>(data[2]));
        hdr.type = static_cast<FrameType>(data[3]);
        hdr.flags = data[4];
        uint32_t raw_sid;
        std::memcpy(&raw_sid, data + 5, 4);
        hdr.stream_id = ntohl(raw_sid) & 0x7FFFFFFF;
        return hdr;
    }

    void encode(uint8_t* out) const noexcept {
        out[0] = static_cast<uint8_t>((length >> 16) & 0xFF);
        out[1] = static_cast<uint8_t>((length >> 8) & 0xFF);
        out[2] = static_cast<uint8_t>(length & 0xFF);
        out[3] = static_cast<uint8_t>(type);
        out[4] = flags;
        uint32_t net_sid = htonl(stream_id & 0x7FFFFFFF);
        std::memcpy(out + 5, &net_sid, 4);
    }
};

inline std::array<uint8_t, 17> make_goaway_frame(uint32_t last_stream_id, uint32_t error_code) noexcept {
    std::array<uint8_t, 17> buf{};
    FrameHeader hdr{
        .length = 8,
        .type = FrameType::GOAWAY,
        .flags = 0,
        .stream_id = 0
    };
    hdr.encode(buf.data());
    uint32_t net_sid = htonl(last_stream_id & 0x7FFFFFFF);
    std::memcpy(buf.data() + 9, &net_sid, 4);
    uint32_t net_err = htonl(error_code);
    std::memcpy(buf.data() + 13, &net_err, 4);
    return buf;
}

inline std::array<uint8_t, 13> make_rst_frame(uint32_t stream_id, uint32_t error_code) noexcept {
    std::array<uint8_t, 13> buf{};
    FrameHeader hdr{
        .length = 4,
        .type = FrameType::RST_STREAM,
        .flags = 0,
        .stream_id = stream_id
    };
    hdr.encode(buf.data());
    uint32_t net_err = htonl(error_code);
    std::memcpy(buf.data() + 9, &net_err, 4);
    return buf;
}

// Ids of recently closed streams. Client stream ids only increase, so a direct-mapped table
// indexed by id holds the most recent ones and a newer stream evicts the oldest: O(1), no
// allocation.
struct RecentlyClosedStreams {
    static constexpr size_t kSlots = 1024;
    int32_t slots[kSlots]{};
    void insert(int32_t id) noexcept { slots[(static_cast<uint32_t>(id) >> 1) & (kSlots - 1)] = id; }
    [[nodiscard]] bool contains(int32_t id) const noexcept {
        return id > 0 && slots[(static_cast<uint32_t>(id) >> 1) & (kSlots - 1)] == id;
    }
    void clear() noexcept { std::memset(slots, 0, sizeof(slots)); }
};

} // namespace aegon::http::v2

