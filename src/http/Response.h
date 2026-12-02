#pragma once

#include "http/Protocol.h"
#include "http/HeaderMap.h"
#include "http/Cookie.h"
#include "storage/File.h"
#include <glaze/glaze.hpp>
#include <string>
#include <string_view>
#include <deque>
#include <memory>
#include <type_traits>
#include <sys/stat.h>

namespace aegon::http {

class Response {
public:
    Response() = default;

    void reset() noexcept {
        version_ = HttpVersion::Http1_1;
        status_ = StatusCode::Ok;
        headers_.clear();
        if (trailers_) {
            trailers_->clear();
        }
        is_trailers_only_ = false;
        if (!body_.empty()) {
            body_.clear();
        }
        body_view_ = {};
        is_chunked_ = false;
        is_sse_ = false;
        is_file_ = false;
        if (!file_path_.empty()) {
            file_path_.clear();
        }
        if (file_handle_) {
            file_handle_.reset();
        }
        file_size_ = 0;
        if (!owned_strings_.empty()) {
            owned_strings_.clear();
        }
        if (body_owner_) {
            body_owner_.reset();
        }
    }

    // Fluent setters
    Response& status(StatusCode code) noexcept {
        status_ = code;
        return *this;
    }

    Response& status(uint16_t code) noexcept {
        status_ = static_cast<StatusCode>(code);
        return *this;
    }

    Response& version(HttpVersion v) noexcept {
        version_ = v;
        return *this;
    }

    [[nodiscard]] HttpVersion version() const noexcept { return version_; }

    Response& header(std::string_view name, std::string_view value) {
        headers_.set(name, value);
        return *this;
    }

    Response& set_header_owned(std::string name, std::string value) {
        owned_strings_.push_back(std::make_unique<std::string>(std::move(name)));
        std::string_view n = *owned_strings_.back();
        owned_strings_.push_back(std::make_unique<std::string>(std::move(value)));
        std::string_view v = *owned_strings_.back();
        headers_.set(n, v);
        return *this;
    }

    /**
     * @brief Set an HTTP cookie using modern C++ designated initializers.
     * Appends a Set-Cookie header per RFC 6265. Supports multiple cookies per response.
     */
    Response& set_cookie(const CookieOptions& options) {
        owned_strings_.push_back(std::make_unique<std::string>(format_cookie(options)));
        headers_.add("Set-Cookie", *owned_strings_.back());
        return *this;
    }

    /**
     * @brief Clear an HTTP cookie on the client by expiring it immediately (Max-Age=0).
     */
    Response& clear_cookie(std::string_view name, std::string_view path = "/", std::string_view domain = {}) {
        return set_cookie({
            .name = name,
            .value = "",
            .path = path,
            .domain = domain,
            .max_age = std::chrono::seconds(0)
        });
    }

    Response& body(std::string b) {
        clear_file();
        body_ = std::move(b);
        body_view_ = {};
        return *this;
    }

    Response& body_view(std::string_view bv) noexcept {
        clear_file();
        body_view_ = bv;
        body_.clear();
        return *this;
    }

    /**
     * Body that is a view into memory owned elsewhere (e.g. a cached static file), kept
     * alive by `owner` until the response is reset. No copy. Header values that point
     * into the same memory are covered by the same owner.
     */
    Response& body_shared(std::shared_ptr<const void> owner, std::string_view bv) noexcept {
        clear_file();
        body_owner_ = std::move(owner);
        body_view_ = bv;
        body_.clear();
        return *this;
    }

    /** Keeps `owner` alive until the response is reset (for views held in headers). */
    Response& retain(std::shared_ptr<const void> owner) noexcept {
        body_owner_ = std::move(owner);
        return *this;
    }

    [[nodiscard]] std::string& body_storage() noexcept {
        clear_file();
        body_view_ = {};
        return body_;
    }

