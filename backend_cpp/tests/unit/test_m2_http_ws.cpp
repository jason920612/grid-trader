// M2 HTTP / WebSocket integration tests: a REAL HttpServer on a random loopback port, driven over TCP.
// Host allow-list 403, CSRF 403, CORS preflight, PIN guard + rate limit + refund, 30-day sessions + PIN-change
// revocation, WebSocket tickets / ping-pong / close codes, X-Account-Id 428 / 400, every read-only endpoint,
// static files with path traversal attempts, llhttp fragmentation / keep-alive / pipelining / smuggling / limits.
#include "doctest_include.hpp"

#include "api/router.hpp"
#include "core/civil_time.hpp"
#include "core/crypto.hpp"
#include "m2_http_client.hpp"
#include "storage/codec_common.hpp"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <thread>

using namespace gt;
using m2test::Conn;
using m2test::Headers;
using m2test::request;
namespace fs = std::filesystem;

namespace {

constexpr const char* kPin = "24681357";
constexpr std::int64_t kT0 = 1'796'653'920'000;

fs::path temp_dir(const char* tag) {
    std::random_device rd;
    const fs::path p = fs::temp_directory_path() / (std::string("gt_m2_") + tag + "_" + std::to_string(rd()));
    fs::create_directories(p);
    return p;
}

void write_text(const fs::path& p, const std::string& s) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << s;
}

nlohmann::ordered_json body_json(const m2test::Resp& r) { return nlohmann::ordered_json::parse(r.body); }

struct TestServer {
    fs::path dir = temp_dir("data");
    fs::path dist = temp_dir("dist");
    core::ManualClock clock{kT0, 1'000'000};
    std::unique_ptr<storage::DataStore> store;
    std::unique_ptr<api::AuthService> auth;
    std::unique_ptr<api::StaticFiles> statics;
    std::unique_ptr<api::Router> router;
    std::unique_ptr<api::HttpServer> server;

    explicit TestServer(bool pin, bool trust_reverse_proxy = false) {
        storage::DataStoreOptions o;
        o.data_dir = dir;
        o.mode = storage::OpenMode::ReadWrite;
        o.env = [trust_reverse_proxy](std::string_view name) -> std::optional<std::string> {
            if (trust_reverse_proxy && name == "GRIDTRADER_TRUST_REVERSE_PROXY") return "1";
            return std::nullopt;
        };
        store = std::make_unique<storage::DataStore>(o);
        const std::string now = core::format_iso_utc(kT0);
        nlohmann::ordered_json settings = nlohmann::ordered_json::object();
        settings["broker_type"] = "paper";
        settings["access_pin_hash"] = pin ? core::crypto::hash_pin_with_salt(kPin, core::crypto::Bytes(16, 7)) : "";
        store->config().set_kv("settings", settings.dump(), now);
        store->config().set_kv("active_account_id", "paper", now);
        seed(store->ledger(core::BrokerType::Paper), now);
        write_text(dist / "index.html", "<html>SPA</html>");
        write_text(dist / "assets" / "app.js", "console.log(1)");
        write_text(dist.parent_path() / (dist.filename().string() + "_secret.txt"), "TOP-SECRET");
        auth = std::make_unique<api::AuthService>(*store, clock, o.env);
        statics = std::make_unique<api::StaticFiles>(dist);
        router = std::make_unique<api::Router>(api::ApiContext{*store, *auth, *statics, {"trusted.example"}, clock});
        api::ServerConfig cfg;
        cfg.port = 0;
        server = std::make_unique<api::HttpServer>(cfg, router->handlers());
        server->start();
    }
    ~TestServer() {
        server->stop();
        server.reset();
        router.reset();
        store.reset();
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::remove(dist.parent_path() / (dist.filename().string() + "_secret.txt"), ec);
        fs::remove_all(dist, ec);
    }
    [[nodiscard]] std::uint16_t port() const { return server->port(); }

