// M2 red-team HTTP hardening tests (REAL HttpServer on a random loopback port):
//   P1-1 connection cap (+ best-effort 503), whole-request deadline (Slowloris trickle), per-write deadline, bounded
//        worker queue (503 + recovery);
//   P2-1 one outbound WebSocket queue cap for broadcasts AND pongs;
//   P2-5 an exception on the net thread is logged and the server keeps serving; a throwing ws_text handler only
//        closes its own session;
//   P2-7 a corrupt global settings row fails closed (guarded routes 503, health never advertises "no PIN").
#include "doctest_include.hpp"

#include "api/router.hpp"
#include "core/civil_time.hpp"
#include "m2_http_client.hpp"
#include "storage/config_db.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <mutex>
#include <random>
#include <thread>

using namespace gt;
using m2test::Conn;
using m2test::request;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

bool wait_for(const std::function<bool()>& pred, int timeout_ms = 3000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(5ms);
    }
    return pred();
}

// A server with trivial handlers: "/slow" blocks its worker until `release`.
struct RawServer {
    std::atomic<bool> release{false};
    std::atomic<int> slow_started{0};
    std::mutex mu;
    std::vector<std::string> errors;
    std::unique_ptr<api::HttpServer> server;

    explicit RawServer(api::ServerConfig cfg) {
        cfg.port = 0;
        api::ServerHandlers h;
        h.http = [this](const api::HttpRequest& r) {
            if (r.path == "/slow") {
                slow_started.fetch_add(1);
                while (!release.load()) std::this_thread::sleep_for(2ms);
            }
            nlohmann::ordered_json j = nlohmann::ordered_json::object();
            j["ok"] = true;
            return api::HttpResponse::json(200, j);
        };
        h.ws_open = [](const api::HttpRequest&) { return api::WsDecision{true, 1000}; };
        h.ws_text = [](std::string_view t) -> std::optional<std::string> {
            if (t == "boom") throw std::runtime_error("ws handler failure");
            return std::string("echo");
        };
        h.on_error = [this](std::string_view event, std::string_view detail) {
            const std::lock_guard<std::mutex> lock(mu);
            errors.push_back(std::string(event) + ":" + std::string(detail));
        };
        server = std::make_unique<api::HttpServer>(cfg, h);
        server->start();
    }
    ~RawServer() {
        release.store(true);
        server->stop();
    }
    [[nodiscard]] std::uint16_t port() const { return server->port(); }
    bool logged(const std::string& line) {
        const std::lock_guard<std::mutex> lock(mu);
        for (const auto& e : errors) {
            if (e == line) return true;
        }
        return false;
    }
};

int close_code(const std::pair<std::uint8_t, std::string>& frame) {
    if (frame.second.size() < 2) return -1;
    return (static_cast<int>(static_cast<std::uint8_t>(frame.second[0])) << 8) | static_cast<std::uint8_t>(frame.second[1]);
}

}  // namespace