    Response& text(std::string_view t) {
        clear_file();
        if (headers_.empty()) {
            headers_.add_raw("Content-Type", "text/plain");
            headers_.mark_flag(HeaderMap::FLAG_CONTENT_TYPE);
        } else {
            headers_.set("Content-Type", "text/plain");
        }
        body_view_ = {};
        body_.assign(t);
        return *this;
    }

    Response& json(std::string_view j) {
        clear_file();
        if (headers_.empty()) {
            headers_.add_raw("Content-Type", "application/json");
            headers_.mark_flag(HeaderMap::FLAG_CONTENT_TYPE);
        } else {
            headers_.set("Content-Type", "application/json");
        }
        body_view_ = {};
        body_.assign(j);
        return *this;
    }

    template <typename T>
        requires (!std::is_convertible_v<T, std::string_view>)
    Response& json(const T& val) {
        clear_file();
        if (headers_.empty()) {
            headers_.add_raw("Content-Type", "application/json");
            headers_.mark_flag(HeaderMap::FLAG_CONTENT_TYPE);
        } else {
            headers_.set("Content-Type", "application/json");
        }
        body_view_ = {};
        body_.clear();
        (void)glz::write_json(val, body_);
        return *this;
    }

    Response& html(std::string_view h) {
        clear_file();
        headers_.set("Content-Type", "text/html; charset=utf-8");
        body_view_ = {};
        body_.assign(h);
        return *this;
    }

    static std::string_view infer_mime_type(std::string_view path) noexcept {
        auto dot = path.rfind('.');
        if (dot == std::string_view::npos) return "application/octet-stream";
        std::string_view ext = path.substr(dot);
        if (ext == ".html" || ext == ".htm") return "text/html; charset=utf-8";
        if (ext == ".css") return "text/css; charset=utf-8";
        if (ext == ".js" || ext == ".mjs") return "application/javascript; charset=utf-8";
        if (ext == ".json") return "application/json; charset=utf-8";
        if (ext == ".map") return "application/json; charset=utf-8";
        if (ext == ".webmanifest" || ext == ".manifest") return "application/manifest+json; charset=utf-8";
        if (ext == ".png") return "image/png";
        if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
        if (ext == ".gif") return "image/gif";
        if (ext == ".svg") return "image/svg+xml";
        if (ext == ".ico") return "image/x-icon";
        if (ext == ".webp") return "image/webp";
        if (ext == ".avif") return "image/avif";
        if (ext == ".txt") return "text/plain; charset=utf-8";
        if (ext == ".pdf") return "application/pdf";
        if (ext == ".wasm") return "application/wasm";
        if (ext == ".woff2") return "font/woff2";
        if (ext == ".woff") return "font/woff";
        if (ext == ".ttf") return "font/ttf";
        if (ext == ".otf") return "font/otf";
        if (ext == ".xml") return "application/xml; charset=utf-8";
        if (ext == ".mp4") return "video/mp4";
        if (ext == ".webm") return "video/webm";
        return "application/octet-stream";
    }

    Response& file(const std::string& filepath, std::string_view mime_type = "") {
        is_file_ = true;
        file_path_ = filepath;
        file_handle_.reset();
        struct stat st{};
        if (::stat(filepath.c_str(), &st) == 0) {
            file_size_ = static_cast<size_t>(st.st_size);
        } else {
            file_size_ = 0;
            status_ = StatusCode::NotFound;
        }

        if (mime_type.empty()) {
            mime_type = infer_mime_type(filepath);
        }
        headers_.set("Content-Type", mime_type);
        return *this;
    }

    Response& file(storage::File file_obj, size_t size, std::string_view mime_type = "application/octet-stream") {
        is_file_ = true;
        file_path_ = file_obj.path();
        file_handle_ = std::make_shared<storage::File>(std::move(file_obj));
        file_size_ = size;
        headers_.set("Content-Type", mime_type);
        return *this;
    }

    [[nodiscard]] bool has_file() const noexcept { return is_file_; }
    [[nodiscard]] const std::string& file_path() const noexcept { return file_path_; }
    [[nodiscard]] std::shared_ptr<storage::File> file_handle() const noexcept { return file_handle_; }
    [[nodiscard]] size_t file_size() const noexcept { return file_size_; }

