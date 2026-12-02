#pragma once

#include "http/Request.h"
#include "http/Response.h"
#include "http/Router.h"
#include "storage/File.h"
#include "storage/FileStream.h"
#include "core/EventLoop.h"
#include "core/OsSocket.h"
#include <nghttp2/nghttp2.h>
#include <array>
#include <vector>
#include <memory>
#include <string>
#include <string_view>
#include <deque>
#include "http/ServiceRegistry.h"
#include "http/ServerConfig.h"
#include "http/v2/Http2Frame.h"

namespace aegon::http::v2 {

struct Http2Stream {
    int32_t stream_id{-1};
    Request req;
    Response res;
    std::string path_storage;
    std::string query_storage;
    static constexpr size_t INLINE_HEADER_ARENA_SIZE = 1024;
    char inline_header_arena[INLINE_HEADER_ARENA_SIZE];
    size_t inline_arena_used{0};
    std::unique_ptr<std::deque<std::pair<std::string, std::string>>> header_storage;

    char status_buf[8]{};
    char cl_buf[24]{};

    void add_header(std::string_view n, std::string_view v) {
        if (inline_arena_used + n.size() + v.size() <= INLINE_HEADER_ARENA_SIZE) {
            char* n_dst = inline_header_arena + inline_arena_used;
            std::memcpy(n_dst, n.data(), n.size());
            inline_arena_used += n.size();

            char* v_dst = inline_header_arena + inline_arena_used;
            std::memcpy(v_dst, v.data(), v.size());
            inline_arena_used += v.size();

            req.headers().add({n_dst, n.size()}, {v_dst, v.size()});
        } else {
            if (!header_storage) {
                header_storage = std::make_unique<std::deque<std::pair<std::string, std::string>>>();
            }
            header_storage->emplace_back(std::string(n), std::string(v));
            const auto& back = header_storage->back();
            req.headers().add(back.first, back.second);
        }
    }

    void add_static_lower_header(std::string_view static_name, std::string_view v) {
        if (inline_arena_used + v.size() <= INLINE_HEADER_ARENA_SIZE) {
            char* v_dst = inline_header_arena + inline_arena_used;
            std::memcpy(v_dst, v.data(), v.size());
            inline_arena_used += v.size();
            req.headers().add_raw(static_name, {v_dst, v.size()});
        } else {
            if (!header_storage) {
                header_storage = std::make_unique<std::deque<std::pair<std::string, std::string>>>();
            }
            header_storage->emplace_back(std::string{}, std::string(v));
            req.headers().add_raw(static_name, header_storage->back().second);
        }
    }

    std::string body_accum;
    size_t body_offset{0};
    size_t headers_total_size{0};
    StatusCode error_status{StatusCode::Ok};
    bool request_complete{false};
    bool response_submitted{false};
    bool reset{false};
    bool trailers_submitted{false};

    // SSE streaming state (lazily allocated)
    std::unique_ptr<std::deque<std::string>> sse_frames;
    bool is_sse{false};
    bool sse_eof{false};

    // gRPC streaming state (lazily allocated)
    std::unique_ptr<std::deque<std::string>> grpc_frames;
    bool is_grpc_stream{false};
    bool grpc_eof{false};
    std::shared_ptr<grpc::GrpcInboundChannel> grpc_inbound{nullptr};
    bool dispatched{false};
    const Handler* matched{nullptr};  // route matched on HEADERS; reused by dispatch

    // File streaming state
    const char* file_data{nullptr};
    size_t file_size{0};
    size_t file_offset{0};
    void* mmap_base{nullptr};
    size_t mmap_size{0};
    bool is_file{false};
    bool file_eof{false};

    Http2Stream();
    ~Http2Stream();
    void cleanup_mmap() noexcept;
    // Back to a fresh stream, keeping the buffers it allocated (streams are pooled).
    void recycle(int32_t id) noexcept;
};

/**
 * @brief Flat open-addressed map from positive HTTP/2 stream_id to owned Http2Stream*.
 * Keeps 64 slots inline (zero heap allocations for <=48 concurrent streams).
 */
class FlatStreamMap {
public:
    static constexpr size_t kInlineCap = 64;
    struct Slot {
        int32_t sid{0}; // 0 = empty, -1 = tombstone
        Http2Stream* val{nullptr};
    };

    FlatStreamMap() noexcept = default;
    ~FlatStreamMap();
    FlatStreamMap(const FlatStreamMap&) = delete;
    FlatStreamMap& operator=(const FlatStreamMap&) = delete;

