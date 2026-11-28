#include "http/v1/Http1Serializer.h"
#include "http/Response.h"
#include <algorithm>
#include <cstring>

namespace aegon::http::v1 {

namespace {

inline void write_sv(char*& p, std::string_view sv) noexcept {
    if (!sv.empty()) {
        std::memcpy(p, sv.data(), sv.size());
        p += sv.size();
    }
}

inline std::string_view status_line_sv(StatusCode status, char* tmp, size_t& tmp_len) noexcept {
    switch (status) {
        case StatusCode::Ok:                  return "HTTP/1.1 200 OK\r\n";
        case StatusCode::Created:             return "HTTP/1.1 201 Created\r\n";
        case StatusCode::NoContent:           return "HTTP/1.1 204 No Content\r\n";
        case StatusCode::NotModified:         return "HTTP/1.1 304 Not Modified\r\n";
        case StatusCode::BadRequest:          return "HTTP/1.1 400 Bad Request\r\n";
        case StatusCode::NotFound:            return "HTTP/1.1 404 Not Found\r\n";
        case StatusCode::InternalServerError: return "HTTP/1.1 500 Internal Server Error\r\n";
        default: {
            char* cur = tmp;
            write_sv(cur, "HTTP/1.1 ");
            auto [ptr, _] = std::to_chars(cur, cur + 8, static_cast<uint16_t>(status));
            cur = ptr;
            *cur++ = ' ';
            write_sv(cur, status_phrase(status));
            *cur++ = '\r';
            *cur++ = '\n';
            tmp_len = static_cast<size_t>(cur - tmp);
            return std::string_view(tmp, tmp_len);
        }
    }
}

inline char* serialize_headers_to_buf(const Response& res, std::string_view sline,
                                      std::string_view date_hdr, char* p) noexcept {
    write_sv(p, sline);

    const auto& headers = res.headers();
    const bool no_content_body = should_suppress_content_length(res.status());

    if (res.is_sse() || res.is_chunked()) {
        if (!headers.has_transfer_encoding()) {
            write_sv(p, "Transfer-Encoding: chunked\r\n");
        }
    } else if (!no_content_body && !headers.has_content_length()) {
        write_sv(p, "Content-Length: ");
        const size_t len = res.has_file() ? res.file_size() : res.body().size();
        if (len < 10) {
            *p++ = static_cast<char>('0' + len);
        } else {
            auto [lptr, unused] = std::to_chars(p, p + 24, len);
            (void)unused;
            p = lptr;
        }
        *p++ = '\r';
        *p++ = '\n';
    }

    if (!date_hdr.empty()) {
        write_sv(p, date_hdr);
    }

    for (const auto& h : headers) {
        write_sv(p, h.name);
        *p++ = ':';
        *p++ = ' ';
        write_sv(p, h.value);
        *p++ = '\r';
        *p++ = '\n';
    }

    *p++ = '\r';
    *p++ = '\n';
    return p;
}

inline size_t compute_header_wire_size(const Response& res, std::string_view sline,
                                       std::string_view date_hdr) noexcept {
    const auto& headers = res.headers();
    size_t sz = sline.size() + date_hdr.size() + 2;
    const bool no_content_body = should_suppress_content_length(res.status());
    if (res.is_sse() || res.is_chunked()) {
        if (!headers.has_transfer_encoding()) sz += 28;
    } else if (!no_content_body && !headers.has_content_length()) {
        sz += 16 + 22; // "Content-Length: " + up to 20 digits + "\r\n"
    }
    for (const auto& h : headers) {
        sz += h.name.size() + h.value.size() + 4;
    }
    return sz;
}

} // namespace

void Http1Serializer::append_headers(const Response& res, std::string& out) {
    char tmp_status[96];
    size_t tmp_len = 0;
    const std::string_view sline = status_line_sv(res.status(), tmp_status, tmp_len);
    const std::string_view date_hdr =
        (!res.headers().has_date() && static_cast<uint16_t>(res.status()) >= 200)
            ? get_http_date_header()
            : std::string_view{};

    const size_t max_hdr_sz = compute_header_wire_size(res, sline, date_hdr);
    if (max_hdr_sz <= 2048) [[likely]] {
        char buf[2048];
        char* end = serialize_headers_to_buf(res, sline, date_hdr, buf);
        out.append(buf, static_cast<size_t>(end - buf));
        return;
    }

    if (out.capacity() - out.size() < max_hdr_sz) [[unlikely]] {
        out.reserve(out.size() + max_hdr_sz);
    }
    std::string dyn(max_hdr_sz, '\0');
    char* end = serialize_headers_to_buf(res, sline, date_hdr, dyn.data());
    out.append(dyn.data(), static_cast<size_t>(end - dyn.data()));
}

void Http1Serializer::append_response(const Response& res, std::string& out) {
    if (!res.is_chunked() && !res.has_file()) [[likely]] {
        char tmp_status[96];
        size_t tmp_len = 0;
        const std::string_view sline = status_line_sv(res.status(), tmp_status, tmp_len);
        const std::string_view date_hdr =
            (!res.headers().has_date() && static_cast<uint16_t>(res.status()) >= 200)
                ? get_http_date_header()
                : std::string_view{};
        const std::string_view body = res.body();
        const size_t max_hdr_sz = compute_header_wire_size(res, sline, date_hdr);

        if (max_hdr_sz + body.size() <= 4096) [[likely]] {
            char buf[4096];
            char* end = serialize_headers_to_buf(res, sline, date_hdr, buf);
            write_sv(end, body);
            out.append(buf, static_cast<size_t>(end - buf));
            return;
        }
    }

    const size_t body_sz = res.has_file() ? 0 : res.body().size();
    const size_t needed = 256 + body_sz;
    if (out.capacity() - out.size() < needed) [[unlikely]] {
        out.reserve(std::max(out.size() + needed, out.capacity() * 2));
    }
    append_headers(res, out);

    if (res.is_chunked()) {
        if (!res.body().empty()) {
            serialize_chunk(res.body(), out);
        }
        serialize_chunk_end(out);
    } else if (!res.has_file()) {
        out.append(res.body());
    }
}

} // namespace aegon::http::v1
