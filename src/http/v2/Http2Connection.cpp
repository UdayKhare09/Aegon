#include <cerrno>
#include "http/v2/Http2Connection.h"
#include "http/v2/Http2Frame.h"
#include "http/SseStream.h"
#include "http/grpc/GrpcStreamChannel.h"
#include "core/simd/SimdString.h"
#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <iostream>
#include <fstream>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>

namespace aegon::http::v2 {

namespace {

constexpr size_t MAX_WORKER_H2_STREAM_POOL = 1024;
thread_local std::vector<std::unique_ptr<Http2Stream>> tls_h2_stream_pool;

// Thread-local nghttp2 slab allocator for <= 512B blocks (nghttp2_stream, outbound items, etc.)
struct Nghttp2SlabPool {
    static constexpr uint32_t kMagic = 0xAE602B01U;
    static constexpr size_t kClasses[4] = {64, 128, 256, 512};
    static constexpr size_t kMaxFreePerClass = 2048;

    struct alignas(16) Header {
        Nghttp2SlabPool* owner;
        uint32_t magic;
        uint32_t user_size;
        uint8_t cls;
        uint8_t pad[7];
    };
    static_assert(sizeof(Header) == 32 || sizeof(Header) == 24 || sizeof(Header) == 16);

    bool alive{true};
    std::array<std::vector<Header*>, 4> free_lists{};

    ~Nghttp2SlabPool() {
        alive = false;
        for (auto& list : free_lists) {
            for (Header* h : list) {
                std::free(h);
            }
            list.clear();
        }
    }

    static uint8_t size_to_class(size_t sz) noexcept {
        const size_t need = sz + sizeof(Header);
        if (need <= 64) return 0;
        if (need <= 128) return 1;
        if (need <= 256) return 2;
        if (need <= 512) return 3;
        return 255;
    }

    void* alloc(size_t sz) noexcept {
        const uint8_t cls = size_to_class(sz);
        Header* h = nullptr;
        if (alive && cls < 4 && !free_lists[cls].empty()) {
            h = free_lists[cls].back();
            free_lists[cls].pop_back();
        } else {
            const size_t total = (cls < 4) ? kClasses[cls] : (sizeof(Header) + sz);
            h = static_cast<Header*>(std::malloc(total));
            if (!h) return nullptr;
        }
        h->owner = this;
        h->magic = kMagic;
        h->user_size = static_cast<uint32_t>(std::min<size_t>(sz, UINT32_MAX));
        h->cls = cls;
        return h + 1;
    }

    void dealloc(void* ptr) noexcept {
        if (!ptr) return;
        Header* h = static_cast<Header*>(ptr) - 1;
        if (h->magic == kMagic && h->owner == this && alive && h->cls < 4 &&
            free_lists[h->cls].size() < kMaxFreePerClass) {
            free_lists[h->cls].push_back(h);
            return;
        }
        std::free(h);
    }

