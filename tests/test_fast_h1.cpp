#include "core/EventLoop.h"
#include "core/OsSocket.h"
#include "core/simd/SimdString.h"
#include "http/HeaderMap.h"
#include "http/Request.h"
#include "http/Response.h"
#include "http/Router.h"
#include "http/Server.h"
#include "http/middleware/Compress.h"
#include "http/v1/Http1Parser.h"
#include "http/v1/Http1Serializer.h"
#include "net/tls/TlsContext.h"
#include "net/tls/TlsStream.h"

#include <arpa/inet.h>
#include <cassert>
#include <chrono>
#include <cstring>
#include <iostream>
#include <netinet/in.h>
#include <openssl/ssl.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace aegon::http;
using aegon::core::simd::SimdString;

namespace {

int connect_tcp(uint16_t port) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    assert(::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    for (int attempt = 0; attempt < 50; ++attempt) {
        if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
            return fd;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    assert(false && "Failed to connect to loopback test server");
    return -1;
}

void send_all_blocking(int fd, std::string_view data) {
    size_t sent = 0;
    while (sent < data.size()) {
        ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        assert(n > 0);
        sent += static_cast<size_t>(n);
    }
}

std::string recv_until(int fd, std::string_view needle) {
    std::string out;
    char buf[4096];
    while (out.find(needle) == std::string::npos) {
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        assert(n > 0);
        out.append(buf, static_cast<size_t>(n));
    }
    return out;
}

std::string recv_until_eof(int fd) {
    std::string out;
    char buf[4096];
    for (;;) {
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        out.append(buf, static_cast<size_t>(n));
    }
    return out;
}

void test_uri_validation_and_headers() {
    std::cout << "[TEST 1] SimdString::parse_and_validate_uri_target & HeaderMap fast paths...\n";
    size_t qm = 0;
    assert(SimdString::parse_and_validate_uri_target("/hello?a=1&b=2", qm));
    assert(qm == 6);
    assert(SimdString::parse_and_validate_uri_target("/plain", qm));
    assert(qm == std::string_view::npos);

    // > 64-byte URI exercises AVX2 / AVX-512 paths when enabled
    std::string long_uri = "/" + std::string(70, 'a') + "?key=value&tail=" + std::string(16, 'z');
    assert(SimdString::parse_and_validate_uri_target(long_uri, qm));
    assert(qm == 71);

    assert(!SimdString::parse_and_validate_uri_target("", qm));
    assert(!SimdString::parse_and_validate_uri_target("/bad#frag", qm));
    assert(!SimdString::parse_and_validate_uri_target("/bad%00null", qm));
    assert(!SimdString::parse_and_validate_uri_target("/" + std::string(64, 'a') + "%0d", qm));
    assert(!SimdString::parse_and_validate_uri_target("/bad space", qm));

    HeaderMap hm;
    hm.set("Host", "example.com");
    hm.set("X-Custom-Header", "abc");
    assert(hm.get("host") == "example.com");
    assert(hm.get("DATE") == std::nullopt);
    assert(hm.get("x-custom-header") == "abc");
}

void test_serializer_and_compress_and_rebase() {
    std::cout << "[TEST 2] Serializer slow-path, Compress q-values, Router flat_static, Request::rebase_views...\n";
    // Large headers (> 2048 bytes) exercise append_headers non-stack fallback directly into `out`.
    Response res;
    res.status(StatusCode::Ok).text("ok");
    for (int i = 0; i < 30; ++i) {
        res.set_header_owned("X-Large-" + std::to_string(i), std::string(80, 'x'));
    }
    std::string wire = "PREFIX:";
    v1::Http1Serializer::append_headers(res, wire);
    assert(wire.starts_with("PREFIX:HTTP/1.1 200 OK\r\n"));
    assert(wire.find("Content-Length: 2\r\n") != std::string::npos);
    assert(wire.ends_with("\r\n\r\n"));

    auto enc = middleware::detail::parse_accept_encoding("br;q=0.4, gzip; q=0.9, deflate;q=invalid");
    assert(enc.br > 0.39f && enc.br < 0.41f);
    assert(enc.gzip > 0.89f && enc.gzip < 0.91f);
    assert(enc.deflate == 0.0f);

    Response vary_res;
    vary_res.header("Vary", "Origin, accept-encoding");
    middleware::detail::merge_vary(vary_res);
    assert(vary_res.headers().get("Vary") == "Origin, accept-encoding");

    std::string raw = "GET /items/42?mode=fast HTTP/1.1\r\nHost: localhost\r\nSec-WebSocket-Key: abcdef\r\n\r\n";
    Request req;
    size_t consumed = 0;
    assert(v1::Http1Parser::parse(raw, req, consumed) == v1::ParseStatus::Complete);
    req.add_param("id", req.path().substr(7));

    std::string moved = raw;
    req.rebase_views(raw.data(), consumed, moved.data());
    std::fill(raw.begin(), raw.end(), 'X');
    assert(req.path() == "/items/42");
    assert(req.query() == "mode=fast");
    assert(req.headers().get("Host") == "localhost");
    assert(req.sec_websocket_key() == "abcdef");
    assert(req.param("id") == "42");

    Router router;
    router.get("/sync", [](Context& ctx) { ctx.res().text("sync-ok"); });
    router.post("/sync", [](Context& ctx) { ctx.res().text("post-ok"); });

    Request req2;
    size_t c2 = 0;
    assert(v1::Http1Parser::parse("DELETE /sync/ HTTP/1.1\r\nHost: a\r\n\r\n", req2, c2) == v1::ParseStatus::Complete);
    Response res2;
    Context ctx2(req2, res2);
    Router::MatchResult m2;
    assert(router.dispatch_sync_or_match(req2, res2, ctx2, m2));
    assert(res2.status() == StatusCode::MethodNotAllowed);
    assert(m2.route_found && m2.method_not_allowed);
    assert((m2.allowed_methods & (1U << static_cast<size_t>(Method::GET))) != 0);
    assert((m2.allowed_methods & (1U << static_cast<size_t>(Method::POST))) != 0);
}

void test_ticket_guard() {
    std::cout << "[TEST 3] Tls13FastKeys ticket guard check...\n";
    aegon::net::tls::TlsContext ctx;
    assert(SSL_CTX_get_num_tickets(ctx.native_handle()) == 0);
    SSL_CTX_set_num_tickets(ctx.native_handle(), 2);
    assert(SSL_CTX_get_num_tickets(ctx.native_handle()) == 2);
}

void test_fast_h1_plaintext_pipeline_async_and_ws() {
    std::cout << "[TEST 4] FastH1Conn plaintext sync + async pipelining and WebSocket handshake...\n";
    constexpr uint16_t PORT = 19921;
    Router router;
    router.get("/sync", [](Context& ctx) {
        ctx.res().text("sync");
    });
    router.add_route(Method::HEAD, "/empty-file", [](Context& ctx) {
        ctx.res().file("/dev/null", "text/plain");
    });
    router.get("/empty-file", [](Context& ctx) {
        ctx.res().file("/dev/null", "text/plain");
    });
    router.get("/delay", [](Context& ctx) -> aegon::core::Task<void> {
        co_await aegon::core::EventLoop::current()->engine().timeout(2'000'000ULL);
        ctx.res().text("delayed");
        co_return;
    });
    router.get("/async-sync", [](Context& ctx) -> aegon::core::Task<void> {
        ctx.res().text("immediate-async");
        co_return;
    });
    router.get("/async-throw", [](Context&) -> aegon::core::Task<void> {
        throw std::runtime_error("boom");
        co_return;
    });
    router.ws("/ws");

    Server server(std::move(router));
    server.listen(PORT, "127.0.0.1", Protocol::H1 | Protocol::H2c);
    std::thread server_thread([&]() { server.run(); });

    // Test 1: Interleaved sync + async + sync in one pipelined write
    {
        int fd = connect_tcp(PORT);
        send_all_blocking(fd,
            "GET /sync HTTP/1.1\r\nHost: localhost\r\n\r\n"
            "GET /delay HTTP/1.1\r\nHost: localhost\r\n\r\n"
            "GET /sync HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
        std::string all = recv_until_eof(fd);
        ::close(fd);
        size_t p1 = all.find("sync");
        size_t p2 = all.find("delayed", p1 == std::string::npos ? 0 : p1 + 4);
        size_t p3 = all.find("sync", p2 == std::string::npos ? 0 : p2 + 7);
        assert(p1 != std::string::npos && p2 != std::string::npos && p3 != std::string::npos);
    }

    // Test 1b: Pipelined HEAD/0-byte file before GET /sync preserves recv buffer for next request
    {
        int fd = connect_tcp(PORT);
        send_all_blocking(fd,
            "HEAD /empty-file HTTP/1.1\r\nHost: localhost\r\n\r\n"
            "GET /empty-file HTTP/1.1\r\nHost: localhost\r\n\r\n"
            "GET /sync HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
        std::string all = recv_until_eof(fd);
        ::close(fd);
        assert(all.find("sync") != std::string::npos);
    }

    // Test 1c: Async handler completing synchronously + async handler exception boundary
    {
        int fd = connect_tcp(PORT);
        send_all_blocking(fd,
            "GET /async-sync HTTP/1.1\r\nHost: localhost\r\n\r\n"
            "GET /async-throw HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
        std::string all = recv_until_eof(fd);
        ::close(fd);
        assert(all.find("immediate-async") != std::string::npos);
        assert(all.find("500 Internal Server Error") != std::string::npos);
        assert(all.find("boom") != std::string::npos);
    }

    // Test 2: WebSocket upgrade validation refusal + successful 101 echo
    {
        int fd_bad = connect_tcp(PORT);
        send_all_blocking(fd_bad,
            "GET /ws HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 8\r\n\r\n");
        std::string bad_resp = recv_until_eof(fd_bad);
        ::close(fd_bad);
        assert(bad_resp.find("426 Upgrade Required") != std::string::npos);

        int fd_ws = connect_tcp(PORT);
        send_all_blocking(fd_ws,
            "GET /ws HTTP/1.1\r\n"
            "Host: localhost\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
            "Sec-WebSocket-Version: 13\r\n\r\n");
        std::string hs = recv_until(fd_ws, "\r\n\r\n");
        assert(hs.find("101 Switching Protocols") != std::string::npos);
        assert(hs.find("s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") != std::string::npos);
        ::close(fd_ws);
    }

    server.stop();
    server_thread.join();
}

void test_fast_h1_tls13_key_update() {
    std::cout << "[TEST 5] FastH1Conn TLS 1.3 Tls13FastKeys + KeyUpdate (update_req 1 and 0)...\n";
    constexpr uint16_t TLS_PORT = 19922;
    Router router;
    router.get("/ping", [](Context& ctx) {
        ctx.res().text("pong");
    });

    Server server(std::move(router));
    server.enable_tls();
    server.listen(TLS_PORT, "127.0.0.1", Protocol::H1Tls);
    std::thread server_thread([&]() { server.run(); });

    SSL_CTX* cli_ctx = SSL_CTX_new(TLS_client_method());
    assert(cli_ctx != nullptr);
    assert(SSL_CTX_set_min_proto_version(cli_ctx, TLS1_3_VERSION) == 1);
    assert(SSL_CTX_set_max_proto_version(cli_ctx, TLS1_3_VERSION) == 1);
    static const unsigned char kAlpnH1[] = "\x08http/1.1";
    assert(SSL_CTX_set_alpn_protos(cli_ctx, kAlpnH1, sizeof(kAlpnH1) - 1) == 0);

    int fd = connect_tcp(TLS_PORT);
    SSL* ssl = SSL_new(cli_ctx);
    assert(ssl != nullptr);
    assert(SSL_set_fd(ssl, fd) == 1);
    assert(SSL_connect(ssl) == 1);
    assert(SSL_version(ssl) == TLS1_3_VERSION);

    auto roundtrip = [&](std::string_view req, std::string_view expected_body) {
        int wr = SSL_write(ssl, req.data(), static_cast<int>(req.size()));
        assert(wr == static_cast<int>(req.size()));
        std::string resp;
        char buf[1024];
        while (resp.find(expected_body) == std::string::npos) {
            int rd = SSL_read(ssl, buf, sizeof(buf));
            assert(rd > 0);
            resp.append(buf, static_cast<size_t>(rd));
        }
        assert(resp.find("200 OK") != std::string::npos);
    };

    roundtrip("GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n", "pong");

    // Client initiates KeyUpdate with SSL_KEY_UPDATE_REQUESTED (1): server updates both RX & TX keys.
    assert(SSL_key_update(ssl, SSL_KEY_UPDATE_REQUESTED) == 1);
    assert(SSL_do_handshake(ssl) == 1);
    roundtrip("GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n", "pong");

    // Client initiates KeyUpdate with SSL_KEY_UPDATE_NOT_REQUESTED (0): server updates RX key only.
    assert(SSL_key_update(ssl, SSL_KEY_UPDATE_NOT_REQUESTED) == 1);
    assert(SSL_do_handshake(ssl) == 1);
    roundtrip("GET /ping HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", "pong");

    SSL_free(ssl);
    ::close(fd);
    SSL_CTX_free(cli_ctx);

    server.stop();
    server_thread.join();
}

void test_fast_h1_middleware_and_error_fallback() {
    std::cout << "[TEST 6] FastH1Conn direct dispatch_matched (middleware + custom error/404)...\n";
    constexpr uint16_t PORT = 19923;
    Router router;
    router.use([](Context& ctx, Next next) -> aegon::core::Task<void> {
        ctx.res().header("X-MW", "applied");
        co_await next(ctx);
    });
    router.get("/ok", [](Context& ctx) {
        ctx.res().text("mw-ok");
    });
    router.get("/delay-mw", [](Context& ctx) -> aegon::core::Task<void> {
        co_await aegon::core::EventLoop::current()->engine().timeout(1'000'000ULL);
        ctx.res().text("mw-delayed");
    });
    router.get("/err", [](Context&) -> aegon::core::Task<void> {
        throw std::runtime_error("mw-err");
        co_return;
    });
    router.set_error_handler([](Context&, std::exception_ptr) -> aegon::core::Task<void> {
        throw std::runtime_error("err-handler-threw");
        co_return;
    });

    Server server(std::move(router));
    server.listen(PORT, "127.0.0.1", Protocol::H1);
    std::thread server_thread([&]() { server.run(); });

    int fd = connect_tcp(PORT);
    send_all_blocking(fd,
        "GET /ok HTTP/1.1\r\nHost: localhost\r\n\r\n"
        "GET /delay-mw HTTP/1.1\r\nHost: localhost\r\n\r\n"
        "GET /missing HTTP/1.1\r\nHost: localhost\r\n\r\n"
        "GET /err HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    std::string all = recv_until_eof(fd);
    ::close(fd);

    assert(all.find("X-MW: applied") != std::string::npos);
    assert(all.find("mw-ok") != std::string::npos);
    assert(all.find("mw-delayed") != std::string::npos);
    assert(all.find("404 Not Found") != std::string::npos);
    assert(all.find("err-handler-threw") != std::string::npos);

    server.stop();
    server_thread.join();
}

void test_fast_h1_handoff_shutdown() {
    std::cout << "[TEST 7] FastH1Conn pending handoff cancelled cleanly on shutdown...\n";
    constexpr uint16_t PORT = 19924;
    Router router;
    router.ws("/ws", [](websocket::WebSocket&) -> aegon::core::Task<void> {
        co_return;
    });

    Server server(std::move(router));
    server.listen(PORT, "127.0.0.1", Protocol::H1 | Protocol::H2c);
    std::thread server_thread([&]() { server.run(); });

    std::vector<int> fds;
    for (int i = 0; i < 4; ++i) {
        int fd = connect_tcp(PORT);
        // Queue WS upgrades and stop server immediately while handoffs/sockets are active.
        send_all_blocking(fd,
            "GET /ws HTTP/1.1\r\n"
            "Host: localhost\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
            "Sec-WebSocket-Version: 13\r\n\r\n");
        fds.push_back(fd);
    }
    server.stop();
    server_thread.join();
    for (int fd : fds) ::close(fd);
}

} // namespace

int main() {
    test_uri_validation_and_headers();
    test_serializer_and_compress_and_rebase();
    test_ticket_guard();
    test_fast_h1_plaintext_pipeline_async_and_ws();
    test_fast_h1_tls13_key_update();
    test_fast_h1_middleware_and_error_fallback();
    test_fast_h1_handoff_shutdown();
    std::cout << "ALL test_fast_h1 tests PASSED.\n";
    return 0;
}