    static void seed(storage::LedgerDb& l, const std::string& now) {
        storage::BotConfig b;
        b.id = "bot-1";
        b.name = "SMH";
        b.symbol = "SMH";
        b.budget_usd = core::Money::from_units(10'000);
        b.total_shares = core::Shares::of(10);
        b.avg_cost = core::parse_px("450.5").value();
        l.save_bot(b, now);
        storage::OrderRecord o;
        o.id = "ord-1";
        o.broker_order_id = "B1";
        o.symbol = "SMH";
        o.quantity = core::Shares::of(5);
        o.limit_price = core::parse_px("440").value();
        o.notional_usd = core::Money::from_units(2200);
        o.status = core::OrderStatus::Submitted;
        o.created_at = now;
        l.save_order(o);
        storage::CashflowEntry e;
        e.id = "cf-1";
        e.bot_id = "bot-1";
        e.bot_name = "SMH, \"wide\"";
        e.symbol = "SMH";
        e.cycle_count = 1;
        e.tier_label = "TP1";
        e.shares_sold = core::Shares::of(3);
        e.avg_cost = core::parse_px("450.5").value();
        e.sell_price = core::parse_px("531.6").value();
        e.gross_proceeds_usd = core::parse_money("1594.8").value();
        e.created_at = now;
        l.save_ledger_entry(e);
        storage::QueuedCompensationOrder c;
        c.id = "comp-1";
        c.symbol = "SMH";
        c.quantity = core::Shares::of(2);
        c.original_trigger_price = core::parse_px("440").value();
        c.reason = "盤後";
        l.save_compensation_order(c, now);
        storage::CustomEtf etf;
        etf.id = "etf-1";
        etf.ticker = "AIX";
        etf.name = "AI";
        storage::EtfConstituent k;
        k.symbol = "NVDA";
        k.target_weight_pct = core::Ratio::from_units(100);
        k.shares = core::Shares::of(2);
        k.avg_cost = core::parse_px("180").value();
        etf.constituents.push_back(k);
        l.save_custom_etf(etf, now);
    }
};

Headers pin_h(const char* ip = "10.0.0.1", const char* pin = kPin) { return {{"X-Access-Pin", pin}, {"X-Real-IP", ip}}; }

}  // namespace

TEST_SUITE("m2.http.security") {
    TEST_CASE("Host allow-list, CSRF and CORS (main.py order)") {
        TestServer s(false);
        CHECK(request(s.port(), "GET", "/api/health", {{"Host", "evil.example"}}).status == 403);
        CHECK(body_json(request(s.port(), "GET", "/api/health", {{"Host", "evil.example:8001"}}))["detail"] ==
              "拒絕未授權的 Host 標頭 (evil.example:8001)");
        for (const char* ok : {"localhost:8001", "127.0.0.1", "[::1]:8001", "x-y.trycloudflare.com", "trusted.example"}) {
            CAPTURE(ok);
            CHECK(request(s.port(), "GET", "/api/health", {{"Host", ok}}).status == 200);
        }
        CHECK(request(s.port(), "GET", "/api/health", {{"Host", "trycloudflare.com"}}).status == 403);
        // CSRF on mutating requests
        CHECK(request(s.port(), "POST", "/api/auth/verify", {{"Origin", "https://evil.example"}}, R"({"pin":"x"})").status == 403);
        CHECK(request(s.port(), "POST", "/api/auth/verify", {{"Sec-Fetch-Site", "cross-site"}}, R"({"pin":"x"})").status == 403);
        CHECK(request(s.port(), "POST", "/api/auth/verify",
                      {{"Sec-Fetch-Site", "cross-site"}, {"Origin", "capacitor://localhost"}}, R"({"pin":"x"})").status == 200);
        CHECK(request(s.port(), "POST", "/api/auth/verify", {{"Origin", "http://127.0.0.1:8001"}}, R"({"pin":"x"})").status == 200);
        CHECK(request(s.port(), "POST", "/api/auth/verify", {{"Origin", "http://localhost:5173"}}, R"({"pin":"x"})").status == 200);
        CHECK(request(s.port(), "GET", "/api/health", {{"Origin", "https://evil.example"}}).status == 200);  // GET: no CSRF
        // CORS preflight + simple headers
        const auto pre = request(s.port(), "OPTIONS", "/api/orders",
                                 {{"Origin", "http://localhost:5173"}, {"Access-Control-Request-Method", "POST"},
                                  {"Access-Control-Request-Headers", "x-access-pin, x-account-id, content-type"}});
        CHECK(pre.status == 200);
        CHECK(pre.header("access-control-allow-origin") == "http://localhost:5173");
        CHECK(pre.header("access-control-allow-credentials") == "true");
        CHECK(pre.header("access-control-allow-headers").find("X-Session-Token") != std::string::npos);
        CHECK(request(s.port(), "OPTIONS", "/api/orders", {{"Origin", "https://evil.example"}, {"Access-Control-Request-Method", "GET"}})
                  .status == 400);
        CHECK(request(s.port(), "OPTIONS", "/api/orders", {{"Origin", "http://localhost:5173"}, {"Access-Control-Request-Method", "GET"},
                                                           {"Access-Control-Request-Headers", "x-evil"}})
                  .body == "Disallowed CORS headers");
        const auto simple = request(s.port(), "GET", "/api/health", {{"Origin", "http://localhost:5173"}});
        CHECK(simple.header("access-control-expose-headers") == "X-Session-Invalid, X-Order-Outcome");
        CHECK(request(s.port(), "GET", "/api/health", {{"Origin", "https://evil.example"}}).header("access-control-allow-origin").empty());
    }
}