    Response& clear_file() noexcept {
        is_file_ = false;
        file_size_ = 0;
        if (!file_path_.empty()) {
            file_path_.clear();
        }
        if (file_handle_) {
            file_handle_.reset();
        }
        return *this;
    }


    Response& chunked() {
        is_chunked_ = true;
        headers_.set("Transfer-Encoding", "chunked");
        return *this;
    }

    [[nodiscard]] bool is_chunked() const noexcept { return is_chunked_; }

    /**
     * @brief Mark response as an SSE stream.
     * Sets required SSE headers. H1 serializer will also add Transfer-Encoding: chunked
     * and suppress Content-Length. H2/H3 use native DATA frames instead.
     */
    Response& sse() {
        is_sse_ = true;
        headers_.set("Content-Type",       "text/event-stream");
        headers_.set("Cache-Control",       "no-cache");
        headers_.set("X-Accel-Buffering",   "no");
        return *this;
    }

    [[nodiscard]] bool is_sse() const noexcept { return is_sse_; }

    // Getters
    [[nodiscard]] StatusCode status() const noexcept { return status_; }
    [[nodiscard]] uint16_t status_code() const noexcept { return static_cast<uint16_t>(status_); }
    [[nodiscard]] bool is_success() const noexcept {
        auto s = static_cast<uint16_t>(status_);
        return s >= 200 && s <= 299;
    }
    [[nodiscard]] const HeaderMap& headers() const noexcept { return headers_; }
    [[nodiscard]] HeaderMap& headers() noexcept { return headers_; }

    Response& trailer(std::string_view name, std::string_view value) {
        ensure_trailers().set(name, value);
        return *this;
    }

    Response& set_trailer_owned(std::string name, std::string value) {
        owned_strings_.push_back(std::make_unique<std::string>(std::move(name)));
        std::string_view n = *owned_strings_.back();
        owned_strings_.push_back(std::make_unique<std::string>(std::move(value)));
        std::string_view v = *owned_strings_.back();
        ensure_trailers().set(n, v);
        return *this;
    }

    [[nodiscard]] const HeaderMap& trailers() const noexcept {
        static const HeaderMap empty_map{};
        return trailers_ ? *trailers_ : empty_map;
    }
    [[nodiscard]] HeaderMap& trailers() { return ensure_trailers(); }
    [[nodiscard]] bool has_trailers() const noexcept { return trailers_ && !trailers_->empty(); }

    Response& trailers_only(bool val = true) noexcept {
        is_trailers_only_ = val;
        return *this;
    }
    [[nodiscard]] bool is_trailers_only() const noexcept { return is_trailers_only_; }

    [[nodiscard]] std::string_view body() const noexcept {
        return !body_view_.empty() ? body_view_ : std::string_view(body_);
    }

    template <typename T>
    [[nodiscard]] std::expected<T, glz::error_ctx> json() const {
        T val{};
        auto ec = glz::read<glz::opts{.error_on_unknown_keys = false}>(val, body());
        if (ec) {
            return std::unexpected(ec);
        }
        return val;
    }

private:
    HeaderMap& ensure_trailers() {
        if (!trailers_) {
            trailers_ = std::make_unique<HeaderMap>();
        }
        return *trailers_;
    }

    HttpVersion version_{HttpVersion::Http1_1};
    StatusCode status_{StatusCode::Ok};
    HeaderMap headers_{};
    std::unique_ptr<HeaderMap> trailers_{};
    std::string body_{};
    std::string_view body_view_{};
    bool is_chunked_{false};
    bool is_sse_{false};
    bool is_trailers_only_{false};
    bool is_file_{false};
    std::string file_path_{};
    std::shared_ptr<storage::File> file_handle_{nullptr};
    size_t file_size_{0};
    std::vector<std::unique_ptr<std::string>> owned_strings_{};
    std::shared_ptr<const void> body_owner_{};
};

} // namespace aegon::http