    [[nodiscard]] Http2Stream* find(int32_t sid) const noexcept {
        if (sid <= 0) return nullptr;
        const size_t mask = cap_ - 1;
        size_t idx = hash_sid(sid) & mask;
        while (true) {
            const int32_t k = slots_[idx].sid;
            if (k == sid) [[likely]] return slots_[idx].val;
            if (k == 0) return nullptr;
            idx = (idx + 1) & mask;
        }
    }

    [[nodiscard]] bool contains(int32_t sid) const noexcept { return find(sid) != nullptr; }

    void insert(int32_t sid, Http2Stream* stream) {
        if ((count_ + tombstones_ + 1) * 4 >= cap_ * 3) {
            rehash((count_ * 2 >= cap_ / 2) ? cap_ * 2 : cap_);
        }
        const size_t mask = cap_ - 1;
        size_t idx = hash_sid(sid) & mask;
        size_t first_tomb = SIZE_MAX;
        while (true) {
            const int32_t k = slots_[idx].sid;
            if (k == 0) {
                size_t dst = (first_tomb != SIZE_MAX) ? first_tomb : idx;
                if (first_tomb != SIZE_MAX) --tombstones_;
                slots_[dst] = {sid, stream};
                ++count_;
                return;
            }
            if (k == -1 && first_tomb == SIZE_MAX) {
                first_tomb = idx;
            } else if (k == sid) {
                slots_[idx].val = stream;
                return;
            }
            idx = (idx + 1) & mask;
        }
    }

    Http2Stream* erase(int32_t sid) noexcept {
        if (sid <= 0) return nullptr;
        const size_t mask = cap_ - 1;
        size_t idx = hash_sid(sid) & mask;
        while (true) {
            const int32_t k = slots_[idx].sid;
            if (k == sid) [[likely]] {
                Http2Stream* s = slots_[idx].val;
                slots_[idx] = {-1, nullptr};
                --count_;
                ++tombstones_;
                return s;
            }
            if (k == 0) return nullptr;
            idx = (idx + 1) & mask;
        }
    }

private:
    static constexpr size_t hash_sid(int32_t sid) noexcept {
        return (static_cast<uint32_t>(sid) >> 1) * 2654435761U;
    }

    void rehash(size_t new_cap) {
        if (new_cap < kInlineCap) new_cap = kInlineCap;
        std::vector<Slot> next_vec;
        Slot* dst_slots = nullptr;
        std::array<Slot, kInlineCap> inline_tmp{};
        if (new_cap == kInlineCap) {
            dst_slots = inline_tmp.data();
        } else {
            next_vec.resize(new_cap);
            dst_slots = next_vec.data();
        }
        const size_t mask = new_cap - 1;
        for (size_t i = 0; i < cap_; ++i) {
            if (slots_[i].sid > 0) {
                size_t idx = hash_sid(slots_[i].sid) & mask;
                while (dst_slots[idx].sid != 0) idx = (idx + 1) & mask;
                dst_slots[idx] = slots_[i];
            }
        }
        if (new_cap == kInlineCap) {
            inline_slots_ = inline_tmp;
            heap_slots_.clear();
            heap_slots_.shrink_to_fit();
            slots_ = inline_slots_.data();
        } else {
            inline_slots_.fill({0, nullptr});
            heap_slots_.swap(next_vec);
            slots_ = heap_slots_.data();
        }
        cap_ = new_cap;
        tombstones_ = 0;
    }

    std::array<Slot, kInlineCap> inline_slots_{};
    std::vector<Slot> heap_slots_{};
    Slot* slots_{inline_slots_.data()};
    size_t cap_{kInlineCap};
    size_t count_{0};
    size_t tombstones_{0};
};

using OutputSender = std::function<core::Task<int>(std::span<const uint8_t>)>;

/**
 * Optional non-suspending output (e.g. TLS): `write` sends the bytes now and returns false on
 * a connection error; whatever the transport could not take it keeps queued, and then
 * `pending` is true and `drain` must be awaited before the next write.
 */
struct DirectOutput {
    std::function<bool(std::span<const uint8_t>)> write;
    std::function<bool()> pending;
    std::function<core::Task<bool>()> drain;
    explicit operator bool() const noexcept { return static_cast<bool>(write); }
};

class Http2Connection {
public:
    Http2Connection(core::EventLoop& loop, core::os_socket_t client_fd, const Router& router, 
                    const ServiceRegistry* services = nullptr, OutputSender sender = nullptr,
                    const ServerConfig& config = {});
    ~Http2Connection();

