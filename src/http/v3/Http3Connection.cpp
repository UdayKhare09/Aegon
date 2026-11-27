#include "http/v3/Http3Connection.h"
#include "net/tls/TlsContext.h"
#include "http/SseStream.h"
#include <array>
#include <charconv>
#include <chrono>
#include <cstring>
#include <iostream>
#include <cstdarg>
#include <atomic>
#include <fstream>
#include "core/OsSocket.h"
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
#include <netinet/udp.h>
#include <openssl/rand.h>

#ifndef UDP_SEGMENT
#define UDP_SEGMENT 103
#endif
#ifndef SOL_UDP
#define SOL_UDP 17
#endif

#include "core/simd/SimdString.h"

namespace aegon::http::v3 {

bool is_prohibited_header(std::string_view n) {
    return is_hop_by_hop_header(n) || core::simd::SimdString::iequals(n, "proxy-connection");
}

Http3Stream::~Http3Stream() {
    cleanup_mmap();
}

void Http3Stream::cleanup_mmap() noexcept {
    if (mmap_base && mmap_base != MAP_FAILED) {
        ::munmap(mmap_base, mmap_size);
        mmap_base = nullptr;
        file_data = nullptr;
        mmap_size = 0;
    }
}

namespace {

uint64_t get_timestamp_ns() {
    auto now = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
}

// nghttp3 callbacks
int h3_recv_header(nghttp3_conn*, int64_t stream_id, int32_t token,
                   nghttp3_rcbuf* name, nghttp3_rcbuf* value, uint8_t flags,
                   void* user_data, void*) {
    return static_cast<Http3Connection*>(user_data)->on_stream_header(
        stream_id, token, name, value, flags);
}

int h3_recv_trailer(nghttp3_conn*, int64_t stream_id, int32_t token,
                    nghttp3_rcbuf* name, nghttp3_rcbuf* value, uint8_t flags,
                    void* user_data, void*) {
    return static_cast<Http3Connection*>(user_data)->on_stream_trailer(
        stream_id, token, name, value, flags);
}

int h3_end_stream(nghttp3_conn*, int64_t stream_id, void* user_data, void*) {
    return static_cast<Http3Connection*>(user_data)->on_stream_end(stream_id);
}

int h3_recv_data(nghttp3_conn*, int64_t stream_id, const uint8_t* data, size_t datalen,
                 void* user_data, void*) {
    return static_cast<Http3Connection*>(user_data)->on_stream_data(stream_id, data, datalen);
}

int h3_stream_close(nghttp3_conn*, int64_t stream_id, uint64_t app_error_code,
                    void* user_data, void*) {
    return static_cast<Http3Connection*>(user_data)->on_stream_close(stream_id, app_error_code);
}

nghttp3_ssize h3_read_data(nghttp3_conn*, int64_t stream_id, nghttp3_vec* vec, size_t veccnt,
                           uint32_t* pflags, void* user_data, void*) {
    return static_cast<Http3Connection*>(user_data)->on_stream_read(stream_id, pflags, vec, veccnt);
}

} // anonymous namespace

Http3Connection::Http3Connection(core::EventLoop& loop, core::os_socket_t udp_fd, const sockaddr_storage& remote_addr,
                                 socklen_t remote_addr_len, const Router& router, SSL_CTX* ssl_ctx,
                                 const ServiceRegistry* services, const ServerConfig& config)
    : loop_(loop), udp_fd_(udp_fd), remote_addr_(remote_addr), remote_addr_len_(remote_addr_len),
      router_(router), ssl_ctx_(ssl_ctx), services_(services),
      rst_burst_limit_(config.rst_burst_limit), config_(config) {}

Http3Connection::~Http3Connection() {
    if (h3conn_) {
        nghttp3_conn_del(h3conn_);
        h3conn_ = nullptr;
    }
    if (qconn_) {
        ngtcp2_conn_del(qconn_);
        qconn_ = nullptr;
    }
    if (ossl_ctx_) {
        ngtcp2_crypto_ossl_ctx_del(ossl_ctx_);
        ossl_ctx_ = nullptr;
    }
    if (ssl_) {
        SSL_set_app_data(ssl_, nullptr);
        SSL_free(ssl_);
        ssl_ = nullptr;
    }
}

void Http3Connection::add_source_conn_id(std::string_view cid) {
    scids_.emplace_back(cid);
    if (on_cid_added_) {
        on_cid_added_(cid);
    }
}

void Http3Connection::remove_source_conn_id(std::string_view cid) {
    std::erase_if(scids_, [&](const std::string& s) { return s == cid; });
    if (on_cid_removed_) {
        on_cid_removed_(cid);
    }
}

void Http3Connection::setup_http3_streams() {
    if (http3_streams_setup_ || !qconn_ || !h3conn_) return;
    if (!ngtcp2_conn_get_handshake_completed(qconn_)) return;

    int64_t ctrl_stream_id = -1;
    if (ngtcp2_conn_open_uni_stream(qconn_, &ctrl_stream_id, nullptr) != 0) {
        return;
    }
    nghttp3_conn_bind_control_stream(h3conn_, ctrl_stream_id);

    int64_t qenc_stream_id = -1;
    int64_t qdec_stream_id = -1;
    if (ngtcp2_conn_open_uni_stream(qconn_, &qenc_stream_id, nullptr) != 0) {
        return;
    }
    if (ngtcp2_conn_open_uni_stream(qconn_, &qdec_stream_id, nullptr) != 0) {
        return;
    }
    nghttp3_conn_bind_qpack_streams(h3conn_, qenc_stream_id, qdec_stream_id);

    http3_streams_setup_ = true;
}

bool Http3Connection::init(const uint8_t* dcid, size_t dcidlen, const uint8_t* scid, size_t scidlen, uint32_t version) {
    if (!ssl_ctx_) return false;

    ssl_ = SSL_new(ssl_ctx_);
    if (!ssl_) return false;

    SSL_set_accept_state(ssl_);
    SSL_set_quic_tls_early_data_enabled(ssl_, 1);

    conn_ref_.get_conn = [](ngtcp2_crypto_conn_ref* ref) -> ngtcp2_conn* {
        return static_cast<Http3Connection*>(ref->user_data)->conn();
    };
    conn_ref_.user_data = this;

    SSL_set_app_data(ssl_, &conn_ref_);
    static constexpr unsigned char ALPN_WIRE_H3[] = "\x02h3";
    static constexpr net::tls::AlpnWireView ALPN_VIEW_H3{ALPN_WIRE_H3, sizeof(ALPN_WIRE_H3) - 1};
    SSL_set_ex_data(ssl_, net::tls::get_alpn_wire_ex_index(),
                    const_cast<net::tls::AlpnWireView*>(&ALPN_VIEW_H3));
    if (ngtcp2_crypto_ossl_configure_server_session(ssl_) != 0) {
        return false;
    }

    // Initialize nghttp3 callbacks
    nghttp3_callbacks h3_cb{};
    h3_cb.recv_header = h3_recv_header;
    h3_cb.recv_trailer = h3_recv_trailer;
    h3_cb.end_stream = h3_end_stream;
    h3_cb.recv_data = h3_recv_data;
    h3_cb.stream_close = h3_stream_close;

    nghttp3_settings h3_settings{};
    nghttp3_settings_default(&h3_settings);
    h3_settings.qpack_max_dtable_capacity = 4096;
    h3_settings.qpack_blocked_streams = 100;

    int rv = nghttp3_conn_server_new(&h3conn_, &h3_cb, &h3_settings, nghttp3_mem_default(), this);
    if (rv != 0) return false;

    // Initialize ngtcp2 callbacks
    ngtcp2_callbacks qcb{};
    qcb.recv_client_initial = ngtcp2_crypto_recv_client_initial_cb;
    qcb.recv_crypto_data = [](ngtcp2_conn* conn, ngtcp2_encryption_level encryption_level,
                              uint64_t offset, const uint8_t* data, size_t datalen,
                              void* user_data) -> int {
        auto* self = static_cast<Http3Connection*>(user_data);
        if (encryption_level == NGTCP2_ENCRYPTION_LEVEL_INITIAL && offset == 0 && !self->client_hello_checked_) {
            // Inspect initial ClientHello once to distinguish missing quic_transport_parameters
            // (0x0039, RFC 9001 §8.2 -> missing_extension 109) from invalid/missing params inside it.
            if (datalen >= 4 && data[0] == 1) {
                size_t ch_len = (static_cast<size_t>(data[1]) << 16) |
                                (static_cast<size_t>(data[2]) << 8) |
                                static_cast<size_t>(data[3]);
                if (4 + ch_len <= datalen) {
                    self->client_hello_checked_ = true;
                    size_t pos = 4 + 2 + 32; // version + random
                    size_t end = 4 + ch_len;
                    bool found_tp = false;
                    if (pos < end) {
                        pos += 1 + data[pos]; // legacy_session_id
                    }
                    if (pos + 2 <= end) {
                        uint16_t cs_len = (static_cast<uint16_t>(data[pos]) << 8) | data[pos + 1];
                        pos += 2 + cs_len;
                    }
                    if (pos < end) {
                        pos += 1 + data[pos]; // legacy_compression_methods
                    }
                    if (pos + 2 <= end) {
                        uint16_t ext_total = (static_cast<uint16_t>(data[pos]) << 8) | data[pos + 1];
                        pos += 2;
                        size_t ext_end = std::min(end, pos + ext_total);
                        while (pos + 4 <= ext_end) {
                            uint16_t ext_type = (static_cast<uint16_t>(data[pos]) << 8) | data[pos + 1];
                            uint16_t ext_len = (static_cast<uint16_t>(data[pos + 2]) << 8) | data[pos + 3];
                            pos += 4;
                            if (pos + ext_len > ext_end) break;
                            if (ext_type == 0x0039) {
                                found_tp = true;
                                break;
                            }
                            pos += ext_len;
                        }
                    }
                    self->client_hello_missing_tp_ = !found_tp;
                }
            }
        }
        return ngtcp2_crypto_recv_crypto_data_cb(conn, encryption_level, offset, data, datalen, user_data);
    };
    qcb.encrypt = ngtcp2_crypto_encrypt_cb;
    qcb.decrypt = ngtcp2_crypto_decrypt_cb;
    qcb.hp_mask = ngtcp2_crypto_hp_mask_cb;
    qcb.recv_retry = ngtcp2_crypto_recv_retry_cb;
    qcb.update_key = ngtcp2_crypto_update_key_cb;
    qcb.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
    qcb.delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
    qcb.get_path_challenge_data = ngtcp2_crypto_get_path_challenge_data_cb;
    qcb.version_negotiation = ngtcp2_crypto_version_negotiation_cb;

    qcb.rand = [](uint8_t* dest, size_t destlen, const ngtcp2_rand_ctx*) {
        RAND_bytes(dest, static_cast<int>(destlen));
    };

    qcb.get_new_connection_id = [](ngtcp2_conn*, ngtcp2_cid* cid, uint8_t* token, size_t cidlen, void* user_data) -> int {
        auto* self = static_cast<Http3Connection*>(user_data);
        RAND_bytes(cid->data, static_cast<int>(cidlen));
        cid->datalen = cidlen;
        RAND_bytes(token, NGTCP2_STATELESS_RESET_TOKENLEN);
        self->add_source_conn_id(std::string_view(reinterpret_cast<const char*>(cid->data), cid->datalen));
        return 0;
    };

    qcb.remove_connection_id = [](ngtcp2_conn*, const ngtcp2_cid* cid, void* user_data) -> int {
        auto* self = static_cast<Http3Connection*>(user_data);
        self->remove_source_conn_id(std::string_view(reinterpret_cast<const char*>(cid->data), cid->datalen));
        return 0;
    };

    qcb.recv_stream_data = [](ngtcp2_conn* conn, uint32_t flags, int64_t stream_id,
                              uint64_t, const uint8_t* data, size_t datalen,
                              void* user_data, void*) -> int {
        auto* self = static_cast<Http3Connection*>(user_data);
        if (!self->h3conn()) return 0;
        int fin = (flags & NGTCP2_STREAM_DATA_FLAG_FIN) ? 1 : 0;
        nghttp3_ssize nconsumed = nghttp3_conn_read_stream(self->h3conn(), stream_id, data, datalen, fin);
        if (nconsumed < 0) {
            self->last_h3_error_ = static_cast<int>(nconsumed);
            return NGTCP2_ERR_CALLBACK_FAILURE;
        }
        ngtcp2_conn_extend_max_stream_offset(conn, stream_id, nconsumed);
        ngtcp2_conn_extend_max_offset(conn, nconsumed);
        return 0;
    };

    qcb.acked_stream_data_offset = [](ngtcp2_conn*, int64_t stream_id,
                                      uint64_t, uint64_t datalen, void* user_data, void*) -> int {
        auto* self = static_cast<Http3Connection*>(user_data);
        if (self->h3conn()) {
            nghttp3_conn_add_ack_offset(self->h3conn(), stream_id, datalen);
        }
        return 0;
    };

    qcb.stream_close = [](ngtcp2_conn* conn, uint32_t, int64_t stream_id,
                          uint64_t app_error_code, void* user_data, void*) -> int {
        auto* self = static_cast<Http3Connection*>(user_data);
        if (self->h3conn()) {
            int rv = nghttp3_conn_close_stream(self->h3conn(), stream_id, app_error_code);
            if (rv != 0 && rv != NGHTTP3_ERR_STREAM_NOT_FOUND) {
                self->last_h3_error_ = rv;
                return NGTCP2_ERR_CALLBACK_FAILURE;
            }
        }
        if ((stream_id & 0x03) == 0) {
            ngtcp2_conn_extend_max_streams_bidi(conn, 1);
        }
        return 0;
    };

    qcb.stream_reset = [](ngtcp2_conn* conn, int64_t stream_id, uint64_t,
                          uint64_t app_error_code, void* user_data, void*) -> int {
        auto* self = static_cast<Http3Connection*>(user_data);
        if (self->h3conn()) {
            int rv = nghttp3_conn_close_stream(self->h3conn(), stream_id, app_error_code);
            if (rv != 0 && rv != NGHTTP3_ERR_STREAM_NOT_FOUND) {
                self->last_h3_error_ = rv;
                return NGTCP2_ERR_CALLBACK_FAILURE;
            }
        }
        if ((stream_id & 0x03) == 0) {
            ngtcp2_conn_extend_max_streams_bidi(conn, 1);
        }
        self->on_stream_reset();
        return 0;
    };

    qcb.stream_stop_sending = [](ngtcp2_conn* conn, int64_t stream_id,
                                uint64_t app_error_code, void* user_data, void*) -> int {
        auto* self = static_cast<Http3Connection*>(user_data);
        if (self->h3conn()) {
            int rv = nghttp3_conn_close_stream(self->h3conn(), stream_id, app_error_code);
            if (rv != 0 && rv != NGHTTP3_ERR_STREAM_NOT_FOUND) {
                self->last_h3_error_ = rv;
                return NGTCP2_ERR_CALLBACK_FAILURE;
            }
        }
        if ((stream_id & 0x03) == 0) {
            ngtcp2_conn_extend_max_streams_bidi(conn, 1);
        }
        return 0;
    };

    qcb.extend_max_local_streams_uni = [](ngtcp2_conn*, uint64_t, void* user_data) -> int {
        auto* self = static_cast<Http3Connection*>(user_data);
        self->setup_http3_streams();
        return 0;
    };

    qcb.handshake_completed = [](ngtcp2_conn*, void* user_data) -> int {
        auto* self = static_cast<Http3Connection*>(user_data);
        self->setup_http3_streams();
        return 0;
    };

    ngtcp2_settings qsettings{};
    ngtcp2_settings_default(&qsettings);
    qsettings.initial_ts = get_timestamp_ns();
    qsettings.log_printf = nullptr;
    qsettings.max_tx_udp_payload_size = 1452;

    ngtcp2_transport_params qparams{};
    ngtcp2_transport_params_default(&qparams);
    qparams.max_udp_payload_size = 1452;
    qparams.initial_max_streams_bidi = 65535;
    qparams.initial_max_streams_uni = 65535;
    qparams.initial_max_stream_data_bidi_remote = 10485760;
    qparams.initial_max_stream_data_bidi_local = 10485760;
    qparams.initial_max_stream_data_uni = 10485760;
    qparams.initial_max_data = 104857600;
    qparams.max_idle_timeout = 30 * NGTCP2_SECONDS;
    qparams.active_connection_id_limit = 8;

    // RFC 9000: Set original_dcid to the DCID from client's Initial packet
    qparams.original_dcid_present = 1;
    ngtcp2_cid_init(&qparams.original_dcid, dcid, dcidlen);

    version_ = version;
    ngtcp2_cid_init(&client_dcid_, dcid, dcidlen);
    ngtcp2_cid_init(&client_scid_, scid, scidlen);

    // Generate local server SCID
    uint8_t local_scid[16];
    RAND_bytes(local_scid, sizeof(local_scid));
    scids_.emplace_back(reinterpret_cast<const char*>(local_scid), sizeof(local_scid));

    ngtcp2_cid qdcid, qscid;
    ngtcp2_cid_init(&qdcid, scid, scidlen); // Remote peer's SCID
    ngtcp2_cid_init(&qscid, local_scid, sizeof(local_scid)); // Local server's SCID

    local_addr_len_ = sizeof(sockaddr_storage);
    if (udp_fd_ < 0 || getsockname(udp_fd_, reinterpret_cast<sockaddr*>(&local_addr_), &local_addr_len_) != 0) {
        auto* sin = reinterpret_cast<sockaddr_in*>(&local_addr_);
        sin->sin_family = AF_INET;
        sin->sin_port = htons(443);
        sin->sin_addr.s_addr = htonl(INADDR_ANY);
        local_addr_len_ = sizeof(sockaddr_in);
    }
    if (remote_addr_len_ == 0 || remote_addr_len_ > sizeof(sockaddr_in6)) {
        auto* sin = reinterpret_cast<sockaddr_in*>(&remote_addr_);
        sin->sin_family = AF_INET;
        sin->sin_port = htons(12345);
        sin->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        remote_addr_len_ = sizeof(sockaddr_in);
    }

    ngtcp2_path path{};
    path.local.addr = const_cast<sockaddr*>(reinterpret_cast<const sockaddr*>(&local_addr_));
    path.local.addrlen = local_addr_len_;
    path.remote.addr = const_cast<sockaddr*>(reinterpret_cast<const sockaddr*>(&remote_addr_));
    path.remote.addrlen = remote_addr_len_;

    rv = ngtcp2_conn_server_new(&qconn_, &qdcid, &qscid, &path, version,
                                &qcb, &qsettings, &qparams, nullptr, this);
    if (rv != 0) return false;

    rv = ngtcp2_crypto_ossl_ctx_new(&ossl_ctx_, ssl_);
    if (rv != 0) return false;

    ngtcp2_conn_set_tls_native_handle(qconn_, ossl_ctx_);
    return true;
}

void Http3Stream::recycle(int64_t id) noexcept {
    cleanup_mmap();
    stream_id = id;
    req.reset();
    req.set_version(HttpVersion::Http3);
    res.reset();
    path_storage.clear();
    query_storage.clear();
    header_storage.clear();
    inline_arena_used = 0;
    body_accum.clear();
    body_offset = 0;
    headers_total_size = 0;
    error_status = StatusCode::Ok;
    request_complete = false;
    response_submitted = false;
    headers_received = false;
    seen_method = false;
    seen_path = false;
    seen_scheme = false;
    seen_authority = false;
    seen_regular_headers = false;
    sse_buf.clear();
    sse_offset = 0;
    is_sse = false;
    sse_eof = false;
    file_data = nullptr;
    file_size = 0;
    file_offset = 0;
    is_file = false;
    file_eof = false;
}

Http3Stream* Http3Connection::get_or_create_stream(int64_t stream_id) {
    auto it = streams_.find(stream_id);
    if (it == streams_.end()) {
        std::unique_ptr<Http3Stream> stream;
        if (!stream_pool_.empty()) {
            stream = std::move(stream_pool_.back());
            stream_pool_.pop_back();
            stream->recycle(stream_id);
        } else {
            stream = std::make_unique<Http3Stream>();
            stream->stream_id = stream_id;
            stream->req.set_version(HttpVersion::Http3);
        }
        auto* ptr = stream.get();
        streams_.emplace(stream_id, std::move(stream));
        return ptr;
    }
    return it->second.get();
}

int Http3Connection::on_stream_header(int64_t stream_id, int32_t, nghttp3_rcbuf* name, nghttp3_rcbuf* value, uint8_t) {
    auto* stream = get_or_create_stream(stream_id);

    auto name_buf = nghttp3_rcbuf_get_buf(name);
    auto val_buf = nghttp3_rcbuf_get_buf(value);

    std::string_view n(reinterpret_cast<const char*>(name_buf.base), name_buf.len);
    std::string_view v(reinterpret_cast<const char*>(val_buf.base), val_buf.len);

    // RFC 9114 §4.2: Connection-specific fields MUST NOT be present
    if (is_prohibited_header(n)) {
        return NGHTTP3_ERR_MALFORMED_HTTP_HEADER;
    }
    if (n.size() == 2 && strncasecmp(n.data(), "te", 2) == 0 && v != "trailers") {
        return NGHTTP3_ERR_MALFORMED_HTTP_HEADER;
    }

    stream->headers_total_size += name_buf.len + val_buf.len;
    if ((stream->headers_total_size > config_.limits.max_headers_size ||
         stream->req.headers().size() >= config_.limits.max_header_count) &&
        stream->error_status == StatusCode::Ok) {
        stream->error_status = StatusCode::RequestHeaderFieldsTooLarge;
    }

    stream->headers_received = true;
    if (stream->seen_regular_headers && n.starts_with(':')) {
        return NGHTTP3_ERR_MALFORMED_HTTP_HEADER;
    }

    if (!core::simd::SimdString::validate_h2_h3_header_value(v)) {
        return NGHTTP3_ERR_MALFORMED_HTTP_HEADER;
    }

    if (n == ":method") {
        if (stream->seen_method) return NGHTTP3_ERR_MALFORMED_HTTP_HEADER;
        stream->seen_method = true;
        stream->req.set_method(string_to_method(v));
    } else if (n == ":path") {
        if (stream->seen_path) return NGHTTP3_ERR_MALFORMED_HTTP_HEADER;
        stream->seen_path = true;
        std::string_view p, q;
        if (!parse_path_header(v, stream->req.method(), p, q, stream->error_status, config_.limits.max_uri_length)) {
            return NGHTTP3_ERR_MALFORMED_HTTP_HEADER;
        }
        stream->path_storage.assign(p.data(), p.size());
        stream->query_storage.assign(q.data(), q.size());
        stream->req.set_path(stream->path_storage);
        stream->req.set_query(stream->query_storage);
    } else if (n == ":scheme") {
        if (stream->seen_scheme) return NGHTTP3_ERR_MALFORMED_HTTP_HEADER;
        stream->seen_scheme = true;
    } else if (n == ":authority") {
        if (stream->seen_authority) return NGHTTP3_ERR_MALFORMED_HTTP_HEADER;
        stream->seen_authority = true;
        if (v.find('@') != std::string_view::npos) {
            return NGHTTP3_ERR_MALFORMED_HTTP_HEADER;
        }
        stream->add_header("Host", v);
    } else if (n.starts_with(':')) {
        return NGHTTP3_ERR_MALFORMED_HTTP_HEADER;
    } else {
        stream->seen_regular_headers = true;
        if (!validate_request_header(n, v, stream->error_status, config_.limits.max_body_size)) {
            return NGHTTP3_ERR_MALFORMED_HTTP_HEADER; // RFC 9114 §4.2 malformed content-length -> H3_MESSAGE_ERROR
        }
        stream->add_header(n, v);
    }

    return 0;
}

int Http3Connection::on_stream_trailer(int64_t stream_id, int32_t, nghttp3_rcbuf* name, nghttp3_rcbuf* value, uint8_t) {
    auto* stream = get_or_create_stream(stream_id);

    auto name_buf = nghttp3_rcbuf_get_buf(name);
    auto val_buf = nghttp3_rcbuf_get_buf(value);

    std::string_view n(reinterpret_cast<const char*>(name_buf.base), name_buf.len);
    std::string_view v(reinterpret_cast<const char*>(val_buf.base), val_buf.len);

    // RFC 9114 §4.3: Pseudo-headers are not permitted in trailers
    if (n.starts_with(':')) {
        return NGHTTP3_ERR_MALFORMED_HTTP_HEADER;
    }

    // RFC 9114 §4.3: Prohibited and framing headers are not permitted in trailers
    if (is_prohibited_header(n) || core::simd::SimdString::iequals(n, "content-length") || core::simd::SimdString::iequals(n, "host")) {
        return NGHTTP3_ERR_MALFORMED_HTTP_HEADER;
    }

    stream->add_header(n, v);
    return 0;
}

int Http3Connection::on_stream_end(int64_t stream_id) {
    auto* stream = get_or_create_stream(stream_id);
    stream->request_complete = true;
    pending_dispatch_.push_back(stream_id);
    return 0;
}

int Http3Connection::on_stream_data(int64_t stream_id, const uint8_t* data, size_t datalen) {
    auto* stream = get_or_create_stream(stream_id);
    if (!stream->headers_received) {
        return NGHTTP3_ERR_H3_FRAME_UNEXPECTED;
    }
    if (stream->body_accum.size() + datalen > config_.limits.max_body_size) {
        if (stream->error_status == StatusCode::Ok) {
            stream->error_status = StatusCode::PayloadTooLarge;
        }
        return 0;
    }
    stream->body_accum.append(reinterpret_cast<const char*>(data), datalen);
    return 0;
}

int Http3Connection::on_stream_close(int64_t stream_id, uint64_t) {
    auto it = streams_.find(stream_id);
    if (it != streams_.end()) {
        if (stream_pool_.size() < 256) {
            it->second->cleanup_mmap();
            stream_pool_.push_back(std::move(it->second));
        }
        streams_.erase(it);
    }
    return 0;
}

void Http3Connection::on_stream_reset() {
    ++rst_count_;
    if (rst_count_ > rst_burst_limit_) {
        closed_ = true;
    }
}

nghttp3_ssize Http3Connection::on_stream_read(int64_t stream_id, uint32_t* pflags, nghttp3_vec* vec, size_t veccnt) {
    if (veccnt == 0) return 0;

    auto it = streams_.find(stream_id);
    if (it == streams_.end()) return NGHTTP3_ERR_CALLBACK_FAILURE;

    auto* stream = it->second.get();

    // SSE streaming path: serve from buffered frames
    if (stream->is_sse) {
        size_t available = (stream->sse_offset < stream->sse_buf.size())
                               ? (stream->sse_buf.size() - stream->sse_offset)
                               : 0;
        if (available == 0) {
            if (stream->sse_eof) {
                *pflags |= NGHTTP3_DATA_FLAG_EOF;
                return 0;
            }
            return NGHTTP3_ERR_WOULDBLOCK;  // resumed by push_sse_frame
        }
        vec[0].base = reinterpret_cast<uint8_t*>(stream->sse_buf.data() + stream->sse_offset);
        vec[0].len  = available;
        stream->sse_offset += available;
        if (stream->sse_offset >= stream->sse_buf.size() && stream->sse_eof) {
            *pflags |= NGHTTP3_DATA_FLAG_EOF;
        }
        return 1;
    }

    // File streaming path: serve directly from mmap memory
    if (stream->is_file) {
        if (stream->req.method() == Method::HEAD || stream->file_size == 0) {
            *pflags |= NGHTTP3_DATA_FLAG_EOF;
            return 0;
        }

        size_t available = (stream->file_offset < stream->file_size)
                               ? (stream->file_size - stream->file_offset)
                               : 0;
        if (available == 0) {
            *pflags |= NGHTTP3_DATA_FLAG_EOF;
            return 0;
        }

        vec[0].base = const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>(stream->file_data + stream->file_offset));
        vec[0].len  = available;
        stream->file_offset += available;
        if (stream->file_offset >= stream->file_size) {
            *pflags |= NGHTTP3_DATA_FLAG_EOF;
        }
        return 1;
    }

