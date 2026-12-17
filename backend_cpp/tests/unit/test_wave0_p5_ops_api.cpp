// Wave 0 Phase 5 Bank-Grade Re-Audit (P1-17..P1-27 + D05/D06/D07 P2s) broker/storage/recovery/API regression suite.
#include "api/app_server.hpp"
#include "api/http_server.hpp"
#include "api/ws.hpp"
#include "broker/shioaji_common.hpp"
#include "broker/shioaji_tw.hpp"
#include "engine/account_manager.hpp"
#include "engine/broker_health.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_sync.hpp"
#include "engine/position_protections.hpp"
#include "engine/reconcile.hpp"
#include "engine/recovery.hpp"
#include "engine/reservations.hpp"
#include "storage/codec_settings.hpp"
#include "storage/idempotency.hpp"
#include "storage/settings_writer.hpp"
#include "m2_http_client.hpp"
#include "m4a_support.hpp"
#include "m4c_api_support.hpp"

#include <doctest/doctest.h>

#include <chrono>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace gt;
using core::BrokerType;
using core::Money;
using core::Px;
using core::Shares;
using m4a::money;
using m4a::ny;
using m4a::px;

Shares sh(std::int64_t n) { return Shares::of(n); }

}  // namespace

TEST_SUITE("wave0.p5.ops_api") {
    TEST_CASE("P1-17/P1-18/P3-5: Shioaji wire parser populates trade metadata and preserves TW T=0 settlement") {
        broker::FeedJson order = broker::FeedJson::object();
        order["price_type"] = "LMT";
        order["time_in_force"] = "ROD";
        order["custom_field"] = "GT1234";
        broker::FeedJson status = broker::FeedJson::object();
        status["order_datetime"] = "2026-12-08 10:15:30";

        broker::BrokerTradeStatus st;
        broker::populate_trade_meta(order, status, st, true);
        CHECK(st.order_type == storage::OrderKind::Lmt);
        CHECK(st.tif == storage::TifType::Rod);
        CHECK(st.custom_field == "GT1234");
        CHECK(st.order_datetime_ms.has_value());

        // TW balance preserves T=0 row (t_day=0) so post-10:00 failed debit detection has exact visibility
        broker::FeedJson bal_raw = broker::FeedJson::object();
        bal_raw["acc_balance"] = 100000;
        broker::FeedJson sett_raw = broker::FeedJson::array({
            broker::FeedJson{{"date", "2026-12-08"}, {"amount", -50000}, {"T", 0}},
            broker::FeedJson{{"date", "2026-12-10"}, {"amount", -20000}, {"T", 2}},
        });
        const auto bal = broker::parse_tw_balance(bal_raw, sett_raw, m4a::tpe("2026-12-08", 10, 30));
        REQUIRE(bal.has_value());
        REQUIRE(bal->settlement_rows.size() == 2U);
        CHECK(bal->settlement_rows[0].t_day == 0);
        CHECK(bal->settlement_rows[0].amount == money("-50000"));
        CHECK(bal->settlement_rows[1].t_day == 2);
    }

    TEST_CASE("P1-20/P1-23/P1-24/P1-25: corrupt SQLite rows isolate order sync/cancel, fail-closed comps/protections/idempotency, and raise critical alerts") {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 10, 30), false);

        // Insert a valid open order + a corrupt order row
        storage::OrderRecord good;
        good.id = "ord-good-p20";
        good.broker_order_id = "BRK-GOOD-P20";
        good.symbol = "NVDA";
        good.action = core::Action::Buy;
        good.order_type = storage::OrderKind::Lmt;
        good.tif = storage::TifType::Day;
        good.leg_type = storage::LegType::Spot;
        good.quantity = sh(5);
        good.limit_price = px("100");
        good.status = core::OrderStatus::Submitted;
        good.created_at = e.ctx->now_iso();
        e.ctx->db().save_order(good);

        e.ledger->db().exec(
            "INSERT INTO orders(id, broker_order_id, bot_id, comp_id, symbol, status, notional_usd, data, created_at) "
            "VALUES ('ord-corrupt-p20', 'BRK-BAD-P20', NULL, NULL, 'NVDA', 'submitted', 0, '{broken json', '2026-12-08T15:00:00Z')");

        // P1-20: sync_broker_orders and emergency_cancel_all_open_orders MUST NOT throw and must still process good order
        CHECK_NOTHROW((void)engine::sync_broker_orders(*e.ctx, false));
        const auto sweep = engine::emergency_cancel_all_open_orders(*e.ctx, "test sweep");
        CHECK(sweep.value("cancelled", 0) + sweep.value("cancel_pending", 0) >= 1);

        // P1-23: corrupt active compensation row ALONE fails closed in buy_reservations with EngineError
        {
            m4a::Env e2(BrokerType::ShioajiLive, ny("2026-12-08", 10, 30), false);
            e2.ledger->db().exec(
                "INSERT INTO compensation_queue(id, symbol, status, data, created_at) "
                "VALUES ('comp-corrupt-p23', 'NVDA', 'queued', '{broken', '2026-12-08T15:00:00Z')");
            CHECK_THROWS_AS((void)engine::buy_reservations(*e2.ctx, e2.ctx->settings()), storage::codec::CodecError);
            engine::report_corrupt_rows(*e2.ctx);
            CHECK(e2.notified_type("corrupt_comp_row_detected"));
        }

        // P1-24: corrupt position protection plan is refused atomically (never drops a rule) & detected
        e.ctx->db().set_kv("pos_prot:NVDA", R"({"symbol":"NVDA","rules":[{"id":"bad","kind":"bogus_kind"}]})", e.ctx->now_iso());
        const auto corrupt_prots = engine::list_corrupt_position_protections(*e.ctx);
        CHECK(corrupt_prots.size() == 1U);
        engine::Json empty_body = engine::Json::object();
        empty_body["rules"] = engine::Json::array();
        CHECK_THROWS_AS((void)engine::save_position_protection_plan(*e.ctx, "NVDA", empty_body), engine::EngineError);

        // P1-25: corrupt idem:* row fails closed with CodecError
        e.ctx->db().set_kv("idem:p25-corrupt", "{not valid json", e.ctx->now_iso());
        CHECK_THROWS_AS((void)storage::get_idempotency_result(e.ctx->db(), "p25-corrupt"), storage::codec::CodecError);

        // Critical corruption alerts emitted via report_corrupt_rows
        engine::report_corrupt_rows(*e.ctx);
        CHECK(e.notified_type("corrupt_order_row_detected"));
        CHECK(e.notified_type("corrupt_protection_row_detected"));
    }

    TEST_CASE("P1-21: recovery sweeps stale-cycle open bot orders") {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 10, 30), false);
        storage::BotConfig bot;
        bot.id = "bot-p21";
        bot.name = "Bot-P21";
        bot.symbol = "NVDA";
        bot.budget_usd = money("10000");
        bot.reference_high = px("100");
        bot.cycle_count = 3;
        bot.status = core::BotStatus::Monitoring;
        e.ctx->db().save_bot(bot, e.ctx->now_iso());

        storage::OrderRecord stale;
        stale.id = "ord-stale-cycle";
        stale.broker_order_id = "BRK-STALE-C2";
        stale.bot_id = bot.id;
        stale.symbol = "NVDA";
        stale.action = core::Action::Buy;
        stale.order_type = storage::OrderKind::Lmt;
        stale.tif = storage::TifType::Day;
        stale.leg_type = storage::LegType::Tranche;
        stale.leg_index = 1;
        stale.cycle_count = 2;  // older than bot.cycle_count (3)!
        stale.quantity = sh(5);
        stale.limit_price = px("90");
        stale.status = core::OrderStatus::Submitted;
        stale.created_at = e.ctx->now_iso();
        e.ctx->db().save_order(stale);

        (void)engine::run_startup_recovery(*e.ctx);
        CHECK(e.mock->cancel_calls >= 1);
    }

    TEST_CASE("P1-26: encrypted SecretsStore beats stale SQLite plaintext, blocks cross-account bleed, and rotation/startup scrubs SQLite") {
        m4a::TempDir tmp;
        storage::DataStoreOptions opts;
        opts.data_dir = tmp.path();
        opts.mode = storage::OpenMode::ReadWrite;
        opts.env = [](std::string_view) -> std::optional<std::string> { return std::nullopt; };

        {
            storage::DataStore ds(opts);
            // Simulate legacy plaintext secret left in grid_trader.db owned by ShioajiLive
            storage::codec::Json legacy = storage::codec::Json::object();
            legacy["broker_type"] = "shioaji_live";
            legacy["shioaji_api_key"] = "OLD-PLAINTEXT-KEY";
            ds.config().set_kv("settings", storage::codec::python_json_dumps(legacy), "2026-12-08T00:00:00Z");

            // Encrypted SecretsStore holds rotated key for ShioajiLive
            ds.secrets().save_changed({{"shioaji_api_key", "NEW-ENCRYPTED-KEY"}}, "shioaji_live", std::string("shioaji_live"));

            // Encrypted MUST beat stale SQLite plaintext
            CHECK(ds.settings_for(BrokerType::ShioajiLive).shioaji_api_key == "NEW-ENCRYPTED-KEY");
            // Global legacy plaintext MUST NOT bleed into non-owner account ShioajiTwLive
            CHECK(ds.settings_for(BrokerType::ShioajiTwLive).shioaji_api_key.empty());

            // Rotating only a secret via save_settings MUST scrub SQLite legacy plaintext
            storage::AppSettings rotated = ds.settings_for(BrokerType::ShioajiLive);
            rotated.shioaji_api_key = "ROTATED-KEY-2";
            storage::save_settings(ds, BrokerType::ShioajiLive, rotated, {"shioaji_api_key"}, "2026-12-08T01:00:00Z");
            CHECK(ds.config().global_settings_raw().value("shioaji_api_key", std::string()).empty());
            CHECK(ds.settings_for(BrokerType::ShioajiLive).shioaji_api_key == "ROTATED-KEY-2");
        }

        // Now inject residual plaintext into account_settings and reopen ReadWrite -> auto-migrates & scrubs!
        {
            storage::LedgerDb l(tmp.path() / "grid_trader_shioaji_tw_live.db", BrokerType::ShioajiTwLive);
            storage::codec::Json acct = storage::codec::Json::object();
            acct["shioaji_api_key"] = "TW-LEGACY-PLAIN";
            l.set_kv("account_settings", storage::codec::python_json_dumps(acct), "2026-12-08T00:00:00Z");
        }
        {
            storage::DataStore ds2(opts);
            CHECK(ds2.settings_for(BrokerType::ShioajiTwLive).shioaji_api_key == "TW-LEGACY-PLAIN");
            CHECK_FALSE(ds2.ledger(BrokerType::ShioajiTwLive).account_settings_raw().contains("shioaji_api_key"));
        }
    }

    TEST_CASE("P1-27 & D07-P2: security headers, duplicate header 400, empty proxy header 403, PIN change revokes WS sessions/tickets, emergency kill bypasses global lockout") {
        m4capi::Rig rig(false, /*trust_reverse_proxy=*/true);

        // 1) Security headers on /api/health
        const auto h = rig.call("GET", "/api/health");
        REQUIRE(h.status == 200);
        CHECK(h.header("x-content-type-options") == "nosniff");
        CHECK(h.header("x-frame-options") == "DENY");
        CHECK(h.header("content-security-policy") == "frame-ancestors 'none'");
        CHECK(h.header("cache-control") == "no-store");

        // 2) Duplicate single-valued security header -> 400 Bad Request
        const auto dup = m2test::request(rig.port, "GET", "/api/health",
                                         {{"Host", "127.0.0.1"}, {"X-Account-Id", "paper"}, {"X-Account-Id", "paper_tw"}});
        CHECK(dup.status == 400);

        // 3) Empty X-Forwarded-For header on loopback -> 403 on /api/internal/tunnel-status
        const auto proxy_empty = rig.call("GET", "/api/internal/tunnel-status", {}, "paper", {{"X-Forwarded-For", ""}});
        CHECK(proxy_empty.status == 403);

        // 4) Connect an active WebSocket before setting PIN, issue a WS ticket, then set PIN -> WS closed with 4401 & old ticket invalid!
        m2test::Conn ws_conn(rig.port);
        ws_conn.send(m2test::ws_handshake("/ws", {{"Host", "127.0.0.1"}, {"Origin", "http://127.0.0.1"}}));
        const auto up = ws_conn.read_response();
        REQUIRE(up.status == 101);

        const auto tkt_r = rig.call("POST", "/api/auth/ws-ticket", "{}", "paper");
        REQUIRE(tkt_r.status == 200);
        const std::string stale_ticket = tkt_r.json["ticket"].get<std::string>();

        const auto set_pin = rig.call("PUT", "/api/settings", R"({"access_pin":"SuperSafe1234"})", "paper");
        REQUIRE(set_pin.status == 200);

        // Active WS MUST receive close frame 4401 immediately!
        const auto frame = ws_conn.ws_read(5000);
        REQUIRE(frame.has_value());
        CHECK(frame->first == static_cast<std::uint8_t>(api::ws::Opcode::Close));
        CHECK(api::ws::close_code_of(frame->second) == api::ws::kCloseUnauthorized);

        // Pre-PIN-change WS ticket MUST be rejected with 4401
        m2test::Conn ws_old(rig.port);
        ws_old.send(m2test::ws_handshake("/ws?ticket=" + stale_ticket, {{"Host", "127.0.0.1"}, {"Origin", "http://127.0.0.1"}}));
        REQUIRE(ws_old.read_response().status == 101);
        const auto rej = ws_old.ws_read(5000);
        REQUIRE(rej.has_value());
        CHECK(api::ws::close_code_of(rej->second) == api::ws::kCloseUnauthorized);

        // 5) Exhaust global PIN rate limit from external attacker IPs -> normal API is 429, emergency kill-switch still works!
        for (int ip_i = 1; ip_i <= 6; ++ip_i) {
            const std::string atk_ip = "203.0.113." + std::to_string(ip_i);
            for (int k = 0; k < 5; ++k) {
                (void)rig.call("POST", "/api/auth/verify", R"({"pin":"wrongpin99"})", "paper", {{"X-Real-IP", atk_ip}});
            }
        }
        // Owner's clean IP hits global 429 on normal endpoint
        const auto blocked_norm = rig.call("GET", "/api/ledger", {}, "paper",
                                           {{"X-Real-IP", "198.51.100.9"}, {"X-Access-Pin", "SuperSafe1234"}});
        CHECK(blocked_norm.status == 429);

        // Owner's clean IP can STILL execute emergency POST /api/kill-switch with valid X-Access-Pin!
        const auto kill_ok = rig.post("/api/kill-switch", {{"enabled", true}}, "paper",
                                      {{"X-Real-IP", "198.51.100.9"}, {"X-Access-Pin", "SuperSafe1234"}});
        CHECK(kill_ok.status == 200);
        CHECK(kill_ok.json.value("kill_switch", false));
    }
}
