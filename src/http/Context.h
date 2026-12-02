#pragma once

#include "http/Request.h"
#include "http/Response.h"
#include "http/ServiceRegistry.h"
#include "http/ProblemDetails.h"
#include "http/SseStream.h"
#include <string>
#include <string_view>
#include <optional>
#include <stdexcept>
#include <typeindex>
#include <unordered_map>
#include <memory>

namespace aegon::http::grpc {
class GrpcInboundChannel;
}

namespace aegon::http {

/**
 * @brief Zero-overhead compile-time Context passed to route handlers.
 *
 * Provides direct access to inbound request data (req), outbound response builder (res),
 * DTO binders (bind_json, bind_query, bind_path), the type-safe ServiceRegistry,
 * and a per-request typed data bag (set, get, local, has) for middleware data passing.
 */
class Context {
private:
    Request& req_;
    Response& res_;
    const ServiceRegistry* services_{nullptr};
    std::unique_ptr<std::unordered_map<std::type_index, std::shared_ptr<void>>> local_store_{nullptr};
    SseWriteFn sse_writer_{nullptr};
    SseProvider sse_provider_{};
    std::function<core::Task<void>(std::string)> grpc_writer_{nullptr};
    std::shared_ptr<grpc::GrpcInboundChannel> grpc_inbound_{nullptr};

public:
    using LocalStore = std::unordered_map<std::type_index, std::shared_ptr<void>>;

    Context(Request& req, Response& res, const ServiceRegistry* services = nullptr) noexcept
        : req_(req), res_(res), services_(services) {}

    [[nodiscard]] std::unique_ptr<LocalStore> take_locals() noexcept {
        return std::move(local_store_);
    }

    void set_locals(std::unique_ptr<LocalStore> locals) noexcept {
        local_store_ = std::move(locals);
    }

    void reset() noexcept {
        if (local_store_) local_store_->clear();
        sse_writer_ = nullptr;
        sse_provider_ = {};
        grpc_writer_ = nullptr;
        grpc_inbound_ = nullptr;
    }

    void set_services(const ServiceRegistry* services) noexcept {
        services_ = services;
    }

    /**
     * @brief Stores a typed value in the per-request data bag.
     */
    template <typename T>
    void set(T value) {
        if (!local_store_) {
            local_store_ = std::make_unique<std::unordered_map<std::type_index, std::shared_ptr<void>>>();
        }
        (*local_store_)[std::type_index(typeid(T))] = std::make_shared<T>(std::move(value));
    }

    /**
     * @brief Retrieves a pointer to the typed value in the per-request data bag, or nullptr if not present.
     */
    template <typename T>
    [[nodiscard]] T* get() noexcept {
        if (!local_store_) return nullptr;
        auto it = local_store_->find(std::type_index(typeid(T)));
        if (it == local_store_->end()) {
            return nullptr;
        }
        return static_cast<T*>(it->second.get());
    }

    template <typename T>
    [[nodiscard]] const T* get() const noexcept {
        if (!local_store_) return nullptr;
        auto it = local_store_->find(std::type_index(typeid(T)));
        if (it == local_store_->end()) {
            return nullptr;
        }
        return static_cast<const T*>(it->second.get());
    }

    /**
     * @brief Retrieves a reference to the typed value in the per-request data bag, throwing std::runtime_error if not set.
     */
    template <typename T>
    [[nodiscard]] T& local() {
        T* ptr = get<T>();
        if (!ptr) {
            throw std::runtime_error("Context: local value of type '" + std::string(typeid(T).name()) + "' was not found.");
        }
        return *ptr;
    }

    template <typename T>
    [[nodiscard]] const T& local() const {
        const T* ptr = get<T>();
        if (!ptr) {
            throw std::runtime_error("Context: local value of type '" + std::string(typeid(T).name()) + "' was not found.");
        }
        return *ptr;
    }

    /**
     * @brief Checks if a typed value is present in the per-request data bag.
     */
    template <typename T>
    [[nodiscard]] bool has() const noexcept {
        if (!local_store_) return false;
        return local_store_->find(std::type_index(typeid(T))) != local_store_->end();
    }

    // Core accessors
    [[nodiscard]] Request& req() noexcept { return req_; }
    [[nodiscard]] const Request& req() const noexcept { return req_; }

    [[nodiscard]] Response& res() noexcept { return res_; }
    [[nodiscard]] const Response& res() const noexcept { return res_; }

    [[nodiscard]] bool is_grpc() const noexcept { return req_.is_grpc(); }

    /**
     * @brief Access the ServiceRegistry pointer.
     */
    [[nodiscard]] const ServiceRegistry* services() const noexcept {
        return services_;
    }

    /**
     * @brief Retrieve a required service by type, throwing std::runtime_error if not found.
     */
    template <typename T>
    [[nodiscard]] T& service(std::string_view name = "") const {
        if (!services_) {
            throw std::runtime_error("Context: ServiceRegistry is not attached.");
        }
        return services_->require<T>(name);
    }