    // Normal (non-SSE) path
    if (stream->req.method() == Method::HEAD) {
        *pflags |= NGHTTP3_DATA_FLAG_EOF;
        return 0;
    }

    std::string_view body = stream->res.body();
    size_t available = (stream->body_offset < body.size()) ? (body.size() - stream->body_offset) : 0;

    vec[0].base = const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>(body.data() + stream->body_offset));
    vec[0].len = available;
    stream->body_offset += available;

    if (stream->body_offset >= body.size()) {
        *pflags |= NGHTTP3_DATA_FLAG_EOF;
    }

    return 1;
}

void Http3Connection::submit_sse_headers(Http3Stream* stream) {
    // Like submit_response but no content-length and no EOF immediately.
    char status_buf[16];
    auto [p_status, _s] = std::to_chars(status_buf, status_buf + sizeof(status_buf),
                                         static_cast<uint16_t>(stream->res.status()));
    size_t status_len = static_cast<size_t>(p_status - status_buf);

    std::array<nghttp3_nv, 16> nva_stack;
    std::vector<nghttp3_nv> nva_heap;
    nghttp3_nv* nva_ptr = nva_stack.data();
    size_t nva_count = 0;

    auto push_nv = [&](const uint8_t* name, size_t namelen, const uint8_t* val, size_t vallen) {
        nghttp3_nv nv{
            .name = const_cast<uint8_t*>(name),
            .value = const_cast<uint8_t*>(val),
            .namelen = namelen,
            .valuelen = vallen,
            .flags = NGHTTP3_NV_FLAG_NONE
        };
        if (nva_count < nva_stack.size() && nva_heap.empty()) {
            nva_stack[nva_count++] = nv;
        } else {
            if (nva_heap.empty()) {
                nva_heap.reserve(16 + stream->res.headers().size());
                for (size_t i = 0; i < nva_count; ++i) nva_heap.push_back(nva_stack[i]);
            }
            nva_heap.push_back(nv);
            nva_count = nva_heap.size();
            nva_ptr = nva_heap.data();
        }
    };

    push_nv(reinterpret_cast<const uint8_t*>(":status"), 7,
            reinterpret_cast<const uint8_t*>(status_buf), status_len);

    if (!stream->res.headers().contains("date") && static_cast<uint16_t>(stream->res.status()) >= 200) {
        auto d = get_http_date();
        push_nv(reinterpret_cast<const uint8_t*>("date"), 4,
                reinterpret_cast<const uint8_t*>(d.data()), d.size());
    }

    std::vector<std::string> lower_names;
    for (const auto& h : stream->res.headers()) {
        if (is_prohibited_header(h.name)) continue;
        if (is_all_lower_ascii(h.name)) {
            push_nv(reinterpret_cast<const uint8_t*>(h.name.data()), h.name.size(),
                    reinterpret_cast<const uint8_t*>(h.value.data()), h.value.size());
        } else {
            if (lower_names.capacity() == 0) {
                lower_names.reserve(stream->res.headers().size());
            }
            lower_names.push_back(to_lower_ascii(h.name));
            const auto& ln = lower_names.back();
            push_nv(reinterpret_cast<const uint8_t*>(ln.data()), ln.size(),
                    reinterpret_cast<const uint8_t*>(h.value.data()), h.value.size());
        }
    }

    nghttp3_data_reader dr{};
    dr.read_data = h3_read_data;

    nghttp3_conn_submit_response(h3conn_, stream->stream_id, nva_ptr, nva_count, &dr);
    stream->response_submitted = true;
}

