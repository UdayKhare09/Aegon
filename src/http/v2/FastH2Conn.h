#pragma once

#include "core/EventLoop.h"
#include "core/OsSocket.h"
#include "core/engine/IoEngine.h"
#include "http/Request.h"
#include "http/Response.h"
#include "http/Router.h"
#include "http/ServerConfig.h"
#include "http/ServiceRegistry.h"
#include "http/v2/Hpack.h"
#include "http/v2/Http2Frame.h"
#include "net/tls/TlsStream.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace aegon::http::v2 {

class FastH2Conn;
struct ActiveH2Stream;
struct HpackBlockCache;

/**
 * @brief Intrusive per-worker list of active FastH2Conn objects so server shutdown
 * closes all idle H2 sockets cleanly without allocating a side container.
 */
struct FastH2ConnList {
    FastH2Conn* head{nullptr};

    void link(FastH2Conn* c) noexcept;
    void unlink(FastH2Conn* c) noexcept;
    void begin_close_all() noexcept;
    void close_all() noexcept;
};

/**
 * @brief Zero-coroutine, zero-alloc RFC 9113 + HPACK HTTP/2 connection driver.
 *
 * Replaces libnghttp2 callbacks, per-stream heap allocations, and per-packet coroutine
 * wakeups with inline frame decoding, static/ring HPACK, direct synchronous dispatch
 * via thread-local scratch, and single-batch cleartext/TLS 1.3 record flushing.
 */
class FastH2Conn final : public core::IoAwaiter {
public:
    static FastH2Conn* create(core::EventLoop& loop,
                              core::os_socket_t fd,
                              const Router& router,
                              const ServiceRegistry* services,
                              const ServerConfig& config,
                              std::string_view alt_svc_hdr,
                              FastH2ConnList& list) noexcept;

    static FastH2Conn* create_tls(core::EventLoop& loop,
                                  core::os_socket_t fd,
                                  const Router& router,
                                  const ServiceRegistry* services,
                                  const ServerConfig& config,
                                  std::string_view alt_svc_hdr,
                                  std::unique_ptr<net::tls::Tls13FastKeys> tls_keys,
                                  FastH2ConnList& list) noexcept;

    void start(std::string initial_data = {}) noexcept;
    void start_tls(std::string initial_ciphertext) noexcept;
    void begin_close_on_shutdown() noexcept;
    void force_close_on_shutdown() noexcept;

    void on_completion(int res, uint32_t cqe_flags) noexcept override;
    void submit() noexcept override {}

private:
    friend struct FastH2ConnList;
    friend struct H2ActiveMap;

    enum ConnFlags : uint16_t {
        FLAG_ARMED           = 1U << 0,
        FLAG_CLOSING         = 1U << 1,
        FLAG_CLOSE_SENT      = 1U << 2,
        FLAG_PAUSED_RECV     = 1U << 3,
        FLAG_PREFACE_DONE    = 1U << 4,
        FLAG_EXPECT_SETTINGS = 1U << 5,
        FLAG_GOAWAY_SENT     = 1U << 6,
        FLAG_GOAWAY_RECV     = 1U << 7,
        FLAG_CANCEL_RECV     = 1U << 8,
    };

    struct ActiveSlot {
        int32_t sid{0}; // 0 = empty, -1 = tombstone
        ActiveH2Stream* val{nullptr};
    };

    FastH2Conn() noexcept = default;
    ~FastH2Conn();

    void init(core::EventLoop& loop,
              core::os_socket_t fd,
              const Router& router,
              const ServiceRegistry* services,
              const ServerConfig& config,
              std::string_view alt_svc_hdr,
              std::unique_ptr<net::tls::Tls13FastKeys> tls_keys,
              FastH2ConnList& list) noexcept;

    void reset_for_recycle() noexcept;
    void recycle_or_delete() noexcept;
    void maybe_destroy() noexcept;
    void rearm_recv() noexcept;
    void begin_close() noexcept;

