#pragma once

#include "http/Context.h"
#include "http/Request.h"
#include "http/Response.h"
#include "http/Router.h"
#include "http/ServiceRegistry.h"
#include "http/v1/Http1Parser.h"
#include "http/v1/Http1Serializer.h"
#include "net/tls/TlsStream.h"
#include "storage/File.h"
#include "storage/FileStream.h"
#include "core/EventLoop.h"
#include "core/OsSocket.h"
#include "core/Task.h"
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "http/ServerConfig.h"

namespace aegon::http::v1 {

// Both hand over the connection's armed multishot recv stream, so no bytes are lost
// between the HTTP/1 reader stopping and the HTTP/2 reader starting.
using H2DirectCallback = std::function<core::Task<void>(core::os_socket_t client_fd, std::string preface_data,
                                                        core::MultishotRecvStream stream)>;
using H2UpgradeCallback = std::function<core::Task<void>(core::os_socket_t client_fd, Request req, std::string settings,
                                                         std::string trailing, core::MultishotRecvStream stream)>;

/**
 * @brief Manages the full lifecycle of an HTTP/1.x connection (both plaintext and TLS).
 * Handles pipelining, request parsing, response batching, keep-alive,
 * RFC 9113 H2C cleartext upgrade, RFC 6455 WebSocket upgrade, and zero-copy file streaming.
 */
class Http1Connection {
public:
    Http1Connection(core::EventLoop& loop, core::os_socket_t client_fd, const Router& router,
                    const ServiceRegistry* services = nullptr,
                    const ServerConfig& config = {});
    ~Http1Connection() = default;

    Http1Connection(const Http1Connection&) = delete;
    Http1Connection& operator=(const Http1Connection&) = delete;

    /**
     * @brief Resets connection state for a new client file descriptor.
     */
    void reset(core::os_socket_t client_fd) noexcept;

    /**
     * @brief Resets connection state with new loop, socket, and router references.
     */
    void reset(core::EventLoop& loop, core::os_socket_t client_fd, const Router& router,
               const ServiceRegistry* services = nullptr,
               const ServerConfig& config = {}) noexcept;

    /**
     * @brief Cleans up connection buffers when returning to the freelist.
     */
    void cleanup() noexcept;

    /**
     * @brief Run connection loop for plaintext HTTP/1.1 on client_fd.
     */
    core::Task<void> run(H2DirectCallback on_h2_direct = nullptr,
                         H2UpgradeCallback on_h2_upgrade = nullptr,
                         bool allow_h2c = true,
                         std::string_view alt_svc_hdr = {});

    /**
     * @brief Run connection loop for TLS HTTP/1.1 on tls_stream.
     */
    core::Task<void> run_tls(net::tls::TlsStream& tls_stream, std::string_view alt_svc_hdr = {});

    /**
     * @brief Generates standard RFC 9112 error response for parser errors.
     */
    static std::optional<Response> make_parse_error_response(ParseStatus status);

    /**
     * @brief Evaluates HTTP/1.x Connection: keep-alive / close semantics (RFC 9112 §9.3).
     */
    static bool evaluate_keep_alive(const Request& req, Response& res);

    /**
     * @brief Formats dynamic Alt-Svc header from the listener's enabled protocols.
     */
    static std::string build_alt_svc_header(uint16_t port, Protocol protocols, bool for_h2 = false);

    /**
     * @brief Validates RFC 6455 Sec-WebSocket-Version header.
     */
    static std::optional<Response> validate_websocket_upgrade(const Request& req);

    /**
     * @brief Validates WebSocket version, route lookup, and Sec-WebSocket-Key.
     * Returns true on success (setting ws_entry_out and key_out); false sets refuse_out.
     */
    static bool prepare_websocket_upgrade(const Router& router,
                                          const Request& req,
                                          std::optional<Response>& refuse_out,
                                          const Router::WebSocketRouteEntry*& ws_entry_out,
                                          std::string_view& key_out);

    /**
     * @brief Streams file using kernel zero-copy or asynchronous persistent storage engine.
     */
    static core::Task<bool> stream_file(core::EventLoop& loop, core::os_socket_t client_fd,
                                        const std::string& file_path, size_t file_size,
                                        std::shared_ptr<storage::File> file_handle = nullptr);

    /**
     * @brief Zero-copy file streaming via kernel splice pipes.
     */
    static core::Task<bool> stream_file_zero_copy(core::EventLoop& loop, core::os_socket_t client_fd,
                                                  const std::string& file_path, size_t file_size);

private:
    core::EventLoop* loop_{nullptr};
    core::os_socket_t client_fd_{core::INVALID_OS_SOCKET};
    const Router* router_{nullptr};
    const ServiceRegistry* services_{nullptr};
    ServerConfig config_{};

    // Pre-allocated recycled per-connection state buffers to eliminate malloc/free churn
    // Sends resp_batch_ (whole) and clears it: a direct send from the loop thread first,
    // the ring only for what the socket did not take. False when the connection is gone.
    core::Task<bool> flush_batch();

    std::string req_accum_;
    std::string resp_batch_;
    Request req_;
    Response res_;
    Context ctx_;
};

} // namespace aegon::http::v1