    void* realloc_blk(void* ptr, size_t new_sz) noexcept {
        if (!ptr) return alloc(new_sz);
        if (new_sz == 0) {
            dealloc(ptr);
            return nullptr;
        }
        Header* h = static_cast<Header*>(ptr) - 1;
        if (h->magic == kMagic && h->cls < 4 && sizeof(Header) + new_sz <= kClasses[h->cls]) {
            h->user_size = static_cast<uint32_t>(new_sz);
            return ptr;
        }
        void* np = alloc(new_sz);
        if (!np) return nullptr;
        const size_t copy_sz = std::min<size_t>(h->user_size, new_sz);
        if (copy_sz > 0) std::memcpy(np, ptr, copy_sz);
        dealloc(ptr);
        return np;
    }
};

thread_local Nghttp2SlabPool tls_ng_slab;

void* ng_malloc_cb(size_t size, void*) {
    return tls_ng_slab.alloc(size);
}
void ng_free_cb(void* ptr, void*) {
    tls_ng_slab.dealloc(ptr);
}
void* ng_calloc_cb(size_t nmemb, size_t size, void*) {
    if (nmemb != 0 && size > SIZE_MAX / nmemb) return nullptr;
    size_t tot = nmemb * size;
    void* p = tls_ng_slab.alloc(tot);
    if (p && tot > 0) std::memset(p, 0, tot);
    return p;
}
void* ng_realloc_cb(void* ptr, size_t size, void*) {
    return tls_ng_slab.realloc_blk(ptr, size);
}

nghttp2_mem* worker_nghttp2_mem() noexcept {
    static nghttp2_mem mem{
        nullptr,
        ng_malloc_cb,
        ng_free_cb,
        ng_calloc_cb,
        ng_realloc_cb
    };
    return &mem;
}

std::string_view static_lower_header_name(std::string_view name) noexcept {
    switch (name.size()) {
        case 4:
            if (name == "ETag" || name == "etag") return "etag";
            if (name == "Vary" || name == "vary") return "vary";
            if (name == "Date" || name == "date") return "date";
            if (name == "Host" || name == "host") return "host";
            break;
        case 5:
            if (name == "Allow" || name == "allow") return "allow";
            break;
        case 6:
            if (name == "Server" || name == "server") return "server";
            break;
        case 8:
            if (name == "Location" || name == "location") return "location";
            break;
        case 12:
            if (name == "Content-Type" || name == "content-type") return "content-type";
            break;
        case 13:
            if (name == "Last-Modified" || name == "last-modified") return "last-modified";
            if (name == "Cache-Control" || name == "cache-control") return "cache-control";
            if (name == "Accept-Ranges" || name == "accept-ranges") return "accept-ranges";
            break;
        case 14:
            if (name == "Content-Length" || name == "content-length") return "content-length";
            break;
        case 16:
            if (name == "Content-Encoding" || name == "content-encoding") return "content-encoding";
            break;
        default:
            break;
    }
    return {};
}

int on_header_cb(nghttp2_session*, const nghttp2_frame* frame,
                 const uint8_t* name, size_t namelen,
                 const uint8_t* value, size_t valuelen,
                 uint8_t flags, void* user_data) {
    return static_cast<Http2Connection*>(user_data)->on_header(
        frame, name, namelen, value, valuelen, flags);
}

int on_data_chunk_recv_cb(nghttp2_session*, uint8_t flags,
                          int32_t stream_id, const uint8_t* data,
                          size_t len, void* user_data) {
    return static_cast<Http2Connection*>(user_data)->on_data_chunk_recv(
        flags, stream_id, data, len);
}

int on_frame_recv_cb(nghttp2_session*, const nghttp2_frame* frame, void* user_data) {
    return static_cast<Http2Connection*>(user_data)->on_frame_recv(frame);
}

int on_frame_send_cb(nghttp2_session*, const nghttp2_frame* frame, void* user_data) {
    return static_cast<Http2Connection*>(user_data)->on_frame_send(frame);
}

int on_invalid_frame_recv_cb(nghttp2_session*, const nghttp2_frame* frame, int lib_error_code, void* user_data) {
    return static_cast<Http2Connection*>(user_data)->on_invalid_frame_recv(frame, lib_error_code);
}

int on_stream_close_cb(nghttp2_session*, int32_t stream_id, uint32_t error_code, void* user_data) {
    return static_cast<Http2Connection*>(user_data)->on_stream_close(stream_id, error_code);
}

ssize_t data_source_read_cb(nghttp2_session*, int32_t stream_id,
                            uint8_t* buf, size_t length,
                            uint32_t* data_flags,
                            nghttp2_data_source*,
                            void* user_data) {
    return static_cast<Http2Connection*>(user_data)->on_data_source_read(
        stream_id, buf, length, data_flags);
}

} // anonymous namespace

Http2Stream::Http2Stream() = default;

Http2Stream::~Http2Stream() {
    cleanup_mmap();
}

void Http2Stream::recycle(int32_t id) noexcept {
    cleanup_mmap();
    stream_id = id;
    req.reset();
    req.set_version(HttpVersion::Http2);
    res.reset();
    if (res.body_storage().capacity() > 65536) {
        std::string{}.swap(res.body_storage());
    }
    if (path_storage.capacity() > 4096) {
        std::string{}.swap(path_storage);
    } else {
        path_storage.clear();
    }
    if (query_storage.capacity() > 4096) {
        std::string{}.swap(query_storage);
    } else {
        query_storage.clear();
    }
    inline_arena_used = 0;
    if (header_storage) header_storage->clear();
    if (body_accum.capacity() > 65536) {
        std::string{}.swap(body_accum);
    } else {
        body_accum.clear();
    }
    body_offset = 0;
    headers_total_size = 0;
    error_status = StatusCode::Ok;
    request_complete = false;
    response_submitted = false;
    reset = false;
    trailers_submitted = false;
    if (sse_frames) sse_frames->clear();
    is_sse = false;
    sse_eof = false;
    if (grpc_frames) grpc_frames->clear();
    is_grpc_stream = false;
    grpc_eof = false;
    grpc_inbound.reset();
    dispatched = false;
    matched = nullptr;
    file_data = nullptr;
    file_size = 0;
    file_offset = 0;
    is_file = false;
    file_eof = false;
}

FlatStreamMap::~FlatStreamMap() {
    for (size_t i = 0; i < cap_; ++i) {
        if (slots_[i].sid > 0) {
            delete slots_[i].val;
        }
    }
}

void Http2Stream::cleanup_mmap() noexcept {
    if (mmap_base && mmap_base != MAP_FAILED) {
        ::munmap(mmap_base, mmap_size);
        mmap_base = nullptr;
        file_data = nullptr;
        mmap_size = 0;
    }
}

Http2Connection::Http2Connection(core::EventLoop& loop, core::os_socket_t client_fd, const Router& router, 
                                 const ServiceRegistry* services, OutputSender sender,
                                 const ServerConfig& config)
    : loop_(loop), client_fd_(client_fd), router_(router), services_(services), sender_(std::move(sender)),
      rst_burst_limit_(config.rst_burst_limit), config_(config) {
    outbound_buf_.reserve(65536);
    send_buf_.reserve(65536);
    nghttp2_session_callbacks* callbacks;
    nghttp2_session_callbacks_new(&callbacks);

    nghttp2_session_callbacks_set_on_header_callback(callbacks, on_header_cb);
    nghttp2_session_callbacks_set_on_data_chunk_recv_callback(callbacks, on_data_chunk_recv_cb);
    nghttp2_session_callbacks_set_on_frame_recv_callback(callbacks, on_frame_recv_cb);
    nghttp2_session_callbacks_set_on_frame_send_callback(callbacks, on_frame_send_cb);
    nghttp2_session_callbacks_set_on_invalid_frame_recv_callback(callbacks, on_invalid_frame_recv_cb);
    nghttp2_session_callbacks_set_on_stream_close_callback(callbacks, on_stream_close_cb);

    nghttp2_option* option;
    nghttp2_option_new(&option);
    nghttp2_option_set_max_continuations(option, 8);               // CVE-2024-27983 CONTINUATION flood
    nghttp2_option_set_max_outbound_ack(option, 100);              // PING / SETTINGS ACK flood
    nghttp2_option_set_stream_reset_rate_limit(option, 1000, 33);  // CVE-2023-44487 Rapid Reset
    nghttp2_option_set_glitch_rate_limit(option, 1000, 33);        // Malformed frames flood

    nghttp2_session_server_new3(&session_, callbacks, this, option, worker_nghttp2_mem());
    nghttp2_option_del(option);
    nghttp2_session_callbacks_del(callbacks);
}

Http2Connection::~Http2Connection() {
    if (session_) {
        nghttp2_session_del(session_);
        session_ = nullptr;
    }
}

Http2Stream* Http2Connection::find_stream(int32_t stream_id) const noexcept {
    if (stream_id == last_sid_ && last_stream_) [[likely]] {
        return last_stream_;
    }
    Http2Stream* s = streams_.find(stream_id);
    if (s) {
        last_sid_ = stream_id;
        last_stream_ = s;
    }
    return s;
}

Http2Stream* Http2Connection::get_or_create_stream(int32_t stream_id) {
    if (auto* existing = find_stream(stream_id)) {
        return existing;
    }
    Http2Stream* ptr = nullptr;
    if (!tls_h2_stream_pool.empty()) {
        auto u = std::move(tls_h2_stream_pool.back());
        tls_h2_stream_pool.pop_back();
        ptr = u.release();
        ptr->recycle(stream_id);
    } else {
        ptr = new Http2Stream();
        ptr->stream_id = stream_id;
        ptr->req.set_version(HttpVersion::Http2);
    }
    streams_.insert(stream_id, ptr);
    last_sid_ = stream_id;
    last_stream_ = ptr;
    return ptr;
}

int Http2Connection::on_header(const nghttp2_frame* frame, const uint8_t* name, size_t namelen,
                               const uint8_t* value, size_t valuelen, uint8_t) {
    if (frame->hd.type != NGHTTP2_HEADERS || frame->headers.cat != NGHTTP2_HCAT_REQUEST) {
        return 0;
    }

    int32_t sid = frame->hd.stream_id;
    if (closed_stream_ids_.contains(sid)) {
        nghttp2_submit_rst_stream(session_, NGHTTP2_FLAG_NONE, sid, NGHTTP2_STREAM_CLOSED);
        return 0;
    }

    Http2Stream* stream = find_stream(sid);
    if (!stream) {
        if (sid <= max_remote_stream_id_) {
            nghttp2_session_terminate_session(session_, NGHTTP2_PROTOCOL_ERROR);
            closed_ = true;
            return NGHTTP2_ERR_CALLBACK_FAILURE;
        }
        max_remote_stream_id_ = sid;
        stream = get_or_create_stream(sid);
    }
    if (stream->request_complete) {
        stream->reset = true;
        nghttp2_submit_rst_stream(session_, NGHTTP2_FLAG_NONE, sid, NGHTTP2_STREAM_CLOSED);
        return 0;
    }

    std::string_view n(reinterpret_cast<const char*>(name), namelen);
    std::string_view v(reinterpret_cast<const char*>(value), valuelen);

    stream->headers_total_size += namelen + valuelen;
    if ((stream->headers_total_size > config_.limits.max_headers_size ||
         stream->req.headers().size() >= config_.limits.max_header_count) &&
        stream->error_status == StatusCode::Ok) {
        stream->error_status = StatusCode::RequestHeaderFieldsTooLarge;
    }

    if (namelen >= 2 && n[0] == ':') {
        if (n == ":method") {
            if (v == "GET") {
                stream->req.set_method(Method::GET);
                return 0;
            }
            if (v == "POST") {
                stream->req.set_method(Method::POST);
                return 0;
            }
            if (!core::simd::SimdString::validate_h2_h3_header_value(v)) {
                return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
            }
            stream->req.set_method(string_to_method(v));
        } else if (n == ":path") {
            if (!core::simd::SimdString::validate_h2_h3_header_value(v)) {
                return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
            }
            std::string_view p, q;
            if (!parse_path_header(v, stream->req.method(), p, q, stream->error_status, config_.limits.max_uri_length)) {
                return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
            }
            stream->path_storage.assign(p.data(), p.size());
            stream->query_storage.assign(q.data(), q.size());
            stream->req.set_path(stream->path_storage);
            stream->req.set_query(stream->query_storage);
        } else if (n == ":authority") {
            if (!core::simd::SimdString::validate_h2_h3_header_value(v) || v.find('@') != std::string_view::npos) {
                return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
            }
            stream->add_static_lower_header("host", v);
        } else if (n == ":scheme") {
            if (v != "https" && v != "http" && !core::simd::SimdString::validate_h2_h3_header_value(v)) {
                return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
            }
        } else {
            if (!core::simd::SimdString::validate_h2_h3_header_value(v)) {
                return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
            }
        }
        return 0;
    }

    if (!core::simd::SimdString::validate_h2_h3_header_value(v)) {
        return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
    }
    if (!validate_request_header(n, v, stream->error_status, config_.limits.max_body_size)) {
        return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE; // RFC 9113 §8.2.1 malformed content-length -> PROTOCOL_ERROR
    }
    stream->add_header(n, v);

    return 0;
}

int Http2Connection::on_data_chunk_recv(uint8_t, int32_t stream_id, const uint8_t* data, size_t len) {
    if (closed_stream_ids_.contains(stream_id)) {
        nghttp2_submit_rst_stream(session_, NGHTTP2_FLAG_NONE, stream_id, NGHTTP2_STREAM_CLOSED);
        return 0;
    }
    auto* stream = get_or_create_stream(stream_id);
    if (stream->request_complete && !stream->grpc_inbound) {
        stream->reset = true;
        nghttp2_submit_rst_stream(session_, NGHTTP2_FLAG_NONE, stream_id, NGHTTP2_STREAM_CLOSED);
        return 0;
    }
    if (stream->grpc_inbound) {
        stream->grpc_inbound->push_data(data, len);
        return 0;
    }
    if (stream->body_accum.size() + len > config_.limits.max_body_size) {
        if (stream->error_status == StatusCode::Ok) {
            stream->error_status = StatusCode::PayloadTooLarge;
        }
        return 0;
    }
    stream->body_accum.append(reinterpret_cast<const char*>(data), len);
    return 0;
}

int Http2Connection::on_frame_recv(const nghttp2_frame* frame) {
    if (frame->hd.type == NGHTTP2_HEADERS) {
        if ((frame->hd.flags & NGHTTP2_FLAG_PRIORITY) &&
            frame->headers.pri_spec.stream_id == frame->hd.stream_id) {
            nghttp2_submit_rst_stream(session_, NGHTTP2_FLAG_NONE, frame->hd.stream_id, NGHTTP2_PROTOCOL_ERROR);
            if (auto* s = find_stream(frame->hd.stream_id)) {
                s->reset = true;
            }
        }
        auto* stream = get_or_create_stream(frame->hd.stream_id);
        if (frame->hd.flags & NGHTTP2_FLAG_END_STREAM) {
            if (stream->grpc_inbound) {
                stream->grpc_inbound->set_eof();
            } else {
                auto match_res = router_.match(stream->req);
                stream->matched = match_res.route_found ? match_res.handler : nullptr;
                if (match_res.handler && match_res.handler->is_streaming()) {
                    stream->grpc_inbound = std::make_shared<grpc::GrpcInboundChannel>();
                    stream->grpc_inbound->set_eof();
                    stream->is_grpc_stream = true;
                }
                stream->request_complete = true;
                pending_dispatch_.push_back(frame->hd.stream_id);
            }
        } else {
            auto match_res = router_.match(stream->req);
            stream->matched = match_res.route_found ? match_res.handler : nullptr;
            if (match_res.handler && match_res.handler->is_streaming()) {
                stream->grpc_inbound = std::make_shared<grpc::GrpcInboundChannel>();
                stream->is_grpc_stream = true;
                pending_dispatch_.push_back(frame->hd.stream_id);
            }
        }
    } else if (frame->hd.type == NGHTTP2_DATA) {
        if (frame->hd.flags & NGHTTP2_FLAG_END_STREAM) {
            auto* stream = get_or_create_stream(frame->hd.stream_id);
            if (stream->grpc_inbound) {
                stream->grpc_inbound->set_eof();
            } else {
                stream->request_complete = true;
                pending_dispatch_.push_back(frame->hd.stream_id);
            }
        }
    } else if (frame->hd.type == NGHTTP2_PRIORITY) {
        if (frame->hd.stream_id == 0) {
            nghttp2_session_terminate_session(session_, NGHTTP2_PROTOCOL_ERROR);
            closed_ = true;
        } else if (frame->priority.pri_spec.stream_id == frame->hd.stream_id) {
            nghttp2_submit_rst_stream(session_, NGHTTP2_FLAG_NONE, frame->hd.stream_id, NGHTTP2_PROTOCOL_ERROR);
            if (auto* s = find_stream(frame->hd.stream_id)) {
                s->reset = true;
            }
        }
    } else if (frame->hd.type == NGHTTP2_RST_STREAM) {
        if (auto* s = find_stream(frame->hd.stream_id)) {
            s->reset = true;
        }
        // CVE-2023-44487: Rapid Reset Attack mitigation
        ++rst_count_;
        if (rst_count_ > rst_burst_limit_) {
            nghttp2_submit_goaway(session_, NGHTTP2_FLAG_NONE, frame->hd.stream_id,
                                  NGHTTP2_ENHANCE_YOUR_CALM, nullptr, 0);
            closed_ = true;
            return NGHTTP2_ERR_CALLBACK_FAILURE;
        }
    } else if (frame->hd.type == NGHTTP2_GOAWAY) {
        closed_ = true;
    }
    return 0;
}

int Http2Connection::on_frame_send(const nghttp2_frame* frame) {
    if (frame->hd.type == NGHTTP2_GOAWAY) {
        closed_ = true;
    }
    return 0;
}

int Http2Connection::on_invalid_frame_recv(const nghttp2_frame* frame, int lib_error_code) {
    uint32_t error_code = NGHTTP2_PROTOCOL_ERROR;
    if (lib_error_code == NGHTTP2_ERR_STREAM_CLOSED || lib_error_code == NGHTTP2_ERR_STREAM_CLOSING) {
        error_code = NGHTTP2_STREAM_CLOSED;
    } else if (lib_error_code == NGHTTP2_ERR_FLOW_CONTROL) {
        error_code = NGHTTP2_FLOW_CONTROL_ERROR;
    } else if (lib_error_code == NGHTTP2_ERR_FRAME_SIZE_ERROR) {
        error_code = NGHTTP2_FRAME_SIZE_ERROR;
    }
    last_error_code_ = error_code;

    if (frame->hd.stream_id != 0) {
        if (auto* s = find_stream(frame->hd.stream_id)) {
            s->reset = true;
        }
        if (error_code == NGHTTP2_FLOW_CONTROL_ERROR) {
            auto rst = make_rst_frame(frame->hd.stream_id, NGHTTP2_FLOW_CONTROL_ERROR);
            outbound_buf_.append(reinterpret_cast<const char*>(rst.data()), rst.size());
        }
        int rv = nghttp2_submit_rst_stream(session_, NGHTTP2_FLAG_NONE, frame->hd.stream_id, error_code);
        if (rv != 0) {
            nghttp2_session_terminate_session(session_, error_code);
            closed_ = true;
        }
    } else {
        nghttp2_session_terminate_session(session_, error_code);
        closed_ = true;
    }
    return 0;
}

int Http2Connection::on_stream_close(int32_t stream_id, uint32_t) {
    closed_stream_ids_.insert(stream_id);
    if (last_sid_ == stream_id) {
        last_sid_ = -1;
        last_stream_ = nullptr;
    }
    if (Http2Stream* s = streams_.erase(stream_id)) {
        s->cleanup_mmap();
        if (tls_h2_stream_pool.size() < MAX_WORKER_H2_STREAM_POOL) {
            tls_h2_stream_pool.emplace_back(s);
        } else {
            delete s;
        }
    }
    return 0;
}

ssize_t Http2Connection::on_data_source_read(int32_t stream_id, uint8_t* buf, size_t length, uint32_t* data_flags) {
    auto* stream = find_stream(stream_id);
    if (!stream) {
        return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
    }

    if (stream->reset || closed_stream_ids_.contains(stream_id)) {
        return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
    }

    // SSE streaming path: drain from queued frames
    if (stream->is_sse) {
        if (!stream->sse_frames || stream->sse_frames->empty()) {
            if (stream->sse_eof) {
                *data_flags |= NGHTTP2_DATA_FLAG_EOF;
                return 0;
            }
            return NGHTTP2_ERR_DEFERRED;  // no data yet — will be resumed by push_sse_frame
        }
        auto& frame = stream->sse_frames->front();
        size_t to_copy = std::min(frame.size(), length);
        std::memcpy(buf, frame.data(), to_copy);
        if (to_copy == frame.size()) {
            stream->sse_frames->pop_front();
        } else {
            frame.erase(0, to_copy);
        }
        if (stream->sse_frames->empty() && stream->sse_eof) {
            *data_flags |= NGHTTP2_DATA_FLAG_EOF;
        }
        return static_cast<ssize_t>(to_copy);
    }

    // gRPC streaming path: drain from queued frames
    if (stream->is_grpc_stream) {
        if (!stream->grpc_frames || stream->grpc_frames->empty()) {
            if (stream->grpc_eof) {
                if (stream->res.has_trailers() && !stream->trailers_submitted) {
                    *data_flags |= (NGHTTP2_DATA_FLAG_EOF | NGHTTP2_DATA_FLAG_NO_END_STREAM);
                    submit_trailers(stream);
                } else {
                    *data_flags |= NGHTTP2_DATA_FLAG_EOF;
                }
                return 0;
            }
            return NGHTTP2_ERR_DEFERRED;
        }
        auto& frame = stream->grpc_frames->front();
        size_t to_copy = std::min(frame.size(), length);
        std::memcpy(buf, frame.data(), to_copy);
        if (to_copy == frame.size()) {
            stream->grpc_frames->pop_front();
        } else {
            frame.erase(0, to_copy);
        }
        if (stream->grpc_frames->empty() && stream->grpc_eof) {
            if (stream->res.has_trailers() && !stream->trailers_submitted) {
                *data_flags |= (NGHTTP2_DATA_FLAG_EOF | NGHTTP2_DATA_FLAG_NO_END_STREAM);
                submit_trailers(stream);
            } else {
                *data_flags |= NGHTTP2_DATA_FLAG_EOF;
            }
        }
        return static_cast<ssize_t>(to_copy);
    }

    // File streaming path: direct slice from mmap or buffer
    if (stream->is_file) {
        if (stream->req.method() == Method::HEAD || stream->file_size == 0) {
            if (stream->res.has_trailers() && !stream->trailers_submitted) {
                *data_flags |= (NGHTTP2_DATA_FLAG_EOF | NGHTTP2_DATA_FLAG_NO_END_STREAM);
                submit_trailers(stream);
            } else {
                *data_flags |= NGHTTP2_DATA_FLAG_EOF;
            }
            return 0;
        }

        size_t available = (stream->file_offset < stream->file_size)
                               ? (stream->file_size - stream->file_offset)
                               : 0;
        size_t to_copy = std::min(available, length);
        if (to_copy > 0 && stream->file_data) {
            std::memcpy(buf, stream->file_data + stream->file_offset, to_copy);
            stream->file_offset += to_copy;
        }

        if (stream->file_offset >= stream->file_size) {
            if (stream->res.has_trailers() && !stream->trailers_submitted) {
                *data_flags |= (NGHTTP2_DATA_FLAG_EOF | NGHTTP2_DATA_FLAG_NO_END_STREAM);
                submit_trailers(stream);
            } else {
                *data_flags |= NGHTTP2_DATA_FLAG_EOF;
            }
        }
        return static_cast<ssize_t>(to_copy);
    }

    // Normal (non-SSE) path: read from buffered response body
    if (stream->req.method() == Method::HEAD) {
        *data_flags |= NGHTTP2_DATA_FLAG_EOF;
        return 0;
    }

    std::string_view body = stream->res.body();
    size_t available = (stream->body_offset < body.size()) ? (body.size() - stream->body_offset) : 0;
    size_t to_copy = std::min(available, length);

    if (to_copy > 0) {
        std::memcpy(buf, body.data() + stream->body_offset, to_copy);
        stream->body_offset += to_copy;
    }

    if (stream->body_offset >= body.size()) {
        if (stream->res.has_trailers() && !stream->trailers_submitted) {
            *data_flags |= (NGHTTP2_DATA_FLAG_EOF | NGHTTP2_DATA_FLAG_NO_END_STREAM);
            submit_trailers(stream);
        } else {
            *data_flags |= NGHTTP2_DATA_FLAG_EOF;
        }
    }

    return static_cast<ssize_t>(to_copy);
}

void Http2Connection::submit_trailers(Http2Stream* stream) {
    if (stream->trailers_submitted) return;
    stream->trailers_submitted = true;

    std::array<nghttp2_nv, 16> nva_stack;
    std::vector<nghttp2_nv> nva_heap;
    nghttp2_nv* nva_ptr = nva_stack.data();
    size_t nva_count = 0;

    auto push_nv = [&](const uint8_t* name, size_t namelen, const uint8_t* val, size_t vallen) {
        nghttp2_nv nv{
            .name = const_cast<uint8_t*>(name),
            .value = const_cast<uint8_t*>(val),
            .namelen = namelen,
            .valuelen = vallen,
            .flags = NGHTTP2_NV_FLAG_NONE
        };
        if (nva_count < nva_stack.size() && nva_heap.empty()) {
            nva_stack[nva_count++] = nv;
        } else {
            if (nva_heap.empty()) {
                nva_heap.reserve(16 + stream->res.trailers().size());
                for (size_t i = 0; i < nva_count; ++i) {
                    nva_heap.push_back(nva_stack[i]);
                }
            }
            nva_heap.push_back(nv);
            nva_count = nva_heap.size();
            nva_ptr = nva_heap.data();
        }
    };

    std::vector<std::string> lower_names;
    for (const auto& t : stream->res.trailers()) {
        if (is_all_lower_ascii(t.name)) {
            push_nv(reinterpret_cast<const uint8_t*>(t.name.data()), t.name.size(),
                    reinterpret_cast<const uint8_t*>(t.value.data()), t.value.size());
        } else {
            if (lower_names.capacity() == 0) {
                lower_names.reserve(stream->res.trailers().size());
            }
            lower_names.push_back(to_lower_ascii(t.name));
            const auto& ln = lower_names.back();
            push_nv(reinterpret_cast<const uint8_t*>(ln.data()), ln.size(),
                    reinterpret_cast<const uint8_t*>(t.value.data()), t.value.size());
        }
    }

    if (nva_count > 0) {
        nghttp2_submit_trailer(session_, stream->stream_id, nva_ptr, nva_count);
    }
}

void Http2Connection::submit_response_headers(Http2Stream* stream, bool include_content_length,
                                              bool include_trailers, bool with_data_provider) {
    std::string_view status_sv;
    if (stream->res.status() == StatusCode::Ok) {
        status_sv = "200";
    } else {
        auto [p_status, _s] = std::to_chars(stream->status_buf, stream->status_buf + sizeof(stream->status_buf),
                                             static_cast<uint16_t>(stream->res.status()));
        status_sv = {stream->status_buf, static_cast<size_t>(p_status - stream->status_buf)};
    }

    std::array<nghttp2_nv, 16> nva_stack;
    std::vector<nghttp2_nv> nva_heap;
    nghttp2_nv* nva_ptr = nva_stack.data();
    size_t nva_count = 0;

    auto push_nv = [&](const uint8_t* name, size_t namelen, const uint8_t* val, size_t vallen, uint8_t flags) {
        nghttp2_nv nv{
            .name = const_cast<uint8_t*>(name),
            .value = const_cast<uint8_t*>(val),
            .namelen = namelen,
            .valuelen = vallen,
            .flags = flags
        };
        if (nva_count < nva_stack.size() && nva_heap.empty()) {
            nva_stack[nva_count++] = nv;
        } else {
            if (nva_heap.empty()) {
                nva_heap.reserve(16 + stream->res.headers().size() + (include_trailers ? stream->res.trailers().size() : 0));
                for (size_t i = 0; i < nva_count; ++i) {
                    nva_heap.push_back(nva_stack[i]);
                }
            }
            nva_heap.push_back(nv);
            nva_count = nva_heap.size();
            nva_ptr = nva_heap.data();
        }
    };

    push_nv(reinterpret_cast<const uint8_t*>(":status"), 7,
            reinterpret_cast<const uint8_t*>(status_sv.data()), status_sv.size(),
            NGHTTP2_NV_FLAG_NO_COPY_NAME | NGHTTP2_NV_FLAG_NO_COPY_VALUE);

    const auto& hdrs = stream->res.headers();
    if (include_content_length && !include_trailers &&
        !should_suppress_content_length(stream->res.status()) && !hdrs.has_content_length()) {
        size_t content_len = stream->res.has_file() ? stream->res.file_size() : stream->res.body().size();
        auto [p_cl, _c] = std::to_chars(stream->cl_buf, stream->cl_buf + sizeof(stream->cl_buf), content_len);
        size_t cl_len = static_cast<size_t>(p_cl - stream->cl_buf);
        push_nv(reinterpret_cast<const uint8_t*>("content-length"), 14,
                reinterpret_cast<const uint8_t*>(stream->cl_buf), cl_len,
                NGHTTP2_NV_FLAG_NO_COPY_NAME | NGHTTP2_NV_FLAG_NO_COPY_VALUE);
    }

    if (!hdrs.has_date() && !(include_content_length && stream->res.has_trailers()) &&
        static_cast<uint16_t>(stream->res.status()) >= 200) {
        auto d = get_http_date();
        push_nv(reinterpret_cast<const uint8_t*>("date"), 4,
                reinterpret_cast<const uint8_t*>(d.data()), d.size(),
                NGHTTP2_NV_FLAG_NO_COPY_NAME);
    }

    char lower_arena[512];
    size_t arena_used = 0;
    std::vector<std::unique_ptr<std::string>> lower_overflow;

    auto push_header_entry = [&](std::string_view name, std::string_view value) {
        if (auto sl = static_lower_header_name(name); !sl.empty()) {
            push_nv(reinterpret_cast<const uint8_t*>(sl.data()), sl.size(),
                    reinterpret_cast<const uint8_t*>(value.data()), value.size(),
                    NGHTTP2_NV_FLAG_NO_COPY_NAME | NGHTTP2_NV_FLAG_NO_COPY_VALUE);
            return;
        }
        if (is_all_lower_ascii(name)) {
            push_nv(reinterpret_cast<const uint8_t*>(name.data()), name.size(),
                    reinterpret_cast<const uint8_t*>(value.data()), value.size(),
                    NGHTTP2_NV_FLAG_NO_COPY_NAME | NGHTTP2_NV_FLAG_NO_COPY_VALUE);
            return;
        }
        if (arena_used + name.size() <= sizeof(lower_arena)) {
            char* dst = lower_arena + arena_used;
            for (size_t i = 0; i < name.size(); ++i) {
                unsigned char c = static_cast<unsigned char>(name[i]);
                dst[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : static_cast<char>(c);
            }
            arena_used += name.size();
            push_nv(reinterpret_cast<const uint8_t*>(dst), name.size(),
                    reinterpret_cast<const uint8_t*>(value.data()), value.size(),
                    NGHTTP2_NV_FLAG_NO_COPY_VALUE);
            return;
        }
        lower_overflow.push_back(std::make_unique<std::string>(to_lower_ascii(name)));
        const auto& ln = *lower_overflow.back();
        push_nv(reinterpret_cast<const uint8_t*>(ln.data()), ln.size(),
                reinterpret_cast<const uint8_t*>(value.data()), value.size(),
                NGHTTP2_NV_FLAG_NO_COPY_VALUE);
    };

    bool saw_alt_svc = false;
    for (const auto& h : hdrs) {
        if (is_hop_by_hop_header(h.name)) continue;
        if (!alt_svc_.empty() && h.name.size() == 7 && iequals(h.name, "alt-svc")) {
            saw_alt_svc = true;
        }
        push_header_entry(h.name, h.value);
    }

    if (include_trailers) {
        for (const auto& t : stream->res.trailers()) {
            push_header_entry(t.name, t.value);
        }
    }

    if (!include_trailers && !alt_svc_.empty() && !saw_alt_svc) {
        push_nv(reinterpret_cast<const uint8_t*>("alt-svc"), 7,
                reinterpret_cast<const uint8_t*>(alt_svc_.data()), alt_svc_.size(),
                NGHTTP2_NV_FLAG_NO_COPY_NAME | NGHTTP2_NV_FLAG_NO_COPY_VALUE);
    }

    if (with_data_provider) {
        nghttp2_data_provider prd;
        prd.source.ptr = stream;
        prd.read_callback = data_source_read_cb;
        nghttp2_submit_response(session_, stream->stream_id, nva_ptr, nva_count, &prd);
    } else {
        nghttp2_submit_response(session_, stream->stream_id, nva_ptr, nva_count, nullptr);
    }
    stream->response_submitted = true;
    if (include_trailers) {
        stream->trailers_submitted = true;
    }
}

void Http2Connection::submit_response(Http2Stream* stream) {
    if (stream->res.is_trailers_only()) {
        submit_response_headers(stream, false, true, false);
        return;
    }
    submit_response_headers(stream, !stream->res.has_trailers(), false, true);
}

void Http2Connection::submit_sse_headers(Http2Stream* stream) {
    submit_response_headers(stream, false, false, true);
}

core::Task<void> Http2Connection::push_sse_frame(Http2Stream* stream, std::string frame) {
    if (stream->reset || closed_stream_ids_.contains(stream->stream_id)) co_return;
    if (!stream->response_submitted) {
        stream->is_sse = true;
        submit_sse_headers(stream);
    }
    if (!stream->sse_frames) {
        stream->sse_frames = std::make_unique<std::deque<std::string>>();
    }
    stream->sse_frames->push_back(std::move(frame));
    nghttp2_session_resume_data(session_, stream->stream_id);
    co_await flush_outbound();
}

void Http2Connection::submit_grpc_headers(Http2Stream* stream) {
    submit_response_headers(stream, false, false, true);
}

core::Task<void> Http2Connection::push_grpc_frame(Http2Stream* stream, std::string frame) {
    if (stream->reset || closed_stream_ids_.contains(stream->stream_id)) co_return;
    if (!stream->response_submitted) {
        stream->is_grpc_stream = true;
        submit_grpc_headers(stream);
    }
    if (!stream->grpc_frames) {
        stream->grpc_frames = std::make_unique<std::deque<std::string>>();
    }
    stream->grpc_frames->push_back(std::move(frame));
    nghttp2_session_resume_data(session_, stream->stream_id);
    co_await flush_outbound();
}

core::Task<bool> Http2Connection::init() {
    nghttp2_settings_entry iv[] = {
        {NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, config_.h2_max_concurrent_streams},
        {NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, config_.h2_initial_window_size}
    };
    int rv = nghttp2_submit_settings(session_, NGHTTP2_FLAG_NONE, iv, 2);
    if (rv != 0) {
        co_return false;
    }
    co_return co_await flush_outbound();
}

namespace {
std::vector<uint8_t> base64url_decode(std::string_view in) {
    std::string s(in);
    for (char& c : s) {
        if (c == '-') c = '+';
        else if (c == '_') c = '/';
    }
    while (s.size() % 4 != 0) {
        s.push_back('=');
    }
    auto decode_char = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    std::vector<uint8_t> out;
    out.reserve(s.size() * 3 / 4);
    for (size_t i = 0; i + 3 < s.size(); i += 4) {
        int a = decode_char(s[i]);
        int b = decode_char(s[i + 1]);
        int c = (s[i + 2] == '=') ? 0 : decode_char(s[i + 2]);
        int d = (s[i + 3] == '=') ? 0 : decode_char(s[i + 3]);
        if (a < 0 || b < 0) break;
        out.push_back(static_cast<uint8_t>((a << 2) | (b >> 4)));
        if (s[i + 2] != '=') {
            out.push_back(static_cast<uint8_t>(((b & 0xf) << 4) | (c >> 2)));
        }
        if (s[i + 3] != '=') {
            out.push_back(static_cast<uint8_t>(((c & 0x3) << 6) | d));
        }
    }
    return out;
}
} // anonymous namespace

core::Task<bool> Http2Connection::upgrade_request(Request req, std::string_view http2_settings) {
    auto settings_bin = base64url_decode(http2_settings);
    int rv = nghttp2_session_upgrade2(session_, settings_bin.data(), settings_bin.size(),
                                      req.method() == Method::HEAD ? 1 : 0, nullptr);
    if (rv != 0) {
        co_return false;
    }

    auto* stream = get_or_create_stream(1);
    stream->req = std::move(req);

    Context ctx(stream->req, stream->res, services_);
    if (!router_.dispatch_sync(stream->req, stream->res, services_, ctx)) {
        co_await router_.dispatch(stream->req, stream->res, services_);
    }

    if (stream->res.has_file()) {
        setup_file_response(stream);
    } else {
        submit_response(stream);
    }
    co_return co_await flush_outbound();
}

core::Task<void> Http2Connection::dispatch_pending_requests() {
    if (pending_dispatch_.empty()) co_return;

    // A local vector (the loop below can suspend, and dispatch may be re-entered meanwhile),
    // whose capacity is handed back afterwards so steady state allocates nothing.
    std::vector<int32_t> ready;
    ready.swap(pending_dispatch_);
    if (dispatch_scratch_.capacity() > 0 && pending_dispatch_.capacity() == 0) {
        pending_dispatch_.swap(dispatch_scratch_);
    }

    for (int32_t sid : ready) {
        if (closed_stream_ids_.contains(sid)) continue;
        auto* stream = find_stream(sid);
        if (!stream) continue;
        if (stream->reset || stream->response_submitted || stream->dispatched) continue;
        stream->dispatched = true;

        if (stream->error_status != StatusCode::Ok) {
            stream->res.status(stream->error_status).text(status_phrase(stream->error_status));
            submit_response(stream);
            continue;
        }

        if (!stream->body_accum.empty()) {
            stream->req.set_body(stream->body_accum);
        }

        Context ctx(stream->req, stream->res, services_);
        if (router_.dispatch_sync(stream->req, stream->res, services_, ctx, stream->matched)) [[likely]] {
            // Handled synchronously inline with 0 coroutines
        } else {
            // Build SSE write-back: pushes each frame into the stream queue and flushes.
            struct H2SseContext {
                Http2Connection* conn;
                Http2Stream* stream;
            } h2_sse_ctx{this, stream};

            SseProvider sse_provider{
                .user_data = &h2_sse_ctx,
                .build = [](void* ud) -> SseWriteFn {
                    auto* c = static_cast<H2SseContext*>(ud);
                    return [conn = c->conn, stream = c->stream](std::string frame) -> core::Task<void> {
                        co_await conn->push_sse_frame(stream, std::move(frame));
                    };
                }
            };

            auto grpc_writer = [conn = this, stream](std::string frame) -> core::Task<void> {
                co_await conn->push_grpc_frame(stream, std::move(frame));
            };

            co_await router_.dispatch(stream->req, stream->res, services_, nullptr, sse_provider, std::move(grpc_writer), stream->grpc_inbound);
        }

        if (stream->res.is_trailers_only()) {
            if (!stream->response_submitted) {
                submit_response(stream);
            }
        } else if (stream->is_grpc_stream) {
            if (!stream->response_submitted) {
                submit_grpc_headers(stream);
            }
            stream->grpc_eof = true;
            if (!stream->res.trailers().contains("grpc-status")) {
                stream->res.trailer("grpc-status", "0");
            }
            nghttp2_session_resume_data(session_, stream->stream_id);
        } else if (stream->res.is_sse()) {
            // Headers were marked by ctx.sse(); submit HEADERS frame if not yet done.
            // Data was already streamed event-by-event via push_sse_frame.
            if (!stream->response_submitted) {
                stream->is_sse = true;
                submit_sse_headers(stream);
            }
            stream->sse_eof = true;  // handler finished; next data_source_read -> EOF
            nghttp2_session_resume_data(session_, stream->stream_id);
        } else if (stream->res.has_file()) {
            setup_file_response(stream);
        } else {
            submit_response(stream);
        }
    }
    ready.clear();
    if (dispatch_scratch_.capacity() < ready.capacity()) {
        dispatch_scratch_.swap(ready);
    }
}

void Http2Connection::setup_file_response(Http2Stream* stream) {
    stream->is_file = true;
    size_t fsize = stream->res.file_size();
    stream->file_size = fsize;
    stream->file_offset = 0;

    if (stream->req.method() == Method::HEAD || fsize == 0) {
        stream->file_eof = true;
        submit_response(stream);
        return;
    }

    int file_fd = -1;
    bool should_close_fd = false;
    if (stream->res.file_handle() && stream->res.file_handle()->is_valid()) {
        file_fd = stream->res.file_handle()->fd();
    } else if (!stream->res.file_path().empty()) {
        file_fd = ::open(stream->res.file_path().c_str(), O_RDONLY | O_CLOEXEC);
        if (file_fd >= 0) {
            should_close_fd = true;
        }
    }

    if (file_fd >= 0) {
        void* mapped = ::mmap(nullptr, fsize, PROT_READ, MAP_SHARED, file_fd, 0);
        if (should_close_fd) {
            ::close(file_fd);
        }
        if (mapped != MAP_FAILED) {
            stream->mmap_base = mapped;
            stream->mmap_size = fsize;
            stream->file_data = static_cast<const char*>(mapped);
            ::madvise(mapped, fsize, MADV_SEQUENTIAL | MADV_WILLNEED);
            submit_response(stream);
            return;
        }
    }

    // Fallback: read file content into Response body
    if (!stream->res.file_path().empty()) {
        std::ifstream ifs(stream->res.file_path(), std::ios::binary);
        if (ifs) {
            std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            stream->res.body(std::move(content));
            stream->is_file = false;
            submit_response(stream);
            return;
        }
    }

    stream->res.status(StatusCode::NotFound).text("Not Found");
    stream->is_file = false;
    submit_response(stream);
}

// Sends one batch: through the direct output (TLS) or a direct send() (cleartext) without
// suspending in the common case; the ring / async drain only for what the socket refused.
core::Task<bool> Http2Connection::send_batch(std::string& buf) {
    const auto* data = reinterpret_cast<const uint8_t*>(buf.data());
    const size_t len = buf.size();
    if (direct_) {
        if (!direct_.write(std::span<const uint8_t>(data, len))) co_return false;
        if (direct_.pending() && !co_await direct_.drain()) co_return false;
        co_return true;
    }
    if (sender_) {
        int sent = co_await sender_(std::span<const uint8_t>(data, len));
        co_return sent > 0;
    }
    int sent = core::IoEngine::send_now(client_fd_, data, len);
    if (sent == static_cast<int>(len)) co_return true;
    if (sent < 0 && sent != -EAGAIN && sent != -EWOULDBLOCK && sent != -EINTR) co_return false;
    size_t done = sent > 0 ? static_cast<size_t>(sent) : 0;
    int rem = co_await loop_.engine().send_all(client_fd_, std::string_view(buf).substr(done));
    co_return rem == static_cast<int>(len - done);
}

core::Task<bool> Http2Connection::flush_outbound() {
    if (is_flushing_) {
        flush_again_ = true;
        co_return true;
    }
    is_flushing_ = true;
    struct FlushGuard {
        Http2Connection& conn;
        ~FlushGuard() { conn.is_flushing_ = false; }
    } guard{*this};

    while (!closed_) {
        flush_again_ = false;

        while (nghttp2_session_want_write(session_)) {
            const uint8_t* data = nullptr;
            ssize_t len = nghttp2_session_mem_send(session_, &data);
            if (len < 0) {
                closed_ = true;
                co_return false;
            }
            if (len == 0 || data == nullptr) {
                break;
            }

            outbound_buf_.append(reinterpret_cast<const char*>(data), static_cast<size_t>(len));

            if (outbound_buf_.size() >= 65536) {
                outbound_buf_.swap(send_buf_);
                outbound_buf_.clear();
                if (!co_await send_batch(send_buf_)) {
                    closed_ = true;
                    co_return false;
                }
            }
        }

        if (!outbound_buf_.empty()) {
            outbound_buf_.swap(send_buf_);
            outbound_buf_.clear();
            if (!co_await send_batch(send_buf_)) {
                closed_ = true;
                co_return false;
            }
        }

        if (!nghttp2_session_want_write(session_) && outbound_buf_.empty() && !flush_again_) {
            break;
        }
    }
    co_return true;
}

core::Task<bool> Http2Connection::feed_data(const void* data, size_t len) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(data);
    size_t rem = len;
    if (rem >= 24 && std::memcmp(p, CLIENT_PREFACE.data(), 24) == 0) {
        p += 24;
        rem -= 24;
    }

    std::array<int32_t, 16> batch_opened{};
    uint8_t batch_opened_n = 0;
    std::array<int32_t, 16> batch_closed{};
    uint8_t batch_closed_n = 0;
    int32_t batch_max_opened_sid = max_remote_stream_id_;
    bool batch_opened_overflow = false;
    auto batch_contains = [](const std::array<int32_t, 16>& arr, uint8_t n, int32_t sid) noexcept {
        for (uint8_t i = 0; i < n; ++i) {
            if (arr[i] == sid) return true;
        }
        return false;
    };

    while (rem >= 9) {
        auto hdr = FrameHeader::decode(p);
        size_t frame_total = 9 + hdr.length;

        if (hdr.type == FrameType::PRIORITY) {
            if (hdr.stream_id == 0) {
                // RFC 7540 §6.3: PRIORITY with stream_id 0 MUST be connection error PROTOCOL_ERROR
                last_error_code_ = NGHTTP2_PROTOCOL_ERROR;
                auto goaway = make_goaway_frame(static_cast<uint32_t>(max_remote_stream_id_), NGHTTP2_PROTOCOL_ERROR);
                outbound_buf_.append(reinterpret_cast<const char*>(goaway.data()), goaway.size());
                closed_ = true;
                (void)co_await flush_outbound();
                co_return false;
            }
            if (rem >= 14 && hdr.length >= 5) {
                uint32_t dep;
                std::memcpy(&dep, p + 9, 4);
                dep = ntohl(dep) & 0x7FFFFFFF;
                if (dep == hdr.stream_id) {
                    // RFC 7540 §5.3.1: Stream cannot depend on itself -> stream error PROTOCOL_ERROR
                    auto rst = make_rst_frame(hdr.stream_id, NGHTTP2_PROTOCOL_ERROR);
                    outbound_buf_.append(reinterpret_cast<const char*>(rst.data()), rst.size());
                    (void)co_await flush_outbound();
                }
            }
        } else if (hdr.type == FrameType::RST_STREAM) {
            if (rem >= 13 && hdr.length == 4 && hdr.stream_id != 0) {
                const int32_t sid = static_cast<int32_t>(hdr.stream_id);
                const bool known_open = streams_.contains(sid) ||
                    batch_contains(batch_opened, batch_opened_n, sid) ||
                    (batch_opened_overflow && sid > max_remote_stream_id_ && sid <= batch_max_opened_sid);
                if (known_open && batch_closed_n < batch_closed.size() &&
                    !batch_contains(batch_closed, batch_closed_n, sid)) {
                    batch_closed[batch_closed_n++] = sid;
                }
            }
        } else if (hdr.type == FrameType::HEADERS) {
            if (hdr.stream_id % 2 == 1) {
                const int32_t sid = static_cast<int32_t>(hdr.stream_id);
                auto* s = find_stream(sid);
                bool is_half_closed = (s && s->request_complete);
                bool is_batch_closed = (batch_closed_n > 0) && batch_contains(batch_closed, batch_closed_n, sid);
                if (closed_stream_ids_.contains(sid) || is_half_closed || is_batch_closed) {
                    // RFC 7540 §5.1: receipt of HEADERS on closed stream MUST be STREAM_CLOSED
                    last_error_code_ = NGHTTP2_STREAM_CLOSED;
                    auto goaway = make_goaway_frame(static_cast<uint32_t>(max_remote_stream_id_), NGHTTP2_STREAM_CLOSED);
                    outbound_buf_.append(reinterpret_cast<const char*>(goaway.data()), goaway.size());
                    closed_ = true;
                    (void)co_await flush_outbound();
                    co_return false;
                }
                if (!s && hdr.stream_id <= static_cast<uint32_t>(max_remote_stream_id_)) {
                    // RFC 7540 §5.1.1: unexpected stream identifier MUST be connection error PROTOCOL_ERROR
                    last_error_code_ = NGHTTP2_PROTOCOL_ERROR;
                    auto goaway = make_goaway_frame(static_cast<uint32_t>(max_remote_stream_id_), NGHTTP2_PROTOCOL_ERROR);
                    outbound_buf_.append(reinterpret_cast<const char*>(goaway.data()), goaway.size());
                    closed_ = true;
                    (void)co_await flush_outbound();
                    co_return false;
                }
                if (!s) {
                    if (batch_opened_n < batch_opened.size()) {
                        batch_opened[batch_opened_n++] = sid;
                    } else {
                        batch_opened_overflow = true;
                    }
                    if (sid > batch_max_opened_sid) {
                        batch_max_opened_sid = sid;
                    }
                }
            }
        } else if (hdr.type == FrameType::DATA) {
            const int32_t sid = static_cast<int32_t>(hdr.stream_id);
            auto* s = find_stream(sid);
            bool is_half_closed = (s && s->request_complete);
            bool is_batch_closed = (batch_closed_n > 0) && batch_contains(batch_closed, batch_closed_n, sid);
            if (closed_stream_ids_.contains(sid) || is_half_closed || is_batch_closed) {
                // RFC 7540 §5.1 & §6.1: DATA on closed stream MUST be stream error STREAM_CLOSED
                auto rst = make_rst_frame(hdr.stream_id, NGHTTP2_STREAM_CLOSED);
                outbound_buf_.append(reinterpret_cast<const char*>(rst.data()), rst.size());
                (void)co_await flush_outbound();
            }
        }

        if (frame_total > rem) {
            break;
        }
        p += frame_total;
        rem -= frame_total;
    }

    ssize_t readlen = nghttp2_session_mem_recv(session_, reinterpret_cast<const uint8_t*>(data), len);
    if (readlen < 0) {
        uint32_t err = (last_error_code_ != 0) ? last_error_code_ : static_cast<uint32_t>(NGHTTP2_PROTOCOL_ERROR);
        if (readlen == NGHTTP2_ERR_FLOW_CONTROL) {
            err = NGHTTP2_FLOW_CONTROL_ERROR;
        } else if (readlen == NGHTTP2_ERR_FRAME_SIZE_ERROR) {
            err = NGHTTP2_FRAME_SIZE_ERROR;
        }
        auto goaway = make_goaway_frame(static_cast<uint32_t>(max_remote_stream_id_), err);
        if (sender_) {
            (void)co_await sender_(std::span<const uint8_t>(goaway.data(), goaway.size()));
        } else {
            (void)co_await loop_.engine().send_all(client_fd_, std::string_view(reinterpret_cast<const char*>(goaway.data()), goaway.size()));
        }
        closed_ = true;
        co_return false;
    }

    if (closed_) {
        uint32_t err = (last_error_code_ != 0) ? last_error_code_ : static_cast<uint32_t>(NGHTTP2_PROTOCOL_ERROR);
        auto goaway = make_goaway_frame(static_cast<uint32_t>(max_remote_stream_id_), err);
        if (sender_) {
            (void)co_await sender_(std::span<const uint8_t>(goaway.data(), goaway.size()));
        } else {
            (void)co_await loop_.engine().send_all(client_fd_, std::string_view(reinterpret_cast<const char*>(goaway.data()), goaway.size()));
        }
        co_return false;
    }

    co_await dispatch_pending_requests();
    bool flushed = co_await flush_outbound();
    if (!nghttp2_session_want_read(session_) && !nghttp2_session_want_write(session_)) {
        closed_ = true;
    }
    co_return flushed && !closed_;
}

bool Http2Connection::wants_read() const noexcept {
    return !closed_ && nghttp2_session_want_read(session_);
}

bool Http2Connection::wants_write() const noexcept {
    return !closed_ && nghttp2_session_want_write(session_);
}

bool Http2Connection::is_closed() const noexcept {
    return closed_;
}

} // namespace aegon::http::v2
