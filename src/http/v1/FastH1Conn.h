#pragma once

#include "core/EventLoop.h"
#include "core/OsSocket.h"
#include "core/engine/IoEngine.h"
#include "http/Request.h"
#include "http/Response.h"
#include "http/Router.h"
#include "http/ServerConfig.h"
#include "http/ServiceRegistry.h"
#include "net/tls/TlsStream.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace aegon::http {
class Server;
namespace v2 {
struct FastH2ConnList;
}
}

namespace aegon::http::v1 {

class FastH1Conn;
struct AsyncReqSlot;

/**
 * @brief Shared callback dispatch table for protocol upgrades out of FastH1Conn.
 * Avoids storing std::function objects per connection.
 */
struct FastH1Callbacks {
    Server* server{nullptr};
    v2::FastH2ConnList* h2_conns{nullptr};
    void (*on_h2_direct)(Server* srv, core::EventLoop& loop, core::os_socket_t fd,
                         std::string initial_data, v2::FastH2ConnList* h2_conns){nullptr};
    void (*on_h2_upgrade)(Server* srv, core::EventLoop& loop, core::os_socket_t fd,
                          Request req, std::string raw_req, std::string settings, std::string trailing){nullptr};
    void (*on_websocket)(Server* srv, core::EventLoop& loop, core::os_socket_t fd,
                         std::string path, const Router::WebSocketRouteEntry* ws_entry,
                         std::string trailing, const ServerConfig* config){nullptr};
};

/**
 * @brief Intrusive per-worker list of active FastH1Conn objects so server shutdown
 * closes all idle sockets cleanly without allocating a side container.
 */
struct FastH1ConnList {
    FastH1Conn* head{nullptr};

    void link(FastH1Conn* c) noexcept;
    void unlink(FastH1Conn* c) noexcept;
    void begin_close_all() noexcept;
    void close_all() noexcept;
};

/**
 * @brief Lean, zero-coroutine HTTP/1.x connection driver for io_uring multishot recv.
 *
 * Idle keep-alive connections retain ~120 bytes inline and zero heap-allocated
 * Request/Response/Context objects, zero coroutine frames, and zero shared_ptr
 * StreamState objects. Synchronous routes execute directly inside on_completion
 * using a per-worker reusable Http1Scratch buffer.
 */
class FastH1Conn final : public core::IoAwaiter {
public:
    static FastH1Conn* create(core::EventLoop& loop,
                              core::os_socket_t fd,
                              const Router& router,
                              const ServiceRegistry* services,
                              const ServerConfig& config,
                              const FastH1Callbacks* callbacks,
                              std::string_view alt_svc_hdr,
                              bool allow_h2c,
                              FastH1ConnList& list) noexcept;

    static FastH1Conn* create_tls(core::EventLoop& loop,
                                  core::os_socket_t fd,
                                  const Router& router,
                                  const ServiceRegistry* services,
                                  const ServerConfig& config,
                                  std::string_view alt_svc_hdr,
                                  std::unique_ptr<net::tls::Tls13FastKeys> tls_keys,
                                  FastH1ConnList& list) noexcept;

    void start() noexcept;
    void start_tls(std::string initial_ciphertext) noexcept;
    void begin_close_on_shutdown() noexcept;
    void force_close_on_shutdown() noexcept;

    void on_completion(int res, uint32_t cqe_flags) noexcept override;
    void submit() noexcept override {}

private:
    struct PendingHandoff;
    friend struct FastH1ConnList;

    enum Flags : uint16_t {
        FLAG_ARMED          = 1U << 0,
        FLAG_FIRST_PKT      = 1U << 1,
        FLAG_ALLOW_H2C      = 1U << 2,
        FLAG_CLOSING        = 1U << 3,
        FLAG_HANDED_OFF     = 1U << 4,
        FLAG_PAUSED_RECV    = 1U << 5,
        FLAG_CLOSE_SENT     = 1U << 6,
    };

    FastH1Conn() noexcept = default;
    ~FastH1Conn() override = default;

    void init(core::EventLoop& loop,
              core::os_socket_t fd,
              const Router& router,
              const ServiceRegistry* services,
              const ServerConfig& config,
              const FastH1Callbacks* callbacks,
              std::string_view alt_svc_hdr,
              bool allow_h2c,
              std::unique_ptr<net::tls::Tls13FastKeys> tls_keys,
              FastH1ConnList& list) noexcept;