TEST_SUITE("m2.redteam.http") {
    TEST_CASE("P1-1: at most max_connections sockets; an extra one gets 503 and is closed; slots are reusable") {
        api::ServerConfig cfg;
        cfg.max_connections = 3;
        RawServer s(cfg);
        std::vector<std::unique_ptr<Conn>> held;
        for (int i = 0; i < 3; ++i) held.push_back(std::make_unique<Conn>(s.port()));
        REQUIRE(wait_for([&] { return s.server->stats().open_connections == 3U; }));
        Conn extra(s.port());
        CHECK(extra.read_response().status == 503);
        CHECK(extra.closed_by_peer());
        CHECK(s.server->stats().refused_connections == 1U);
        held.pop_back();
        REQUIRE(wait_for([&] { return s.server->stats().open_connections == 2U; }));
        CHECK(request(s.port(), "GET", "/fast").status == 200);
    }

    TEST_CASE("P1-1: a request trickled one byte at a time is cut at request_timeout_ms (Slowloris)") {
        api::ServerConfig cfg;
        cfg.request_timeout_ms = 600;
        cfg.idle_timeout_ms = 60'000;  // the idle timer alone would never fire: every byte re-arms it
        RawServer s(cfg);
        Conn c(s.port());
        c.send("GET /fast HTTP/1.1\r\nHost: 127.0.0.1\r\nX-Slow: ");
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < 40 && s.server->stats().request_timeouts == 0U; ++i) {
            std::this_thread::sleep_for(100ms);
            try {
                c.send("a");
            } catch (const std::runtime_error&) {
                break;  // the server already closed the socket
            }
        }
        CHECK(s.server->stats().request_timeouts == 1U);
        CHECK(c.closed_by_peer());
        CHECK(std::chrono::steady_clock::now() - t0 < 3s);
        // keep-alive: the gap BETWEEN requests is governed by the idle timer, not the request deadline
        Conn k(s.port());
        k.send(m2test::build_request("GET", "/fast", {}));
        CHECK(k.read_response().status == 200);
        std::this_thread::sleep_for(900ms);
        k.send(m2test::build_request("GET", "/fast", {}));
        CHECK(k.read_response().status == 200);
        CHECK(s.server->stats().request_timeouts == 1U);
    }

    TEST_CASE("M3 P2-1: a CRLF trickle BEFORE the request line (no on_message_begin) is still cut by the deadline") {
        api::ServerConfig cfg;
        cfg.request_timeout_ms = 600;
        cfg.idle_timeout_ms = 60'000;  // every "\r\n" re-arms the idle timer: only the request deadline can fire
        RawServer s(cfg);
        Conn c(s.port());
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < 40 && s.server->stats().request_timeouts == 0U; ++i) {
            try {
                c.send("\r\n");  // llhttp skips leading CRLFs without any parser callback
            } catch (const std::runtime_error&) {
                break;
            }
            std::this_thread::sleep_for(100ms);
        }
        CHECK(s.server->stats().request_timeouts == 1U);
        CHECK(c.closed_by_peer());
        CHECK(std::chrono::steady_clock::now() - t0 < 3s);
        // a normal keep-alive request after an idle gap is unaffected
        Conn k(s.port());
        k.send(m2test::build_request("GET", "/fast", {}));
        CHECK(k.read_response().status == 200);
        std::this_thread::sleep_for(900ms);
        k.send(m2test::build_request("GET", "/fast", {}));
        CHECK(k.read_response().status == 200);
        CHECK(s.server->stats().request_timeouts == 1U);
    }

    TEST_CASE("P1-1: a full worker queue answers 503 immediately, then recovers") {
        api::ServerConfig cfg;
        cfg.worker_threads = 1;
        cfg.max_pending_jobs = 1;
        RawServer s(cfg);
        Conn slow(s.port());
        slow.send(m2test::build_request("GET", "/slow", {}));
        REQUIRE(wait_for([&] { return s.slow_started.load() == 1; }));
        const auto busy = request(s.port(), "GET", "/fast");
        CHECK(busy.status == 503);
        CHECK(busy.header("retry-after") == "1");
        CHECK(s.server->stats().queue_full_503 == 1U);
        Conn ws(s.port());  // the WebSocket upgrade decision needs a worker slot too
        ws.send(m2test::ws_handshake("/ws"));
        CHECK(ws.read_response().status == 503);
        s.release.store(true);
        CHECK(slow.read_response().status == 200);
        REQUIRE(wait_for([&] { return s.server->stats().pending_jobs == 0U; }));
        CHECK(request(s.port(), "GET", "/fast").status == 200);
    }

    TEST_CASE("P2-5: an exception on the net thread is logged and the server keeps serving") {
        RawServer s(api::ServerConfig{});
        s.server->run_on_net_thread([] { throw std::runtime_error("injected net fault"); });
        REQUIRE(wait_for([&] { return s.server->stats().net_exceptions == 1U; }));
        CHECK(s.logged("net_thread_exception:injected net fault"));
        CHECK(request(s.port(), "GET", "/fast").status == 200);
        Conn c(s.port());
        c.send(m2test::ws_handshake("/ws"));
        REQUIRE(c.read_response().status == 101);
        c.ws_send(0x1, "hi");
        auto f = c.ws_read();
        REQUIRE(f.has_value());
        CHECK(f->second == "echo");
        c.ws_send(0x1, "boom");  // a throwing ws_text handler closes ONLY this session (1013)
        f = c.ws_read();
        REQUIRE(f.has_value());
        CHECK(f->first == 0x8U);
        CHECK(close_code(*f) == 1013);
        CHECK(s.server->stats().net_exceptions == 1U);
        CHECK(request(s.port(), "GET", "/fast").status == 200);
    }

    TEST_CASE("P1-1 / P2-1: a WebSocket peer that stops reading hits the queue cap and the write deadline") {
        api::ServerConfig cfg;
        cfg.write_timeout_ms = 800;
        cfg.max_ws_queue = 8;
        RawServer s(cfg);
        Conn c(s.port(), 4096);  // tiny receive buffer and the test never reads from it again
        c.send(m2test::ws_handshake("/ws"));
        REQUIRE(c.read_response().status == 101);
        REQUIRE(wait_for([&] { return s.server->ws_session_count() == 1U; }));
        s.server->broadcast_text(std::string(16U * 1024U * 1024U, 'x'));  // cannot be delivered: the write blocks
        std::this_thread::sleep_for(50ms);
        for (int i = 0; i < 20; ++i) c.ws_send(0x9, "p");  // pongs queue behind it -> the shared cap trips
        CHECK(wait_for([&] { return s.server->stats().ws_queue_overflows >= 1U; }, 5000));
        CHECK(wait_for([&] { return s.server->stats().write_timeouts >= 1U; }, 5000));
        CHECK(wait_for([&] { return s.server->ws_session_count() == 0U; }, 5000));
        CHECK(request(s.port(), "GET", "/fast").status == 200);
    }
}

