// M4-C2 end-to-end API scenarios, part 2: the write guard (4 in flight -> 503 + retry-after, an in-flight key ->
// 409, the 25 s deadline -> 504 + X-Order-Outcome: unknown with the queued job never executed), the /ws live push,
// the SPA / static serving + traversal refusal, the security middleware, PIN sessions, custom ETFs and the
// ledger / pools / kill switch / settings / paper reset / broker / Telegram routes.
#include "m4c_api_support.hpp"
#include "m4a_support.hpp"
#include "api/dto.hpp"
#include "engine/typhoon.hpp"

#include <algorithm>
#include <future>
#include <thread>

using namespace m4capi;

namespace {

const Json kSpot = {{"symbol", "SMH"}, {"action", "BUY"}, {"order_type", "LMT"}, {"tif", "DAY"}, {"quantity", 1}, {"limit_price", 999}};

// Reads WebSocket frames until one contains `needle` (text frames only).
bool ws_wait_for(m2test::Conn& c, const std::string& needle) {
    for (int i = 0; i < 20; ++i) {
        const auto f = c.ws_read(20'000);
        if (!f) return false;
        if (f->first == 0x1 && f->second.find(needle) != std::string::npos) return true;
    }
    return false;
}

}  // namespace

TEST_SUITE("m4c.api") {
    TEST_CASE("write guard: 4 in flight -> 503 retry-after 1; same key in flight -> 409") {
        Rig rig;
        REQUIRE(rig.post("/api/market/simulate", Json{{"symbol", "SMH"}, {"price", 900.0}}).status == 200);
        auto& g = rig.srv->write_guard();
        {
            auto s1 = g.acquire(gt::core::BrokerType::Paper, std::nullopt);
            auto s2 = g.acquire(gt::core::BrokerType::Paper, std::nullopt);
            auto s3 = g.acquire(gt::core::BrokerType::Paper, std::nullopt);
            auto s4 = g.acquire(gt::core::BrokerType::Paper, std::nullopt);
            CHECK(g.inflight(gt::core::BrokerType::Paper) == 4);
            auto busy = rig.post("/api/spot/order", kSpot, "paper", idem("spot-busy-00001"));
            CHECK(busy.status == 503);
            CHECK(busy.header("retry-after") == "1");
            CHECK(busy.detail().find("寫入佇列忙碌") != std::string::npos);
            // other accounts are never blocked by a busy one
            CHECK(rig.post("/api/kill-switch", Json{{"enabled", false}}, "paper_tw").status == 200);
        }
        CHECK(g.inflight(gt::core::BrokerType::Paper) == 0);
        {
            auto held = g.acquire(gt::core::BrokerType::Paper, std::string("spot-dup-000001"));
            auto dup = rig.post("/api/spot/order", kSpot, "paper", idem("spot-dup-000001"));
            CHECK(dup.status == 409);
            CHECK(dup.detail().find("仍在處理中") != std::string::npos);
        }
        CHECK(rig.post("/api/spot/order", kSpot, "paper", idem("spot-dup-000001")).status == 200);
    }

    TEST_CASE("deadline: a queued order past the timeout -> 504 + X-Order-Outcome unknown, never executed later") {
        Rig rig;
        rig.srv->write_guard().set_default_timeout_ms(400);
        std::promise<void> gate;
        auto opened = gate.get_future().share();
        rig.srv->manager().actor(gt::core::BrokerType::Paper).post_async([opened](gt::engine::EngineContext&, gt::engine::OrderGateway&) {
            (void)opened.wait_for(std::chrono::seconds(30));  // the strand is busy
        });
        auto r = rig.post("/api/spot/order", kSpot, "paper", idem("spot-slow-00001"));
        CHECK(r.status == 504);
        CHECK(r.header("x-order-outcome") == "unknown");
        CHECK(r.detail().find("結果不明") != std::string::npos);
        auto t = rig.post("/api/bots/none/toggle", Json{{"paused", true}});  // unknown_outcome_on_timeout = false
        CHECK(t.status == 504);
        CHECK(t.header("x-order-outcome").empty());
        gate.set_value();
        rig.srv->write_guard().set_default_timeout_ms(25'000);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        auto orders = rig.call("GET", "/api/orders");
        CHECK(orders.json.empty());  // cancelled before it started: no broker / ledger side effect
        CHECK(rig.srv->write_guard().inflight(gt::core::BrokerType::Paper) == 0);
    }

    TEST_CASE("WebSocket /ws: accepted without PIN, receives the live refresh + engine events, ping -> pong") {
        Rig rig;
        REQUIRE(rig.post("/api/market/simulate", Json{{"symbol", "SMH"}, {"price", 900.0}}).status == 200);
        m2test::Conn ws(rig.port);
        ws.send(m2test::ws_handshake("/ws", {{"Host", "127.0.0.1"}}));
        const auto hs = ws.read_response();
        REQUIRE(hs.status == 101);
        CHECK(rig.post("/api/kill-switch", Json{{"enabled", true}}).status == 200);
        CHECK(ws_wait_for(ws, "\"refresh\""));
        CHECK(rig.post("/api/spot/order", kSpot, "paper", idem("spot-ws-0000001")).status == 400);  // killed
        CHECK(rig.post("/api/kill-switch", Json{{"enabled", false}}).status == 200);
        CHECK(rig.post("/api/spot/order", kSpot, "paper", idem("spot-ws-0000002")).status == 200);
        CHECK(ws_wait_for(ws, "order_filled"));  // engine event pushed by the AccountManager sink
        ws.ws_send(0x1, "ping");
        CHECK(ws_wait_for(ws, "pong"));
        m2test::Conn evil(rig.port);
        evil.send(m2test::ws_handshake("/ws", {{"Host", "127.0.0.1"}, {"Origin", "https://evil.example"}}));
        CHECK(evil.read_response().status == 101);
        const auto close = evil.ws_read(5'000);
        REQUIRE(close.has_value());
        CHECK(close->first == 0x8);  // 4403 forbidden origin
    }

    TEST_CASE("SPA + static: index fallback, assets, traversal blocked, unknown /api 404 / 405") {
        Rig rig;
        auto root = rig.call("GET", "/", {}, "");
        CHECK(root.status == 200);
        CHECK(root.raw.body.find("GridTrader") != std::string::npos);
        CHECK(rig.call("GET", "/settings/deep/link", {}, "").raw.body.find("GridTrader") != std::string::npos);
        auto js = rig.call("GET", "/assets/app.js", {}, "");
        CHECK(js.status == 200);
        CHECK(js.header("content-type").find("javascript") != std::string::npos);
        CHECK(rig.call("GET", "/assets/missing.js", {}, "").status == 404);
        auto trav = rig.call("GET", "/..%2F..%2Fetc%2Fpasswd", {}, "");
        CHECK(trav.raw.body.find("root:") == std::string::npos);
        auto api404 = rig.call("GET", "/api/nope", {}, "");
        CHECK(api404.status == 404);
        CHECK(api404.detail() == "API endpoint not found");
        CHECK(rig.call("POST", "/api/nope", "{}", "paper").status == 405);
        CHECK(rig.call("PUT", "/api/orders", "{}", "paper").status == 405);
    }

    TEST_CASE("security middleware: Host allow-list, CSRF, account header, PIN + session token") {
        Rig rig;
        CHECK(rig.call("GET", "/api/dashboard", {}, "paper", {{"Host", "evil.example"}}).status == 403);
        CHECK(rig.post("/api/kill-switch", Json{{"enabled", false}}, "paper", {{"Origin", "https://evil.example"}}).status == 403);
        CHECK(rig.post("/api/kill-switch", Json{{"enabled", false}}, "paper", {{"Sec-Fetch-Site", "cross-site"}}).status == 403);
        auto unk = rig.call("GET", "/api/dashboard", {}, "nope_acct");
        CHECK(unk.status == 400);
        CHECK(unk.detail().find("'nope_acct'") != std::string::npos);
        // PIN: set it (session token re-issued), then every protected route needs the token or the PIN
        auto set = rig.call("PUT", "/api/settings", Json{{"access_pin", "short"}}.dump());
        CHECK(set.status == 400);
        set = rig.call("PUT", "/api/settings", Json{{"access_pin", "pin-12345678"}}.dump());
        REQUIRE(set.status == 200);
        const std::string tok = set.json["session_token"].get<std::string>();
        CHECK(!tok.empty());
        CHECK(rig.call("GET", "/api/dashboard").status == 401);
        CHECK(rig.call("GET", "/api/health", {}, "").json["has_pin"] == true);
        CHECK(rig.call("GET", "/api/dashboard", {}, "paper", {{"X-Session-Token", tok}}).status == 200);
        CHECK(rig.call("GET", "/api/dashboard", {}, "paper", {{"X-Access-Pin", "pin-12345678"}}).status == 200);
        auto v = rig.post("/api/auth/verify", Json{{"pin", "pin-12345678"}}, "");
        CHECK(v.status == 200);
        CHECK(!v.json["session_token"].get<std::string>().empty());
        CHECK(rig.post("/api/auth/verify", Json{{"pin", "wrong-pin-0000"}}, "").status == 401);
        m2test::Conn ws(rig.port);
        ws.send(m2test::ws_handshake("/ws", {{"Host", "127.0.0.1"}}));
        CHECK(ws.read_response().status == 101);
        const auto closed = ws.ws_read(5'000);
        REQUIRE(closed.has_value());
        CHECK(closed->first == 0x8);  // 4401: no ticket
    }

    TEST_CASE("custom ETFs: themes, CRUD, preview, trade, compensations, kbars") {
        Rig rig;
        auto th = rig.call("GET", "/api/custom-etfs/themes");
        REQUIRE(th.status == 200);
        REQUIRE(!th.json.empty());
        const Json theme = th.json[0];
        Json cons = Json::array();
        for (const auto& c : theme["constituents"]) {
            cons.push_back(Json{{"symbol", c["symbol"]}, {"name_zh", c["name_zh"]}, {"target_weight_pct", c["target_weight_pct"]}});
        }
        auto tk = rig.call("GET", "/api/custom-etfs/themes/" + theme["id"].get<std::string>() + "/kbars?days=30");
        CHECK(tk.status == 200);
        CHECK(rig.call("GET", "/api/custom-etfs/themes/nope/kbars").status == 404);
        const Json body = {{"ticker", "MYETF"}, {"name", "My ETF"}, {"theme_id", theme["id"]}, {"constituents", cons}};
        CHECK(rig.post("/api/custom-etfs", Json{{"ticker", "X1"}, {"name", "x"}, {"constituents", Json::array()}}, "paper",
                       idem("etf-key-0000000"))
                  .status == 422);
        auto c = rig.post("/api/custom-etfs", body, "paper", idem("etf-key-0000001"));
        REQUIRE(c.status == 200);
        const std::string id = c.json["id"].get<std::string>();
        CHECK(rig.call("GET", "/api/custom-etfs").json.size() == 1);
        auto p = rig.call("PATCH", "/api/custom-etfs/" + id, Json{{"name", "Renamed ETF"}}.dump());
        REQUIRE(p.status == 200);
        CHECK(p.json["name"] == "Renamed ETF");
        CHECK(rig.call("PATCH", "/api/custom-etfs/nope", Json{{"name", "x"}}.dump()).status == 404);
        const Json buy = {{"action", "BUY"}, {"budget_usd", 5000}};
        auto pv = rig.post("/api/custom-etfs/" + id + "/preview", buy);
        REQUIRE(pv.status == 200);
        CHECK(pv.json.contains("legs"));
        CHECK(rig.post("/api/custom-etfs/" + id + "/preview", Json{{"action", "BUY"}}).status == 422);
        auto tr = rig.post("/api/custom-etfs/" + id + "/trade", buy, "paper", idem("etftrade-0000001"));
        CHECK(tr.status == 200);
        auto cc = rig.post("/api/custom-etfs/" + id + "/compensations/cancel", Json::object());
        CHECK(cc.status == 200);
        auto k = rig.call("GET", "/api/custom-etfs/" + id + "/kbars?days=30");
        CHECK(k.status == 200);
        CHECK(rig.call("GET", "/api/custom-etfs/nope/kbars").status == 404);
        auto refused = rig.call("DELETE", "/api/custom-etfs/" + id);
        CHECK(refused.status == 400);  // constituents still held
        auto del = rig.call("DELETE", "/api/custom-etfs/" + id + "?transfer_shares_to_manual=true");
        CHECK(del.status == 200);
        CHECK(rig.call("GET", "/api/custom-etfs").json.empty());
    }

    TEST_CASE("ledger + CSV, pools, withdraw, kill switch, settings, paper reset, broker, Telegram") {
        Rig rig;
        CHECK(rig.call("GET", "/api/ledger").json.is_array());
        auto csv = rig.call("GET", "/api/ledger/export.csv");
        REQUIRE(csv.status == 200);
        CHECK(csv.raw.body.rfind("\xEF\xBB\xBF", 0) == 0);
        CHECK(csv.raw.body.find("總成交額(USD)") != std::string::npos);
        CHECK(csv.header("content-disposition") == "attachment; filename=grid_cashflow_ledger_paper.csv");
        CHECK(rig.call("GET", "/api/ledger/export.csv", {}, "paper_tw").raw.body.find("總成交額(TWD)") != std::string::npos);

        auto pools = rig.call("GET", "/api/dashboard").json["pools"];
        const auto ver = pools["version"].get<std::int64_t>();
        Json put = pools;
        put["broker_cash_usd"] = 60000;
        auto pp = rig.call("PUT", "/api/pools", put.dump());
        REQUIRE(pp.status == 200);
        CHECK(pp.json["broker_cash_usd"] == 60000.0);
        CHECK(rig.call("PUT", "/api/pools", put.dump()).status == 409);  // stale version
        CHECK(rig.call("PATCH", "/api/pools", Json{{"broker_cash_usd", 1}}.dump()).status == 400);  // expected_version required
        CHECK(rig.call("PATCH", "/api/pools", Json{{"broker_cash_usd", 1}, {"expected_version", ver}}.dump()).status == 409);
        auto pt = rig.call("PATCH", "/api/pools", Json{{"emergency_cash_usd", 1234.5}, {"expected_version", ver + 1}}.dump());
        REQUIRE(pt.status == 200);
        CHECK(rig.post("/api/pools/withdraw-skimmed", Json{{"amount_usd", 10}}).status == 428);
        CHECK(rig.post("/api/pools/withdraw-skimmed", Json{{"amount_usd", 10}}, "paper", idem("wd-key-00000001")).status == 400);  // pool empty
        CHECK(rig.post("/api/pools/sync-broker-balance", Json::object()).status == 400);  // paper has no bank balance

        auto on = rig.post("/api/kill-switch", Json{{"enabled", true}});
        REQUIRE(on.status == 200);
        CHECK(on.json["kill_switch"] == true);
        CHECK(on.json["kill_switch_persisted"] == true);
        CHECK(rig.call("GET", "/api/dashboard").json["settings"]["kill_switch"] == true);
        auto off = rig.post("/api/kill-switch", Json{{"enabled", false}});
        REQUIRE(off.status == 200);
        CHECK(off.json["kill_switch"] == false);

        auto st = rig.call("PUT", "/api/settings", Json{{"account_label", "My Paper"}, {"open_buffer_minutes", 5}}.dump());
        REQUIRE(st.status == 200);
        CHECK(st.json["ok"] == true);
        CHECK(st.json["broker_changed"] == false);
        CHECK(st.json["broker"]["broker_type"] == "paper");
        CHECK(rig.call("GET", "/api/dashboard").json["account"]["label"] == "My Paper");
        CHECK(rig.call("PUT", "/api/settings", Json{{"open_buffer_minutes", 99}}.dump()).status == 422);
        CHECK(rig.call("PUT", "/api/settings", Json{{"shioaji_api_key", "ab••••"}}.dump(), "shioaji_sim").status == 400);
        CHECK(rig.call("PUT", "/api/settings", Json{{"broker_type", "shioaji_sim"}}.dump()).status == 400);

        auto reset = rig.post("/api/paper/reset", Json::object());
        REQUIRE(reset.status == 200);
        CHECK(reset.json["message"] == "已清空模擬盤測試帳本與部位");
        CHECK(rig.post("/api/paper/reset", Json::object(), "shioaji_sim").status == 403);
        auto rc = rig.post("/api/broker/reconnect", Json::object());
        REQUIRE(rc.status == 200);
        CHECK(rc.json["connected"] == true);
        auto rc2 = rig.post("/api/broker/reconnect", Json::object(), "shioaji_sim");
        REQUIRE(rc2.status == 200);
        CHECK(rc2.json["connected"] == false);
        auto sy = rig.post("/api/broker/sync", Json::object());
        REQUIRE(sy.status == 200);
        CHECK(sy.json["reconciliation"]["status"] == "paper_simulated");
        CHECK(rig.post("/api/broker/apply-cash-sync", Json::object()).status != 500);
        auto tg = rig.post("/api/telegram/test", Json::object());
        CHECK(tg.status == 400);
        CHECK(tg.detail() == "尚未設定 Telegram Bot Token 或 Chat ID");
    }

    TEST_CASE("P1-1 / P1-2: TW multi-leg manual bot order preserves unknown on replay and breaks cleanly on order_blocked") {
        using gt::core::BrokerType;
        gt::core::ManualClock clk(m4a::tpe("2026-12-07", 10, 0), 1'000'000);
        auto tw_mock = std::make_shared<m4a::MockBroker>(BrokerType::ShioajiTwLive);
        gt::feeds::Quote q50;
        q50.symbol = "0050";
        q50.price = m4a::px("100");
        q50.prev_close = m4a::px("100");
        q50.high_52w = m4a::px("110");
        q50.low_52w = m4a::px("80");
        q50.high_52w_is_live = true;
        q50.rth_session_ready = true;
        q50.source = gt::feeds::QuoteSource::ShioajiTw;
        q50.origin = gt::feeds::QuoteOrigin::StreamTick;
        q50.ts_utc_ms = clk.now_utc_ms();
        tw_mock->clock = &clk;
        tw_mock->full_quotes["0050"] = q50;
        tw_mock->evidence = gt::broker::MarketOpenEvidence{"2026-12-07", true, true};
        tw_mock->probe = true;
        tw_mock->balance = gt::broker::BrokerAccountBalance{};
        tw_mock->balance->currency = "TWD";
        tw_mock->balance->available_cash = m4a::money("500000");
        tw_mock->balance->total_cash = m4a::money("500000");
        tw_mock->balance->settlement_verified = true;

        TempDir data{"tw_ml_data"};
        TempDir dist{"tw_ml_dist"};
        std::filesystem::create_directories(dist.path());
        std::ofstream(dist.path() / "index.html") << "<!doctype html>";
        gt::api::AppServerConfig c;
        c.host = "127.0.0.1";
        c.port = 0;
        c.data_dir = data.path();
        c.static_dir = dist.path();
        c.monitor = false;
        c.offline = true;
        c.sidecars = false;
        c.seed_demo = false;
        c.clock = &clk;
        c.market_http = std::make_shared<m3test::MockHttp>();
        c.telegram_http = std::make_shared<m3test::MockHttp>();
        c.env = [](std::string_view) -> std::optional<std::string> { return std::nullopt; };
        c.broker_override = [&](BrokerType a) -> std::shared_ptr<gt::broker::IBroker> {
            return a == BrokerType::ShioajiTwLive ? tw_mock : std::make_shared<m4a::MockBroker>(a);
        };
        gt::api::AppServer srv(c);
        srv.start();
        (void)srv.manager().actor(BrokerType::ShioajiTwLive).post_sync([](gt::engine::EngineContext& e, gt::engine::OrderGateway&) {
            (void)gt::engine::update_tw_market_open_facts(e);
            return 0;
        });
        const std::uint16_t port = srv.port();
        auto post_tw = [&](const std::string& path, const Json& body, m2test::Headers extra = {}) {
            m2test::Headers h = {{"Content-Type", "application/json"}, {"Host", "127.0.0.1"}, {"X-Account-Id", "shioaji_tw_live"}};
            for (auto& e : extra) h.push_back(std::move(e));
            Reply r;
            r.raw = m2test::request(port, "POST", path, h, body.dump());
            r.status = r.raw.status;
            try { r.json = r.raw.body.empty() ? Json() : Json::parse(r.raw.body); } catch (...) {}
            return r;
        };
        auto sync_p = post_tw("/api/pools/sync-broker-balance", Json::object());
        REQUIRE(sync_p.status == 200);
        auto bot_r = post_tw("/api/bots", {
            {"symbol", "0050"}, {"budget_usd", 200000}, {"immediate_first_tranche", false},
        }, idem("bot-tw-ml-00001"));
        INFO(bot_r.raw.body);
        REQUIRE(bot_r.status == 200);
        const std::string bot_id = bot_r.json["id"].get<std::string>();

        // P1-2: Broker unhealthy on leg 0 -> HTTP 503, 0 broker orders sent, key NOT burned -> retry succeeds after reconnect!
        tw_mock->healthy = false;
        auto blk = post_tw("/api/bots/" + bot_id + "/manual-order", {{"action", "BUY"}, {"quantity", 1500}}, idem("ml-unhealthy-1"));
        INFO("blk=" << blk.raw.body);
        CHECK(blk.status == 503);
        CHECK(tw_mock->place_calls == 0);

        tw_mock->healthy = true;
        // Re-using the EXACT same key after reconnect succeeds cleanly (was NOT burned by order_blocked!)
        // P1-1: Leg 0 accepted (Submitted), Leg 1 returns Unknown -> HTTP 400 + X-Order-Outcome: unknown;
        // retrying with the EXACT same key MUST STILL return 400 + X-Order-Outcome: unknown (never collapses to 200 leg 0!)
        gt::broker::BrokerOrderResult leg0;
        leg0.status = gt::broker::OrderOutcome::Submitted;
        leg0.broker_order_id = "BRK-LEG0";
        leg0.message = "accepted";
        gt::broker::BrokerOrderResult leg1;
        leg1.status = gt::broker::OrderOutcome::Unknown;
        leg1.message = "network timeout on odd leg";
        tw_mock->results.push_back(leg0);
        tw_mock->results.push_back(leg1);
        auto unk1 = post_tw("/api/bots/" + bot_id + "/manual-order", {{"action", "BUY"}, {"quantity", 1500}}, idem("ml-unhealthy-1"));
        CHECK(unk1.status == 400);
        CHECK(unk1.raw.header("x-order-outcome") == "unknown");
        CHECK(tw_mock->place_calls == 2);

        // Retry with the same key: must replay live legs (leg 0 Submitted + leg 1 Unknown) -> STILL 400 + unknown, 0 new calls!
        auto unk2 = post_tw("/api/bots/" + bot_id + "/manual-order", {{"action", "BUY"}, {"quantity", 1500}}, idem("ml-unhealthy-1"));
        CHECK(unk2.status == 400);
        CHECK(unk2.raw.header("x-order-outcome") == "unknown");
        CHECK(tw_mock->place_calls == 2);

        srv.stop();
    }

    TEST_CASE("combined live total_capital_usd derives TW+US live net worth on live dashboards without altering paper/sim") {
        using gt::core::BrokerType;
        gt::core::ManualClock clk(m4a::tpe("2026-12-07", 10, 0), 100'000);
        auto tw_mock = std::make_shared<m4a::MockBroker>(BrokerType::ShioajiTwLive);
        auto us_mock = std::make_shared<m4a::MockBroker>(BrokerType::ShioajiLive);
        TempDir data{"live_cap_data"};
        TempDir dist{"live_cap_dist"};
        std::filesystem::create_directories(dist.path());
        std::ofstream(dist.path() / "index.html") << "<!doctype html>";
        gt::api::AppServerConfig c;
        c.host = "127.0.0.1";
        c.port = 0;
        c.data_dir = data.path();
        c.static_dir = dist.path();
        c.monitor = false;
        c.offline = true;
        c.sidecars = false;
        c.seed_demo = false;
        c.clock = &clk;
        c.market_http = std::make_shared<m3test::MockHttp>();
        c.telegram_http = std::make_shared<m3test::MockHttp>();
        c.env = [](std::string_view) -> std::optional<std::string> { return std::nullopt; };
        c.broker_override = [&](BrokerType a) -> std::shared_ptr<gt::broker::IBroker> {
            if (a == BrokerType::ShioajiTwLive) return tw_mock;
            if (a == BrokerType::ShioajiLive) return us_mock;
            return std::make_shared<m4a::MockBroker>(a);
        };
        gt::api::AppServer srv(c);
        srv.start();
        // Seed deterministic balances on TW Live (NT$100,000) & US Live ($1,000)
        (void)srv.manager().actor(BrokerType::ShioajiTwLive).post_sync([](gt::engine::EngineContext& e, gt::engine::OrderGateway&) {
            auto p = e.pools();
            p.broker_cash_usd = m4a::money("100000");
            p.emergency_cash_usd = m4a::money("0");
            p.total_capital_usd = m4a::money("50000");
            p.balance_confirmed = true;
            e.save_pools(p);
            e.touch();  // publish the seeded ledger stamp before the dashboard read
            return 0;
        });
        (void)srv.manager().actor(BrokerType::ShioajiLive).post_sync([](gt::engine::EngineContext& e, gt::engine::OrderGateway&) {
            auto p = e.pools();
            p.broker_cash_usd = m4a::money("1000");
            p.emergency_cash_usd = m4a::money("0");
            p.total_capital_usd = m4a::money("23127");
            p.balance_confirmed = true;
            e.save_pools(p);
            e.touch();  // publish the seeded ledger stamp before the dashboard read
            return 0;
        });
        const std::uint16_t port = srv.port();
        auto get_dash = [&](const std::string& aid) {
            Reply r;
            r.raw = m2test::request(port, "GET", "/api/dashboard", {{"Host", "127.0.0.1"}, {"X-Account-Id", aid}}, "");
            r.status = r.raw.status;
            r.json = Json::parse(r.raw.body);
            return r;
        };
        const auto tw_d = get_dash("shioaji_tw_live");
        REQUIRE(tw_d.status == 200);
        const auto& gls = tw_d.json["global_live_summary"];
        REQUIRE(gls.is_object());
        REQUIRE(!gls["total_net_worth_twd"].is_null());
        REQUIRE(!gls["total_net_worth_usd"].is_null());
        CHECK(tw_d.json["pools"]["total_capital_usd"] == gls["total_net_worth_twd"]);
        CHECK(tw_d.json["pools"]["broker_cash_usd"] == 100000.0);

        const auto us_d = get_dash("shioaji_live");
        REQUIRE(us_d.status == 200);
        CHECK(us_d.json["pools"]["total_capital_usd"] == us_d.json["global_live_summary"]["total_net_worth_usd"]);
        CHECK(us_d.json["pools"]["broker_cash_usd"] == 1000.0);

        const auto paper_d = get_dash("paper");
        REQUIRE(paper_d.status == 200);
        CHECK(paper_d.json["pools"]["total_capital_usd"] != paper_d.json["global_live_summary"]["total_net_worth_usd"]);

        // Audit P1-4: /api/health exposes secret-free live_brokers map (configured/connected/healthy)
        const auto h_raw = m2test::request(port, "GET", "/api/health", {{"Host", "127.0.0.1"}}, "");
        REQUIRE(h_raw.status == 200);
        const Json h_json = Json::parse(h_raw.body);
        REQUIRE(h_json.contains("live_brokers"));
        REQUIRE(h_json["live_brokers"].contains("shioaji_live"));
        REQUIRE(h_json["live_brokers"].contains("shioaji_tw_live"));
        CHECK(h_json["live_brokers"]["shioaji_live"]["configured"] == false);
        CHECK(h_json["live_brokers"]["shioaji_tw_live"]["configured"] == false);

        // Audit P1-3: global_live_summary uses supplied live FX rate (e.g. 30.0) instead of hardcoded 32.5
        using DtoJson = gt::api::dto::Json;
        std::vector<DtoJson> fx_rows = {
            DtoJson{{"account_id", "shioaji_live"}, {"is_live", true}, {"currency", "USD"}, {"market", "US"},
                    {"net_worth_native", 1000.0}, {"net_worth_usd", 1000.0}, {"holdings_value_native", 0.0}, {"holdings_value_usd", 0.0},
                    {"broker_cash_native", 1000.0}, {"broker_cash_usd", 1000.0}, {"emergency_cash_native", 0.0}, {"emergency_cash_usd", 0.0},
                    {"skimmed_cash_pool_native", 0.0}, {"skimmed_cash_pool_usd", 0.0}, {"sgov_parked_native", 0.0}, {"sgov_parked_usd", 0.0}},
            DtoJson{{"account_id", "shioaji_tw_live"}, {"is_live", true}, {"currency", "TWD"}, {"market", "TW"},
                    {"net_worth_native", 90000.0}, {"net_worth_usd", 3000.0}, {"holdings_value_native", 0.0}, {"holdings_value_usd", 0.0},
                    {"broker_cash_native", 90000.0}, {"broker_cash_usd", 3000.0}, {"emergency_cash_native", 0.0}, {"emergency_cash_usd", 0.0},
                    {"skimmed_cash_pool_native", 0.0}, {"skimmed_cash_pool_usd", 0.0}, {"sgov_parked_native", 0.0}, {"sgov_parked_usd", 0.0}},
        };
        const std::vector<BrokerType> all_ids(gt::storage::kAccountIds.begin(), gt::storage::kAccountIds.end());
        const DtoJson gls30 = gt::api::dto::global_live_summary(fx_rows, all_ids, 3'000'000'000);  // 30.0 USD/TWD
        CHECK(gls30["usd_twd_rate"] == 30.0);
        CHECK(gls30["total_net_worth_usd"] == 4000.0);   // 1000 + 90000 / 30 = 4000
        CHECK(gls30["total_net_worth_twd"] == 120000.0); // 1000 * 30 + 90000 = 120000
        srv.stop();
    }

    TEST_CASE("Audit P1-3 & P1-4 end-to-end: Monitor refreshes live Yahoo USD/TWD FX onto /api/dashboard, and corrupt secrets fail-close /api/health") {
        using gt::core::BrokerType;
        gt::core::ManualClock clk(m4a::tpe("2026-12-07", 10, 0), 100'000);
        auto http = std::make_shared<m3test::MockHttp>();
        http->on("/chart/TWD%3DX", 200,
                 R"({"chart":{"result":[{"meta":{"regularMarketPrice":30.0,"chartPreviousClose":30.0}}]}})");
        TempDir data{"live_fx_e2e_data"};
        TempDir dist{"live_fx_e2e_dist"};
        std::filesystem::create_directories(dist.path());
        std::ofstream(dist.path() / "index.html") << "<!doctype html>";
        gt::api::AppServerConfig c;
        c.host = "127.0.0.1";
        c.port = 0;
        c.data_dir = data.path();
        c.static_dir = dist.path();
        c.monitor = true;
        c.poll_interval_ms = 200;
        c.offline = false;
        c.sidecars = false;
        c.seed_demo = false;
        c.clock = &clk;
        c.market_http = http;
        c.telegram_http = std::make_shared<m3test::MockHttp>();
        c.env = [](std::string_view) -> std::optional<std::string> { return std::nullopt; };
        c.broker_override = [&](BrokerType a) -> std::shared_ptr<gt::broker::IBroker> {
            return std::make_shared<m4a::MockBroker>(a);
        };
        gt::api::AppServer srv(c);
        srv.start();
        (void)srv.manager().actor(BrokerType::ShioajiTwLive).post_sync([](gt::engine::EngineContext& e, gt::engine::OrderGateway&) {
            auto p = e.pools();
            p.broker_cash_usd = m4a::money("90000");
            p.emergency_cash_usd = m4a::money("0");
            p.total_capital_usd = m4a::money("90000");
            p.balance_confirmed = true;
            e.save_pools(p);
            e.touch();  // publish the seeded ledger stamp before the dashboard read
            return 0;
        });
        (void)srv.manager().actor(BrokerType::ShioajiLive).post_sync([](gt::engine::EngineContext& e, gt::engine::OrderGateway&) {
            auto p = e.pools();
            p.broker_cash_usd = m4a::money("1000");
            p.emergency_cash_usd = m4a::money("0");
            p.total_capital_usd = m4a::money("1000");
            p.balance_confirmed = true;
            e.save_pools(p);
            e.touch();  // publish the seeded ledger stamp before the dashboard read
            return 0;
        });
        const std::uint16_t port = srv.port();
        auto get_json = [&](const std::string& path, const std::string& aid) {
            m2test::Headers h = {{"Host", "127.0.0.1"}};
            if (!aid.empty()) h.push_back({"X-Account-Id", aid});
            const auto raw = m2test::request(port, "GET", path, h, "");
            return std::make_pair(raw.status, Json::parse(raw.body));
        };
        // Wait for Monitor::loop() to refresh live USD/TWD FX (30.0) off-strand
        bool saw_fx_30 = false;
        for (int i = 0; i < 40; ++i) {
            const auto [st, d] = get_json("/api/dashboard", "shioaji_live");
            if (st == 200 && d["global_live_summary"]["usd_twd_rate"] == 30.0) {
                saw_fx_30 = true;
                CHECK(d["summary"]["usd_twd_rate"] == 30.0);
                CHECK(d["global_live_summary"]["total_net_worth_usd"] == 4000.0);    // 1000 + 90000 / 30
                CHECK(d["global_live_summary"]["total_net_worth_twd"] == 120000.0);  // 1000 * 30 + 90000
                CHECK(d["pools"]["total_capital_usd"] == 4000.0);
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        CHECK(saw_fx_30);

        // Audit P1-4: healthy /api/health reports secrets_decrypt_failed == false
        const auto [hs1, h1] = get_json("/api/health", "");
        REQUIRE(hs1 == 200);
        CHECK(h1["status"] == "ok");
        CHECK(h1["secrets_decrypt_failed"] == false);

        // Corrupt .gridtrader_secrets.enc (simulating wrong GRIDTRADER_MASTER_KEY) -> /api/health MUST fail-close!
        {
            std::ofstream f(data.path() / ".gridtrader_secrets.enc", std::ios::binary | std::ios::trunc);
            f << "NOT_VALID_ENCRYPTED_PAYLOAD";
        }
        const auto [hs2, h2] = get_json("/api/health", "");
        REQUIRE(hs2 == 200);
        CHECK(h2["secrets_decrypt_failed"] == true);
        CHECK(h2["status"] == "degraded");
        srv.stop();
    }
}