    /**
     * @brief Checks if a service of type T (and optional name) is registered.
     */
    template <typename T>
    [[nodiscard]] bool has_service(std::string_view name = "") const noexcept {
        return services_ ? services_->has<T>(name) : false;
    }

    /**
     * @brief Retrieve an optional service by type (and optional name), returning nullptr if not registered.
     */
    template <typename T>
    [[nodiscard]] T* try_service(std::string_view name = "") const noexcept {
        return services_ ? services_->get<T>(name) : nullptr;
    }

    /**
     * @brief Backward-compatible alias for try_service<T>().
     */
    template <typename T>
    [[nodiscard]] T* state() const noexcept {
        return try_service<T>();
    }

    /**
     * @brief Binds inbound JSON body into typed DTO T with automatic validation & 422 error response.
     */
    template <typename T>
    [[nodiscard]] std::optional<T> bind_json() {
        return req_.bind_json<T>(res_);
    }

    /**
     * @brief Binds URL query string into typed DTO T with automatic validation & 422 error response.
     */
    template <typename T>
    [[nodiscard]] std::optional<T> bind_query() {
        return req_.bind_query<T>(res_);
    }

    /**
     * @brief Binds route parameters into typed DTO T with automatic validation & 422 error response.
     */
    template <typename T>
    [[nodiscard]] std::optional<T> bind_path() {
        return req_.bind_path<T>(res_);
    }

    /**
     * @brief Binds URL-encoded form body into typed DTO T with automatic validation & 422 error response.
     */
    template <typename T>
    [[nodiscard]] std::optional<T> bind_form() {
        return req_.bind_form<T>(res_);
    }

    /**
     * @brief Parses an inbound multipart/form-data payload.
     * All file and field pointers point directly into the connection body buffer (zero-copy).
     */
    [[nodiscard]] std::optional<MultipartFormData> multipart() const {
        return req_.multipart();
    }

    /**
     * @brief Emits a standardized RFC 7807 Problem Details response.
     */
    Response& problem(StatusCode status, std::string_view title, std::string_view detail = "", std::string_view type = "about:blank") {
        ProblemDetails pd{
            .type = std::string(type),
            .title = std::string(title),
            .status = static_cast<int>(status),
            .detail = std::string(detail),
            .instance = std::string(req_.path())
        };
        res_.status(status).body(pd.to_json());
        res_.header("Content-Type", "application/problem+json");
        return res_;
    }

    /**
     * @brief Serves a static file directly with zero-copy kernel or asynchronous direct I/O streaming.
     */
    Response& send_file(const std::string& filepath, std::string_view mime_type = "") {
        return res_.file(filepath, mime_type);
    }

    /**
     * @brief Serves a pre-opened storage::File directly (e.g. NVMe direct I/O handle).
     */
    Response& send_file(storage::File file, size_t size, std::string_view mime_type = "application/octet-stream") {
        return res_.file(std::move(file), size, mime_type);
    }

    /**
     * @brief Inject the connection-layer SSE write-back function.
     * Called by the connection before dispatch(). Not part of the developer-facing API.
     */
    void set_sse_writer(SseWriteFn fn) noexcept {
        sse_writer_ = std::move(fn);
    }

    void set_sse_provider(SseProvider provider) noexcept {
        sse_provider_ = provider;
    }

    void set_grpc_writer(std::function<core::Task<void>(std::string)> fn) noexcept {
        grpc_writer_ = std::move(fn);
    }

    [[nodiscard]] const std::function<core::Task<void>(std::string)>& grpc_writer() const noexcept {
        return grpc_writer_;
    }

    void set_grpc_inbound(std::shared_ptr<grpc::GrpcInboundChannel> inbound) noexcept {
        grpc_inbound_ = std::move(inbound);
    }

    [[nodiscard]] const std::shared_ptr<grpc::GrpcInboundChannel>& grpc_inbound() const noexcept {
        return grpc_inbound_;
    }

    /**
     * @brief Upgrade this response to a Server-Sent Events stream.
     *
     * Sets Content-Type: text/event-stream and other required headers on the response,
     * then returns an SseStream the handler can co_await on to push events directly
     * to the client as they are produced.
     *
     * Works identically on HTTP/1.1 (chunked transfer), HTTP/2 (DATA frames),
     * and HTTP/3 (QUIC stream DATA).
     *
     * Example:
     *   auto stream = co_await ctx.sse();
     *   co_await stream.event("update", "hello");
     */
    /**
     * @brief Creates and returns an SseStream synchronously.
     */
    SseStream create_sse_stream() {
        res_.sse();                              // set headers, mark flag
        if (!sse_writer_ && sse_provider_.build) {
            sse_writer_ = sse_provider_.build(sse_provider_.user_data);
        }
        return SseStream(sse_writer_);
    }

    core::Task<SseStream> sse() {
        co_return create_sse_stream();
    }
};

} // namespace aegon::http