TEST_SUITE("m2.redteam.settings") {
    TEST_CASE("P2-7: a corrupt settings row fails closed: guarded routes 503, health advertises a PIN") {
        std::random_device rd;
        const fs::path dir = fs::temp_directory_path() / ("gt_m2h_" + std::to_string(rd()) + std::to_string(rd()));
        const fs::path dist = dir / "dist";
        fs::create_directories(dist);
        {
            core::ManualClock clock{1'796'653'920'000, 1'000'000};
            storage::DataStoreOptions o;
            o.data_dir = dir / "data";
            o.mode = storage::OpenMode::ReadWrite;
            o.env = [](std::string_view) -> std::optional<std::string> { return std::nullopt; };
            storage::DataStore store(o);
            store.config().set_kv("settings", "{\"access_pin_hash\": \"pbkdf2$trunc", "now");  // torn write
            api::AuthService auth(store, clock, o.env);
            api::StaticFiles statics(dist);
            api::Router router(api::ApiContext{store, auth, statics, {}, clock});
            api::ServerConfig cfg;
            cfg.port = 0;
            api::HttpServer server(cfg, router.handlers());
            server.start();
            CHECK(request(server.port(), "GET", "/api/orders").status == 503);  // never "PIN disabled"
            CHECK(request(server.port(), "GET", "/api/dashboard").status == 503);
            const auto h = request(server.port(), "GET", "/api/health");
            CHECK(h.status == 200);
            CHECK(nlohmann::json::parse(h.body)["has_pin"] == true);
            CHECK_THROWS_AS(store.config().set_active_account_id(core::BrokerType::PaperTw, "now"),
                            storage::ConfigCorruptError);  // a writer never replaces the corrupt row with {}
            CHECK(store.config().get_kv("settings") == std::optional<std::string>("{\"access_pin_hash\": \"pbkdf2$trunc"));
            server.stop();
        }
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
}
