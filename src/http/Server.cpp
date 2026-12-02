#include "http/Server.h"
#include "net/tcp/TcpListener.h"
#include "net/SocketOptions.h"
#include "http/v1/FastH1Conn.h"
#include "http/v1/Http1Connection.h"
#include "http/v2/FastH2Conn.h"
#include "http/v2/Http2Connection.h"
#include "http/v2/Http2Frame.h"
#include "http/websocket/WebSocketConnection.h"
#include "net/tls/TlsContext.h"
#include "net/tls/Tls13RecordCrypto.h"
#include "net/tls/TlsStream.h"
#include "http/v3/Http3Server.h"
#include "core/OsSocket.h"
#include "log/Logger.h"
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <stdexcept>
#include <iostream>
#include <algorithm>
#include <cerrno>
#include <csignal>

namespace aegon::http {

namespace {
inline thread_local std::vector<std::unique_ptr<v1::Http1Connection>> tls_http1_pool;
constexpr size_t MAX_HTTP1_POOL_CAPACITY = 1024;

constexpr unsigned char ALPN_WIRE_H2_H1[] = "\x02h2\x08http/1.1";
constexpr unsigned char ALPN_WIRE_H2[]    = "\x02h2";
constexpr unsigned char ALPN_WIRE_H1[]    = "\x08http/1.1";

constexpr net::tls::AlpnWireView ALPN_VIEW_H2_H1{ALPN_WIRE_H2_H1, sizeof(ALPN_WIRE_H2_H1) - 1};
constexpr net::tls::AlpnWireView ALPN_VIEW_H2{ALPN_WIRE_H2, sizeof(ALPN_WIRE_H2) - 1};
constexpr net::tls::AlpnWireView ALPN_VIEW_H1{ALPN_WIRE_H1, sizeof(ALPN_WIRE_H1) - 1};

const net::tls::AlpnWireView* alpn_for_protocols(Protocol p) noexcept {
    const bool h1 = has_protocol(p, Protocol::H1Tls);
    const bool h2 = has_protocol(p, Protocol::H2);
    if (h1 && h2) return &ALPN_VIEW_H2_H1;
    if (h2) return &ALPN_VIEW_H2;
    return &ALPN_VIEW_H1;
}

std::string format_protocols(Protocol p) {
    std::string out;
    auto add = [&](Protocol flag, std::string_view name) {
        if (has_protocol(p, flag)) {
            if (!out.empty()) out.push_back('|');
            out.append(name);
        }
    };
    add(Protocol::H1, "h1");
    add(Protocol::H1Tls, "h1tls");
    add(Protocol::H2c, "h2c");
    add(Protocol::H2, "h2");
    add(Protocol::H3, "h3");
    return out.empty() ? "none" : out;
}

void validate_listeners_for_run(const std::vector<Server::ListenerConfig>& listeners,
                                bool tls_enabled, const void* tls_ctx) {
    if (listeners.empty()) {
        throw std::runtime_error("Server configuration error: no listeners configured");
    }
    for (const auto& l : listeners) {
        if (has_protocol(l.protocols, Protocol::H1Tls | Protocol::H2 | Protocol::H3) &&
            (!tls_enabled || !tls_ctx)) {
            throw std::runtime_error(
                "Server TLS configuration error: TLS/QUIC listener on port " +
                std::to_string(l.port) + " requires enable_tls()");
        }
    }
}
}

Server::Server() = default;
Server::Server(Router router) : router_(std::move(router)) {}
Server::~Server() = default;

Server::Server(Server&& other) noexcept
    : router_(std::move(other.router_)),
      host_(std::move(other.host_)),
      port_(other.port_),
      listeners_(std::move(other.listeners_)),
      services_(std::move(other.services_)),
      startup_hooks_(std::move(other.startup_hooks_)),
      shutdown_hooks_(std::move(other.shutdown_hooks_)),
      background_workers_(std::move(other.background_workers_)),
      running_(other.running_.load()),
      workers_(std::move(other.workers_)),
      config_(other.config_),
      tls_enabled_(other.tls_enabled_),
      tls_ctx_(std::move(other.tls_ctx_))
{
}

Server& Server::operator=(Server&& other) noexcept {
    if (this != &other) {
        router_ = std::move(other.router_);
        host_ = std::move(other.host_);
        port_ = other.port_;
        listeners_ = std::move(other.listeners_);
        services_ = std::move(other.services_);
        startup_hooks_ = std::move(other.startup_hooks_);
        shutdown_hooks_ = std::move(other.shutdown_hooks_);
        background_workers_ = std::move(other.background_workers_);
        running_.store(other.running_.load());
        workers_ = std::move(other.workers_);
        config_ = other.config_;
        tls_enabled_ = other.tls_enabled_;
        tls_ctx_ = std::move(other.tls_ctx_);
    }
    return *this;
}

Server& Server::listen(ListenerConfig cfg) {
    if (cfg.port == 0) {
        throw std::runtime_error("Server configuration error: port must be greater than 0 (1-65535)");
    }
    if (cfg.protocols == Protocol::None) {
        throw std::runtime_error("Server configuration error: listener must enable at least one protocol");
    }
    const bool has_plain_tcp = has_protocol(cfg.protocols, Protocol::H1 | Protocol::H2c);
    const bool has_tls_tcp   = has_protocol(cfg.protocols, Protocol::H1Tls | Protocol::H2);
    if (has_plain_tcp && has_tls_tcp) {
        throw std::runtime_error(
            "Server configuration error: cannot mix plaintext TCP (H1/H2c) and TLS TCP (H1Tls/H2) on the same port");
    }
    port_ = cfg.port;
    host_ = cfg.host;
    listeners_.push_back(std::move(cfg));
    return *this;
}

Server& Server::enable_tls(const std::string& cert_file, const std::string& key_file) {
    tls_ctx_ = std::make_unique<net::tls::TlsContext>();
    if (!cert_file.empty() && !key_file.empty()) {
        if (::access(cert_file.c_str(), R_OK) != 0) {
            throw std::runtime_error("Server TLS configuration error: certificate file does not exist or is unreadable: " + cert_file);
        }
        if (::access(key_file.c_str(), R_OK) != 0) {
            throw std::runtime_error("Server TLS configuration error: key file does not exist or is unreadable: " + key_file);
        }
        if (!tls_ctx_->load_cert_and_key(cert_file, key_file)) {
            throw std::runtime_error("Failed to load TLS certificate and key from files: " + cert_file);
        }
    } else {
        if (!tls_ctx_->generate_self_signed("localhost")) {
            throw std::runtime_error("Failed to generate in-memory self-signed TLS certificate");
        }
    }
    tls_enabled_ = true;
    return *this;
}

core::os_socket_t Server::create_listen_socket(uint16_t port, const std::string& host) {
    if (port == 0) {
        throw std::runtime_error("Server configuration error: port must be greater than 0 (1-65535)");
    }

    net::TcpListenConfig listen_cfg;
    listen_cfg.port = port;
    listen_cfg.host = host;
    listen_cfg.reuse_addr = true;
    listen_cfg.reuse_port = true;
    listen_cfg.tcp_nodelay = config_.tcp.nodelay;
    listen_cfg.tcp_keepalive = config_.tcp.keepalive;
    listen_cfg.keepidle = config_.tcp.keepidle;
    listen_cfg.keepintvl = config_.tcp.keepintvl;
    listen_cfg.keepcnt = config_.tcp.keepcnt;
    listen_cfg.backlog = 32768;

    auto listener = net::TcpListener::bind(port, host, listen_cfg);
    if (!listener) {
        throw std::runtime_error("Failed to bind and listen on " + host + ":" + std::to_string(port));
    }
    return listener->release();
}

core::Task<void> Server::run_h2_loop(core::EventLoop& loop, core::os_socket_t client_fd, v2::Http2Connection& h2,
                                     std::string initial_data,
                                     std::optional<core::MultishotRecvStream> existing_stream) {
    if (!initial_data.empty()) {
        bool ok = co_await h2.feed_data(initial_data.data(), initial_data.size());
        if (!ok) {
            (void)(co_await loop.engine().close(client_fd));
            co_return;
        }
    }

    auto stream = existing_stream.has_value()
        ? std::move(*existing_stream)
        : loop.engine().recv_multishot_stream(client_fd, loop.buffer_pool().bgid());
    while (running_ && !h2.is_closed() && h2.wants_read()) {
        auto recv_res = co_await stream.next();
        if (recv_res.bytes <= 0) {
            break;
        }

        auto buf_slice = loop.buffer_pool().get_buffer(recv_res.bid, recv_res.bytes);
        bool ok = co_await h2.feed_data(buf_slice.data(), buf_slice.size());
        loop.buffer_pool().return_buffer(recv_res.bid);

        if (!ok) {
            break;
        }
    }

    (void)(co_await loop.engine().close(client_fd));
}

core::Task<void> Server::handle_http2_connection(core::EventLoop& loop, core::os_socket_t client_fd, std::string initial_data,
                                                  std::optional<core::MultishotRecvStream> existing_stream) {
    v2::Http2Connection h2(loop, client_fd, router_, services_.get(), nullptr, config_);
    bool ok = co_await h2.init();
    if (!ok) {
        (void)(co_await loop.engine().close(client_fd));
        co_return;
    }

    co_await run_h2_loop(loop, client_fd, h2, std::move(initial_data), std::move(existing_stream));
}

core::Task<void> Server::handle_http2_upgrade(core::EventLoop& loop, core::os_socket_t client_fd, Request req, std::string http2_settings,
                                              std::string initial_data,
                                              std::optional<core::MultishotRecvStream> existing_stream) {
    v2::Http2Connection h2(loop, client_fd, router_, services_.get(), nullptr, config_);
    bool ok = co_await h2.init();
    if (!ok) {
        (void)(co_await loop.engine().close(client_fd));
        co_return;
    }

    ok = co_await h2.upgrade_request(std::move(req), http2_settings);
    if (!ok) {
        (void)(co_await loop.engine().close(client_fd));
        co_return;
    }

    co_await run_h2_loop(loop, client_fd, h2, std::move(initial_data), std::move(existing_stream));
}

core::Task<void> Server::handle_http2_upgrade_raw(core::EventLoop& loop, core::os_socket_t client_fd,
                                                  Request req, std::string raw_req, std::string http2_settings,
                                                  std::string initial_data) {
    (void)raw_req;
    co_await handle_http2_upgrade(loop, client_fd, std::move(req), std::move(http2_settings),
                                  std::move(initial_data), std::nullopt);
}

core::Task<void> Server::handle_tls_connection(core::EventLoop& loop, core::os_socket_t client_fd,
                                           Protocol protocols, std::string_view h1_alt_svc, std::string_view h2_alt_svc,
                                           v1::FastH1ConnList& fast_conns, v2::FastH2ConnList& fast_h2_conns) {
    net::tls::TlsStream tls_stream(loop, client_fd, tls_ctx_->native_handle());
    tls_stream.allow_ktls(config_.ktls);
    tls_stream.set_alpn_wire(alpn_for_protocols(protocols));
    bool ok = co_await tls_stream.handshake();
    if (!ok) {
        (void)(co_await loop.engine().close(client_fd));
        co_return;
    }

    std::string_view alpn = tls_stream.alpn();
    const bool allow_h1 = has_protocol(protocols, Protocol::H1Tls);
    const bool allow_h2 = has_protocol(protocols, Protocol::H2);

    if (alpn == "h2") {
        if (!allow_h2) {
            (void)(co_await loop.engine().close(client_fd));
            co_return;
        }
        if (loop.engine().supports_raw_multishot()) {
            std::string remaining_rx;
            if (auto fast_keys = tls_stream.try_extract_tls13_fast_keys(remaining_rx)) {
                auto* conn = v2::FastH2Conn::create_tls(loop, client_fd, router_, services_.get(), config_,
                                                        h2_alt_svc, std::move(fast_keys), fast_h2_conns);
                conn->start_tls(std::move(remaining_rx));
                co_return;
            }
        }
        v2::OutputSender sender = [&](std::span<const uint8_t> data) -> core::Task<int> {
            co_return co_await tls_stream.write_plaintext(data.data(), data.size());
        };

        v2::Http2Connection h2(loop, client_fd, router_, services_.get(), std::move(sender), config_);
        h2.set_direct_output(v2::DirectOutput{
            .write = [&](std::span<const uint8_t> data) { return tls_stream.write_now(data.data(), data.size()); },
            .pending = [&] { return tls_stream.has_pending_output(); },
            .drain = [&]() -> core::Task<bool> { co_return co_await tls_stream.drain(); },
        });
        if (!h2_alt_svc.empty()) {
            h2.set_alt_svc(std::string(h2_alt_svc));
        }
        ok = co_await h2.init();
        if (!ok) {
            (void)(co_await loop.engine().close(client_fd));
            co_return;
        }

        char read_buf[16384];
        while (running_ && !h2.is_closed() && h2.wants_read()) {
            int n = co_await tls_stream.read_plaintext(read_buf, sizeof(read_buf));
            if (n <= 0) break;

            ok = co_await h2.feed_data(read_buf, static_cast<size_t>(n));
            if (!ok) break;
        }
    } else if (alpn == "http/1.1" || alpn.empty()) {
        if (!allow_h1) {
            // Listener requires HTTP/2 (ALPN "h2") with no HTTP/1.1 fallback.
            (void)(co_await loop.engine().close(client_fd));
            co_return;
        }
        if (loop.engine().supports_raw_multishot()) {
            std::string remaining_rx;
            if (auto fast_keys = tls_stream.try_extract_tls13_fast_keys(remaining_rx)) {
                auto* conn = v1::FastH1Conn::create_tls(loop, client_fd, router_, services_.get(), config_,
                                                        h1_alt_svc, std::move(fast_keys), fast_conns);
                conn->start_tls(std::move(remaining_rx));
                co_return;
            }
        }
        std::unique_ptr<v1::Http1Connection> h1;
        if (!tls_http1_pool.empty()) {
            h1 = std::move(tls_http1_pool.back());
            tls_http1_pool.pop_back();
            h1->reset(loop, client_fd, router_, services_.get(), config_);
        } else {
            h1 = std::make_unique<v1::Http1Connection>(loop, client_fd, router_, services_.get(), config_);
        }
        co_await h1->run_tls(tls_stream, h1_alt_svc);
        h1->cleanup();
        if (tls_http1_pool.size() < MAX_HTTP1_POOL_CAPACITY) {
            tls_http1_pool.push_back(std::move(h1));
        }
    }

    (void)(co_await loop.engine().shutdown(client_fd, SHUT_WR));
    (void)(co_await loop.engine().close(client_fd));
}

core::Task<void> Server::handle_connection(core::EventLoop& loop, core::os_socket_t client_fd,
                                           bool allow_h2c, std::string_view alt_svc_hdr) {
    std::unique_ptr<v1::Http1Connection> h1;
    if (!tls_http1_pool.empty()) {
        h1 = std::move(tls_http1_pool.back());
        tls_http1_pool.pop_back();
        h1->reset(loop, client_fd, router_, services_.get(), config_);
    } else {
        h1 = std::make_unique<v1::Http1Connection>(loop, client_fd, router_, services_.get(), config_);
    }

    if (allow_h2c) {
        co_await h1->run(
            [this, &loop](core::os_socket_t fd, std::string preface_data, core::MultishotRecvStream stream) -> core::Task<void> {
                co_await handle_http2_connection(loop, fd, std::move(preface_data), std::move(stream));
            },
            [this, &loop](core::os_socket_t fd, Request req, std::string settings, std::string trailing,
                          core::MultishotRecvStream stream) -> core::Task<void> {
                co_await handle_http2_upgrade(loop, fd, std::move(req), std::move(settings), std::move(trailing),
                                              std::move(stream));
            },
            true,
            alt_svc_hdr
        );
    } else {
        co_await h1->run(nullptr, nullptr, false, alt_svc_hdr);
    }

    h1->cleanup();
    if (tls_http1_pool.size() < MAX_HTTP1_POOL_CAPACITY) {
        tls_http1_pool.push_back(std::move(h1));
    }
}


core::Task<void> Server::accept_loop(core::EventLoop& loop, core::os_socket_t listen_fd,
                                     Protocol protocols, std::string_view h1_alt_svc, std::string_view h2_alt_svc,
                                     v1::FastH1ConnList& fast_conns, v2::FastH2ConnList& fast_h2_conns,
                                     const v1::FastH1Callbacks& fast_cbs) {
    const bool is_tls_tcp = has_protocol(protocols, Protocol::H1Tls | Protocol::H2);
    const bool allow_h1   = has_protocol(protocols, Protocol::H1);
    const bool allow_h2c  = has_protocol(protocols, Protocol::H2c);
    const bool raw_multi  = loop.engine().supports_raw_multishot();
    const bool use_fast_h1 = !is_tls_tcp && allow_h1 && raw_multi;
    const bool use_fast_h2 = !is_tls_tcp && !allow_h1 && allow_h2c && raw_multi;
    while (running_) {
        auto stream = loop.engine().accept_multishot(listen_fd);
        while (running_) {
            auto accept_res = co_await stream.next();
            if (!running_) {
                if (accept_res.fd != core::INVALID_OS_SOCKET && accept_res.fd >= 0) {
                    core::close_socket(accept_res.fd);
                }
                break;
            }
            if (accept_res.fd == core::INVALID_OS_SOCKET || accept_res.fd < 0) {
                const int err = -accept_res.fd;
                if (err == EMFILE || err == ENFILE || err == ENOBUFS || err == ENOMEM) {
                    (void)(co_await loop.engine().timeout(1'000'000ULL));
                }
                break;
            }
            if (is_tls_tcp) {
                loop.spawn(handle_tls_connection(loop, accept_res.fd, protocols, h1_alt_svc, h2_alt_svc, fast_conns, fast_h2_conns));
            } else if (use_fast_h1) {
                auto* conn = v1::FastH1Conn::create(loop, accept_res.fd, router_, services_.get(), config_,
                                                    &fast_cbs, h1_alt_svc, allow_h2c, fast_conns);
                conn->start();
            } else if (use_fast_h2) {
                auto* conn = v2::FastH2Conn::create(loop, accept_res.fd, router_, services_.get(), config_,
                                                    h2_alt_svc, fast_h2_conns);
                conn->start();
            } else if (allow_h1) {
                loop.spawn(handle_connection(loop, accept_res.fd, allow_h2c, h1_alt_svc));
            } else {
                loop.spawn(handle_http2_connection(loop, accept_res.fd, ""));
            }
        }
    }
}

void Server::run_event_loop(const std::vector<ListenerConfig>& active_listeners,
                            std::optional<int> cpu_core,
                            bool spawn_background) {
    struct ActiveListener {
        core::os_socket_t fd;
        Protocol protocols;
        std::string h1_alt_svc;
        std::string h2_alt_svc;
    };
    std::vector<ActiveListener> thread_listeners;
    for (const auto& l : active_listeners) {
        if (!has_protocol(l.protocols, Protocol::H1 | Protocol::H1Tls | Protocol::H2c | Protocol::H2)) {
            continue; // UDP/QUIC-only (Protocol::H3) listener: no TCP socket
        }
        core::os_socket_t fd = create_listen_socket(l.port, l.host);
        std::string h1_alt = l.alt_svc.has_value()
            ? *l.alt_svc
            : v1::Http1Connection::build_alt_svc_header(l.port, l.protocols, /*for_h2=*/false);
        std::string h2_alt = l.alt_svc.has_value()
            ? *l.alt_svc
            : v1::Http1Connection::build_alt_svc_header(l.port, l.protocols, /*for_h2=*/true);
        thread_listeners.push_back({fd, l.protocols, std::move(h1_alt), std::move(h2_alt)});
    }

    core::EngineConfig engine_cfg;
    engine_cfg.type = config_.engine_type;
    engine_cfg.entries = config_.ring_entries;

    v1::FastH1ConnList fast_conns;
    v2::FastH2ConnList fast_h2_conns;
    v1::FastH1Callbacks fast_cbs{
        .server = this,
        .h2_conns = &fast_h2_conns,
        .on_h2_direct = [](Server* srv, core::EventLoop& l, core::os_socket_t fd,
                           std::string init_data, v2::FastH2ConnList* h2_list) {
            if (l.engine().supports_raw_multishot() && h2_list) {
                auto* conn = v2::FastH2Conn::create(l, fd, srv->router_, srv->services_.get(),
                                                    srv->config_, {}, *h2_list);
                conn->start(std::move(init_data));
                return;
            }
            l.spawn(srv->handle_http2_connection(l, fd, std::move(init_data), std::nullopt));
        },
        .on_h2_upgrade = [](Server* srv, core::EventLoop& l, core::os_socket_t fd,
                            Request req, std::string raw_req, std::string settings, std::string trailing) {
            l.spawn(srv->handle_http2_upgrade_raw(l, fd, std::move(req), std::move(raw_req),
                                                  std::move(settings), std::move(trailing)));
        },
        .on_websocket = [](Server*, core::EventLoop& l, core::os_socket_t fd, std::string path,
                           const Router::WebSocketRouteEntry* ws_entry, std::string trailing,
                           const ServerConfig* cfg) {
            auto run_ws = [](core::EventLoop& loop_ref, core::os_socket_t sock, std::string ws_path,
                             const Router::WebSocketRouteEntry* entry, std::string init,
                             const ServerConfig* config_ptr) -> core::Task<void> {
                auto stream = loop_ref.engine().recv_multishot_stream(sock, loop_ref.buffer_pool().bgid());
                websocket::WebSocketConnection ws_conn(loop_ref, sock, std::move(ws_path),
                                                      entry->handler, entry->echo_handler,
                                                      config_ptr->websocket);
                co_await ws_conn.run(std::move(stream), std::move(init));
            };
            l.spawn(run_ws(l, fd, std::move(path), ws_entry, std::move(trailing), cfg));
        },
    };
    {
        core::EventLoop loop(engine_cfg, config_.buffer_pool_entries, config_.buffer_size);
        if (cpu_core) {
            loop.pin_to_core(*cpu_core);
        }

        {
            std::lock_guard lock(loops_mutex_);
            if (!running_) {
                for (const auto& al : thread_listeners) {
                    core::close_socket(al.fd);
                }
                return;
            }
            active_loops_.push_back(&loop);
        }
        struct LoopGuard {
            Server& s;
            core::EventLoop* l;
            ~LoopGuard() {
                std::lock_guard lock(s.loops_mutex_);
                std::erase(s.active_loops_, l);
            }
        } loop_guard{*this, &loop};

        for (auto& al : thread_listeners) {
            loop.spawn(accept_loop(loop, al.fd, al.protocols, al.h1_alt_svc, al.h2_alt_svc,
                                   fast_conns, fast_h2_conns, fast_cbs));
        }

        if (spawn_background) {
            for (const auto& worker : background_workers_) {
                loop.spawn(worker(*this, loop));
            }
        }

        std::vector<std::unique_ptr<v3::Http3Server>> local_h3_servers;
        if (tls_enabled_ && tls_ctx_) {
            for (const auto& l : active_listeners) {
                if (has_protocol(l.protocols, Protocol::H3)) {
                    auto h3 = std::make_unique<v3::Http3Server>(loop, l.port, router_, tls_ctx_->native_handle(), services_.get(), config_);
                    if (h3->start()) {
                        loop.spawn(h3->run_receive_loop());
                        loop.spawn(h3->run_timer_loop());
                        local_h3_servers.push_back(std::move(h3));
                    }
                }
            }
        }

        loop.run();

        fast_conns.begin_close_all();
        fast_h2_conns.begin_close_all();
        for (auto& h3 : local_h3_servers) {
            if (h3) h3->stop();
        }
        local_h3_servers.clear();
    }

    fast_conns.close_all();
    fast_h2_conns.close_all();
    for (const auto& al : thread_listeners) {
        core::close_socket(al.fd);
    }
    tls_http1_pool.clear();
}

void Server::run() {
#if defined(SIGPIPE)
    ::signal(SIGPIPE, SIG_IGN);
#endif
    validate_listeners_for_run(listeners_, tls_enabled_, tls_ctx_.get());
    running_ = true;

    // 1. Freeze service registry for zero-lock hot-path lookups during request handling
    services_->freeze();

    // 2. Run asynchronous startup lifecycle hooks before listening
    for (const auto& hook : startup_hooks_) {
        core::EventLoop init_loop;
        init_loop.spawn(hook(*this));
        init_loop.run();
    }

    for (const auto& l : listeners_) {
        log::info("Aegon listening on {}:{} [protocols={}, workers=1]",
                  l.host, l.port, format_protocols(l.protocols));
    }

    run_event_loop(listeners_, std::nullopt, true);
}

void Server::run(size_t threads) {
    validate_listeners_for_run(listeners_, tls_enabled_, tls_ctx_.get());
    running_ = true;

    // 1. Freeze service registry for zero-lock hot-path lookups across all worker threads
    services_->freeze();

    // 2. Run asynchronous startup lifecycle hooks once across the cluster
    for (const auto& hook : startup_hooks_) {
        core::EventLoop init_loop;
        init_loop.spawn(hook(*this));
        init_loop.run();
    }

    for (const auto& l : listeners_) {
        log::info("Aegon listening on {}:{} [protocols={}, workers={}]",
                  l.host, l.port, format_protocols(l.protocols), threads);
    }

    workers_.clear();

    for (size_t i = 0; i < threads; ++i) {
        workers_.emplace_back([this, i]() {
            try {
                std::optional<int> core_id;
                cpu_set_t current_mask;
                if (pthread_getaffinity_np(pthread_self(), sizeof(cpu_set_t), &current_mask) == 0) {
                    std::vector<int> allowed;
                    for (int c = 0; c < CPU_SETSIZE; ++c) {
                        if (CPU_ISSET(c, &current_mask)) allowed.push_back(c);
                    }
                    if (config_.pin_workers && i < allowed.size()) {
                        core_id = allowed[i];
                    }
                }

                run_event_loop(listeners_, core_id, i == 0);
            } catch (const std::exception& e) {
                log::error("Worker thread {} error: {}", i, e.what());
            }
        });
    }

    for (auto& w : workers_) {
        if (w.joinable()) {
            w.join();
        }
    }
}

void Server::stop() {
    running_ = false;
    log::info("Aegon server stopping");

    // Unblock any pending accept loops by pulsing TCP listeners
    for (const auto& l : listeners_) {
        if (!has_protocol(l.protocols, Protocol::H1 | Protocol::H1Tls | Protocol::H2c | Protocol::H2)) {
            continue;
        }
        auto fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0) {
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_port = htons(l.port);
            ::inet_pton(AF_INET, (l.host.empty() || l.host == "0.0.0.0") ? "127.0.0.1" : l.host.c_str(), &a.sin_addr);
            (void)::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a));
            core::close_socket(fd);
        }
    }

    {
        std::lock_guard lock(loops_mutex_);
        for (auto* l : active_loops_) {
            if (l) l->stop();
        }
    }

    // Run asynchronous shutdown lifecycle hooks
    for (const auto& hook : shutdown_hooks_) {
        core::EventLoop stop_loop;
        stop_loop.spawn(hook(*this));
        stop_loop.run();
    }
}

} // namespace aegon::http