    void reset_for_recycle() noexcept;
    void recycle_or_delete() noexcept;
    void maybe_destroy() noexcept;
    void begin_close() noexcept;
    void rearm_recv() noexcept;
    std::string& ensure_accum();
    void trim_accum(size_t consumed) noexcept;

    void process_tls_bytes(std::string_view slice, int bid) noexcept;
    bool apply_tls_key_update(uint8_t update_req) noexcept;
    bool encrypt_tls_payload(std::string_view plain, std::string& out, uint8_t record_type = 0x17) noexcept;
    bool encrypt_tls_payload_parts(std::string_view part1, std::string_view part2, std::string& out, uint8_t record_type = 0x17) noexcept;
    void send_wire_and_finish(std::string_view wire, bool keep_alive) noexcept;
    void process_buffer(std::string_view slice, int bid) noexcept;
    void process_accumulated() noexcept;
    void retain_unparsed(bool using_accum, std::string_view data, size_t off) noexcept;
    void maybe_add_alt_svc(Response& res) const noexcept;
    void begin_handoff(std::unique_ptr<PendingHandoff> h, std::string_view upgrade_resp) noexcept;
    bool try_h2c_direct_handoff(std::string_view data, int bid, bool& buffer_held) noexcept;
    bool try_h2c_upgrade_handoff(std::string_view data, std::string_view unparsed,
                                 size_t off, size_t bytes_consumed,
                                 int bid, bool& buffer_held) noexcept;
    bool try_ws_upgrade_handoff(std::string_view data, size_t off, size_t bytes_consumed,
                                int bid, bool& buffer_held, bool& keep_alive) noexcept;
    bool dispatch_sync_result(bool using_accum, std::string_view data,
                              size_t& off, size_t bytes_consumed,
                              int bid, bool& buffer_held, bool& keep_alive) noexcept;
    void dispatch_async_request(const Router::MatchResult& match_res, bool using_accum,
                                std::string_view data, std::string_view unparsed,
                                size_t off, size_t bytes_consumed) noexcept;
    void flush_or_schedule(bool keep_alive) noexcept;
    void finish_handoff() noexcept;

    static void dispatch_handoff(PendingHandoff& h,
                                 const FastH1Callbacks* cbs,
                                 core::EventLoop* loop,
                                 core::os_socket_t fd,
                                 const ServerConfig* cfg) noexcept;
    static core::Task<void> run_async_handoff_flush(std::unique_ptr<PendingHandoff> h,
                                                    const FastH1Callbacks* cbs,
                                                    core::EventLoop* loop,
                                                    core::os_socket_t fd,
                                                    const ServerConfig* cfg);
    static void on_async_slot_done(void* slot_ptr, std::exception_ptr ex) noexcept;
    static core::Task<void> run_async_special(FastH1Conn* conn,
                                              AsyncReqSlot* slot,
                                              bool keep_alive);
    static core::Task<void> run_async_flush(FastH1Conn* conn, std::string pending, bool close_after);
    static core::Task<void> run_async_file(FastH1Conn* conn,
                                           std::string file_path,
                                           size_t file_size,
                                           std::shared_ptr<storage::File> file_handle,
                                           bool close_after);
    static core::Task<void> run_enobufs_rearm(FastH1Conn* conn);
    static core::Task<bool> send_plain_or_tls_async(FastH1Conn* conn, std::string_view plain);
    static core::Task<bool> stream_tls_file(FastH1Conn* conn, std::string file_path, size_t file_size);

    core::EventLoop* loop_{nullptr};
    const Router* router_{nullptr};
    const ServiceRegistry* services_{nullptr};
    const ServerConfig* config_{nullptr};
    const FastH1Callbacks* callbacks_{nullptr};
    FastH1ConnList* list_{nullptr};
    std::string_view alt_svc_hdr_{};

    std::unique_ptr<std::string> req_accum_{};
    std::unique_ptr<PendingHandoff> handoff_{};
    std::unique_ptr<net::tls::Tls13FastKeys> tls_{};

    FastH1Conn* prev_{nullptr};
    FastH1Conn* next_{nullptr};

    uint64_t conn_id_{0};
    core::os_socket_t fd_{core::INVALID_OS_SOCKET};
    uint16_t flags_{0};
    uint16_t inflight_{0};
};

} // namespace aegon::http::v1