void Http3Connection::push_sse_frame(Http3Stream* stream, std::string frame) {
    if (!stream->response_submitted) {
        stream->is_sse = true;
        submit_sse_headers(stream);
    }
    if (stream->sse_offset >= stream->sse_buf.size()) {
        stream->sse_buf.clear();
        stream->sse_offset = 0;
    }
    stream->sse_buf.append(frame);
    nghttp3_conn_resume_stream(h3conn_, stream->stream_id);
    flush_outbound();
}

void Http3Connection::submit_response(Http3Stream* stream) {
    char status_buf[16];
    auto [p_status, _s] = std::to_chars(status_buf, status_buf + sizeof(status_buf), static_cast<uint16_t>(stream->res.status()));
    size_t status_len = static_cast<size_t>(p_status - status_buf);

    char cl_buf[32];
    size_t content_len = stream->res.has_file() ? stream->res.file_size() : stream->res.body().size();
    auto [p_cl, _c] = std::to_chars(cl_buf, cl_buf + sizeof(cl_buf), content_len);
    size_t cl_len = static_cast<size_t>(p_cl - cl_buf);

    std::array<nghttp3_nv, 16> nva_stack;
    std::vector<nghttp3_nv> nva_heap;
    nghttp3_nv* nva_ptr = nva_stack.data();
    size_t nva_count = 0;

    auto push_nv = [&](const uint8_t* name, size_t namelen, const uint8_t* val, size_t vallen) {
        nghttp3_nv nv{
            .name = const_cast<uint8_t*>(name),
            .value = const_cast<uint8_t*>(val),
            .namelen = namelen,
            .valuelen = vallen,
            .flags = NGHTTP3_NV_FLAG_NONE
        };
        if (nva_count < nva_stack.size() && nva_heap.empty()) {
            nva_stack[nva_count++] = nv;
        } else {
            if (nva_heap.empty()) {
                nva_heap.reserve(16 + stream->res.headers().size());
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
            reinterpret_cast<const uint8_t*>(status_buf), status_len);

    if (!should_suppress_content_length(stream->res.status()) && !stream->res.headers().contains("content-length")) {
        push_nv(reinterpret_cast<const uint8_t*>("content-length"), 14,
                reinterpret_cast<const uint8_t*>(cl_buf), cl_len);
    }

    if (!stream->res.headers().contains("date") && static_cast<uint16_t>(stream->res.status()) >= 200) {
        auto d = get_http_date();
        push_nv(reinterpret_cast<const uint8_t*>("date"), 4,
                reinterpret_cast<const uint8_t*>(d.data()), d.size());
    }

    std::vector<std::string> lower_names;

    for (const auto& h : stream->res.headers()) {
        if (is_prohibited_header(h.name)) {
            continue;
        }
        if (is_all_lower_ascii(h.name)) {
            push_nv(reinterpret_cast<const uint8_t*>(h.name.data()), h.name.size(),
                    reinterpret_cast<const uint8_t*>(h.value.data()), h.value.size());
        } else {
            if (lower_names.capacity() == 0) {
                lower_names.reserve(stream->res.headers().size());
            }
            lower_names.push_back(to_lower_ascii(h.name));
            const auto& ln = lower_names.back();
            push_nv(reinterpret_cast<const uint8_t*>(ln.data()), ln.size(),
                    reinterpret_cast<const uint8_t*>(h.value.data()), h.value.size());
        }
    }

    nghttp3_data_reader dr{};
    dr.read_data = h3_read_data;

    nghttp3_conn_submit_response(h3conn_, stream->stream_id, nva_ptr, nva_count, &dr);
    stream->response_submitted = true;
}

core::Task<void> Http3Connection::dispatch_pending_requests() {
    if (pending_dispatch_.empty()) co_return;

    // Local (the loop can suspend and dispatch be re-entered); capacity is handed back after.
    std::vector<int64_t> ready;
    ready.swap(pending_dispatch_);
    if (dispatch_scratch_.capacity() > 0 && pending_dispatch_.capacity() == 0) {
        pending_dispatch_.swap(dispatch_scratch_);
    }

    for (int64_t sid : ready) {
        auto it = streams_.find(sid);
        if (it == streams_.end()) continue;
        auto* stream = it->second.get();
        if (stream->response_submitted) continue;

        if (stream->error_status != StatusCode::Ok) {
            stream->res.status(stream->error_status).text(status_phrase(stream->error_status));
            submit_response(stream);
            continue;
        }

        if (!stream->body_accum.empty()) {
            stream->req.set_body(stream->body_accum);
        }

        Context ctx(stream->req, stream->res, services_);
        if (router_.dispatch_sync(stream->req, stream->res, services_, ctx)) [[likely]] {
            // Handled synchronously inline with 0 coroutines
        } else {
            struct H3SseContext {
                Http3Connection* conn;
                Http3Stream* stream;
            } h3_sse_ctx{this, stream};

            SseProvider sse_provider{
                .user_data = &h3_sse_ctx,
                .build = [](void* ud) -> SseWriteFn {
                    auto* c = static_cast<H3SseContext*>(ud);
                    return [conn = c->conn, stream = c->stream](std::string frame) -> core::Task<void> {
                        conn->push_sse_frame(stream, std::move(frame));
                        co_return;
                    };
                }
            };

            co_await router_.dispatch(stream->req, stream->res, services_, nullptr, sse_provider);
        }

        if (stream->res.is_sse()) {
            if (!stream->response_submitted) {
                stream->is_sse = true;
                submit_sse_headers(stream);
            }
            stream->sse_eof = true;   // handler done; next on_stream_read -> EOF
            nghttp3_conn_resume_stream(h3conn_, stream->stream_id);
            flush_outbound();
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

void Http3Connection::setup_file_response(Http3Stream* stream) {
    stream->is_file = true;
    size_t fsize = stream->res.file_size();
    stream->file_size = fsize;
    stream->file_offset = 0;

    if (stream->req.method() == Method::HEAD || fsize == 0) {
        stream->file_eof = true;
        submit_response(stream);
        nghttp3_conn_resume_stream(h3conn_, stream->stream_id);
        flush_outbound();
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
            nghttp3_conn_resume_stream(h3conn_, stream->stream_id);
            flush_outbound();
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
            nghttp3_conn_resume_stream(h3conn_, stream->stream_id);
            flush_outbound();
            return;
        }
    }

    stream->res.status(StatusCode::NotFound).text("Not Found");
    stream->is_file = false;
    submit_response(stream);
    nghttp3_conn_resume_stream(h3conn_, stream->stream_id);
    flush_outbound();
}

uint64_t Http3Connection::get_expiry() const noexcept {
    if (!qconn_) return UINT64_MAX;
    return ngtcp2_conn_get_expiry(qconn_);
}

bool Http3Connection::handle_expiry() {
    if (!qconn_ || closed_) return false;
    uint64_t now = get_timestamp_ns();
    int rv = ngtcp2_conn_handle_expiry(qconn_, now);
    if (rv != 0) {
        closed_ = true;
        return false;
    }
    return flush_outbound();
}

void Http3Connection::shutdown() {
    if (h3conn_ && http3_streams_setup_) {
        nghttp3_conn_submit_shutdown_notice(h3conn_);
    }
}

bool Http3Connection::flush_outbound() {
    if (!qconn_) return false;
    if (ngtcp2_conn_get_negotiated_version(qconn_) == 0) {
        return true;
    }

    size_t max_payload = ngtcp2_conn_get_max_tx_udp_payload_size(qconn_);
    if (max_payload == 0 || max_payload > 1500) {
        max_payload = 1452;
    }

    ngtcp2_path_storage ps;
    ngtcp2_path_storage_init(&ps, reinterpret_cast<const ngtcp2_sockaddr*>(&local_addr_), local_addr_len_,
                             reinterpret_cast<const ngtcp2_sockaddr*>(&remote_addr_), remote_addr_len_, nullptr);

    constexpr size_t BATCH_SIZE = 64;
    struct FlushBuffers {
        alignas(64) uint8_t packet_bufs[BATCH_SIZE][1500];
        iovec iovs[BATCH_SIZE];
        mmsghdr msgs[BATCH_SIZE];
        char cmsg_bufs[BATCH_SIZE][CMSG_SPACE(sizeof(uint16_t))];
    };
    static thread_local FlushBuffers fb;
    static std::atomic<bool> gso_supported{true};
    size_t batch_count = 0;

    auto flush_batch = [&]() -> bool {
        if (batch_count == 0) return true;

        bool use_gso = gso_supported.load(std::memory_order_relaxed);
        size_t num_msgs = 0;

        for (size_t i = 0; i < batch_count; ) {
            size_t seg_size = fb.iovs[i].iov_len;
            size_t j = i + 1;
            size_t total_bytes = seg_size;

            if (use_gso && seg_size > 0) {
                while (j < batch_count && (j - i) < 64 && fb.iovs[j - 1].iov_len == seg_size &&
                       fb.iovs[j].iov_len <= seg_size && (total_bytes + fb.iovs[j].iov_len) <= 65000) {
                    total_bytes += fb.iovs[j].iov_len;
                    j++;
                }
            }

            size_t run_len = j - i;
            mmsghdr& m = fb.msgs[num_msgs];
            m.msg_hdr.msg_name = const_cast<sockaddr*>(reinterpret_cast<const sockaddr*>(&remote_addr_));
            m.msg_hdr.msg_namelen = remote_addr_len_;
            m.msg_hdr.msg_iov = &fb.iovs[i];
            m.msg_hdr.msg_iovlen = run_len;
            m.msg_hdr.msg_flags = 0;

            if (use_gso && run_len > 1) {
                m.msg_hdr.msg_control = fb.cmsg_bufs[num_msgs];
                m.msg_hdr.msg_controllen = CMSG_SPACE(sizeof(uint16_t));
                auto* cm = CMSG_FIRSTHDR(&m.msg_hdr);
                cm->cmsg_level = SOL_UDP;
                cm->cmsg_type = UDP_SEGMENT;
                cm->cmsg_len = CMSG_LEN(sizeof(uint16_t));
                *reinterpret_cast<uint16_t*>(CMSG_DATA(cm)) = static_cast<uint16_t>(seg_size);
            } else {
                m.msg_hdr.msg_control = nullptr;
                m.msg_hdr.msg_controllen = 0;
            }

            num_msgs++;
            i = j;
        }

        int sent = ::sendmmsg(udp_fd_, fb.msgs, static_cast<unsigned int>(num_msgs), 0);
        if (sent < 0) {
            if (errno == EINVAL && use_gso) {
                gso_supported.store(false, std::memory_order_relaxed);
                for (size_t k = 0; k < batch_count; ++k) {
                    fb.msgs[k].msg_hdr.msg_name = const_cast<sockaddr*>(reinterpret_cast<const sockaddr*>(&remote_addr_));
                    fb.msgs[k].msg_hdr.msg_namelen = remote_addr_len_;
                    fb.msgs[k].msg_hdr.msg_iov = &fb.iovs[k];
                    fb.msgs[k].msg_hdr.msg_iovlen = 1;
                    fb.msgs[k].msg_hdr.msg_control = nullptr;
                    fb.msgs[k].msg_hdr.msg_controllen = 0;
                    fb.msgs[k].msg_hdr.msg_flags = 0;
                }
                sent = ::sendmmsg(udp_fd_, fb.msgs, static_cast<unsigned int>(batch_count), 0);
            }
            if (sent < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    batch_count = 0;
                    return true;
                }
                batch_count = 0;
                return false;
            }
        }
        batch_count = 0;
        return true;
    };

    const uint64_t now_ts = get_timestamp_ns();
    bool write_more = false;

    while (true) {
        int64_t stream_id = -1;
        int fin = 0;
        nghttp3_vec vec[16];
        nghttp3_ssize veccnt = 0;

        if (h3conn_ && ngtcp2_conn_get_handshake_completed(qconn_)) {
            veccnt = nghttp3_conn_writev_stream(h3conn_, &stream_id, &fin, vec, 16);
            if (veccnt < 0) {
                closed_ = true;
                return false;
            }
        }

        if (stream_id < 0 && !write_more) {
            ngtcp2_ssize pdatalen = 0;
            ngtcp2_pkt_info pi{};
            uint8_t* cur_buf = fb.packet_bufs[batch_count];
            ngtcp2_ssize nwrite = ngtcp2_conn_writev_stream(
                qconn_, &ps.path, &pi, cur_buf, max_payload, &pdatalen,
                NGTCP2_WRITE_STREAM_FLAG_NONE, -1, nullptr, 0, now_ts);
            if (nwrite > 0) {
                fb.iovs[batch_count].iov_base = cur_buf;
                fb.iovs[batch_count].iov_len = static_cast<size_t>(nwrite);
                batch_count++;
                if (batch_count == BATCH_SIZE) {
                    if (!flush_batch()) return false;
                }
            }
            break;
        }

        uint8_t* cur_buf = fb.packet_bufs[batch_count];
        ngtcp2_pkt_info pi{};
        ngtcp2_ssize pdatalen = 0;

        uint32_t flags = NGTCP2_WRITE_STREAM_FLAG_MORE;
        if (fin) {
            flags |= NGTCP2_WRITE_STREAM_FLAG_FIN;
        }

        ngtcp2_ssize nwrite = 0;

        if (stream_id >= 0) {
            nwrite = ngtcp2_conn_writev_stream(
                qconn_, &ps.path, &pi, cur_buf, max_payload, &pdatalen,
                flags, stream_id, reinterpret_cast<const ngtcp2_vec*>(vec), static_cast<size_t>(veccnt), now_ts);
        } else {
            nwrite = ngtcp2_conn_writev_stream(
                qconn_, &ps.path, &pi, cur_buf, max_payload, &pdatalen,
                NGTCP2_WRITE_STREAM_FLAG_NONE, -1, nullptr, 0, now_ts);
        }

        if (nwrite == NGTCP2_ERR_WRITE_MORE) {
            if (h3conn_ && stream_id >= 0 && pdatalen >= 0) {
                int rv = nghttp3_conn_add_write_offset(h3conn_, stream_id, static_cast<size_t>(pdatalen));
                if (rv != 0) {
                    closed_ = true;
                    return false;
                }
            }
            write_more = true;
            continue;
        }

        if (nwrite <= 0) {
            break;
        }

        if (h3conn_ && stream_id >= 0 && pdatalen >= 0) {
            int rv = nghttp3_conn_add_write_offset(h3conn_, stream_id, static_cast<size_t>(pdatalen));
            if (rv != 0) {
                closed_ = true;
                return false;
            }
        }

        fb.iovs[batch_count].iov_base = cur_buf;
        fb.iovs[batch_count].iov_len = static_cast<size_t>(nwrite);
        batch_count++;
        write_more = false;

        if (batch_count == BATCH_SIZE) {
            if (!flush_batch()) return false;
        }
    }

    if (batch_count > 0) {
        if (!flush_batch()) return false;
    }

    return true;
}

core::Task<bool> Http3Connection::feed_datagram(std::span<const uint8_t> pkt,
                                                const sockaddr_storage& from_addr,
                                                socklen_t from_len,
                                                bool flush) {
    if (!qconn_) co_return false;

    remote_addr_ = from_addr;
    remote_addr_len_ = from_len;

    ngtcp2_path path{};
    path.local.addr = const_cast<sockaddr*>(reinterpret_cast<const sockaddr*>(&local_addr_));
    path.local.addrlen = local_addr_len_;
    path.remote.addr = const_cast<sockaddr*>(reinterpret_cast<const sockaddr*>(&remote_addr_));
    path.remote.addrlen = remote_addr_len_;

    ngtcp2_pkt_info pi{};
    int rv = ngtcp2_conn_read_pkt(qconn_, &path, &pi, pkt.data(), pkt.size(), get_timestamp_ns());
    if (rv == NGTCP2_ERR_DRAINING) {
        closed_ = true;
        co_return true;
    }
    if (rv != 0) {
        if (rv != NGTCP2_ERR_CLOSING) {
            ngtcp2_ccerr ccerr;
            ngtcp2_ccerr_default(&ccerr);
            if (rv == NGTCP2_ERR_CRYPTO || rv == NGTCP2_ERR_DROP_CONN ||
                (rv == NGTCP2_ERR_REQUIRED_TRANSPORT_PARAM && client_hello_missing_tp_)) {
                uint8_t alert = ngtcp2_conn_get_tls_alert2(qconn_);
                if (alert == 0 || (rv == NGTCP2_ERR_REQUIRED_TRANSPORT_PARAM && client_hello_missing_tp_)) {
                    alert = 109; // missing_extension per RFC 9001 §8.2
                }
                ngtcp2_ccerr_set_tls_alert(&ccerr, alert, nullptr, 0);
            } else if (last_h3_error_ < 0) {
                uint64_t app_err = nghttp3_err_infer_quic_app_error_code(last_h3_error_);
                ngtcp2_ccerr_set_application_error(&ccerr, app_err, nullptr, 0);
            } else {
                ngtcp2_ccerr_set_liberr(&ccerr, rv, nullptr, 0);
            }

            size_t max_payload = ngtcp2_conn_get_max_tx_udp_payload_size(qconn_);
            if (max_payload == 0 || max_payload > 1500) max_payload = 1452;
            uint8_t out[1500];
            ngtcp2_ssize nwrite = 0;
            if (ngtcp2_conn_get_negotiated_version(qconn_) != 0 && rv != NGTCP2_ERR_DROP_CONN) {
                ngtcp2_pkt_info close_pi{};
                nwrite = ngtcp2_conn_write_connection_close(
                    qconn_, &path, &close_pi, out, max_payload, &ccerr, get_timestamp_ns());
            }
            if (nwrite <= 0 && version_ != 0) {
                nwrite = ngtcp2_crypto_write_connection_close(
                    out, sizeof(out), version_, &client_scid_, &client_dcid_, ccerr.error_code, nullptr, 0);
            }
            if (nwrite > 0 && udp_fd_ != core::INVALID_OS_SOCKET) {
                sendto(udp_fd_, reinterpret_cast<const char*>(out), static_cast<int>(nwrite), 0,
                       reinterpret_cast<const sockaddr*>(&remote_addr_), remote_addr_len_);
            }
        }
        closed_ = true;
        co_return false;
    }

    if (is_closed()) {
        co_return flush ? flush_outbound() : true;
    }

    co_await dispatch_pending_requests();
    co_return flush ? flush_outbound() : true;
}

bool Http3Connection::is_closed() const noexcept {
    return closed_ || (qconn_ && (ngtcp2_conn_in_closing_period2(qconn_) || ngtcp2_conn_in_draining_period2(qconn_)));
}

} // namespace aegon::http::v3