    Http2Connection(const Http2Connection&) = delete;
    Http2Connection& operator=(const Http2Connection&) = delete;

    /**
     * @brief Initialize session, submit server SETTINGS frame, and flush initial handshake.
     */
    core::Task<bool> init();

    /**
     * @brief Handle RFC 9113 §3.2 HTTP/1.1 to HTTP/2 upgrade on stream 1.
     */
    core::Task<bool> upgrade_request(Request req, std::string_view http2_settings);

    /**
     * @brief Feed inbound wire data received from io_uring into nghttp2 state machine.
     */
    core::Task<bool> feed_data(const void* data, size_t len);

    /**
     * @brief Check if there are any completed requests and dispatch them through the router.
     */
    core::Task<void> dispatch_pending_requests();

    /**
     * @brief Flush all outbound queued frames from nghttp2 to client socket via io_uring.
     */
    core::Task<bool> flush_outbound();
    core::Task<bool> send_batch(std::string& buf);

    void set_alt_svc(std::string alt_svc) noexcept { alt_svc_ = std::move(alt_svc); }
    void set_direct_output(DirectOutput out) noexcept { direct_ = std::move(out); }

    [[nodiscard]] bool wants_read() const noexcept;
    [[nodiscard]] bool wants_write() const noexcept;
    [[nodiscard]] bool is_closed() const noexcept;

    // nghttp2 callback trampolines
    int on_header(const nghttp2_frame* frame, const uint8_t* name, size_t namelen,
                  const uint8_t* value, size_t valuelen, uint8_t flags);
    int on_data_chunk_recv(uint8_t flags, int32_t stream_id, const uint8_t* data, size_t len);
    int on_frame_recv(const nghttp2_frame* frame);
    int on_frame_send(const nghttp2_frame* frame);
    int on_invalid_frame_recv(const nghttp2_frame* frame, int lib_error_code);
    int on_stream_close(int32_t stream_id, uint32_t error_code);
    ssize_t on_data_source_read(int32_t stream_id, uint8_t* buf, size_t length, uint32_t* data_flags);

private:
    Http2Stream* get_or_create_stream(int32_t stream_id);
    void submit_response(Http2Stream* stream);
    void submit_trailers(Http2Stream* stream);
    /**
     * @brief Submit HEADERS frame only (no body) for SSE — must be called before dispatch.
     */
    void submit_sse_headers(Http2Stream* stream);
    void submit_grpc_headers(Http2Stream* stream);
    /**
     * @brief Push a pre-formatted SSE frame into the stream's outbound queue.
     * Resumes nghttp2 data sending and flushes to wire.
     */
    core::Task<void> push_sse_frame(Http2Stream* stream, std::string frame);
    /**
     * @brief Push a 5-byte framed gRPC response into the stream's outbound queue.
     */
    core::Task<void> push_grpc_frame(Http2Stream* stream, std::string frame);

    /**
     * @brief Set up zero-copy mmap-backed file streaming response for HTTP/2.
     */
    void setup_file_response(Http2Stream* stream);

    void submit_response_headers(Http2Stream* stream, bool include_content_length, bool include_trailers, bool with_data_provider);
    Http2Stream* find_stream(int32_t stream_id) const noexcept;

    core::EventLoop& loop_;
    core::os_socket_t client_fd_;
    const Router& router_;
    const ServiceRegistry* services_{nullptr};

    nghttp2_session* session_{nullptr};
    FlatStreamMap streams_;
    mutable int32_t last_sid_{-1};
    mutable Http2Stream* last_stream_{nullptr};
    std::vector<int32_t> pending_dispatch_;
    std::vector<int32_t> dispatch_scratch_;               // swapped with pending_dispatch_
    OutputSender sender_{nullptr};
    DirectOutput direct_{};
    std::string outbound_buf_;
    std::string send_buf_;
    std::string alt_svc_;
    bool closed_{false};
    bool is_flushing_{false};
    bool flush_again_{false};
    uint32_t rst_count_{0};
    uint32_t rst_burst_limit_{100};
    int32_t max_remote_stream_id_{0};
    uint32_t last_error_code_{0};
    RecentlyClosedStreams closed_stream_ids_;
    ServerConfig config_{};
};

} // namespace aegon::http::v2
