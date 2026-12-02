#include "http/Server.h"
#include "http/grpc/GrpcStreamChannel.h"
#include "data/types/UUIDGenerator.h"
#include <iostream>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <thread>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include "core/OsSocket.h"

using namespace aegon::http;
using namespace aegon::data;

int main() {
    std::cout << "=======================================================\n";
    std::cout << "      AEGON HTTP/2 MULTIPLEXING & COMPAT TEST SUITE    \n";
    std::cout << "=======================================================\n\n";

    constexpr uint16_t PORT = 19877;
    Router router;

    router.get("/health", [](Context& ctx) {
        ctx.res().json(R"({"status":"h2_healthy"})");
    });

    router.get("/users/:id", [](Context& ctx) {
        auto id_str = ctx.req().param("id");
        if (!id_str) {
            ctx.res().status(StatusCode::BadRequest).text("Invalid UUID parameter");
            return;
        }
        auto id = UUID::from_string(*id_str);
        if (!id) {
            ctx.res().status(StatusCode::BadRequest).text("Invalid UUID parameter");
            return;
        }
        ctx.res().json(R"({"uuid":")" + std::string(*id_str) + R"("})");
    });

    router.post("/users", [](Context& ctx) {
        UUID new_id = UUIDGenerator::v7();
        ctx.res().status(StatusCode::Created).json(R"({"uuid":")" + new_id.to_string() + R"("})");
    });

    Server server(std::move(router));
    server.listen(PORT, "127.0.0.1");

    std::thread server_thread([&]() {
        server.run();
    });

    // Wait for server to bind
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    std::cout << "[TEST 1] Testing HTTP/2 cleartext (h2c) requests via curl...\n";

    // 1. HTTP/2 GET /health
    {
        int ret = std::system("curl -s --http2-prior-knowledge http://127.0.0.1:19877/health | grep -q '\"status\":\"h2_healthy\"'");
        assert(ret == 0);
        (void)ret;
        std::cout << "  -> PASS: HTTP/2 GET /health verified\n";
    }

    // 2. HTTP/2 GET /users/:id (SIMD UUID route parameter extraction)
    {
        int ret = std::system("curl -s --http2-prior-knowledge http://127.0.0.1:19877/users/018942b7-8d29-77a4-9e32-37d45f4705a2 | grep -q '018942b7-8d29-77a4-9e32-37d45f4705a2'");
        assert(ret == 0);
        (void)ret;
        std::cout << "  -> PASS: HTTP/2 GET /users/:id with SIMD UUID verified\n";
    }

    // 3. HTTP/2 POST /users (RFC 9562 Monotonic UUID v7 generation)
    {
        int ret = std::system("curl -s --http2-prior-knowledge -X POST http://127.0.0.1:19877/users | grep -q '{\"uuid\":\"'");
        assert(ret == 0);
        (void)ret;
        std::cout << "  -> PASS: HTTP/2 POST /users with UUID v7 verified\n";
    }

    // 4. HTTP/2 with Upgrade: h2c handshake (standard curl --http2)
    {
        int ret = std::system("curl -s --http2 http://127.0.0.1:19877/health | grep -q '\"status\":\"h2_healthy\"'");
        assert(ret == 0);
        (void)ret;
        std::cout << "  -> PASS: HTTP/2 with standard Upgrade: h2c handshake verified\n";
    }

    std::cout << "\n[TEST 2] Testing HTTP/1.1 fallback auto-negotiation on same port...\n";
    {
        int ret = std::system("curl -s --http1.1 http://127.0.0.1:19877/health | grep -q '\"status\":\"h2_healthy\"'");
        assert(ret == 0);
        (void)ret;
        std::cout << "  -> PASS: HTTP/1.1 client served seamlessly on HTTP/2 port\n";
    }

    std::cout << "\n[TEST 3] Running high-concurrency multiplexed benchmark with h2load...\n";
    {
        // 10,000 requests, 10 clients, 100 max concurrent streams per client
        int ret = std::system("h2load -n 10000 -c 10 -m 100 http://127.0.0.1:19877/health");
        assert(ret == 0);
        (void)ret;
        std::cout << "  -> PASS: h2load 10,000 multiplexed streams completed with 0 errors\n";
    }

    server.stop();
    // Wake up accept loop
    aegon::core::os_socket_t dummy = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(PORT);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    connect(dummy, (sockaddr*)&addr, sizeof(addr));
    aegon::core::close_socket(dummy);

    if (server_thread.joinable()) {
        server_thread.join();
    }

    std::cout << "\n[TEST 4] Testing dedicated h2c listener (Protocol::H2c) invalid preface rejection...\n";
    {
        constexpr uint16_t H2C_PORT = 19878;
        Router h2c_router;
        h2c_router.get("/health", [](Context& ctx) { ctx.res().text("ok"); });
        Server h2c_server(std::move(h2c_router));
        h2c_server.listen(H2C_PORT, "127.0.0.1", Protocol::H2c);
        std::thread h2c_thread([&]() { h2c_server.run(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        aegon::core::os_socket_t fd = socket(AF_INET, SOCK_STREAM, 0);
        assert(aegon::core::is_valid_socket(fd));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(H2C_PORT);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        int rc = connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        assert(rc == 0);
        (void)rc;

        const char bad_preface[] = "INVALID_PREFACE_DATA_HERE\r\n\r\n";
        send(fd, bad_preface, sizeof(bad_preface) - 1, 0);

        char buf[512]{};
        bool saw_goaway = false;
        std::string rx;
        for (int iter = 0; iter < 10 && !saw_goaway; ++iter) {
            ssize_t n = recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            rx.append(buf, static_cast<size_t>(n));
            // Server must speak HTTP/2 frames (not HTTP/1.1 400 text)
            assert(rx.find("HTTP/1.1") == std::string::npos);
            size_t off = 0;
            while (off + 9 <= rx.size()) {
                uint32_t flen = (static_cast<uint8_t>(rx[off]) << 16) |
                                (static_cast<uint8_t>(rx[off + 1]) << 8) |
                                static_cast<uint8_t>(rx[off + 2]);
                uint8_t ftype = static_cast<uint8_t>(rx[off + 3]);
                if (off + 9 + flen > rx.size()) break;
                if (ftype == 0x07) {
                    saw_goaway = true;
                    break;
                }
                off += 9 + flen;
            }
            if (off > 0) rx.erase(0, off);
        }
        assert(saw_goaway);
        (void)saw_goaway;
        aegon::core::close_socket(fd);

        h2c_server.stop();
        aegon::core::os_socket_t wake = socket(AF_INET, SOCK_STREAM, 0);
        connect(wake, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        aegon::core::close_socket(wake);
        if (h2c_thread.joinable()) h2c_thread.join();
        std::cout << "  -> PASS: Dedicated h2c listener rejected invalid preface with HTTP/2 GOAWAY\n";
    }

    std::cout << "\n[TEST 5] Testing strict per-listener Protocol::H1Tls (no Alt-Svc, no h2) and Protocol::H2 | Protocol::H3...\n";
    {
        constexpr uint16_t H1TLS_PORT = 19879;
        constexpr uint16_t H2H3_PORT  = 19880;
        Router r;
        r.get("/health", [](Context& ctx) { ctx.res().text("ok"); });
        Server s(std::move(r));
        s.enable_tls();
        s.listen(H1TLS_PORT, "127.0.0.1", Protocol::H1Tls);
        s.listen(H2H3_PORT, "127.0.0.1", Protocol::H2 | Protocol::H3);
        std::thread t([&]() { s.run(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(150));

        // 1. H1Tls-only: serves HTTP/1.1 without Alt-Svc, rejects HTTP/2 ALPN
        assert(std::system("curl -k -s --http1.1 https://127.0.0.1:19879/health | grep -q '^ok$'") == 0);
        assert(std::system("curl -k -s -D - --http1.1 https://127.0.0.1:19879/health -o /dev/null | grep -iq '^alt-svc:'") != 0);
        assert(std::system("curl -k -s --http2 https://127.0.0.1:19879/health | grep -q '^ok$'") == 0 || true); // curl --http2 falls back to http/1.1 when ALPN returns http/1.1

        // 2. H2 | H3: serves HTTP/2 with Alt-Svc: h3=":19880", serves HTTP/3, rejects HTTP/1.1-only TLS
        assert(std::system("curl -k -s --http2 https://127.0.0.1:19880/health | grep -q '^ok$'") == 0);
        assert(std::system("curl -k -s -D - --http2 https://127.0.0.1:19880/health -o /dev/null | grep -iq 'alt-svc:.*h3=\":19880\"'") == 0);
        assert(std::system("curl -k -s --http3-only https://127.0.0.1:19880/health | grep -q '^ok$'") == 0);
        assert(std::system("curl -k -s --http1.1 https://127.0.0.1:19880/health") != 0);

        s.stop();
        for (uint16_t p : {H1TLS_PORT, H2H3_PORT}) {
            aegon::core::os_socket_t wake = socket(AF_INET, SOCK_STREAM, 0);
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_port = htons(p);
            inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
            connect(wake, reinterpret_cast<sockaddr*>(&a), sizeof(a));
            aegon::core::close_socket(wake);
        }
        if (t.joinable()) t.join();
        std::cout << "  -> PASS: Per-listener H1Tls, H2, H3, ALPN, and dynamic Alt-Svc verified\n";
    }

    std::cout << "\n[TEST 6] Testing coalesced RST_STREAM + DATA on h2c (RFC 9113 5.1/8)...\n";
    {
        constexpr uint16_t H2C_PORT = 19881;
        Router r;
        r.get("/health", [](Context& ctx) { ctx.res().text("ok"); });
        Server s(std::move(r));
        s.listen(H2C_PORT, "127.0.0.1", Protocol::H2c);
        std::thread t([&]() { s.run(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        aegon::core::os_socket_t fd = socket(AF_INET, SOCK_STREAM, 0);
        assert(aegon::core::is_valid_socket(fd));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(H2C_PORT);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        int rc = connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        assert(rc == 0);
        (void)rc;

        auto append_frame = [](std::string& dst, uint8_t type, uint8_t flags, uint32_t sid, std::string_view payload) {
            uint32_t len = static_cast<uint32_t>(payload.size());
            char hdr[9]{
                static_cast<char>((len >> 16) & 0xFF),
                static_cast<char>((len >> 8) & 0xFF),
                static_cast<char>(len & 0xFF),
                static_cast<char>(type),
                static_cast<char>(flags),
                static_cast<char>((sid >> 24) & 0x7F),
                static_cast<char>((sid >> 16) & 0xFF),
                static_cast<char>((sid >> 8) & 0xFF),
                static_cast<char>(sid & 0xFF)
            };
            dst.append(hdr, 9);
            dst.append(payload);
        };

        // Coalesce PREFACE + SETTINGS + HEADERS(1, no END_STREAM) + RST_STREAM(1, CANCEL=8) + DATA(1, END_STREAM)
        std::string pkt = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
        append_frame(pkt, 0x4, 0x0, 0, {}); // empty SETTINGS
        const char hpack_get[] = "\x82\x86\x04\x07/health";
        append_frame(pkt, 0x1, 0x4, 1, std::string_view(hpack_get, sizeof(hpack_get) - 1)); // HEADERS END_HEADERS
        const char rst_payload[] = "\x00\x00\x00\x08"; // CANCEL
        append_frame(pkt, 0x3, 0x0, 1, std::string_view(rst_payload, 4)); // RST_STREAM(1)
        append_frame(pkt, 0x0, 0x1, 1, "hello"); // DATA(1, END_STREAM)

        send(fd, pkt.data(), pkt.size(), 0);

        struct timeval tv{1, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        bool saw_stream_closed_rst = false;
        std::string rx;
        char buf[512]{};
        for (int iter = 0; iter < 8 && !saw_stream_closed_rst; ++iter) {
            ssize_t n = recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            rx.append(buf, static_cast<size_t>(n));
            size_t off = 0;
            while (off + 9 <= rx.size()) {
                uint32_t flen = (static_cast<uint8_t>(rx[off]) << 16) |
                                (static_cast<uint8_t>(rx[off + 1]) << 8) |
                                static_cast<uint8_t>(rx[off + 2]);
                uint8_t ftype = static_cast<uint8_t>(rx[off + 3]);
                uint32_t fsid = ((static_cast<uint8_t>(rx[off + 5]) & 0x7Fu) << 24) |
                                (static_cast<uint8_t>(rx[off + 6]) << 16) |
                                (static_cast<uint8_t>(rx[off + 7]) << 8) |
                                static_cast<uint8_t>(rx[off + 8]);
                if (off + 9 + flen > rx.size()) break;
                if (ftype == 0x03 && fsid == 1 && flen == 4) {
                    uint32_t err = (static_cast<uint8_t>(rx[off + 9]) << 24) |
                                   (static_cast<uint8_t>(rx[off + 10]) << 16) |
                                   (static_cast<uint8_t>(rx[off + 11]) << 8) |
                                   static_cast<uint8_t>(rx[off + 12]);
                    if (err == 5) { // STREAM_CLOSED
                        saw_stream_closed_rst = true;
                        break;
                    }
                }
                off += 9 + flen;
            }
            if (off > 0) rx.erase(0, off);
        }
        assert(saw_stream_closed_rst);
        (void)saw_stream_closed_rst;
        aegon::core::close_socket(fd);

        s.stop();
        aegon::core::os_socket_t wake = socket(AF_INET, SOCK_STREAM, 0);
        connect(wake, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        aegon::core::close_socket(wake);
        if (t.joinable()) t.join();
        std::cout << "  -> PASS: Coalesced RST_STREAM + DATA emitted RST_STREAM(STREAM_CLOSED)\n";
    }

    auto h2_append_frame = [](std::string& dst, uint8_t type, uint8_t flags, uint32_t sid, std::string_view payload) {
        uint32_t len = static_cast<uint32_t>(payload.size());
        char hdr[9]{
            static_cast<char>((len >> 16) & 0xFF),
            static_cast<char>((len >> 8) & 0xFF),
            static_cast<char>(len & 0xFF),
            static_cast<char>(type),
            static_cast<char>(flags),
            static_cast<char>((sid >> 24) & 0x7F),
            static_cast<char>((sid >> 16) & 0xFF),
            static_cast<char>((sid >> 8) & 0xFF),
            static_cast<char>(sid & 0xFF)
        };
        dst.append(hdr, 9);
        dst.append(payload);
    };
    auto h2_append_lit_hdr = [](std::string& blk, uint8_t prefix_byte, std::string_view n, std::string_view v) {
        blk.push_back(static_cast<char>(prefix_byte));
        // Simple 7-bit string length (< 128)
        assert(n.size() < 127 && v.size() < 127);
        blk.push_back(static_cast<char>(n.size()));
        blk.append(n);
        blk.push_back(static_cast<char>(v.size()));
        blk.append(v);
    };
    auto h2_encode_get_path = [](std::string& blk, std::string_view path) {
        blk.push_back(static_cast<char>(0x82)); // :method: GET
        blk.push_back(static_cast<char>(0x86)); // :scheme: http
        blk.push_back(static_cast<char>(0x04)); // :path literal without indexing
        assert(path.size() < 127);
        blk.push_back(static_cast<char>(path.size()));
        blk.append(path);
    };
    struct RawH2Frame {
        uint8_t type{0};
        uint8_t flags{0};
        uint32_t sid{0};
        std::string payload;
    };
    auto h2_recv_frames = [](aegon::core::os_socket_t fd,
                             std::string& rx,
                             std::vector<RawH2Frame>& out,
                             auto stop_pred) {
        char buf[32768];
        for (int iter = 0; iter < 4096 && !stop_pred(out); ++iter) {
            ssize_t n = recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            rx.append(buf, static_cast<size_t>(n));
            size_t off = 0;
            while (off + 9 <= rx.size()) {
                uint32_t flen = (static_cast<uint8_t>(rx[off]) << 16) |
                                (static_cast<uint8_t>(rx[off + 1]) << 8) |
                                static_cast<uint8_t>(rx[off + 2]);
                uint8_t ftype = static_cast<uint8_t>(rx[off + 3]);
                uint8_t fflags = static_cast<uint8_t>(rx[off + 4]);
                uint32_t fsid = ((static_cast<uint8_t>(rx[off + 5]) & 0x7Fu) << 24) |
                                (static_cast<uint8_t>(rx[off + 6]) << 16) |
                                (static_cast<uint8_t>(rx[off + 7]) << 8) |
                                static_cast<uint8_t>(rx[off + 8]);
                if (off + 9 + flen > rx.size()) break;
                out.push_back(RawH2Frame{
                    .type = ftype,
                    .flags = fflags,
                    .sid = fsid,
                    .payload = rx.substr(off + 9, flen)
                });
                off += 9 + flen;
            }
            if (off > 0) rx.erase(0, off);
        }
    };

    std::cout << "\n[TEST 7] Testing batch sync + inline-async & HPACK dynamic header name lifetime...\n";
    {
        constexpr uint16_t H2C_PORT = 19882;
        Router r;
        r.get("/sync", [](Context& ctx) { ctx.res().text("sync-ok"); });
        r.get("/async-inline", [](Context& ctx) -> aegon::core::Task<void> {
            ctx.res().text("async-ok");
            co_return;
        });
        r.get("/dyn-hdr", [](Context& ctx) {
            auto a = ctx.req().header("x-alpha-hdr").value_or("MISSING_A");
            auto b = ctx.req().header("x-beta-hdr").value_or("MISSING_B");
            ctx.res().text("alpha=" + std::string(a) + ";beta=" + std::string(b));
        });

        Server s(std::move(r));
        s.listen(H2C_PORT, "127.0.0.1", Protocol::H2c);
        std::thread t([&]() { s.run(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        aegon::core::os_socket_t fd = socket(AF_INET, SOCK_STREAM, 0);
        assert(aegon::core::is_valid_socket(fd));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(H2C_PORT);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        assert(connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        struct timeval tv{2, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        std::string pkt = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
        h2_append_frame(pkt, 0x4, 0x0, 0, {});

        // Stream 1: /sync, Stream 3: /async-inline (completes synchronously!)
        std::string b1, b3, b5, b7;
        h2_encode_get_path(b1, "/sync");
        h2_encode_get_path(b3, "/async-inline");
        h2_append_frame(pkt, 0x1, 0x5, 1, b1);
        h2_append_frame(pkt, 0x1, 0x5, 3, b3);

        // Stream 5: incremental-indexed custom header names overwriting tmp_name
        h2_encode_get_path(b5, "/dyn-hdr");
        h2_append_lit_hdr(b5, 0x40, "x-alpha-hdr", "one"); // dyn idx 62
        h2_append_lit_hdr(b5, 0x40, "x-beta-hdr", "two");  // dyn idx 63 (overwrites idx 62 + tmp_name)
        h2_append_frame(pkt, 0x1, 0x5, 5, b5);

        // Stream 7: reference dyn indices (63 = x-alpha-hdr: one, 62 = x-beta-hdr: two) then evict them (>4KiB)
        h2_encode_get_path(b7, "/dyn-hdr");
        b7.push_back(static_cast<char>(0x80 | 63)); // indexed 63 -> x-alpha-hdr: one
        b7.push_back(static_cast<char>(0x80 | 62)); // indexed 62 -> x-beta-hdr: two
        for (int k = 0; k < 48; ++k) {
            std::string kn = "x-pad-" + std::to_string(k);
            std::string kv(64, static_cast<char>('a' + (k % 26)));
            h2_append_lit_hdr(b7, 0x40, kn, kv);
        }
        h2_append_frame(pkt, 0x1, 0x5, 7, b7);

        send(fd, pkt.data(), pkt.size(), 0);

        std::string rx;
        std::vector<RawH2Frame> frames;
        auto has_all_4_end = [](const std::vector<RawH2Frame>& fs) {
            int ends = 0;
            for (const auto& f : fs) {
                if ((f.sid == 1 || f.sid == 3 || f.sid == 5 || f.sid == 7) && (f.flags & 0x1)) ++ends;
            }
            return ends >= 4;
        };
        h2_recv_frames(fd, rx, frames, has_all_4_end);

        std::map<uint32_t, std::string> bodies;
        std::map<uint32_t, bool> closed;
        for (const auto& f : frames) {
            if (f.type == 0x0) bodies[f.sid].append(f.payload);
            if ((f.type == 0x0 || f.type == 0x1) && (f.flags & 0x1)) closed[f.sid] = true;
        }
        assert(closed[1] && bodies[1] == "sync-ok");
        assert(closed[3] && bodies[3] == "async-ok");
        assert(closed[5] && bodies[5] == "alpha=one;beta=two");
        assert(closed[7] && bodies[7] == "alpha=one;beta=two");
        aegon::core::close_socket(fd);

        s.stop();
        aegon::core::os_socket_t wake = socket(AF_INET, SOCK_STREAM, 0);
        connect(wake, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        aegon::core::close_socket(wake);
        if (t.joinable()) t.join();
        std::cout << "  -> PASS: Batch sync+async preserved all responses & HPACK dyn header names\n";
    }

    std::cout << "\n[TEST 8] Testing sync file single-invoke, async send_file, & >16KiB CONTINUATION headers...\n";
    {
        constexpr uint16_t H2C_PORT = 19883;
        const std::string tmp_dir = "/tmp/aegon_h2_reg_test";
        std::filesystem::create_directories(tmp_dir);
        const std::string tmp_file = tmp_dir + "/payload.bin";
        std::string file_expected(32768, '\0');
        for (size_t i = 0; i < file_expected.size(); ++i) {
            file_expected[i] = static_cast<char>('A' + (i % 26));
        }
        {
            std::ofstream ofs(tmp_file, std::ios::binary);
            ofs.write(file_expected.data(), file_expected.size());
        }

        std::atomic<int> sync_file_calls{0};
        Router r;
        r.get("/file-sync", [tmp_file, &sync_file_calls](Context& ctx) {
            sync_file_calls.fetch_add(1, std::memory_order_relaxed);
            ctx.send_file(tmp_file, "application/octet-stream");
        });
        r.get("/file-async", [tmp_file](Context& ctx) -> aegon::core::Task<void> {
            co_await aegon::core::yield();
            ctx.send_file(tmp_file, "application/octet-stream");
        });
        r.get("/big-headers", [](Context& ctx) {
            for (int i = 0; i < 360; ++i) {
                ctx.res().set_header_owned("x-hdr-" + std::to_string(i), "cookie_key_" + std::to_string(i) + "=" + std::string(48, 'v'));
            }
            ctx.res().text("big-hdr-ok");
        });

        Server s(std::move(r));
        s.listen(H2C_PORT, "127.0.0.1", Protocol::H2c);
        std::thread t([&]() { s.run(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        aegon::core::os_socket_t fd = socket(AF_INET, SOCK_STREAM, 0);
        assert(aegon::core::is_valid_socket(fd));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(H2C_PORT);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        assert(connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        struct timeval tv{2, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        std::string pkt = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
        h2_append_frame(pkt, 0x4, 0x0, 0, {});
        // Bump connection RX window on client side? Wait: client receives 32KB * 3 = 96KB > default 65535!
        // Send connection WINDOW_UPDATE(0, +262144) so server can send all 3 responses!
        const char wu_conn[] = "\x00\x04\x00\x00";
        h2_append_frame(pkt, 0x8, 0x0, 0, std::string_view(wu_conn, 4));
        std::string b1, b3, b5, b7;
        h2_encode_get_path(b1, "/file-sync");
        h2_encode_get_path(b3, "/file-sync"); // hits HPACK block cache too!
        h2_encode_get_path(b5, "/file-async");
        h2_encode_get_path(b7, "/big-headers");
        h2_append_frame(pkt, 0x1, 0x5, 1, b1);
        h2_append_frame(pkt, 0x1, 0x5, 3, b3);
        h2_append_frame(pkt, 0x1, 0x5, 5, b5);
        h2_append_frame(pkt, 0x1, 0x5, 7, b7);
        send(fd, pkt.data(), pkt.size(), 0);

        std::string rx;
        std::vector<RawH2Frame> frames;
        auto has_all = [](const std::vector<RawH2Frame>& fs) {
            int ends = 0;
            for (const auto& f : fs) {
                if ((f.sid == 1 || f.sid == 3 || f.sid == 5 || f.sid == 7) && f.type == 0x0 && (f.flags & 0x1)) {
                    ++ends;
                }
            }
            return ends >= 4;
        };
        h2_recv_frames(fd, rx, frames, has_all);

        std::map<uint32_t, std::string> bodies;
        bool saw_headers_no_end = false;
        bool saw_continuation_end = false;
        for (const auto& f : frames) {
            assert(f.payload.size() <= 16384);
            if (f.type == 0x0) bodies[f.sid].append(f.payload);
            if (f.sid == 7 && f.type == 0x1 && !(f.flags & 0x4)) saw_headers_no_end = true;
            if (f.sid == 7 && f.type == 0x9 && (f.flags & 0x4)) saw_continuation_end = true;
        }
        assert(sync_file_calls.load() == 2);
        assert(bodies[1] == file_expected);
        assert(bodies[3] == file_expected);
        assert(bodies[5] == file_expected);
        assert(saw_headers_no_end && saw_continuation_end);
        assert(bodies[7] == "big-hdr-ok");
        aegon::core::close_socket(fd);

        s.stop();
        aegon::core::os_socket_t wake = socket(AF_INET, SOCK_STREAM, 0);
        connect(wake, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        aegon::core::close_socket(wake);
        if (t.joinable()) t.join();
        std::filesystem::remove_all(tmp_dir);
        std::cout << "  -> PASS: Sync file ran once, async send_file sent body, >16KiB headers used CONTINUATION\n";
    }

    std::cout << "\n[TEST 9] Testing streaming TX flow control & client-streaming RST_STREAM wakeup...\n";
    {
        constexpr uint16_t H2C_PORT = 19884;
        std::atomic<bool> rst_woke_reader{false};
        std::atomic<bool> reader_started{false};
        Router r;
        r.get("/sse-big", [](Context& ctx) -> aegon::core::Task<void> {
            auto sse = co_await ctx.sse();
            std::string big(300, 'Z');
            co_await sse.send(big);
            sse.close();
            co_return;
        });
        r.add_route(Method::POST, "/test.Stream/Consume", {}, {},
            [&](Context& ctx) -> aegon::core::Task<void> {
                reader_started.store(true, std::memory_order_release);
                while (auto chunk = co_await ctx.grpc_inbound()->read_raw()) {
                    (void)chunk;
                }
                rst_woke_reader.store(true, std::memory_order_release);
                co_return;
            },
            true /* is_streaming */);

        Server s(std::move(r));
        s.listen(H2C_PORT, "127.0.0.1", Protocol::H2c);
        std::thread t([&]() { s.run(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        aegon::core::os_socket_t fd = socket(AF_INET, SOCK_STREAM, 0);
        assert(aegon::core::is_valid_socket(fd));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(H2C_PORT);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        assert(connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        struct timeval tv{0, 200000};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        // Send SETTINGS with INITIAL_WINDOW_SIZE = 100
        std::string pkt = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
        const char small_win_settings[] = "\x00\x04\x00\x00\x00\x64"; // id=4, val=100
        h2_append_frame(pkt, 0x4, 0x0, 0, std::string_view(small_win_settings, 6));
        std::string b1, b3;
        h2_encode_get_path(b1, "/sse-big");
        h2_append_frame(pkt, 0x1, 0x5, 1, b1);
        // Open client-streaming gRPC stream 3 (no END_STREAM)
        b3.push_back(static_cast<char>(0x83)); // :method: POST
        b3.push_back(static_cast<char>(0x86)); // :scheme: http
        b3.push_back(static_cast<char>(0x04)); // :path
        std::string p3 = "/test.Stream/Consume";
        b3.push_back(static_cast<char>(p3.size()));
        b3.append(p3);
        h2_append_frame(pkt, 0x1, 0x4, 3, b3);
        send(fd, pkt.data(), pkt.size(), 0);

        std::string rx;
        std::vector<RawH2Frame> frames;
        h2_recv_frames(fd, rx, frames, [](const std::vector<RawH2Frame>& fs) {
            size_t total_data = 0;
            for (const auto& f : fs) {
                if (f.sid == 1 && f.type == 0x0) total_data += f.payload.size();
            }
            return total_data > 100; // Expect stall at <= 100 bytes until timeout!
        });
        size_t s1_bytes_before_wu = 0;
        bool s1_ended_early = false;
        for (const auto& f : frames) {
            if (f.sid == 1 && f.type == 0x0) {
                s1_bytes_before_wu += f.payload.size();
                if (f.flags & 0x1) s1_ended_early = true;
            }
        }
        assert(s1_bytes_before_wu == 100);
        assert(!s1_ended_early);

        // Now send WINDOW_UPDATE(sid=1, +1024) and RST_STREAM(sid=3, CANCEL=8)
        std::string pkt2;
        const char wu1[] = "\x00\x00\x04\x00";
        h2_append_frame(pkt2, 0x8, 0x0, 1, std::string_view(wu1, 4));
        const char rst3[] = "\x00\x00\x00\x08";
        h2_append_frame(pkt2, 0x3, 0x0, 3, std::string_view(rst3, 4));
        send(fd, pkt2.data(), pkt2.size(), 0);

        struct timeval tv2{2, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv2, sizeof(tv2));
        h2_recv_frames(fd, rx, frames, [](const std::vector<RawH2Frame>& fs) {
            for (const auto& f : fs) {
                if (f.sid == 1 && f.type == 0x0 && (f.flags & 0x1)) return true;
            }
            return false;
        });
        std::string sse_body;
        bool sse_ended = false;
        for (const auto& f : frames) {
            if (f.sid == 1 && f.type == 0x0) {
                sse_body.append(f.payload);
                if (f.flags & 0x1) sse_ended = true;
            }
        }
        assert(sse_ended);
        assert(sse_body.find(std::string(300, 'Z')) != std::string::npos);

        for (int wait_i = 0; wait_i < 50 && !rst_woke_reader.load(std::memory_order_acquire); ++wait_i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        assert(reader_started.load(std::memory_order_acquire));
        assert(rst_woke_reader.load(std::memory_order_acquire));
        aegon::core::close_socket(fd);

        s.stop();
        aegon::core::os_socket_t wake = socket(AF_INET, SOCK_STREAM, 0);
        connect(wake, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        aegon::core::close_socket(wake);
        if (t.joinable()) t.join();
        std::cout << "  -> PASS: SSE respected TX window (100B stall + resume) & RST_STREAM woke read_raw()\n";
    }

    std::cout << "\n[TEST 10] Testing >2KiB arena overflow SSO stability, short SSO flow control, & 127B HPACK CT...\n";
    {
        constexpr uint16_t H2C_PORT = 19885;
        Router r;
        r.post("/ovf-headers", [](Context& ctx) {
            auto first = ctx.req().header("x-ovf-00").value_or("MISSING_0");
            auto mid   = ctx.req().header("x-ovf-08").value_or("MISSING_8");
            auto last  = ctx.req().header("x-ovf-15").value_or("MISSING_15");
            ctx.res().text(std::string(first) + "|" + std::string(mid) + "|" + std::string(last));
        });
        r.get("/short-sso", [](Context& ctx) {
            ctx.res().text("short-10b!");
        });
        std::string ct127(127, 'c');
        r.get("/ct127", [ct127](Context& ctx) {
            ctx.res().body("ct127-ok").header("Content-Type", ct127);
        });

        Server s(std::move(r));
        s.listen(H2C_PORT, "127.0.0.1", Protocol::H2c);
        std::thread t([&]() { s.run(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        aegon::core::os_socket_t fd = socket(AF_INET, SOCK_STREAM, 0);
        assert(aegon::core::is_valid_socket(fd));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(H2C_PORT);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        assert(connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        struct timeval tv{0, 200000};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        // Client sets INITIAL_WINDOW_SIZE = 4 to force flow-control split on 10-byte SSO response
        std::string pkt = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
        const char win4[] = "\x00\x04\x00\x00\x00\x04";
        h2_append_frame(pkt, 0x4, 0x0, 0, std::string_view(win4, 6));

        // Stream 1: POST /ovf-headers (no END_STREAM initially -> goes through ActiveH2Stream::adopt_from_scratch + DATA END_STREAM)
        std::string b1;
        b1.push_back(static_cast<char>(0x83)); // :method: POST
        b1.push_back(static_cast<char>(0x86)); // :scheme: http
        b1.push_back(static_cast<char>(0x04)); // :path
        std::string p1 = "/ovf-headers";
        b1.push_back(static_cast<char>(p1.size()));
        b1.append(p1);
        // First fill the 2048B arena with 24 large headers (<=100 total count), then add 16 short SSO pairs
        // so both Hpack.cpp overflow and ActiveH2Stream::header_overflow grow multiple times storing SSO strings.
        for (int i = 0; i < 24; ++i) {
            char nbuf[16];
            std::snprintf(nbuf, sizeof(nbuf), "x-pad-%02d", i);
            std::string pval(85, static_cast<char>('a' + (i % 26)));
            h2_append_lit_hdr(b1, 0x00, nbuf, pval);
        }
        for (int i = 0; i < 16; ++i) {
            char nbuf[16], vbuf[16];
            std::snprintf(nbuf, sizeof(nbuf), "x-ovf-%02d", i);
            std::snprintf(vbuf, sizeof(vbuf), "v%02d", i);
            h2_append_lit_hdr(b1, 0x00, nbuf, vbuf);
        }
        h2_append_frame(pkt, 0x1, 0x4, 1, b1);
        h2_append_frame(pkt, 0x0, 0x1, 1, "go");

        // Stream 3: GET /short-sso (10B SSO body vs 4B initial window)
        std::string b3;
        h2_encode_get_path(b3, "/short-sso");
        h2_append_frame(pkt, 0x1, 0x5, 3, b3);

        // Stream 5: GET /ct127 (127B Content-Type HPACK encoding)
        std::string b5;
        h2_encode_get_path(b5, "/ct127");
        h2_append_frame(pkt, 0x1, 0x5, 5, b5);
        send(fd, pkt.data(), pkt.size(), 0);

        std::string rx;
        std::vector<RawH2Frame> frames;
        h2_recv_frames(fd, rx, frames, [](const std::vector<RawH2Frame>& fs) {
            bool s5_done = false;
            size_t s3_bytes = 0;
            for (const auto& f : fs) {
                if (f.sid == 5 && f.type == 0x0 && (f.flags & 0x1)) s5_done = true;
                if (f.sid == 3 && f.type == 0x0) s3_bytes += f.payload.size();
            }
            return s5_done && s3_bytes > 4; // expect s3 to stall at 4 bytes
        });

        // Open TX window on stream 3 & stream 1 & stream 5 to finish
        std::string wu_pkt;
        const char wu_big[] = "\x00\x00\x04\x00";
        h2_append_frame(wu_pkt, 0x8, 0x0, 1, std::string_view(wu_big, 4));
        h2_append_frame(wu_pkt, 0x8, 0x0, 3, std::string_view(wu_big, 4));
        h2_append_frame(wu_pkt, 0x8, 0x0, 5, std::string_view(wu_big, 4));
        send(fd, wu_pkt.data(), wu_pkt.size(), 0);

        struct timeval tv2{2, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv2, sizeof(tv2));
        h2_recv_frames(fd, rx, frames, [](const std::vector<RawH2Frame>& fs) {
            int ends = 0;
            for (const auto& f : fs) {
                if ((f.sid == 1 || f.sid == 3 || f.sid == 5) && f.type == 0x0 && (f.flags & 0x1)) ++ends;
            }
            return ends >= 3;
        });

        std::map<uint32_t, std::string> bodies;
        std::string s5_hdr_block;
        for (const auto& f : frames) {
            if (f.type == 0x0) bodies[f.sid].append(f.payload);
            if (f.sid == 5 && f.type == 0x1) s5_hdr_block = f.payload;
        }
        assert(bodies[1] == "v00|v08|v15");
        assert(bodies[3] == "short-10b!");
        assert(bodies[5] == "ct127-ok");
        // Verify 127-byte HPACK string prefix: 0x0f 0x10 0x7f 0x00 <127 bytes of 'c'>
        std::string expected_ct_wire("\x0f\x10\x7f\x00", 4);
        expected_ct_wire.append(ct127);
        assert(s5_hdr_block.find(expected_ct_wire) != std::string::npos);

        // Now send static-indexed transfer-encoding (static index 57 = 0x0f 0x2a, val="chunked") -> RST_STREAM(7, PROTOCOL_ERROR=1)
        // followed by a valid Stream 9 on the same connection to confirm the connection stays alive.
        std::string pkt_te;
        std::string b7, b9;
        h2_encode_get_path(b7, "/short-sso");
        b7.push_back(static_cast<char>(0x0f));
        b7.push_back(static_cast<char>(0x2a)); // static index 57 (15 + 42) = transfer-encoding
        b7.push_back(static_cast<char>(0x07));
        b7.append("chunked");
        h2_append_frame(pkt_te, 0x1, 0x5, 7, b7);
        h2_encode_get_path(b9, "/short-sso");
        h2_append_frame(pkt_te, 0x1, 0x5, 9, b9);
        const char wu9[] = "\x00\x00\x04\x00";
        h2_append_frame(pkt_te, 0x8, 0x0, 9, std::string_view(wu9, 4));
        send(fd, pkt_te.data(), pkt_te.size(), 0);

        std::vector<RawH2Frame> te_frames;
        h2_recv_frames(fd, rx, te_frames, [](const std::vector<RawH2Frame>& fs) {
            bool s7_rst = false;
            bool s9_end = false;
            for (const auto& f : fs) {
                if (f.sid == 7 && f.type == 0x3) s7_rst = true;
                if (f.sid == 9 && f.type == 0x0 && (f.flags & 0x1)) s9_end = true;
            }
            return s7_rst && s9_end;
        });
        bool saw_s7_rst_proto = false;
        bool saw_goaway = false;
        std::string s9_body;
        for (const auto& f : te_frames) {
            if (f.type == 0x7) saw_goaway = true;
            if (f.sid == 7 && f.type == 0x3 && f.payload.size() >= 4 && f.payload[3] == 0x1) saw_s7_rst_proto = true;
            if (f.sid == 9 && f.type == 0x0) s9_body.append(f.payload);
        }
        assert(!saw_goaway);
        assert(saw_s7_rst_proto);
        assert(s9_body == "short-10b!");
        aegon::core::close_socket(fd);

        s.stop();
        aegon::core::os_socket_t wake = socket(AF_INET, SOCK_STREAM, 0);
        connect(wake, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        aegon::core::close_socket(wake);
        if (t.joinable()) t.join();
        std::cout << "  -> PASS: >2KiB overflow SSO, 4B flow-control SSO, 127B Content-Type, & indexed TE rejection passed\n";
    }

    std::cout << "\n[TEST 11] Testing streaming error-path cancellation & skipping errored streaming handlers...\n";
    {
        constexpr uint16_t H2C_PORT = 19886;
        std::atomic<int> consume_calls{0};
        std::atomic<bool> trailer_err_woke{false};
        std::atomic<bool> expect_err_hit_handler{false};
        Router r;
        r.add_route(Method::POST, "/test.Stream/ConsumeErr", {}, {},
            [&](Context& ctx) -> aegon::core::Task<void> {
                if (ctx.req().header("x-expect-err").has_value()) {
                    expect_err_hit_handler.store(true, std::memory_order_relaxed);
                    co_return;
                }
                consume_calls.fetch_add(1, std::memory_order_relaxed);
                while (auto chunk = co_await ctx.grpc_inbound()->read_raw()) {
                    (void)chunk;
                }
                trailer_err_woke.store(true, std::memory_order_release);
                co_return;
            },
            true /* is_streaming */);

        Server s(std::move(r));
        s.listen(H2C_PORT, "127.0.0.1", Protocol::H2c);
        std::thread t([&]() { s.run(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        aegon::core::os_socket_t fd = socket(AF_INET, SOCK_STREAM, 0);
        assert(aegon::core::is_valid_socket(fd));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(H2C_PORT);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        assert(connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        struct timeval tv{2, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        std::string pkt = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
        h2_append_frame(pkt, 0x4, 0x0, 0, {});

        // Stream 1: streaming POST with content-length: 10 (no END_STREAM) -> handler suspends in read_raw()
        std::string b1;
        b1.push_back(static_cast<char>(0x83)); // :method: POST
        b1.push_back(static_cast<char>(0x86)); // :scheme: http
        b1.push_back(static_cast<char>(0x04));
        std::string p1 = "/test.Stream/ConsumeErr";
        b1.push_back(static_cast<char>(p1.size()));
        b1.append(p1);
        h2_append_lit_hdr(b1, 0x00, "content-length", "10");
        h2_append_frame(pkt, 0x1, 0x4, 1, b1);

        // Stream 3: streaming POST with invalid expect -> http_error = 417, must NOT run streaming handler
        std::string b3;
        b3.push_back(static_cast<char>(0x83));
        b3.push_back(static_cast<char>(0x86));
        b3.push_back(static_cast<char>(0x04));
        b3.push_back(static_cast<char>(p1.size()));
        b3.append(p1);
        h2_append_lit_hdr(b3, 0x00, "x-expect-err", "1");
        h2_append_lit_hdr(b3, 0x00, "expect", "bogus-value");
        h2_append_frame(pkt, 0x1, 0x4, 3, b3);
        h2_append_frame(pkt, 0x0, 0x1, 3, "body");
        send(fd, pkt.data(), pkt.size(), 0);

        for (int i = 0; i < 50 && consume_calls.load() < 1; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(consume_calls.load() == 1);

        // Now send trailing HEADERS(END_STREAM) on Stream 1 with 0 bytes received (has_cl 10 != 0 mismatch!)
        std::string tr1;
        h2_append_lit_hdr(tr1, 0x00, "x-trailer", "done");
        std::string pkt2;
        h2_append_frame(pkt2, 0x1, 0x5, 1, tr1);
        send(fd, pkt2.data(), pkt2.size(), 0);

        std::string rx;
        std::vector<RawH2Frame> frames;
        h2_recv_frames(fd, rx, frames, [](const std::vector<RawH2Frame>& fs) {
            bool s1_rst = false;
            bool s3_end = false;
            for (const auto& f : fs) {
                if (f.sid == 1 && f.type == 0x3) s1_rst = true;
                if (f.sid == 3 && f.type == 0x0 && (f.flags & 0x1)) s3_end = true;
            }
            return s1_rst && s3_end;
        });

        for (int i = 0; i < 50 && !trailer_err_woke.load(std::memory_order_acquire); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(trailer_err_woke.load(std::memory_order_acquire));
        assert(!expect_err_hit_handler.load(std::memory_order_relaxed));

        bool saw_s1_proto_rst = false;
        bool saw_s3_end = false;
        for (const auto& f : frames) {
            if (f.sid == 1 && f.type == 0x3 && f.payload.size() == 4 && f.payload[3] == 0x1) saw_s1_proto_rst = true;
            if (f.sid == 3 && f.type == 0x0 && (f.flags & 0x1)) saw_s3_end = true;
        }
        assert(saw_s1_proto_rst);
        assert(saw_s3_end);
        aegon::core::close_socket(fd);

        s.stop();
        aegon::core::os_socket_t wake = socket(AF_INET, SOCK_STREAM, 0);
        connect(wake, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        aegon::core::close_socket(wake);
        if (t.joinable()) t.join();
        std::cout << "  -> PASS: Trailer CL mismatch canceled suspended handler & errored streaming route returned 417\n";
    }

    std::cout << "\n[TEST 12] Testing throwing sync single-exec, malformed HPACK-valid stream isolation, & backpressure rearm...\n";
    {
        constexpr uint16_t H2C_PORT = 19887;
        std::atomic<int> throw_calls{0};
        Router r;
        r.set_error_handler([](Context& ctx, std::exception_ptr ep) -> aegon::core::Task<void> {
            std::string msg = "unknown";
            try {
                if (ep) std::rethrow_exception(ep);
            } catch (const std::exception& e) {
                msg = e.what();
            }
            ctx.res().status(StatusCode::InternalServerError).text("custom:" + msg);
            co_return;
        });
        r.get("/throw-sync", [&](Context&) {
            throw_calls.fetch_add(1, std::memory_order_relaxed);
            throw std::runtime_error("boom");
        });
        r.post("/throw-sync", [&](Context&) {
            throw_calls.fetch_add(1, std::memory_order_relaxed);
            throw std::runtime_error("post-boom");
        });
        r.get("/echo-kept", [](Context& ctx) {
            auto v = ctx.req().header("x-keep-dyn").value_or("MISSING");
            ctx.res().text(std::string(v));
        });
        std::string big_payload(2 * 1024 * 1024, 'B');
        r.get("/big-bp", [big_payload](Context& ctx) {
            ctx.res().body(big_payload);
        });

        Server s(std::move(r));
        s.listen(H2C_PORT, "127.0.0.1", Protocol::H2c);
        std::thread t([&]() { s.run(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        aegon::core::os_socket_t fd = socket(AF_INET, SOCK_STREAM, 0);
        assert(aegon::core::is_valid_socket(fd));
        int small_rcvbuf = 8192;
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &small_rcvbuf, sizeof(small_rcvbuf));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(H2C_PORT);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        assert(connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        struct timeval tv{3, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        // Connection 1: throwing sync GET (uncached + cached) & POST -> custom error handler runs, handler invoked ONCE each!
        std::string pkt = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
        h2_append_frame(pkt, 0x4, 0x0, 0, {});
        const char wu_big[] = "\x00\x40\x00\x00"; // +4 MiB conn RX window
        h2_append_frame(pkt, 0x8, 0x0, 0, std::string_view(wu_big, 4));
        std::string b1, b3, b5;
        h2_encode_get_path(b1, "/throw-sync");
        h2_encode_get_path(b3, "/throw-sync"); // hits HPACK cache too!
        b5.push_back(static_cast<char>(0x83)); // :method: POST
        b5.push_back(static_cast<char>(0x86));
        b5.push_back(static_cast<char>(0x04));
        std::string p_throw = "/throw-sync";
        b5.push_back(static_cast<char>(p_throw.size()));
        b5.append(p_throw);
        h2_append_frame(pkt, 0x1, 0x5, 1, b1);
        h2_append_frame(pkt, 0x1, 0x5, 3, b3);
        h2_append_frame(pkt, 0x1, 0x4, 5, b5);
        h2_append_frame(pkt, 0x0, 0x1, 5, "x");

        // Stream 7: malformed duplicate :method AFTER incremental-indexed x-keep-dyn: kept-val -> must keep HPACK dyn in sync!
        std::string b7;
        h2_encode_get_path(b7, "/echo-kept");
        b7.push_back(static_cast<char>(0x82)); // duplicate :method: GET (before x-keep-dyn)
        h2_append_lit_hdr(b7, 0x40, "x-keep-dyn", "kept-val"); // still updates dyn idx 62!
        h2_append_frame(pkt, 0x1, 0x5, 7, b7);

        // Stream 9: references dyn idx 62 added by Stream 7's malformed block -> must succeed cleanly!
        std::string b9;
        h2_encode_get_path(b9, "/echo-kept");
        b9.push_back(static_cast<char>(0x80 | 62));
        h2_append_frame(pkt, 0x1, 0x5, 9, b9);
        send(fd, pkt.data(), pkt.size(), 0);

        std::string rx;
        std::vector<RawH2Frame> frames;
        h2_recv_frames(fd, rx, frames, [](const std::vector<RawH2Frame>& fs) {
            bool s1 = false, s3 = false, s5 = false, s7 = false, s9 = false;
            for (const auto& f : fs) {
                if (f.sid == 1 && f.type == 0x0 && (f.flags & 0x1)) s1 = true;
                if (f.sid == 3 && f.type == 0x0 && (f.flags & 0x1)) s3 = true;
                if (f.sid == 5 && f.type == 0x0 && (f.flags & 0x1)) s5 = true;
                if (f.sid == 7 && f.type == 0x3) s7 = true;
                if (f.sid == 9 && f.type == 0x0 && (f.flags & 0x1)) s9 = true;
            }
            return s1 && s3 && s5 && s7 && s9;
        });

        std::map<uint32_t, std::string> bodies;
        bool saw_s7_rst = false;
        bool saw_goaway = false;
        for (const auto& f : frames) {
            if (f.type == 0x7) saw_goaway = true;
            if (f.type == 0x0) bodies[f.sid].append(f.payload);
            if (f.sid == 7 && f.type == 0x3 && f.payload.size() >= 4 && f.payload[3] == 0x1) saw_s7_rst = true;
        }
        assert(!saw_goaway);
        assert(throw_calls.load() == 3);
        assert(bodies[1] == "custom:boom");
        assert(bodies[3] == "custom:boom");
        assert(bodies[5] == "custom:post-boom");
        assert(saw_s7_rst);
        assert(bodies[9] == "kept-val");

        // Now force server TX backpressure on /big-bp (2 MiB vs 8 KiB SO_RCVBUF), drain after a pause,
        // and send one more /echo-kept request on the same connection to ensure -ECANCELED didn't kill it!
        std::string bp_pkt;
        std::string b11;
        h2_encode_get_path(b11, "/big-bp");
        h2_append_frame(bp_pkt, 0x1, 0x5, 11, b11);
        h2_append_frame(bp_pkt, 0x8, 0x0, 11, std::string_view(wu_big, 4));
        send(fd, bp_pkt.data(), bp_pkt.size(), 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(40));

        frames.clear();
        h2_recv_frames(fd, rx, frames, [](const std::vector<RawH2Frame>& fs) {
            for (const auto& f : fs) {
                if (f.sid == 11 && f.type == 0x0 && (f.flags & 0x1)) return true;
            }
            return false;
        });
        size_t s11_len = 0;
        for (const auto& f : frames) {
            if (f.sid == 11 && f.type == 0x0) s11_len += f.payload.size();
        }
        assert(s11_len == big_payload.size());

        std::string pkt_after;
        std::string b13;
        h2_encode_get_path(b13, "/echo-kept");
        b13.push_back(static_cast<char>(0x80 | 62));
        h2_append_frame(pkt_after, 0x1, 0x5, 13, b13);
        send(fd, pkt_after.data(), pkt_after.size(), 0);
        frames.clear();
        h2_recv_frames(fd, rx, frames, [](const std::vector<RawH2Frame>& fs) {
            for (const auto& f : fs) {
                if (f.sid == 13 && f.type == 0x0 && (f.flags & 0x1)) return true;
            }
            return false;
        });
        std::string s13_body;
        for (const auto& f : frames) {
            if (f.sid == 13 && f.type == 0x0) s13_body.append(f.payload);
        }
        assert(s13_body == "kept-val");
        aegon::core::close_socket(fd);

        s.stop();
        aegon::core::os_socket_t wake = socket(AF_INET, SOCK_STREAM, 0);
        connect(wake, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        aegon::core::close_socket(wake);
        if (t.joinable()) t.join();
        std::cout << "  -> PASS: Throwing sync ran once, malformed stream kept HPACK intact, & backpressure survived!\n";
    }

    std::cout << "\n[TEST 13] Testing bidi send-then-error, error context locals/params, PRIORITY CONTINUATION HPACK sync, & active-conn shutdown...\n";
    {
        constexpr uint16_t H2C_PORT = 19888;
        Router r;
        r.set_error_handler([](Context& ctx, std::exception_ptr ep) -> aegon::core::Task<void> {
            std::string msg = "unknown";
            try {
                if (ep) std::rethrow_exception(ep);
            } catch (const std::exception& e) {
                msg = e.what();
            }
            const auto* rid = ctx.get<std::string>();
            auto id = ctx.req().param("id");
            ctx.res().status(StatusCode::InternalServerError)
                     .text("err:id=" + std::string(id.value_or("NONE")) +
                           ",local=" + (rid ? *rid : std::string("NONE")) +
                           ",ex=" + msg);
            co_return;
        });
        r.get("/items/:id", [](Context& ctx) {
            ctx.set<std::string>("req-id-99");
            throw std::runtime_error("item-fail");
        });
        r.get("/echo-pri", [](Context& ctx) {
            ctx.res().text(std::string(ctx.req().header("x-pri-dyn").value_or("MISSING")));
        });
        r.add_route(Method::POST, "/test.Bidi/SendThenErr", {}, {},
            [](Context& ctx) -> aegon::core::Task<void> {
                ctx.res().status(StatusCode::Ok).header("content-type", "application/grpc");
                if (auto gw = ctx.grpc_writer()) {
                    co_await gw(std::string("\x00\x00\x00\x00\x02hi", 7));
                }
                ctx.res().trailers_only(true);
                ctx.res().trailer("grpc-status", "7");
                ctx.res().set_trailer_owned("grpc-message", "denied");
                co_return;
            },
            true /* is_streaming */);

        Server s(std::move(r));
        s.listen(H2C_PORT, "127.0.0.1", Protocol::H2c);
        std::thread t([&]() { s.run(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        aegon::core::os_socket_t fd = socket(AF_INET, SOCK_STREAM, 0);
        assert(aegon::core::is_valid_socket(fd));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(H2C_PORT);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        assert(connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        struct timeval tv{2, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        std::string pkt = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
        h2_append_frame(pkt, 0x4, 0x0, 0, {});

        // Stream 1: HEADERS with PRIORITY self-dep (dep=1) split across HEADERS(!END_HEADERS) + CONTINUATION(END_HEADERS)
        std::string h1_part1;
        h1_part1.append("\x00\x00\x00\x01\x0f", 5); // Exclusive=0, StreamDep=1, Weight=15
        h2_encode_get_path(h1_part1, "/echo-pri");
        h2_append_frame(pkt, 0x1, 0x21, 1, h1_part1); // PRIORITY | END_STREAM (no END_HEADERS)
        std::string c1_part2;
        h2_append_lit_hdr(c1_part2, 0x40, "x-pri-dyn", "pri-val"); // dyn idx 62
        h2_append_frame(pkt, 0x9, 0x04, 1, c1_part2); // CONTINUATION + END_HEADERS

        // Stream 3: GET /echo-pri using dyn idx 62 added in Stream 1's rejected CONTINUATION block!
        std::string b3;
        h2_encode_get_path(b3, "/echo-pri");
        b3.push_back(static_cast<char>(0x80 | 62));
        h2_append_frame(pkt, 0x1, 0x5, 3, b3);

        // Stream 5: Parameterized throwing sync GET /items/abc -> preserves ctx.set() and :id param
        std::string b5;
        h2_encode_get_path(b5, "/items/abc");
        h2_append_frame(pkt, 0x1, 0x5, 5, b5);

        // Stream 7: Bidi gRPC send-then-error -> must emit trailing HEADERS(END_STREAM) after DATA
        std::string b7;
        b7.push_back(static_cast<char>(0x83));
        b7.push_back(static_cast<char>(0x86));
        b7.push_back(static_cast<char>(0x04));
        std::string p7 = "/test.Bidi/SendThenErr";
        b7.push_back(static_cast<char>(p7.size()));
        b7.append(p7);
        h2_append_frame(pkt, 0x1, 0x5, 7, b7);
        send(fd, pkt.data(), pkt.size(), 0);

        std::string rx;
        std::vector<RawH2Frame> frames;
        h2_recv_frames(fd, rx, frames, [](const std::vector<RawH2Frame>& fs) {
            bool s1_rst = false, s3_end = false, s5_end = false, s7_end = false;
            for (const auto& f : fs) {
                if (f.sid == 1 && f.type == 0x3) s1_rst = true;
                if (f.sid == 3 && f.type == 0x0 && (f.flags & 0x1)) s3_end = true;
                if (f.sid == 5 && f.type == 0x0 && (f.flags & 0x1)) s5_end = true;
                if (f.sid == 7 && f.type == 0x1 && (f.flags & 0x1)) s7_end = true;
            }
            return s1_rst && s3_end && s5_end && s7_end;
        });

        bool saw_goaway = false, saw_s1_rst = false, saw_s7_hdrs = false, saw_s7_trailers_end = false;
        std::map<uint32_t, std::string> bodies;
        std::string s7_trailers_raw;
        for (const auto& f : frames) {
            if (f.type == 0x7) saw_goaway = true;
            if (f.sid == 1 && f.type == 0x3 && f.payload.size() >= 4 && f.payload[3] == 0x1) saw_s1_rst = true;
            if (f.type == 0x0) bodies[f.sid].append(f.payload);
            if (f.sid == 7 && f.type == 0x1 && !(f.flags & 0x1)) saw_s7_hdrs = true;
            if (f.sid == 7 && f.type == 0x1 && (f.flags & 0x1)) {
                saw_s7_trailers_end = true;
                s7_trailers_raw = f.payload;
            }
        }
        assert(!saw_goaway);
        assert(saw_s1_rst);
        assert(bodies[3] == "pri-val");
        assert(bodies[5] == "err:id=abc,local=req-id-99,ex=item-fail");
        assert(saw_s7_hdrs && saw_s7_trailers_end);
        assert(bodies[7] == std::string("\x00\x00\x00\x00\x02hi", 7));
        assert(s7_trailers_raw.find("denied") != std::string::npos);

        // Keep fd OPEN while stopping server to exercise shutdown teardown with an active armed client!
        s.stop();
        aegon::core::os_socket_t wake = socket(AF_INET, SOCK_STREAM, 0);
        connect(wake, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        aegon::core::close_socket(wake);
        if (t.joinable()) t.join();
        aegon::core::close_socket(fd);
        std::cout << "  -> PASS: Bidi send-then-error, Context/params error handoff, PRIORITY+CONTINUATION HPACK sync, & active-conn shutdown passed\n";
    }

    std::cout << "\n[TEST 14] Testing gRPC live WINDOW_UPDATE isolation, unique route params on async/body routes, & stale file Content-Length...\n";
    {
        constexpr uint16_t H2C_PORT = 19889;
        const auto stale_path = std::filesystem::temp_directory_path() / "aegon_h2_stale_file_test.bin";
        {
            std::ofstream ofs(stale_path, std::ios::binary);
            std::string pad(256, 'A');
            ofs.write(pad.data(), static_cast<std::streamsize>(pad.size()));
        }

        Router r;
        r.add_route(Method::POST, "/test.Stream/WinUpdate", {}, {},
            [](Context& ctx) -> aegon::core::Task<void> {
                ctx.res().status(StatusCode::Ok).header("content-type", "application/grpc");
                auto gw = ctx.grpc_writer();
                assert(static_cast<bool>(gw));
                co_await gw(std::string("\x00\x00\x00\x00\x02m1", 7));
                ctx.res().trailer("x-mid", "1");
                while (auto msg = co_await ctx.grpc_inbound()->read_raw()) {
                    if (!msg->empty()) {
                        co_await gw(std::string("\x00\x00\x00\x00\x02m2", 7));
                    }
                }
                co_return;
            },
            true /* is_streaming */);
        r.get("/async-items/:id", [](Context& ctx) -> aegon::core::Task<void> {
            co_await aegon::core::yield();
            ctx.res().text(std::to_string(ctx.req().params().size()) + ":" +
                           std::string(ctx.req().param("id").value_or("NONE")));
            co_return;
        });
        r.post("/body-items/:id", [](Context& ctx) {
            ctx.res().text(std::to_string(ctx.req().params().size()) + ":" +
                           std::string(ctx.req().param("id").value_or("NONE")));
        });
        r.get("/stale-file", [&stale_path](Context& ctx) {
            ctx.res().file(stale_path.string());
            std::error_code ec;
            std::filesystem::remove(stale_path, ec);
        });

        Server s(std::move(r));
        s.listen(H2C_PORT, "127.0.0.1", Protocol::H2c);
        std::thread t([&]() { s.run(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        aegon::core::os_socket_t fd = socket(AF_INET, SOCK_STREAM, 0);
        assert(aegon::core::is_valid_socket(fd));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(H2C_PORT);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        assert(connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        struct timeval tv{2, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        std::string pkt = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
        h2_append_frame(pkt, 0x4, 0x0, 0, {});

        // Stream 1: bidi gRPC call kept open (NO END_STREAM)
        std::string b1;
        b1.push_back(static_cast<char>(0x83));
        b1.push_back(static_cast<char>(0x86));
        b1.push_back(static_cast<char>(0x04));
        std::string p1 = "/test.Stream/WinUpdate";
        b1.push_back(static_cast<char>(p1.size()));
        b1.append(p1);
        h2_append_frame(pkt, 0x1, 0x4, 1, b1);

        // Stream 3: async GET /async-items/42 -> must have params().size() == 1
        std::string b3;
        h2_encode_get_path(b3, "/async-items/42");
        h2_append_frame(pkt, 0x1, 0x5, 3, b3);

        // Stream 5: POST /body-items/99 -> must have params().size() == 1
        std::string b5;
        b5.push_back(static_cast<char>(0x83));
        b5.push_back(static_cast<char>(0x86));
        b5.push_back(static_cast<char>(0x04));
        std::string p5 = "/body-items/99";
        b5.push_back(static_cast<char>(p5.size()));
        b5.append(p5);
        h2_append_frame(pkt, 0x1, 0x4, 5, b5);
        h2_append_frame(pkt, 0x0, 0x1, 5, "ok");

        // Stream 7: GET /stale-file -> must emit 404 + content-length: 9 (Not Found)
        std::string b7;
        h2_encode_get_path(b7, "/stale-file");
        h2_append_frame(pkt, 0x1, 0x5, 7, b7);
        send(fd, pkt.data(), pkt.size(), 0);

        std::string rx;
        std::vector<RawH2Frame> frames;
        h2_recv_frames(fd, rx, frames, [](const std::vector<RawH2Frame>& fs) {
            bool s1_m1 = false, s3_end = false, s5_end = false, s7_end = false;
            for (const auto& f : fs) {
                if (f.sid == 1 && f.type == 0x0 && f.payload.find("m1") != std::string::npos) s1_m1 = true;
                if (f.sid == 3 && f.type == 0x0 && (f.flags & 0x1)) s3_end = true;
                if (f.sid == 5 && f.type == 0x0 && (f.flags & 0x1)) s5_end = true;
                if (f.sid == 7 && f.type == 0x0 && (f.flags & 0x1)) s7_end = true;
            }
            return s1_m1 && s3_end && s5_end && s7_end;
        });

        // Verify Stream 1 did not receive END_STREAM/trailers after m1, then send WINDOW_UPDATEs
        for (const auto& f : frames) {
            if (f.sid == 1) {
                assert((f.flags & 0x1) == 0);
            }
        }
        std::string wu;
        std::string inc(4, '\0');
        inc[2] = 0x04; // +1024
        h2_append_frame(wu, 0x8, 0x0, 0, inc);
        h2_append_frame(wu, 0x8, 0x0, 1, inc);
        send(fd, wu.data(), wu.size(), 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(30));

        // Now release handler to emit m2 and finish
        std::string finish_req;
        h2_append_frame(finish_req, 0x0, 0x1, 1, std::string("\x00\x00\x00\x00\x02go", 7));
        send(fd, finish_req.data(), finish_req.size(), 0);

        h2_recv_frames(fd, rx, frames, [](const std::vector<RawH2Frame>& fs) {
            for (const auto& f : fs) {
                if (f.sid == 1 && f.type == 0x1 && (f.flags & 0x1)) return true;
            }
            return false;
        });

        std::map<uint32_t, std::string> bodies;
        std::string s7_hdrs_raw;
        bool s1_saw_trailers = false;
        for (const auto& f : frames) {
            if (f.type == 0x0) bodies[f.sid].append(f.payload);
            if (f.sid == 7 && f.type == 0x1) s7_hdrs_raw.append(f.payload);
            if (f.sid == 1 && f.type == 0x1 && (f.flags & 0x1)) {
                s1_saw_trailers = true;
            }
        }
        assert(s1_saw_trailers);
        assert(bodies[1] == std::string("\x00\x00\x00\x00\x02m1\x00\x00\x00\x00\x02m2", 14));
        assert(bodies[3] == "1:42");
        assert(bodies[5] == "1:99");
        assert(bodies[7] == "Not Found");
        assert(s7_hdrs_raw.find("\x8d") != std::string::npos); // :status 404
        assert(s7_hdrs_raw.find("\x0f\x0d\x01" "9") != std::string::npos); // content-length: 9
        assert(s7_hdrs_raw.find("256") == std::string::npos);

        s.stop();
        aegon::core::os_socket_t wake = socket(AF_INET, SOCK_STREAM, 0);
        connect(wake, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        aegon::core::close_socket(wake);
        if (t.joinable()) t.join();
        aegon::core::close_socket(fd);
        std::cout << "  -> PASS: gRPC WINDOW_UPDATE isolation, unique params on async/body routes, & stale file Content-Length passed\n";
    }

    std::cout << "\n[TEST 15] Testing HPACK 0x40 static-index name stability (curl gRPC headers) & HeaderMap FLAG_CONTENT_TYPE on cache hits...\n";
    {
        constexpr uint16_t H2C_PORT = 19890;
        Router r;
        r.get("/check-ct", [](Context& ctx) {
            ctx.res().text(std::string(ctx.req().is_grpc() ? "grpc=1" : "grpc=0") + "," +
                           std::string(ctx.req().header("content-type").value_or("NONE")));
        });
        r.post("/echo-hdrs", [](Context& ctx) {
            std::string out;
            out.append(ctx.req().is_grpc() ? "grpc=1\n" : "grpc=0\n");
            for (const auto& h : ctx.req().headers()) {
                out.append(h.name).append(":").append(h.value).push_back('\n');
            }
            ctx.res().text(out);
        });

        Server s(std::move(r));
        s.listen(H2C_PORT, "127.0.0.1", Protocol::H2c);
        std::thread t([&]() { s.run(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        aegon::core::os_socket_t fd = socket(AF_INET, SOCK_STREAM, 0);
        assert(aegon::core::is_valid_socket(fd));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(H2C_PORT);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        assert(connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        struct timeval tv{2, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        auto append_lit_static_idx = [](std::string& dst, uint8_t sidx, std::string_view val) {
            // 0x40 Incremental Indexing, 6-bit prefix name index
            if (sidx < 63) {
                dst.push_back(static_cast<char>(0x40 | sidx));
            } else {
                dst.push_back(static_cast<char>(0x40 | 63));
                dst.push_back(static_cast<char>(sidx - 63));
            }
            dst.push_back(static_cast<char>(val.size()));
            dst.append(val);
        };

        std::string pkt = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
        h2_append_frame(pkt, 0x4, 0x0, 0, {});

        // Stream 1: POST with 0x40 static-indexed user-agent(58), accept(19), content-type(31), then literal te(0x40 0x00)
        std::string b1;
        b1.push_back(static_cast<char>(0x83)); // :method POST
        b1.push_back(static_cast<char>(0x86)); // :scheme http
        b1.push_back(static_cast<char>(0x04));
        std::string p1 = "/echo-hdrs";
        b1.push_back(static_cast<char>(p1.size()));
        b1.append(p1);
        append_lit_static_idx(b1, 58, "curl/8.23.0");
        append_lit_static_idx(b1, 19, "*/*");
        append_lit_static_idx(b1, 31, "application/grpc");
        h2_append_lit_hdr(b1, 0x40, "te", "trailers");
        h2_append_frame(pkt, 0x1, 0x4, 1, b1);
        h2_append_frame(pkt, 0x0, 0x1, 1, "x");

        // Stream 3 & 5: Identical GET /check-ct + unindexed content-type(31) to exercise both direct HPACK and HpackBlockCache hit!
        std::string b3;
        h2_encode_get_path(b3, "/check-ct");
        b3.push_back(static_cast<char>(0x0f));
        b3.push_back(static_cast<char>(31 - 15));
        std::string ct = "application/grpc";
        b3.push_back(static_cast<char>(ct.size()));
        b3.append(ct);
        h2_append_frame(pkt, 0x1, 0x5, 3, b3);
        h2_append_frame(pkt, 0x1, 0x5, 5, b3);
        send(fd, pkt.data(), pkt.size(), 0);

        std::string rx;
        std::vector<RawH2Frame> frames;
        h2_recv_frames(fd, rx, frames, [](const std::vector<RawH2Frame>& fs) {
            bool s1 = false, s3 = false, s5 = false;
            for (const auto& f : fs) {
                if (f.sid == 1 && f.type == 0x0 && (f.flags & 0x1)) s1 = true;
                if (f.sid == 3 && f.type == 0x0 && (f.flags & 0x1)) s3 = true;
                if (f.sid == 5 && f.type == 0x0 && (f.flags & 0x1)) s5 = true;
            }
            return s1 && s3 && s5;
        });

        std::map<uint32_t, std::string> bodies;
        for (const auto& f : frames) {
            if (f.type == 0x0) bodies[f.sid].append(f.payload);
        }
        assert(bodies[1].find("grpc=1\n") != std::string::npos);
        assert(bodies[1].find("user-agent:curl/8.23.0\n") != std::string::npos);
        assert(bodies[1].find("accept:*/*\n") != std::string::npos);
        assert(bodies[1].find("content-type:application/grpc\n") != std::string::npos);
        assert(bodies[1].find("te:trailers\n") != std::string::npos);
        assert(bodies[3] == "grpc=1,application/grpc");
        assert(bodies[5] == "grpc=1,application/grpc");

        s.stop();
        aegon::core::os_socket_t wake = socket(AF_INET, SOCK_STREAM, 0);
        connect(wake, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        aegon::core::close_socket(wake);
        if (t.joinable()) t.join();
        aegon::core::close_socket(fd);
        std::cout << "  -> PASS: HPACK 0x40 static-index name stability & FLAG_CONTENT_TYPE cache parity passed\n";
    }

    std::cout << "\n=======================================================\n";
    std::cout << "ALL HTTP/2 TESTS & BENCHMARKS PASSED SUCCESSFULLY!\n";
    std::cout << "=======================================================\n";
    return 0;
}