TEST_SUITE("m2.http.auth") {
    TEST_CASE("PIN guard: 401 without quota, reserve-before-PBKDF2, refund on success, cached PIN, sessions") {
        TestServer s(true, /*trust_reverse_proxy=*/true);
        CHECK(body_json(request(s.port(), "GET", "/api/health"))["has_pin"] == true);
        // missing PIN: 401 and NEVER consumes quota
        for (int i = 0; i < 12; ++i) CHECK(request(s.port(), "GET", "/api/orders", {{"X-Real-IP", "10.0.0.9"}}).status == 401);
        // a correct PIN refunds its slot and seeds the cache
        CHECK(request(s.port(), "GET", "/api/orders", pin_h("10.0.0.2")).status == 200);
        // 8 wrong PINs from one IP -> limited (429), even for a wrong PIN
        for (int i = 0; i < 8; ++i) CHECK(request(s.port(), "GET", "/api/orders", pin_h("10.0.0.3", "11111111")).status == 401);
        CHECK(request(s.port(), "GET", "/api/orders", pin_h("10.0.0.3", "11111111")).status == 429);
        CHECK(request(s.port(), "GET", "/api/orders", {{"X-Real-IP", "10.0.0.3"}}).status == 429);  // limited IP, no PIN
        // M2 red-team P1-2: the limiter is checked BEFORE the PIN cache - a limited IP gets 429 even for the correct,
        // already cached PIN (the cache is no guessing oracle) ...
        CHECK(request(s.port(), "GET", "/api/orders", pin_h("10.0.0.3")).status == 429);
        // ... while other IPs keep working with the cached PIN, and a cache hit refunds its slot (no quota drain)
        for (int i = 0; i < 20; ++i) CHECK(request(s.port(), "GET", "/api/orders", pin_h("10.0.0.7")).status == 200);
        for (int i = 0; i < 7; ++i) CHECK(request(s.port(), "GET", "/api/orders", pin_h("10.0.0.7", "11111111")).status == 401);
        CHECK(request(s.port(), "GET", "/api/orders", pin_h("10.0.0.7")).status == 200);  // 7 fails + refunded hits < 8
        // the 5-minute window slides
        s.clock.advance_ms(301'000);
        CHECK(request(s.port(), "GET", "/api/orders", pin_h("10.0.0.3", "11111111")).status == 401);
        // /api/auth/verify issues a 30-day session token
        const auto v = body_json(request(s.port(), "POST", "/api/auth/verify", {{"X-Real-IP", "10.0.0.4"}},
                                         std::string(R"({"pin":" )") + kPin + R"( "})"));
        REQUIRE(v["ok"] == true);
        const std::string tok = v["session_token"].get<std::string>();
        CHECK(request(s.port(), "GET", "/api/accounts", {{"X-Session-Token", tok}}).status == 200);
        CHECK(request(s.port(), "POST", "/api/auth/verify", {}, R"({"pin":"00000000"})").status == 401);
        CHECK(request(s.port(), "POST", "/api/auth/verify", {}, R"({"nope":1})").status == 422);
        CHECK(request(s.port(), "POST", "/api/auth/verify", {}, "{bad json").status == 422);
        const auto renewed = body_json(request(s.port(), "POST", "/api/auth/session", {{"X-Session-Token", tok}}));
        CHECK(renewed["expires_at"].get<std::int64_t>() == kT0 / 1000 + 301 + 30 * 86'400);
        // 30 days later the token is dead; a valid PIN still works and flags X-Session-Invalid
        s.clock.advance_ms(30LL * 86'400'000);
        CHECK(request(s.port(), "GET", "/api/accounts", {{"X-Session-Token", tok}}).status == 401);
        Headers both = pin_h("10.0.0.5");
        both.emplace_back("X-Session-Token", tok);
        const auto flagged = request(s.port(), "GET", "/api/accounts", both);
        CHECK(flagged.status == 200);
        CHECK(flagged.header("x-session-invalid") == "1");
        // changing the PIN revokes every session
        const std::string fresh = body_json(request(s.port(), "POST", "/api/auth/session", pin_h("10.0.0.6")))["session_token"].get<std::string>();
        CHECK(request(s.port(), "GET", "/api/orders", {{"X-Session-Token", fresh}}).status == 200);
        nlohmann::ordered_json st = nlohmann::ordered_json::object();
        st["access_pin_hash"] = core::crypto::hash_pin_with_salt("13579246", core::crypto::Bytes(16, 9));
        s.store->config().set_kv("settings", st.dump(), "now");
        CHECK(request(s.port(), "GET", "/api/orders", {{"X-Session-Token", fresh}}).status == 401);
    }

    TEST_CASE("X-Account-Id: 400 blank / unknown, active account when absent, 428 for writes") {
        TestServer s(false);
        CHECK(request(s.port(), "GET", "/api/orders", {{"X-Account-Id", " "}}).status == 400);
        const auto unknown = request(s.port(), "GET", "/api/orders", {{"X-Account-Id", "nope"}});
        CHECK(unknown.status == 400);
        CHECK(body_json(unknown)["detail"].get<std::string>().find("'nope'") != std::string::npos);
        CHECK(body_json(request(s.port(), "GET", "/api/orders")).size() == 1U);  // active = paper
        CHECK(body_json(request(s.port(), "GET", "/api/orders", {{"X-Account-Id", "paper"}})).size() == 1U);
        CHECK(body_json(request(s.port(), "GET", "/api/orders", {{"X-Account-Id", "shioaji_live"}})).empty());
        CHECK(request(s.port(), "POST", "/api/orders/ord-1/cancel", {}, "{}").status == 428);
        CHECK(request(s.port(), "POST", "/api/orders/ord-1/cancel", {{"X-Account-Id", "bad"}}, "{}").status == 400);
        CHECK(request(s.port(), "POST", "/api/orders/ord-1/cancel", {{"X-Account-Id", "paper"}}, "{}").status == 501);
    }
}

TEST_SUITE("m2.http.routes") {
    TEST_CASE("every read-only endpoint answers with the Python contract shape") {
        TestServer s(false);
        const auto acc = body_json(request(s.port(), "GET", "/api/accounts"));
        CHECK(acc["active_account_id"] == "paper");
        REQUIRE(acc["accounts"].size() == 7U);
        CHECK(acc["accounts"][0]["account_id"] == "paper");
        CHECK(acc["accounts"][0]["bots_count"] == 1);
        CHECK(acc["accounts"][0]["holdings_value_native"].get<double>() == doctest::Approx(4865.0));  // 4505 + 360
        CHECK(acc["accounts"][0]["valuation_uses_cost_fallback"] == true);
        CHECK(acc["accounts"][2]["balance_unconfirmed"] == true);  // live: 0 cash, unconfirmed
        CHECK(acc["global_live_summary"]["included_account_ids"].size() == 2U);
        const auto dash = body_json(request(s.port(), "GET", "/api/dashboard"));
        for (const char* k : {"account", "broker", "market_session", "reconciliation", "anti_default_guard", "settings",
                              "pools", "summary", "bots", "custom_etfs", "manual_positions", "pending_signals",
                              "compensation_queue", "velocity_guards", "price_overrides", "global_live_summary"}) {
            CAPTURE(k);
            CHECK(dash.contains(k));
        }
        CHECK(dash["settings"].contains("access_pin_hash") == false);
        CHECK(dash["bots"][0]["quote_unavailable"] == true);
        CHECK(dash["summary"]["queued_compensation_count"] == 1);
        CHECK(body_json(request(s.port(), "GET", "/api/orders"))[0]["id"] == "ord-1");
        CHECK(body_json(request(s.port(), "GET", "/api/ledger"))[0]["id"] == "cf-1");
        const auto csv = request(s.port(), "GET", "/api/ledger/export.csv");
        CHECK(csv.header("content-type") == "text/csv; charset=utf-8");
        CHECK(csv.body.rfind("\xEF\xBB\xBF時間 (UTC),", 0) == 0);
        CHECK(csv.body.find("\"SMH, \"\"wide\"\"\",SMH,1,TP1,3,450.5,531.6,1594.8,0.0") != std::string::npos);
        CHECK(body_json(request(s.port(), "GET", "/api/compensation"))[0]["id"] == "comp-1");
        CHECK(body_json(request(s.port(), "GET", "/api/compensation?status=executed")).empty());
        CHECK(body_json(request(s.port(), "GET", "/api/signals")).empty());
        const auto etfs = body_json(request(s.port(), "GET", "/api/custom-etfs"));
        CHECK(etfs[0]["nav_verified"] == false);
        CHECK(etfs[0]["constituents"][0]["market_value_usd"].get<double>() == doctest::Approx(360.0));
        const auto wl = body_json(request(s.port(), "GET", "/api/watchlist"));
        CHECK(wl.size() == 10U);  // 9 US catalog + 1 custom ETF
        CHECK(wl[9]["is_custom_etf"] == true);
        CHECK(body_json(request(s.port(), "GET", "/api/watchlist", {{"X-Account-Id", "paper_tw"}})).size() == 12U);
        CHECK(request(s.port(), "GET", "/api/nope").status == 404);
    }

    TEST_CASE("static files: SPA fallback, MIME and path traversal blocked") {
        TestServer s(false);
        CHECK(request(s.port(), "GET", "/").body == "<html>SPA</html>");
        CHECK(request(s.port(), "GET", "/some/route").body == "<html>SPA</html>");
        const auto js = request(s.port(), "GET", "/assets/app.js");
        CHECK(js.header("content-type") == "text/javascript; charset=utf-8");
        CHECK(js.body == "console.log(1)");
        CHECK(request(s.port(), "GET", "/assets/missing.js").status == 404);
        const std::string secret = "/../" + s.dist.filename().string() + "_secret.txt";
        for (const std::string& t : {secret, std::string("/%2e%2e/") + s.dist.filename().string() + "_secret.txt",
                                     std::string("/assets/../../") + s.dist.filename().string() + "_secret.txt",
                                     std::string("/..%5c") + s.dist.filename().string() + "_secret.txt",
                                     std::string("/C:/Windows/win.ini"), std::string("/%00index.html")}) {
            CAPTURE(t);
            const auto r = request(s.port(), "GET", t);
            CHECK(r.body.find("TOP-SECRET") == std::string::npos);
            CHECK((r.status == 404 || r.body == "<html>SPA</html>"));
        }
        CHECK(s.statics->resolve("/../x").has_value() == false);
        CHECK(s.statics->resolve("/index.html").has_value());
    }
}

TEST_SUITE("m2.ws") {
    TEST_CASE("tickets are single use / 45 s; ping-pong; 4401 / 4403 close codes; broadcast; 1001 on stop") {
        TestServer s(true);
        const auto ws_close_code = [&](const std::string& target, const Headers& extra) {
            Conn c(s.port());
            c.send(m2test::ws_handshake(target, extra));
            const auto r = c.read_response();
            REQUIRE(r.status == 101);
            const auto f = c.ws_read();
            REQUIRE(f.has_value());
            REQUIRE(f->first == 0x8U);
            return (static_cast<int>(static_cast<std::uint8_t>(f->second[0])) << 8) | static_cast<std::uint8_t>(f->second[1]);
        };
        const std::string t1 = body_json(request(s.port(), "POST", "/api/auth/ws-ticket", pin_h()))["ticket"].get<std::string>();
        CHECK(t1.size() == 32U);
        CHECK(request(s.port(), "POST", "/api/auth/ws-ticket").status == 401);  // ticket issuing needs auth
        CHECK(ws_close_code("/ws", {}) == 4401);
        CHECK(ws_close_code("/ws?ticket=" + t1, {{"Origin", "https://evil.example"}}) == 4403);  // checked first
        CHECK(ws_close_code("/ws?ticket=forged", {}) == 4401);
        {
            Conn c(s.port());
            c.send(m2test::ws_handshake("/ws?ticket=" + t1));
            const auto r = c.read_response();
            REQUIRE(r.status == 101);
            CHECK(r.header("sec-websocket-accept") == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");  // RFC 6455 example
            c.ws_send(0x1, "ping");
            auto f = c.ws_read();
            REQUIRE(f.has_value());
            CHECK(*f == std::make_pair(std::uint8_t{0x1}, std::string(R"({"type":"pong"})")));
            c.ws_send(0x9, "hb");
            f = c.ws_read();
            REQUIRE(f.has_value());
            CHECK(*f == std::make_pair(std::uint8_t{0xA}, std::string("hb")));
            for (int i = 0; i < 100 && s.server->ws_session_count() == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
            s.server->broadcast_text(R"({"type":"refresh","account_id":"paper"})");
            f = c.ws_read();
            REQUIRE(f.has_value());
            CHECK(f->second == R"({"type":"refresh","account_id":"paper"})");
            c.ws_send(0x8, std::string("\x03\xe8", 2));
            f = c.ws_read();
            REQUIRE(f.has_value());
            CHECK(f->first == 0x8U);
            CHECK(f->second.substr(0, 2) == std::string("\x03\xe8", 2));
        }
        CHECK(ws_close_code("/ws?ticket=" + t1, {}) == 4401);  // single use
        const std::string t2 = body_json(request(s.port(), "POST", "/api/auth/ws-ticket", pin_h()))["ticket"].get<std::string>();
        s.clock.advance_ms(46'000);
        CHECK(ws_close_code("/ws?ticket=" + t2, {}) == 4401);  // expired after 45 s
        const std::string t3 = body_json(request(s.port(), "POST", "/api/auth/ws-ticket", pin_h()))["ticket"].get<std::string>();
        Conn live(s.port());
        live.send(m2test::ws_handshake("/ws?ticket=" + t3));
        REQUIRE(live.read_response().status == 101);
        live.ws_send(0x1, std::string("\xff\xfe", 2));  // invalid UTF-8 text -> 1007
        const auto bad = live.ws_read();
        REQUIRE(bad.has_value());
        CHECK(bad->second.substr(0, 2) == std::string("\x03\xef", 2));
        const std::string t4 = body_json(request(s.port(), "POST", "/api/auth/ws-ticket", pin_h()))["ticket"].get<std::string>();
        Conn going(s.port());
        going.send(m2test::ws_handshake("/ws?ticket=" + t4));
        REQUIRE(going.read_response().status == 101);
        for (int i = 0; i < 100 && s.server->ws_session_count() == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        s.server->stop();
        const auto bye = going.ws_read();
        REQUIRE(bye.has_value());
        CHECK(bye->second.substr(0, 2) == std::string("\x03\xe9", 2));  // 1001 going away
    }
}

TEST_SUITE("m2.http.parser") {
    TEST_CASE("fragmented bytes, keep-alive, pipelining, smuggling guard, size limits") {
        TestServer s(false);
        {
            Conn c(s.port());
            c.send_slowly(m2test::build_request("GET", "/api/health", {}), 1);
            CHECK(c.read_response().status == 200);
            c.send(m2test::build_request("GET", "/api/signals", {}));  // keep-alive: same connection
            CHECK(c.read_response().body == "[]");
            c.send(m2test::build_request("GET", "/api/signals", {}) + m2test::build_request("GET", "/api/health", {}));
            CHECK(c.read_response().body == "[]");  // pipelined: answered in order
            CHECK(c.read_response().status == 200);
        }
        {
            Conn c(s.port());
            c.send("POST /api/auth/verify HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 5\r\n"
                   "Transfer-Encoding: chunked\r\n\r\n0\r\n\r\n");
            CHECK(c.read_response().status == 400);
            CHECK(c.closed_by_peer());
        }
        {
            Conn c(s.port());
            c.send("POST /api/auth/verify HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 3000000\r\n\r\n");
            CHECK(c.read_response().status == 413);
        }
        {
            Conn c(s.port());
            c.send("POST /api/auth/verify HTTP/1.1\r\nHost: 127.0.0.1\r\nTransfer-Encoding: chunked\r\n\r\n");
            const std::string chunk(1024 * 1024, 'a');
            char hex[16];
            std::snprintf(hex, sizeof(hex), "%zx\r\n", chunk.size());
            c.send(hex + chunk + "\r\n" + hex + chunk + "\r\n" + hex + chunk + "\r\n0\r\n\r\n");
            CHECK(c.read_response().status == 413);
        }
        {
            Conn c(s.port());
            c.send("GET /api/health HTTP/1.1\r\nHost: 127.0.0.1\r\nX-Big: " + std::string(70 * 1024, 'x') + "\r\n\r\n");
            CHECK(c.read_response().status == 431);
        }
        {
            Conn c(s.port());
            c.send("GARBAGE\r\n\r\n");
            CHECK(c.read_response().status == 400);
        }
        CHECK(request(s.port(), "GET", "/other", {{"Upgrade", "websocket"}, {"Connection", "Upgrade"}}).status == 404);
        CHECK(request(s.port(), "GET", "/ws", {{"Upgrade", "websocket"}, {"Connection", "Upgrade"}}).status == 400);
    }
}
