// M4-C2 end-to-end API scenarios on a REAL AppServer (loopback :0, temp data + dist dirs, offline): every route group
// over HTTP - health / auth / accounts / dashboard / market / signals / bots / spot / orders / compensation.
// The write guard, WebSocket, SPA, security and custom-ETF / pools / settings groups are in test_m4c_api_more.cpp.
#include "m4c_api_support.hpp"
#include "m4a_support.hpp"
#include "api/dashboard_live.hpp"
#include "api/dto.hpp"
#include "engine/cash_gate.hpp"
#include "engine/reconcile.hpp"
#include "engine/spot_orders.hpp"

#include <algorithm>

using namespace m4capi;

TEST_SUITE("m4c.api") {
    TEST_CASE("route table includes the latest reconciliation report and disposition reserve reconciliation") {
        Rig rig;
        CHECK(rig.srv->routes().size() == 78);
        const auto all = rig.srv->routes().describe();
        for (const char* r : {"GET /api/health", "POST /api/accounts/kill-all", "GET /api/market/kbars/{symbol}", "GET /api/market/orderbook/{symbol}", "DELETE /api/bots/{bot_id}",
                              "POST /api/orders/{order_id}/reverse-manual-fill", "POST /api/custom-etfs/{etf_id}/compensations/cancel",
                              "POST /api/disposition/reconcile-reserve", "GET /api/reconciliation",
                              "PUT /api/settings", "POST /api/telegram/test", "GET /api/internal/tunnel-status",
                              "GET /api/position-protections", "PUT /api/position-protections/{symbol}",
                              "DELETE /api/position-protections/{symbol}", "POST /api/watchlist", "DELETE /api/watchlist/{symbol}",
                              "GET /api/screener/stocks", "GET /api/screener/presets", "POST /api/screener/refresh",
                              "GET /api/wallet/withdrawable", "POST /api/broker/cash-sync/acknowledge-deficit",
                              "GET /api/chart-drawings", "PUT /api/chart-drawings",
                              "GET /api/terminal-layouts", "PUT /api/terminal-layouts",
                              "POST /api/bots/classic-grid/ai-recommend",
                              "POST /api/bots/classic-grid/preview", "POST /api/bots/classic-grid",
                              "POST /api/bots/{bot_id}/classic-grid/preview-edit", "PUT /api/bots/{bot_id}/classic-grid",
                              "POST /api/bots/{bot_id}/extract-profit"}) {
            CHECK(std::find(all.begin(), all.end(), std::string(r)) != all.end());
        }
    }

    TEST_CASE("health, auth (no PIN), accounts list / switch / kill-all") {
        Rig rig;
        auto h = rig.call("GET", "/api/health", {}, "");
        REQUIRE(h.status == 200);
        CHECK(h.json["app"] == "GridTrader");
        CHECK(h.json["status"] == "ok");
        CHECK(h.json["has_pin"] == false);
        CHECK(h.json["monitor_tasks"].size() == 7);
        CHECK(h.json["monitor_tasks"]["paper"]["status"] == "starting");
        auto v = rig.post("/api/auth/verify", Json{{"pin", ""}}, "");
        CHECK(v.status == 200);
        CHECK(v.json["ok"] == true);
        auto s = rig.post("/api/auth/session", Json::object(), "");
        CHECK(s.status == 200);
        CHECK(s.json["expires_at"] == 0);
        auto t = rig.post("/api/auth/ws-ticket", Json::object(), "");
        CHECK(t.status == 200);
        CHECK(t.json["ticket"].get<std::string>().size() >= 20);
        auto ts = rig.call("GET", "/api/internal/tunnel-status", {}, "");
        CHECK(ts.status == 200);
        CHECK(ts.json.contains("pin_len"));

        auto acc = rig.call("GET", "/api/accounts", {}, "");
        REQUIRE(acc.status == 200);
        CHECK(acc.json["accounts"].size() == 7);
        CHECK(acc.json["active_account_id"] == "paper");
        CHECK(acc.json.contains("global_live_summary"));
        for (const auto& a : acc.json["accounts"]) {
            if (a["account_id"] == "shioaji_sim") {
                CHECK(a["connected"] == false);
                CHECK(a["broker_account_id"] == "未連線");
            }
        }
        auto sw = rig.post("/api/accounts/switch", Json{{"account_id", "paper_tw"}}, "paper");
        REQUIRE(sw.status == 200);
        CHECK(sw.json["active_account_id"] == "paper_tw");
        CHECK(sw.json["previous_account_id"] == "paper");
        CHECK(sw.json["account"]["currency"] == "TWD");
        auto live = rig.post("/api/accounts/switch", Json{{"account_id", "shioaji_live"}}, "paper_tw");
        CHECK(live.status == 400);
        CHECK(live.detail().find("confirm_live_switch") != std::string::npos);
        auto bad = rig.post("/api/accounts/switch", Json{{"account_id", "nope"}}, "paper");
        CHECK(bad.status == 422);
        CHECK(bad.json["detail"][0]["type"] == "literal_error");
        auto kill = rig.post("/api/accounts/kill-all", Json{{"include_paper", false}}, "");
        REQUIRE(kill.status == 200);
        CHECK(kill.json["include_paper"] == false);
        CHECK(kill.json["total_failed"] == 0);
        CHECK(kill.json["accounts"].size() == 5);
        auto cp = rig.post("/api/accounts/copy-shioaji-credentials",
                           Json{{"source_account_id", "shioaji_sim"}, {"target_account_id", "shioaji_live"}}, "shioaji_live");
        CHECK(cp.status == 400);  // cross tier without confirmation
        auto cp2 = rig.post("/api/accounts/copy-shioaji-credentials",
                            Json{{"source_account_id", "shioaji_sim"}, {"target_account_id", "shioaji_tw_sim"}}, "shioaji_tw_sim");
        CHECK(cp2.status == 400);  // nothing stored yet
        CHECK(cp2.detail().find("尚未儲存永豐 API 金鑰") != std::string::npos);
    }

    TEST_CASE("dashboard, watchlist, market simulate / kbars, legacy signals") {
        Rig rig;
        auto d = rig.call("GET", "/api/dashboard");
        REQUIRE(d.status == 200);
        for (const char* k : {"account", "broker", "market_session", "reconciliation", "anti_default_guard", "settings", "pools", "summary",
                              "bots", "custom_etfs", "manual_positions", "pending_signals", "compensation_queue", "velocity_guards",
                              "price_overrides", "global_live_summary"}) {
            CHECK_MESSAGE(d.json.contains(k), k);
        }
        CHECK(d.json["broker"]["connected"] == true);
        CHECK(d.json["summary"]["currency"] == "USD");
        auto d2 = rig.call("GET", "/api/dashboard");  // served from the snapshot-version cache
        CHECK(d2.status == 200);
        CHECK(d2.json["summary"] == d.json["summary"]);
        auto tw = rig.call("GET", "/api/dashboard", {}, "paper_tw");
        CHECK(tw.json["summary"]["currency"] == "TWD");

        auto wd = rig.call("GET", "/api/wallet/withdrawable", {}, "paper");
        REQUIRE(wd.status == 200);
        CHECK(wd.json["currency"] == "USD");
        CHECK(wd.json["broker_verified"] == true);
        CHECK(wd.json["safe_withdrawable_usd"].get<double>() >= 0.0);
        auto ack_no_key = rig.post("/api/broker/cash-sync/acknowledge-deficit", Json{{"reason", "轉出資金"}}, "paper");
        CHECK(ack_no_key.status == 428);  // requires X-Idempotency-Key
        auto ack_paper = rig.post("/api/broker/cash-sync/acknowledge-deficit",
                                  Json{{"reason", "轉出資金"}, {"idempotency_key", "idem-test-paper-1"}}, "paper");
        CHECK(ack_paper.status == 400);  // paper account rejected

        auto w = rig.call("GET", "/api/watchlist");
        REQUIRE(w.status == 200);
        REQUIRE(!w.json.empty());
        CHECK(w.json[0].contains("sparkline"));
        CHECK(w.json[0]["quote_unavailable"] == false);

        auto sim = rig.post("/api/market/simulate", Json{{"symbol", "smh"}, {"price", 123.45}});
        REQUIRE(sim.status == 200);
        CHECK(sim.json["quote"]["symbol"] == "SMH");
        CHECK(sim.json["quote"]["is_override"] == true);
        CHECK(sim.json["dashboard"]["price_overrides"].contains("SMH"));
        auto clr = rig.post("/api/market/simulate", Json{{"symbol", "SMH"}, {"price", nullptr}});
        CHECK(clr.status == 200);
        CHECK(clr.json["quote"]["is_override"] == false);
        auto live = rig.post("/api/market/simulate", Json{{"symbol", "SMH"}, {"price", 10}}, "shioaji_sim");
        CHECK(live.status == 403);
        auto badsym = rig.post("/api/market/simulate", Json{{"symbol", "!!"}, {"price", 10}});
        CHECK(badsym.status == 400);

        auto k = rig.call("GET", "/api/market/kbars/smh?days=30");
        REQUIRE(k.status == 200);
        CHECK(k.json["symbol"] == "SMH");
        CHECK(k.json["bars"].size() == 30);
        CHECK(k.json["history"]["bar_count"] == 30);
        CHECK(rig.call("GET", "/api/market/kbars/SMH?days=10").status == 422);
        CHECK(rig.call("GET", "/api/market/kbars/SMH?range=2w").status == 400);
        auto r6 = rig.call("GET", "/api/market/kbars/SMH?range=6m");
        CHECK(r6.status == 200);
        CHECK(r6.json["history"]["range"] == "6m");

        auto sig = rig.call("GET", "/api/signals");
        CHECK(sig.status == 200);
        CHECK(sig.json.empty());
        CHECK(rig.post("/api/signals/x/approve", Json::object()).status == 410);
        CHECK(rig.post("/api/signals/x/dismiss", Json::object()).status == 410);
    }

    TEST_CASE("bots: preview, create (idempotency key required), patch, toggle, manual order, delete") {
        Rig rig;
        auto pv = rig.post("/api/bots/preview", Json{{"symbol", "SMH"}, {"budget_usd", 5000}});
        REQUIRE(pv.status == 200);
        CHECK(pv.json.is_object());
        auto pv_bad = rig.post("/api/bots/preview", Json{{"symbol", "SMH"}, {"budget_usd", 5000}, {"tranche_weights", Json::array({1, 2})}});
        CHECK(pv_bad.status == 422);
        CHECK(pv_bad.json["detail"][0]["msg"].get<std::string>().rfind("Value error, ", 0) == 0);
        const Json create = {{"symbol", "SMH"}, {"budget_usd", 5000}, {"immediate_first_tranche", true}};
        CHECK(rig.post("/api/bots", create).status == 428);
        CHECK(rig.post("/api/bots", create, "paper", idem("short")).status == 400);
        CHECK(rig.post("/api/bots", create, "").status == 428);  // X-Account-Id required on writes
        auto c = rig.post("/api/bots", create, "paper", idem("bot-key-00000001"));
        REQUIRE(c.status == 200);
        const std::string id = c.json["id"].get<std::string>();
        CHECK(c.json["symbol"] == "SMH");
        CHECK(c.json["total_shares"].get<std::int64_t>() > 0);  // paper: the first tranche filled immediately
        auto again = rig.post("/api/bots", create, "paper", idem("bot-key-00000001"));
        CHECK(again.status == 200);
        CHECK(again.json["id"] == id);  // replay: the same bot, never a second one
        CHECK(again.header("x-idempotent-replay") == "1");
        auto other = rig.post("/api/bots", Json{{"symbol", "SMH"}, {"budget_usd", 6000}}, "paper", idem("bot-key-00000001"));
        CHECK(other.status == 409);

        auto p = rig.call("PATCH", "/api/bots/" + id, Json{{"name", "Renamed"}}.dump());
        REQUIRE(p.status == 200);
        CHECK(p.json["name"] == "Renamed");
        CHECK(rig.call("PATCH", "/api/bots/bot-none", Json{{"name", "x"}}.dump()).status == 404);
        auto t1 = rig.post("/api/bots/" + id + "/toggle", Json{{"paused", true}});
        REQUIRE(t1.status == 200);
        CHECK(t1.json["is_paused"] == true);
        auto t2 = rig.call("POST", "/api/bots/" + id + "/toggle", {});  // no body = flip
        REQUIRE(t2.status == 200);
        CHECK(t2.json["is_paused"] == false);

        auto mb = rig.post("/api/bots/" + id + "/manual-order", Json{{"action", "BUY"}, {"quantity", 1}}, "paper", idem("man-key-00000001"));
        REQUIRE(mb.status == 200);
        CHECK(mb.json["event"] == "order_filled");
        CHECK(mb.json["order"]["leg_type"] == "tranche");
        CHECK(mb.json["account_id"] == "paper");
        auto mb2 = rig.post("/api/bots/" + id + "/manual-order", Json{{"action", "BUY"}, {"quantity", 1}}, "paper", idem("man-key-00000001"));
        CHECK(mb2.status == 200);
        CHECK(mb2.json["idempotent_replay"] == true);
        CHECK(mb2.json["order"]["id"] == mb.json["order"]["id"]);
        CHECK(rig.post("/api/bots/" + id + "/manual-order", Json{{"action", "HOLD"}}, "paper", idem("man-key-00000002")).status == 422);
        auto ms = rig.post("/api/bots/" + id + "/manual-order", Json{{"action", "SELL"}, {"quantity", 1}}, "paper", idem("man-key-00000003"));
        CHECK(ms.status == 200);
        CHECK(ms.json["order"]["action"] == "SELL");

        auto refused = rig.call("DELETE", "/api/bots/" + id);
        CHECK(refused.status == 400);  // still holds shares
        auto del = rig.call("DELETE", "/api/bots/" + id + "?transfer_shares_to_manual=true");
        REQUIRE(del.status == 200);
        CHECK(del.json["deleted"] == true);
        CHECK(rig.call("DELETE", "/api/bots/" + id).status == 404);
        CHECK(rig.call("DELETE", "/api/bots/x?transfer_shares_to_manual=maybe").status == 422);
        auto dash = rig.call("GET", "/api/dashboard");
        CHECK(dash.json["bots"].empty());
        CHECK(dash.json["manual_positions"].size() == 1);
    }

    TEST_CASE("spot preview / order / replay / 409, orders, cancel, review, reverse, compensation") {
        Rig rig;
        REQUIRE(rig.post("/api/market/simulate", Json{{"symbol", "SMH"}, {"price", 350.0}}).status == 200);
        const Json spot = {{"symbol", "SMH"}, {"action", "BUY"}, {"order_type", "LMT"}, {"tif", "DAY"}, {"quantity", 2}, {"limit_price", 400}};
        auto pv = rig.post("/api/spot/preview", spot);
        REQUIRE(pv.status == 200);
        auto bad = rig.post("/api/spot/preview", Json{{"symbol", "SMH"}, {"action", "BUY"}});
        CHECK(bad.status == 422);
        CHECK(bad.json["detail"][0]["loc"] == Json::array({"body", "quantity"}));
        auto o = rig.post("/api/spot/order", spot, "paper", idem("spot-key-0000001"));
        REQUIRE(o.status == 200);
        CHECK(o.json["filled"] == true);
        CHECK(o.json["order"]["bot_name"] == "手動現股交易");
        CHECK(o.json["order"]["note"].get<std::string>().rfind("手動買進 | 手續費 $", 0) == 0);
        CHECK(o.json.contains("fees"));
        auto rep = rig.post("/api/spot/order", spot, "paper", idem("spot-key-0000001"));
        REQUIRE(rep.status == 200);
        CHECK(rep.json["idempotent_replay"] == true);
        CHECK(rep.json["order"]["id"] == o.json["order"]["id"]);
        CHECK(!rep.json.contains("fees"));
        Json changed = spot;
        changed["quantity"] = 3;
        CHECK(rig.post("/api/spot/order", changed, "paper", idem("spot-key-0000001")).status == 409);

        auto orders = rig.call("GET", "/api/orders");
        REQUIRE(orders.status == 200);
        REQUIRE(orders.json.size() == 1);
        const std::string oid = orders.json[0]["id"].get<std::string>();
        CHECK(rig.post("/api/orders/" + oid + "/cancel", Json::object()).status == 400);  // terminal
        CHECK(rig.post("/api/orders/" + oid + "/resolve-review", Json{{"action", "mark_cancelled"}}).status == 400);
        CHECK(rig.post("/api/orders/" + oid + "/resolve-review", Json{{"action", "mark_filled"}, {"fill_price", 1}, {"filled_quantity", 1}})
                  .status == 428);  // mark_filled needs a key
        CHECK(rig.post("/api/orders/" + oid + "/reverse-manual-fill", Json{{"note", "x"}}).status == 409);
        CHECK(rig.post("/api/orders/nope/cancel", Json::object()).status == 400);

        auto comp = rig.call("GET", "/api/compensation");
        CHECK(comp.status == 200);
        CHECK(comp.json.is_array());
        auto q = rig.post("/api/spot/order",
                          Json{{"symbol", "SMH"}, {"action", "BUY"}, {"order_type", "LMT"}, {"tif", "DAY"}, {"quantity", 1}, {"limit_price", 300},
                               {"queue_for_open", true}},
                          "paper", idem("spot-key-0000002"));
        REQUIRE(q.status == 200);
        CHECK(q.json["queued"] == true);
        const std::string cid = q.json["compensation"]["id"].get<std::string>();
        auto queued = rig.call("GET", "/api/compensation?status=queued");
        CHECK(queued.json.size() == 1);
        auto cc = rig.post("/api/compensation/" + cid + "/cancel", Json::object());
        REQUIRE(cc.status == 200);
        CHECK(cc.json["status"] == "cancelled_user");
        auto fl = rig.call("POST", "/api/compensation/flush?simulate_open=true");
        REQUIRE(fl.status == 200);
        CHECK(fl.json.contains("processed"));
        CHECK(rig.post("/api/compensation/nope/cancel", Json::object()).status == 400);
    }

    TEST_CASE("cancel compensation immediately updates dashboard cache, previews, withdrawable, and cash_block") {
        // Part 1: Real HTTP AppServer + hot 2s DashboardCache + back-to-back cancel -> zero stale cache hits
        {
            Rig rig;
            auto d0 = rig.call("GET", "/api/dashboard");
            REQUIRE(d0.status == 200);
            const double avail_cash = d0.json["summary"]["available_broker_cash_usd"].get<double>();
            REQUIRE(avail_cash > 10000.0);

            // Queue two BUY spot compensations reserving most of the account cash (~$15,000 each on paper $100k -> use 160 shares @ $300 each = ~$48k x 2 = ~$96k)
            const std::int64_t leg_qty = static_cast<std::int64_t>((avail_cash * 0.45) / 300.0);
            REQUIRE(leg_qty >= 5);
            auto q1 = rig.post("/api/spot/order",
                               Json{{"symbol", "SMH"}, {"action", "BUY"}, {"order_type", "LMT"}, {"tif", "DAY"},
                                    {"quantity", leg_qty}, {"limit_price", 300}, {"queue_for_open", true}},
                               "paper", idem("comp-calc-000001"));
            REQUIRE(q1.status == 200);
            REQUIRE(q1.json["queued"] == true);
            const std::string cid1 = q1.json["compensation"]["id"].get<std::string>();

            auto q2 = rig.post("/api/spot/order",
                               Json{{"symbol", "SMH"}, {"action", "BUY"}, {"order_type", "LMT"}, {"tif", "DAY"},
                                    {"quantity", leg_qty}, {"limit_price", 300}, {"queue_for_open", true}},
                               "paper", idem("comp-calc-000002"));
            REQUIRE(q2.status == 200);
            REQUIRE(q2.json["queued"] == true);
            const std::string cid2 = q2.json["compensation"]["id"].get<std::string>();

            // Warm DashboardCache (2s TTL) while both buy comps are queued
            auto d_queued = rig.call("GET", "/api/dashboard");
            REQUIRE(d_queued.status == 200);
            const double res_both = d_queued.json["summary"]["staged_buy_reserved_usd"].get<double>();
            const double free_both = d_queued.json["summary"]["free_unencumbered_cash_usd"].get<double>();
            CHECK(d_queued.json["summary"]["queued_compensation_count"] == 2);
            CHECK(res_both > avail_cash * 0.80);
            CHECK(free_both < avail_cash * 0.20);

            const Json spot_req = {{"symbol", "SMH"}, {"action", "BUY"}, {"order_type", "LMT"}, {"tif", "DAY"},
                                   {"quantity", leg_qty}, {"limit_price", 300}, {"queue_for_open", true}};
            auto pv_before = rig.post("/api/spot/preview", spot_req);
            REQUIRE(pv_before.status == 200);
            CHECK(pv_before.json["sufficient_funds"] == false);

            const Json cg_req = {{"symbol", "SMH"}, {"lower_price", 200}, {"upper_price", 400}, {"grid_count", 4},
                                 {"grid_mode", "arithmetic"}, {"budget_usd", avail_cash * 0.50},
                                 {"slippage_limit_pct", 0.3}, {"initial_buy_enabled", true}, {"current_price", 300}};
            auto cg_before = rig.post("/api/bots/classic-grid/preview", cg_req);
            REQUIRE(cg_before.status == 200);
            CHECK(cg_before.json["can_afford"] == false);

            auto wd_before = rig.call("GET", "/api/wallet/withdrawable");
            REQUIRE(wd_before.status == 200);
            CHECK(wd_before.json["buy_reservations_usd"].get<double>() == doctest::Approx(res_both).epsilon(0.05));

            // Cancel #1 and IMMEDIATELY fetch dashboard inside the 2s DashboardCache TTL (0ms delay)
            const std::uint64_t ver_before = rig.srv->manager().actor(gt::core::BrokerType::Paper).snapshot()->version;
            auto c1 = rig.post("/api/compensation/" + cid1 + "/cancel", Json::object());
            REQUIRE(c1.status == 200);
            CHECK(c1.json["status"] == "cancelled_user");
            // WriteGuard::run must publish the bumped snapshot version BEFORE returning HTTP 200
            CHECK(rig.srv->manager().actor(gt::core::BrokerType::Paper).snapshot()->version > ver_before);

            auto d_after1 = rig.call("GET", "/api/dashboard");
            REQUIRE(d_after1.status == 200);
            CHECK(d_after1.json["summary"]["queued_compensation_count"] == 1);
            CHECK(d_after1.json["summary"]["staged_buy_reserved_usd"].get<double>() < res_both * 0.60);
            CHECK(d_after1.json["summary"]["free_unencumbered_cash_usd"].get<double>() > free_both + 1000.0);

            // Immediately cancel #2 (still well inside 2s TTL) and check dashboard + spot/classic-grid previews + withdrawable
            auto c2 = rig.post("/api/compensation/" + cid2 + "/cancel", Json::object());
            REQUIRE(c2.status == 200);
            CHECK(c2.json["status"] == "cancelled_user");

            auto d_after2 = rig.call("GET", "/api/dashboard");
            REQUIRE(d_after2.status == 200);
            CHECK(d_after2.json["summary"]["queued_compensation_count"] == 0);
            CHECK(d_after2.json["summary"]["staged_buy_reserved_usd"].get<double>() == doctest::Approx(0.0));
            CHECK(d_after2.json["summary"]["free_unencumbered_cash_usd"].get<double>() == doctest::Approx(avail_cash).epsilon(0.02));

            auto pv_after = rig.post("/api/spot/preview", spot_req);
            REQUIRE(pv_after.status == 200);
            CHECK(pv_after.json["sufficient_funds"] == true);
            CHECK(pv_after.json["broker_cash_usd"].get<double>() == doctest::Approx(avail_cash).epsilon(0.02));
            CHECK(pv_after.json["max_buyable_shares"].get<std::int64_t>() >= leg_qty);

            auto cg_after = rig.post("/api/bots/classic-grid/preview", cg_req);
            REQUIRE(cg_after.status == 200);
            CHECK(cg_after.json["can_afford"] == true);
            CHECK(cg_after.json["available_cash_usd"].get<double>() == doctest::Approx(avail_cash).epsilon(0.02));

            auto wd_after = rig.call("GET", "/api/wallet/withdrawable");
            REQUIRE(wd_after.status == 200);
            CHECK(wd_after.json["buy_reservations_usd"].get<double>() == doctest::Approx(0.0));
            CHECK(wd_after.json["safe_withdrawable_usd"].get<double>() == doctest::Approx(avail_cash).epsilon(0.02));
        }

        // Part 2: Engine live-account cash_block auto-clear, cash_epoch/backoff wake, and reconciliation.cash sync
        {
            using namespace gt;
            m4a::TempDir dir;
            storage::DataStoreOptions store_opt;
            store_opt.data_dir = dir.path();
            store_opt.mode = storage::OpenMode::ReadWrite;
            storage::DataStore store(std::move(store_opt));
            auto& ledger = store.ledger(core::BrokerType::ShioajiLive);
            core::ManualClock clock(m4a::ny("2026-12-10", 17, 0), 1'000'000);
            market::TwseCalendarRegistry cal;
            storage::AppSettings st;
            st.broker_type = core::BrokerType::ShioajiLive;
            auto mock = std::make_shared<m4a::MockBroker>(core::BrokerType::ShioajiLive);
            mock->clock = &clock;
            broker::BrokerAccountBalance bal;
            bal.currency = "USD";
            bal.available_cash = m4a::money("5802.48");
            bal.total_cash = m4a::money("5802.48");
            bal.buy_settlements_prefunded = true;
            bal.settlement_verified = true;
            mock->balance = bal;
            mock->quotes["SPCX"] = m4a::px("136.00");

            engine::EngineDeps deps;
            deps.account = core::BrokerType::ShioajiLive;
            deps.ledger = &ledger;
            deps.broker = mock;
            deps.clock = &clock;
            deps.calendar = &cal;
            deps.calendar_rw = &cal;
            deps.settings = [&st] { return st; };
            deps.marker_dir = dir.path();
            engine::EngineContext ctx(std::move(deps));
            ctx.set_recovery_complete(true);
            auto pools = ctx.pools();
            pools.broker_cash_usd = m4a::money("5802.48");
            ctx.save_pools(pools, true);

            storage::QueuedCompensationOrder c;
            c.id = "comp-live-cancel-1";
            c.source = storage::CompSource::Spot;
            c.bot_name = "手動現股交易";
            c.symbol = "SPCX";
            c.action = core::Action::Buy;
            c.order_type = storage::OrderKind::Lmt;
            c.leg_type = storage::LegType::Spot;
            c.quantity = core::Shares::of(42);
            c.budget_cap_usd = m4a::money("5725.58");
            c.original_trigger_price = m4a::px("136.00");
            c.max_buy_limit_price = m4a::px("136.00");
            c.tif = storage::TifType::Day;
            c.status = core::CompStatus::Queued;
            c.created_at = ctx.now_iso();
            ledger.save_compensation_order(c, ctx.now_iso());

            // Reconcile while comp is queued -> caches local_reserved_buy_usd == 5725.58 in last_reconciliation
            (void)engine::reconcile_positions(ctx);
            REQUIRE(ctx.runtime().last_reconciliation["cash"]["local_reserved_buy_usd"].get<double>() ==
                    doctest::Approx(5725.58).epsilon(0.01));

            // Latch non-blocking InsufficientCash notice, account CashMismatch block & bot backoff while only $76.90 is free
            engine::emit_buy_cash_blocked_throttled(ctx, "SPCX", "自由可用美元不足", engine::BlockCode::InsufficientCash,
                                                    m4a::money("1000.00"));
            engine::emit_buy_cash_blocked_throttled(ctx, "SPCX", "帳戶資金差額待核對", engine::BlockCode::CashMismatch,
                                                    m4a::money("1000.00"));
            engine::note_cash_block_backoff(ctx, "bot-wait", 1);
            REQUIRE(ctx.cash_block().active);
            REQUIRE(ctx.cash_block().insufficient.count("SPCX") == 1);
            REQUIRE(engine::cash_block_backoff_active(ctx, "bot-wait", 1));
            const std::uint64_t epoch_before = ctx.balance().cash_epoch;

            // Cancel queued BUY comp -> BOTH global CashMismatch block AND InsufficientCash notice auto-clear, backoff cleared, cash_epoch bumped,
            // and dashboard DTO must immediately show 0 reservation in both summary AND reconciliation.cash!
            (void)engine::cancel_compensation_order(ctx, c.id);
            CHECK_FALSE(ctx.cash_block().active);
            CHECK(ctx.cash_block().insufficient.empty());
            CHECK_FALSE(engine::cash_block_backoff_active(ctx, "bot-wait", 1));
            CHECK(ctx.balance().cash_epoch > epoch_before);

            const api::DashboardLive live = api::collect_dashboard_live(ctx, nullptr);
            CHECK_FALSE(live.cash_block_active);
            CHECK(live.staged_buy_reserved.is_zero());
            const Json dash = api::dto::dashboard(store, core::BrokerType::ShioajiLive, ctx.now_ms(), ctx.now_iso(), &live);
            CHECK(dash["summary"]["staged_buy_reserved_usd"].get<double>() == doctest::Approx(0.0));
            CHECK(dash["summary"]["free_unencumbered_cash_usd"].get<double>() == doctest::Approx(5802.48).epsilon(0.01));
            CHECK(dash["anti_default_guard"]["cash_block_active"] == false);
            CHECK(dash["reconciliation"]["cash"]["local_reserved_buy_usd"].get<double>() == doctest::Approx(0.0));
        }
    }
}