    void send_initial_settings() noexcept;
    void process_tls_bytes(std::string_view slice, int bid) noexcept;
    void process_plain_bytes(std::string_view slice, int bid) noexcept;
    bool handle_headers_block(int32_t sid,
                              const uint8_t* block,
                              size_t block_len,
                              bool end_stream,
                              std::string& tx_plain,
                              std::string& tx_wire,
                              bool force_rst = false) noexcept;
    void emit_sync_response(int32_t sid,
                            const Request& req,
                            Response& res,
                            std::string& tx_plain,
                            std::string& tx_wire) noexcept;
    void dispatch_active_stream(ActiveH2Stream* s,
                                std::string& tx_plain,
                                std::string& tx_wire) noexcept;
    bool submit_active_response(ActiveH2Stream* s,
                                std::string& tx_plain,
                                std::string& tx_wire) noexcept;
    void cancel_active_stream(ActiveH2Stream* s) noexcept;
    bool cancel_and_maybe_retire_stream(int32_t sid,
                                        ActiveH2Stream* s,
                                        std::string& tx_plain,
                                        std::string& tx_wire) noexcept;
    void wake_tx_window_waiters(std::string& tx_plain, std::string& tx_wire) noexcept;
    template <typename EncodeFn>
    void append_headers_or_continuation(int32_t sid,
                                        uint8_t base_flags,
                                        std::string& tx_plain,
                                        EncodeFn&& encode_fn) const noexcept;
    void drain_tx_windows(std::string& tx_plain, std::string& tx_wire) noexcept;
    bool flush_tx(std::string& tx_plain, std::string& tx_wire) noexcept;

    void append_goaway(uint32_t error_code, std::string& tx_plain) noexcept;
    void append_rst_stream(int32_t sid, uint32_t error_code, std::string& tx_plain) noexcept;
    void append_settings_ack(std::string& tx_plain) noexcept;
    void append_ping_ack(const uint8_t* opaque8, std::string& tx_plain) noexcept;
    void append_window_update(int32_t sid, uint32_t inc, std::string& tx_plain) noexcept;

    [[nodiscard]] ActiveH2Stream* find_active(int32_t sid) const noexcept;
    void insert_active(int32_t sid, ActiveH2Stream* s);
    ActiveH2Stream* erase_active(int32_t sid) noexcept;
    void clear_all_active() noexcept;

    static core::Task<void> run_async_stream(FastH2Conn* conn, ActiveH2Stream* s);
    static core::Task<void> run_async_flush(FastH2Conn* conn, std::string pending, bool close_after);
    static core::Task<void> run_enobufs_rearm(FastH2Conn* conn);

    core::EventLoop* loop_{nullptr};
    const Router* router_{nullptr};
    const ServiceRegistry* services_{nullptr};
    const ServerConfig* config_{nullptr};
    std::string_view alt_svc_hdr_{};
    std::unique_ptr<net::tls::Tls13FastKeys> tls_{};

    std::string rx_accum_{};
    std::string cont_buf_{};
    std::string tx_pending_{};
    HpackDynTable dyn_table_{};
    HpackBlockCache* hpack_cache_{nullptr};
    RecentlyClosedStreams closed_ids_{};

    std::array<ActiveSlot, 32> active_inline_{};
    std::vector<ActiveSlot> active_heap_{};
    ActiveSlot* active_slots_{active_inline_.data()};
    size_t active_cap_{32};
    size_t active_count_{0};
    size_t active_tombstones_{0};

    FastH2ConnList* list_{nullptr};
    FastH2Conn* prev_{nullptr};
    FastH2Conn* next_{nullptr};

    uint64_t conn_id_{0};
    core::os_socket_t fd_{core::INVALID_OS_SOCKET};
    uint32_t inflight_{0};
    uint32_t tx_waiter_count_{0};
    uint16_t flags_{0};
    uint8_t cont_count_{0};
    bool cont_end_stream_{false};
    bool cont_stream_err_{false};
    int32_t cont_sid_{0};
    int32_t max_remote_stream_id_{0};
    uint32_t peer_initial_window_{65535};
    uint32_t peer_max_frame_size_{16384};
    int64_t conn_tx_window_{65535};
    int64_t conn_rx_window_{65535};
    uint32_t rst_count_{0};
};

} // namespace aegon::http::v2
