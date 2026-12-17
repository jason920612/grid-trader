// Unit & integration tests for manual position staged TP / SL / Trailing protection engine and HTTP API.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest_include.hpp"

#include "m4b_support.hpp"
#include "m4c_api_support.hpp"
#include "m5_support.hpp"

#include "engine/account_ops.hpp"
#include "engine/close_out.hpp"
#include "engine/intents.hpp"
#include "engine/order_sync.hpp"
#include "engine/order_updates.hpp"
#include "engine/position_protections.hpp"
#include "engine/spot_orders.hpp"
#include "engine/subscriptions.hpp"
#include "engine/watcher_index.hpp"

using namespace gt;
using namespace m4a;
using namespace m4b;
using engine::Json;

namespace {

storage::ManualPosition seed_manual_pos(Env& e, const std::string& sym, std::int64_t shares, const char* avg_cost) {
    storage::ManualPosition mp;
    mp.symbol = sym;
    mp.shares = Shares::of(shares);
    mp.avg_cost = px(avg_cost);
    mp.total_cost_basis = core::notional(mp.avg_cost, mp.shares);
    return e.ledger->save_manual_position(mp, e.ctx->now_iso());
}

void seed_tw_buy_today(Env& tw, const std::string& sym, std::int64_t shares, const char* price, const char* oid,
                       const char* bid, const char* fid) {
    storage::OrderRecord o;
    o.id = oid;
    o.broker_order_id = bid;
    o.broker_type = core::BrokerType::ShioajiTwLive;
    o.leg_type = storage::LegType::Spot;
    o.symbol = sym;
    o.action = core::Action::Buy;
    o.order_type = storage::OrderKind::Lmt;
    o.tif = storage::TifType::Rod;
    o.quantity = Shares::of(shares);
    o.filled_quantity = Shares::of(shares);
    o.limit_price = px(price);
    o.fill_price = px(price);
    o.status = core::OrderStatus::Filled;
    o.submitted_et_date = "2026-12-07";
    o.created_at = tw.ctx->now_iso();
    tw.ledger->save_order(o);
    storage::OrderFill f;
    f.id = fid;
    f.order_id = o.id;
    f.broker_order_id = o.broker_order_id;
    f.symbol = sym;
    f.action = "BUY";
    f.delta_qty = Shares::of(shares);
    f.cum_filled_qty = Shares::of(shares);
    f.fill_price = px(price);
    f.notional_usd = engine::notional_4dp(px(price), Shares::of(shares));
    f.fee_usd = money("150");
    f.created_at = tw.ctx->now_iso();
    REQUIRE(tw.ledger->record_order_fill(f));
}

Json tp_rule(const char* label, double trigger, double pct, const char* exec = "protective_lmt") {
    return Json{{"kind", "take_profit"},
                {"label", label},
                {"trigger_price", trigger},
                {"qty_mode", "percent"},
                {"qty_pct", pct},
                {"exec_type", exec},
                {"slippage_pct", 0.5}};
}

Json sl_rule(const char* label, double trigger, double pct, const char* exec = "market") {
    return Json{{"kind", "stop_loss"},
                {"label", label},
                {"trigger_price", trigger},
                {"qty_mode", "percent"},
                {"qty_pct", pct},
                {"exec_type", exec},
                {"slippage_pct", 1.0}};
}

}  // namespace

TEST_SUITE("position_protections.engine") {
    TEST_CASE("validation: crossed price guard, >100% guard, no position guard, TW tick snapping") {
        Env e(core::BrokerType::ShioajiLive, ny("2026-12-07", 10, 30), false);
        set_quote(e, "NVDA", "150.00");

        // No manual position -> refused
        CHECK_THROWS_AS(engine::save_position_protection_plan(*e.ctx, "NVDA", Json{{"rules", Json::array({tp_rule("TP1", 170.0, 50)})}}),
                        engine::EngineError);

        seed_manual_pos(e, "NVDA", 100, "140.00");

        // TP <= current price -> refused unless allow_immediate_trigger == true
        CHECK_THROWS_AS(engine::save_position_protection_plan(*e.ctx, "NVDA", Json{{"rules", Json::array({tp_rule("TP1", 145.0, 50)})}}),
                        engine::EngineError);
        // SL >= current price -> refused unless allow_immediate_trigger == true
        CHECK_THROWS_AS(engine::save_position_protection_plan(*e.ctx, "NVDA", Json{{"rules", Json::array({sl_rule("SL1", 155.0, 50)})}}),
                        engine::EngineError);

        // > 100% on TP side -> refused
        CHECK_THROWS_AS(engine::save_position_protection_plan(
                            *e.ctx, "NVDA",
                            Json{{"rules", Json::array({tp_rule("TP1", 160.0, 60), tp_rule("TP2", 180.0, 50)})}}),
                        engine::EngineError);

        // 100% TP + 100% SL simultaneously -> ALLOWED (OCO-safe!)
        const auto plan = engine::save_position_protection_plan(
            *e.ctx, "NVDA",
            Json{{"rules", Json::array({tp_rule("TP1", 165.0, 50), tp_rule("TP2", 180.0, 50),
                                        sl_rule("SL1", 140.0, 50), sl_rule("SL2", 130.0, 50)})}});
        CHECK(plan.rules.size() == 4);
        CHECK(plan.base_shares == Shares::of(100));

        // WatcherIndex & Subscription priority include NVDA
        const auto ws = engine::build_watcher_set(*e.ctx);
        CHECK((ws->reasons("NVDA") & engine::kWatchPositionProtection) != 0);
        CHECK(ws->active_protections == 1);
        const auto sub_plan = engine::plan_subscriptions(*e.ctx, {});
        CHECK(std::find(sub_plan.priority.begin(), sub_plan.priority.end(), "NVDA") != sub_plan.priority.end());

        // TW tick snapping: 2330 at 1050 -> TP 1101 snaps up to 1105 (tick 5 for >= 1000)
        Env tw(core::BrokerType::ShioajiTwLive, tpe("2026-12-07", 10, 0), false);
        set_quote(tw, "2330", "1050");
        seed_manual_pos(tw, "2330", 1000, "1000");
        const auto tw_plan = engine::save_position_protection_plan(
            *tw.ctx, "2330", Json{{"rules", Json::array({tp_rule("TP1", 1101.0, 100)})}});
        REQUIRE(tw_plan.rules.size() == 1);
        CHECK(tw_plan.rules[0].trigger_price == px("1105"));
    }

    TEST_CASE("staged TP 33%+33%+34% on 10 shares eliminates dust and sells exact 10 shares") {
        Env e(core::BrokerType::Paper, ny("2026-12-07", 10, 30), true);
        e.md->set_override("NVDA", px("100.00"));
        seed_manual_pos(e, "NVDA", 10, "95.00");

        (void)engine::save_position_protection_plan(
            *e.ctx, "NVDA",
            Json{{"rules", Json::array({tp_rule("TP1", 110.0, 33), tp_rule("TP2", 120.0, 33), tp_rule("TP3", 130.0, 34)})}});

        // Hit TP1 -> sells floor(10*33%)=3 shares (7 left)
        e.md->set_override("NVDA", px("111.00"));
        (void)engine::evaluate_position_protections(*e.ctx, *e.gw, "NVDA");
        auto pos = e.ledger->get_manual_position("NVDA");
        REQUIRE(pos.has_value());
        CHECK(pos->shares == Shares::of(7));

        // Hit TP2 -> sells 3 shares (4 left)
        e.md->set_override("NVDA", px("121.00"));
        (void)engine::evaluate_position_protections(*e.ctx, *e.gw, "NVDA");
        pos = e.ledger->get_manual_position("NVDA");
        REQUIRE(pos.has_value());
        CHECK(pos->shares == Shares::of(4));

        // Hit TP3 (last 34% bringing cumulative to 100%) -> sells remaining 4 shares (0 left, no dust!)
        e.md->set_override("NVDA", px("131.00"));
        (void)engine::evaluate_position_protections(*e.ctx, *e.gw, "NVDA");
        pos = e.ledger->get_manual_position("NVDA");
        CHECK(!pos.has_value());

        const auto final_plan = engine::get_position_protection(*e.ctx, "NVDA");
        REQUIRE(final_plan.has_value());
        for (const auto& r : final_plan->rules) CHECK(r.status == engine::ProtectionStatus::Filled);
    }

    TEST_CASE("OCO cap: TP1 sells 50%, then crash hits SL1+SL2 -> capped at remaining 50, zero oversell") {
        Env e(core::BrokerType::Paper, ny("2026-12-07", 10, 30), true);
        e.md->set_override("SMH", px("200.00"));
        seed_manual_pos(e, "SMH", 100, "190.00");

        (void)engine::save_position_protection_plan(
            *e.ctx, "SMH",
            Json{{"rules", Json::array({tp_rule("TP1", 220.0, 50), tp_rule("TP2", 240.0, 50),
                                        sl_rule("SL1", 180.0, 60), sl_rule("SL2", 170.0, 40)})}});

        // TP1 fires -> sells 50 shares, 50 left
        e.md->set_override("SMH", px("221.00"));
        (void)engine::evaluate_position_protections(*e.ctx, *e.gw, "SMH");
        CHECK(e.ledger->get_manual_position("SMH")->shares == Shares::of(50));

        // Crash directly to 165 -> SL1 wants 60 but capped at free=50 -> sells 50, position hits 0, SL2 & TP2 auto-cancelled!
        e.md->set_override("SMH", px("165.00"));
        (void)engine::evaluate_position_protections(*e.ctx, *e.gw, "SMH");
        CHECK(!e.ledger->get_manual_position("SMH").has_value());

        Shares total_sold;
        for (const auto& o : e.ledger->list_orders(50)) {
            if (o.action == core::Action::Sell) total_sold = total_sold + o.filled_quantity;
        }
        CHECK(total_sold == Shares::of(100));

        const auto p = engine::get_position_protection(*e.ctx, "SMH");
        REQUIRE(p.has_value());
        int filled = 0, cancelled = 0;
        for (const auto& r : p->rules) {
            if (r.status == engine::ProtectionStatus::Filled) ++filled;
            if (r.status == engine::ProtectionStatus::Cancelled) ++cancelled;
        }
        CHECK(filled == 2);     // TP1 + SL1
        CHECK(cancelled == 2);  // TP2 + SL2
    }

    TEST_CASE("trailing_profit arms on activation, ratchets HWM upward, triggers on pullback; trailing_stop ratchets immediately") {
        Env e(core::BrokerType::Paper, ny("2026-12-07", 10, 30), true);
        e.md->set_override("AAPL", px("100.00"));
        seed_manual_pos(e, "AAPL", 100, "100.00");

        Json tprof = {{"kind", "trailing_profit"}, {"label", "移動止盈"}, {"activation_price", 110.0},
                      {"trailing_pct", 5.0}, {"qty_mode", "percent"}, {"qty_pct", 50},
                      {"exec_type", "protective_lmt"}, {"slippage_pct", 0.5}};
        Json tstop = {{"kind", "trailing_stop"}, {"label", "移動止損"}, {"trailing_pct", 8.0},
                      {"qty_mode", "percent"}, {"qty_pct", 100}, {"exec_type", "market"}};
        (void)engine::save_position_protection_plan(*e.ctx, "AAPL", Json{{"rules", Json::array({tprof, tstop})}});

        auto p = engine::get_position_protection(*e.ctx, "AAPL");
        REQUIRE(p.has_value());
        CHECK(p->rules[0].trailing_armed == false);
        CHECK(p->rules[1].trailing_armed == true);
        CHECK(p->rules[1].trigger_price == px("92.00"));  // 100 * 0.92

        // Price rises to 120 -> trailing_profit arms (HWM=120, stop=114), trailing_stop ratchets (HWM=120, stop=110.40)
        e.md->set_override("AAPL", px("120.00"));
        (void)engine::evaluate_position_protections(*e.ctx, *e.gw, "AAPL");
        p = engine::get_position_protection(*e.ctx, "AAPL");
        CHECK(p->rules[0].trailing_armed == true);
        CHECK(p->rules[0].high_water_mark == px("120.00"));
        CHECK(p->rules[0].trigger_price == px("114.00"));
        CHECK(p->rules[1].trigger_price == px("110.40"));
        CHECK(e.ledger->get_manual_position("AAPL")->shares == Shares::of(100));

        // Pullback to 113.50 -> triggers trailing_profit (50 shares), trailing_stop (110.40) stays active!
        e.md->set_override("AAPL", px("113.50"));
        (void)engine::evaluate_position_protections(*e.ctx, *e.gw, "AAPL");
        CHECK(e.ledger->get_manual_position("AAPL")->shares == Shares::of(50));

        // Pullback to 110.00 -> triggers trailing_stop -> closes remaining 50 shares!
        e.md->set_override("AAPL", px("110.00"));
        (void)engine::evaluate_position_protections(*e.ctx, *e.gw, "AAPL");
        CHECK(!e.ledger->get_manual_position("AAPL").has_value());
    }

    TEST_CASE("crash-recovery dedup prevents double sell, kill switch blocks, and TW T+0 lock queues next-day comp") {
        // 1) Crash recovery dedup
        Env e(core::BrokerType::ShioajiLive, ny("2026-12-07", 10, 30), false);
        set_quote(e, "MSFT", "400.00");
        seed_manual_pos(e, "MSFT", 50, "380.00");

        auto plan = engine::save_position_protection_plan(*e.ctx, "MSFT", Json{{"rules", Json::array({tp_rule("TP1", 420.0, 100)})}});
        const std::string rid = plan.rules[0].id;

        // Simulate a crash after OrderGateway saved the submitted order with idempotency key "pprot:<rid>:0"
        storage::OrderRecord pre;
        pre.id = "ord-crash-relink-1";
        pre.broker_order_id = "BRK-CRASH-1";
        pre.broker_type = core::BrokerType::ShioajiLive;
        pre.leg_type = storage::LegType::Spot;
        pre.symbol = "MSFT";
        pre.action = core::Action::Sell;
        pre.order_type = storage::OrderKind::Lmt;
        pre.tif = storage::TifType::Day;
        pre.quantity = Shares::of(50);
        pre.limit_price = px("418.00");
        pre.status = core::OrderStatus::Submitted;
        pre.idempotency_key = "pprot:" + rid + ":0";
        pre.created_at = e.ctx->now_iso();
        e.ledger->save_order(pre);

        set_quote(e, "MSFT", "425.00");
        (void)engine::evaluate_position_protections(*e.ctx, *e.gw, "MSFT");
        CHECK(e.mock->placed.empty());  // NO duplicate broker order submitted!
        const auto relinked = engine::get_position_protection(*e.ctx, "MSFT");
        REQUIRE(relinked.has_value());
        CHECK(relinked->rules[0].status == engine::ProtectionStatus::Triggered);
        CHECK(relinked->rules[0].linked_order_ids == std::vector<std::string>{"ord-crash-relink-1"});

        // 2) Kill switch blocks evaluation
        Env ek(core::BrokerType::Paper, ny("2026-12-07", 10, 30), true);
        ek.md->set_override("QQQM", px("200.00"));
        seed_manual_pos(ek, "QQQM", 20, "190.00");
        (void)engine::save_position_protection_plan(*ek.ctx, "QQQM", Json{{"rules", Json::array({sl_rule("SL1", 190.0, 100)})}});
        ek.settings.kill_switch = true;
        ek.md->set_override("QQQM", px("180.00"));
        (void)engine::evaluate_position_protections(*ek.ctx, *ek.gw, "QQQM");
        CHECK(ek.ledger->get_manual_position("QQQM")->shares == Shares::of(20));

        // 3) TW T+0 lock defers protection sell to next TW trading day's compensation queue
        Env tw(core::BrokerType::ShioajiTwLive, tpe("2026-12-07", 10, 0), false);
        set_quote(tw, "2330", "1050");
        seed_manual_pos(tw, "2330", 1000, "1050");
        seed_tw_buy_today(tw, "2330", 1000, "1050", "ord-tw-buy-today", "TWB-1", "fill-tw-buy-1");

        (void)engine::save_position_protection_plan(*tw.ctx, "2330", Json{{"rules", Json::array({sl_rule("SL1", 1000.0, 100)})}});
        set_quote(tw, "2330", "995");
        (void)engine::evaluate_position_protections(*tw.ctx, *tw.gw, "2330");
        CHECK(tw.mock->placed.empty());  // Not rejected with broker; cleanly deferred to next trading day!
        const auto comps = tw.ledger->list_compensation_orders(std::string("queued"));
        REQUIRE(comps.size() == 1);
        CHECK(comps[0].symbol == "2330");
        CHECK(comps[0].wait_code == "t1_locked");
        CHECK(comps[0].id.rfind("comp-pprot-", 0) == 0);
        CHECK(comps[0].target_et_date == std::optional<std::string>("2026-12-08"));
        // Phase 20 TW wording check: must NEVER contain "T+1"
        CHECK(comps[0].reason.find("T+1") == std::string::npos);
        const auto twp = engine::get_position_protection(*tw.ctx, "2330");
        REQUIRE(twp.has_value());
        CHECK(twp->rules[0].status == engine::ProtectionStatus::Triggered);
        CHECK(twp->rules[0].linked_comp_id == std::optional<std::string>(comps[0].id));
    }

    TEST_CASE("HTTP API end-to-end with paper /api/market/simulate and paper reset cleanup") {
        m4capi::Rig rig;
        const std::string hdr = "paper";

        // Buy 20 shares of TSLA via spot order on paper account
        auto buy = rig.post("/api/spot/order",
                            Json{{"symbol", "TSLA"}, {"action", "BUY"}, {"order_type", "MKT"}, {"quantity", 20}, {"tif", "DAY"}},
                            hdr, m4capi::idem("pprot-test-buy-1"));
        REQUIRE(buy.status == 200);

        // Save staged TP + SL plan via PUT /api/position-protections/TSLA
        auto put = rig.call("PUT", "/api/position-protections/TSLA",
                            Json{{"rules", Json::array({tp_rule("TP1", 500.0, 50), sl_rule("SL1", 300.0, 100)})}}.dump(), hdr);
        REQUIRE(put.status == 200);
        CHECK(put.json["symbol"] == "TSLA");
        CHECK(put.json["rules"].size() == 2);

        // GET /api/position-protections returns our plan
        auto list = rig.call("GET", "/api/position-protections", {}, hdr);
        REQUIRE(list.status == 200);
        REQUIRE(list.json.is_array());
        REQUIRE(list.json.size() == 1);
        CHECK(list.json[0]["symbol"] == "TSLA");

        // Simulate price jumping to $510 -> TP1 automatically fills 10 shares!
        auto sim = rig.post("/api/market/simulate", Json{{"symbol", "TSLA"}, {"price", 510.0}}, hdr);
        REQUIRE(sim.status == 200);
        auto list2 = rig.call("GET", "/api/position-protections", {}, hdr);
        REQUIRE(list2.status == 200);
        CHECK(list2.json[0]["rules"][0]["status"] == "filled");
        CHECK(list2.json[0]["rules"][0]["filled_shares"] == 10);
        CHECK(list2.json[0]["rules"][1]["status"] == "active");

        // DELETE /api/position-protections/TSLA?clear_history=true removes remaining active + history
        auto del = rig.call("DELETE", "/api/position-protections/TSLA?clear_history=true", {}, hdr);
        REQUIRE(del.status == 200);
        CHECK(del.json["removed_active"] == 1);
        auto list3 = rig.call("GET", "/api/position-protections", {}, hdr);
        REQUIRE(list3.status == 200);
        CHECK(list3.json.empty());
    }

    TEST_CASE("Audit P1-1: protection orders never roll into manual intents, after-close cancel re-arms, intraday user cancel stops") {
        Env e(core::BrokerType::ShioajiLive, ny("2026-12-07", 15, 50), false);
        set_quote(e, "NVDA", "150.00");
        seed_manual_pos(e, "NVDA", 100, "140.00");

        (void)engine::save_position_protection_plan(
            *e.ctx, "NVDA", Json{{"rules", Json::array({tp_rule("TP1", 160.0, 50, "protective_lmt")})}});

        // Trigger TP1 -> places working LMT order (50 shares)
        set_quote(e, "NVDA", "161.00");
        (void)engine::evaluate_position_protections(*e.ctx, *e.gw, "NVDA");
        REQUIRE(e.mock->placed.size() == 1);
        auto p = engine::get_position_protection(*e.ctx, "NVDA");
        REQUIRE(p->rules[0].status == engine::ProtectionStatus::Triggered);
        REQUIRE(p->rules[0].linked_order_ids.size() == 1);
        const std::string oid = p->rules[0].linked_order_ids[0];

        // Stamp alive-at-close at 15:59:30 ET (as order_sync does on live working orders near the close), then jump past close
        e.clock.set_utc_ms(ny("2026-12-07", 15, 59) + 30'000);
        auto ord = e.ledger->get_order_by_id(oid);
        REQUIRE(ord.has_value());
        CHECK(engine::intent_seen_tracked(*e.ctx, *ord));
        engine::stamp_intent_seen_working(*e.ctx, *ord);

        e.clock.set_utc_ms(ny("2026-12-07", 16, 10));
        ord->status = core::OrderStatus::Expired;
        e.ledger->save_order(*ord);
        CHECK(!engine::on_order_session_expired(*e.ctx, *ord).has_value());
        CHECK(e.ledger->list_compensation_orders().empty());

        // Simulate live broker reporting Cancelled after close with alive-at-close evidence -> must re-arm Active (attempt=1)
        ord->status = core::OrderStatus::Cancelled;
        ord->user_cancel_requested = false;
        e.ledger->save_order(*ord);
        (void)engine::reconcile_position_protections(*e.ctx, "NVDA");
        p = engine::get_position_protection(*e.ctx, "NVDA");
        CHECK(p->rules[0].status == engine::ProtectionStatus::Active);
        CHECK(p->rules[0].trigger_attempt == 1);

        // Audit R2 P2-3: offline intraday broker-app cancel (last seen working at 11:00 AM, processed after close) must NOT re-arm!
        e.clock.set_utc_ms(ny("2026-12-08", 11, 0));
        set_quote(e, "NVDA", "162.00");
        (void)engine::evaluate_position_protections(*e.ctx, *e.gw, "NVDA");
        REQUIRE(e.mock->placed.size() == 2);
        p = engine::get_position_protection(*e.ctx, "NVDA");
        REQUIRE(p->rules[0].linked_order_ids.size() == 1);
        auto ord2 = e.ledger->get_order_by_id(p->rules[0].linked_order_ids[0]);
        REQUIRE(ord2.has_value());
        e.clock.set_utc_ms(ny("2026-12-08", 16, 15));
        ord2->status = core::OrderStatus::Cancelled;
        ord2->user_cancel_requested = false;
        e.ledger->save_order(*ord2);
        (void)engine::reconcile_position_protections(*e.ctx, "NVDA");
        p = engine::get_position_protection(*e.ctx, "NVDA");
        CHECK(p->rules[0].status == engine::ProtectionStatus::Cancelled);
    }

    TEST_CASE("Audit P1-2: partial fill on SL re-arms for exact residual shares until target_shares is complete") {
        Env e(core::BrokerType::ShioajiLive, ny("2026-12-07", 15, 50), false);
        set_quote(e, "AMD", "100.00");
        seed_manual_pos(e, "AMD", 1000, "105.00");

        (void)engine::save_position_protection_plan(
            *e.ctx, "AMD", Json{{"rules", Json::array({sl_rule("SL1", 92.0, 100, "protective_lmt")})}});

        // Drop to 91 -> places SL1 for 1000 shares
        set_quote(e, "AMD", "91.00");
        (void)engine::evaluate_position_protections(*e.ctx, *e.gw, "AMD");
        REQUIRE(e.mock->placed.size() == 1);
        CHECK(e.mock->placed[0].quantity == Shares::of(1000));
        auto p = engine::get_position_protection(*e.ctx, "AMD");
        REQUIRE(p->rules[0].target_shares == Shares::of(1000));
        const std::string oid1 = p->rules[0].linked_order_ids[0];

        // 300 shares fill, remaining 700 expire at close
        auto o1 = e.ledger->get_order_by_id(oid1);
        REQUIRE(o1.has_value());
        o1->filled_quantity = Shares::of(300);
        o1->fill_price = px("90.50");
        o1->cum_filled_value_usd = engine::notional_4dp(px("90.50"), Shares::of(300));
        o1->status = core::OrderStatus::Expired;
        e.ledger->save_order(*o1);
        seed_manual_pos(e, "AMD", 700, "105.00");  // reflect 300 sold

        (void)engine::reconcile_position_protections(*e.ctx, "AMD");
        p = engine::get_position_protection(*e.ctx, "AMD");
        CHECK(p->rules[0].status == engine::ProtectionStatus::Active);
        CHECK(p->rules[0].prior_filled_shares == Shares::of(300));
        CHECK(p->rules[0].filled_shares == Shares::of(300));
        CHECK(p->rules[0].trigger_attempt == 1);

        // Next session: price still 90 -> re-triggers for residual 700 ONLY
        e.clock.set_utc_ms(ny("2026-12-08", 10, 0));
        set_quote(e, "AMD", "90.00");
        (void)engine::evaluate_position_protections(*e.ctx, *e.gw, "AMD");
        REQUIRE(e.mock->placed.size() == 2);
        CHECK(e.mock->placed[1].quantity == Shares::of(700));

        // Finish filling the 700 shares -> rule completes Filled at 1000 total!
        p = engine::get_position_protection(*e.ctx, "AMD");
        auto o2 = e.ledger->get_order_by_id(p->rules[0].linked_order_ids[0]);
        REQUIRE(o2.has_value());
        o2->filled_quantity = Shares::of(700);
        o2->fill_price = px("89.50");
        o2->cum_filled_value_usd = engine::notional_4dp(px("89.50"), Shares::of(700));
        o2->status = core::OrderStatus::Filled;
        e.ledger->save_order(*o2);
        e.ledger->delete_manual_position("AMD");

        (void)engine::reconcile_position_protections(*e.ctx, "AMD");
        p = engine::get_position_protection(*e.ctx, "AMD");
        CHECK(p->rules[0].status == engine::ProtectionStatus::Filled);
        CHECK(p->rules[0].filled_shares == Shares::of(1000));
    }

    TEST_CASE("Audit P1-3: SL automatically OCO-cancels resting TP order to free shares and execute stop-loss") {
        Env e(core::BrokerType::ShioajiLive, ny("2026-12-07", 10, 30), false);
        set_quote(e, "META", "500.00");
        seed_manual_pos(e, "META", 100, "480.00");

        (void)engine::save_position_protection_plan(
            *e.ctx, "META",
            Json{{"rules", Json::array({tp_rule("TP1", 520.0, 100, "protective_lmt"), sl_rule("SL1", 460.0, 100, "market")})}});

        // Spike to 521 -> TP1 submits working LMT reserving all 100 shares
        set_quote(e, "META", "521.00");
        (void)engine::evaluate_position_protections(*e.ctx, *e.gw, "META");
        REQUIRE(e.mock->placed.size() == 1);
        auto p0 = engine::get_position_protection(*e.ctx, "META");
        REQUIRE(p0->rules[0].linked_order_ids.size() == 1);
        const auto tp_ord = e.ledger->get_order_by_id(p0->rules[0].linked_order_ids[0]);
        REQUIRE(tp_ord.has_value());
        const std::string tp_brk_id = tp_ord->broker_order_id;
        CHECK(engine::free_manual_sell_shares(*e.ctx, "META") == Shares::of(0));

        // Reversal crash to 455 -> SL1 triggers and OCO-cancels TP1's resting order!
        set_quote(e, "META", "455.00");
        (void)engine::evaluate_position_protections(*e.ctx, *e.gw, "META");
        CHECK(e.mock->cancel_calls == 1);
        CHECK(e.mock->last_cancel_id == tp_brk_id);

        // Broker confirms TP1 cancelled -> next tick immediately releases 100 shares and submits SL1 MKT!
        broker::BrokerTradeStatus st;
        st.broker_order_id = tp_brk_id; st.symbol = "META"; st.action = core::Action::Sell; st.has_action = true;
        st.order_qty = Shares::of(100); st.order_datetime_ms = e.clock.now_utc_ms(); st.status = broker::TradeStatus::Cancelled;
        e.mock->statuses[tp_brk_id] = st;
        (void)engine::sync_broker_orders(*e.ctx);
        (void)engine::evaluate_position_protections(*e.ctx, *e.gw, "META");
        REQUIRE(e.mock->placed.size() == 2);
        CHECK(e.mock->placed[1].order_type == core::OrderType::Mkt);
        CHECK(e.mock->placed[1].quantity == Shares::of(100));
    }

    TEST_CASE("Audit P2-1, P2-4, P2-6: edit bumps attempt, non-RTH quote never ratchets HWM, terminal id rejected") {
        Env e(core::BrokerType::ShioajiLive, ny("2026-12-07", 10, 30), false);
        set_quote(e, "GOOG", "180.00");
        seed_manual_pos(e, "GOOG", 50, "170.00");

        Json tstop = {{"kind", "trailing_stop"}, {"label", "移動止損"}, {"trailing_pct", 5.0},
                      {"qty_mode", "percent"}, {"qty_pct", 100}, {"exec_type", "market"}};
        auto p1 = engine::save_position_protection_plan(*e.ctx, "GOOG", Json{{"rules", Json::array({tstop})}});
        REQUIRE(p1.rules.size() == 1);
        const std::string rid = p1.rules[0].id;
        CHECK(p1.rules[0].high_water_mark == px("180.00"));
        CHECK(p1.rules[0].trigger_attempt == 0);

        // Off-hours (18:00 ET) with a non-RTH Yahoo quote at 250 must NOT ratchet HWM upward on save!
        e.clock.set_utc_ms(ny("2026-12-07", 18, 0));
        feeds::Quote yahoo_q;
        yahoo_q.symbol = "GOOG";
        yahoo_q.price = px("250.00");
        yahoo_q.source = feeds::QuoteSource::Yahoo;
        yahoo_q.origin = feeds::QuoteOrigin::Snapshot;
        yahoo_q.rth_session_ready = false;
        e.mock->full_quotes["GOOG"] = yahoo_q;

        Json edited = tstop;
        edited["id"] = rid;
        auto p2 = engine::save_position_protection_plan(*e.ctx, "GOOG", Json{{"rules", Json::array({edited})}});
        CHECK(p2.rules[0].high_water_mark == px("180.00"));  // NOT ratcheted to 250!
        CHECK(p2.rules[0].trigger_attempt == 1);              // P2-1: bumped on edit!

        // P2-6: once a rule is Filled, re-submitting its id must be rejected!
        e.mock->full_quotes.erase("GOOG");
        e.clock.set_utc_ms(ny("2026-12-08", 10, 30));
        set_quote(e, "GOOG", "160.00");
        (void)engine::evaluate_position_protections(*e.ctx, *e.gw, "GOOG");
        auto p3 = engine::get_position_protection(*e.ctx, "GOOG");
        auto ord = e.ledger->get_order_by_id(p3->rules[0].linked_order_ids[0]);
        ord->filled_quantity = Shares::of(50);
        ord->fill_price = px("160.00");
        ord->cum_filled_value_usd = engine::notional_4dp(px("160.00"), Shares::of(50));
        ord->status = core::OrderStatus::Filled;
        e.ledger->save_order(*ord);
        (void)engine::reconcile_position_protections(*e.ctx, "GOOG");
        CHECK(engine::get_position_protection(*e.ctx, "GOOG")->rules[0].status == engine::ProtectionStatus::Filled);

        CHECK_THROWS_AS(engine::save_position_protection_plan(*e.ctx, "GOOG", Json{{"rules", Json::array({edited})}}),
                        engine::EngineError);
    }

    TEST_CASE("Audit P2-2 & P2-3: TW mixed free + T+0 locked submits free now and atomically queues locked remainder") {
        Env tw(core::BrokerType::ShioajiTwLive, tpe("2026-12-07", 10, 0), false);
        set_quote(tw, "2330", "1050");
        seed_manual_pos(tw, "2330", 1500, "1040");  // 1000 yesterday (free) + 500 today (T+0 locked)
        seed_tw_buy_today(tw, "2330", 500, "1050", "ord-tw-mixed-buy-today", "TWB-MIX-1", "fill-tw-mix-1");

        (void)engine::save_position_protection_plan(*tw.ctx, "2330", Json{{"rules", Json::array({sl_rule("SL1", 1000.0, 100)})}});
        set_quote(tw, "2330", "990");
        (void)engine::evaluate_position_protections(*tw.ctx, *tw.gw, "2330");

        // 1000 free submitted now + 500 T+0-locked queued atomically with deterministic comp-pprot-* id!
        REQUIRE(tw.mock->placed.size() == 1);
        CHECK(tw.mock->placed[0].quantity == Shares::of(1000));
        const auto comps = tw.ledger->list_compensation_orders(std::string("queued"));
        REQUIRE(comps.size() == 1);
        CHECK(comps[0].quantity == Shares::of(500));
        CHECK(comps[0].wait_code == "t1_locked");
        CHECK(comps[0].id.rfind("comp-pprot-", 0) == 0);
        const auto p = engine::get_position_protection(*tw.ctx, "2330");
        REQUIRE(p.has_value());
        CHECK(p->rules[0].status == engine::ProtectionStatus::Triggered);
        CHECK(p->rules[0].linked_order_ids.size() == 1);
        CHECK(p->rules[0].linked_comp_id == std::optional<std::string>(comps[0].id));
    }

    TEST_CASE("Audit P2-5: resting SL protective LMT above falling market chases down after 45 s") {
        Env e(core::BrokerType::ShioajiLive, ny("2026-12-07", 10, 30), false);
        set_quote(e, "TSM", "200.00");
        seed_manual_pos(e, "TSM", 100, "195.00");

        (void)engine::save_position_protection_plan(
            *e.ctx, "TSM", Json{{"rules", Json::array({sl_rule("SL1", 190.0, 100, "protective_lmt")})}});

        // Drop to 188 -> places protective LMT around 188 * 0.99 = 186.12
        set_quote(e, "TSM", "188.00");
        (void)engine::evaluate_position_protections(*e.ctx, *e.gw, "TSM");
        REQUIRE(e.mock->placed.size() == 1);
        auto p0 = engine::get_position_protection(*e.ctx, "TSM");
        REQUIRE(p0->rules[0].linked_order_ids.size() == 1);
        const auto o0 = e.ledger->get_order_by_id(p0->rules[0].linked_order_ids[0]);
        REQUIRE(o0.has_value());
        const Px first_lim = o0->limit_price;
        const std::string first_brk = o0->broker_order_id;
        CHECK(first_lim > px("185.00"));

        // 20 s later market drops to 180 -> < 45 s cooldown, should NOT chase yet
        e.clock.set_utc_ms(ny("2026-12-07", 10, 30) + 20'000);
        set_quote(e, "TSM", "180.00");
        (void)engine::evaluate_position_protections(*e.ctx, *e.gw, "TSM");
        CHECK(e.mock->cancel_calls == 0);
        CHECK(e.mock->placed.size() == 1);

        // 50 s after initial order -> >= 45 s cooldown -> cancels old limit!
        e.clock.set_utc_ms(ny("2026-12-07", 10, 30) + 50'000);
        set_quote(e, "TSM", "180.00");
        (void)engine::evaluate_position_protections(*e.ctx, *e.gw, "TSM");
        CHECK(e.mock->cancel_calls == 1);
        CHECK(e.mock->last_cancel_id == first_brk);

        // Broker confirms cancel -> next eval immediately re-submits lower protective LMT!
        broker::BrokerTradeStatus st;
        st.broker_order_id = first_brk; st.symbol = "TSM"; st.action = core::Action::Sell; st.has_action = true;
        st.order_qty = Shares::of(100); st.order_datetime_ms = e.clock.now_utc_ms(); st.status = broker::TradeStatus::Cancelled;
        e.mock->statuses[first_brk] = st;
        (void)engine::sync_broker_orders(*e.ctx);
        (void)engine::evaluate_position_protections(*e.ctx, *e.gw, "TSM");
        REQUIRE(e.mock->placed.size() == 2);
        const auto p = engine::get_position_protection(*e.ctx, "TSM");
        REQUIRE(p->rules[0].linked_order_ids.size() == 1);
        const auto o1 = e.ledger->get_order_by_id(p->rules[0].linked_order_ids[0]);
        REQUIRE(o1.has_value());
        CHECK(o1->limit_price < first_lim);
        CHECK(o1->limit_price <= px("180.00"));
        CHECK(p->rules[0].chase_reprice_count == 1);
    }

    TEST_CASE("Audit R2 P1 & P2-5: optimistic concurrency 409 conflict, removed_ids guard, and base_shares preservation") {
        m4capi::Rig rig;
        const std::string hdr = "paper";

        REQUIRE(rig.post("/api/spot/order",
                         Json{{"symbol", "AVGO"}, {"action", "BUY"}, {"order_type", "MKT"}, {"quantity", 100}, {"tif", "DAY"}},
                         hdr, m4capi::idem("r2-p1-buy"))
                    .status == 200);

        auto put1 = rig.call("PUT", "/api/position-protections/AVGO",
                             Json{{"rules", Json::array({tp_rule("TP1", 500.0, 50), sl_rule("SL1", 100.0, 100)})}}.dump(), hdr);
        REQUIRE(put1.status == 200);
        const std::string rev1 = put1.json["updated_at"].get<std::string>();
        const std::string tp1_id = put1.json["rules"][0]["id"].get<std::string>();

        // Stale expected_updated_at -> 409 Conflict!
        auto stale = rig.call("PUT", "/api/position-protections/AVGO",
                              Json{{"rules", Json::array({tp_rule("TP1", 510.0, 50)})},
                                   {"expected_updated_at", "2020-01-01T00:00:00Z"}}
                                  .dump(),
                              hdr);
        CHECK(stale.status == 409);

        // Omitting existing Active SL1 without listing it in removed_ids -> 409 Conflict!
        Json tp1_edit = tp_rule("TP1", 510.0, 50);
        tp1_edit["id"] = tp1_id;
        auto drop_sl = rig.call("PUT", "/api/position-protections/AVGO",
                                Json{{"rules", Json::array({tp1_edit})},
                                     {"expected_updated_at", rev1},
                                     {"removed_ids", Json::array()}}
                                    .dump(),
                                hdr);
        CHECK(drop_sl.status == 409);

        // Selling half manually and editing TP1 keeps base_shares == 100 unless rebase=true (R2 P2-5)!
        REQUIRE(rig.post("/api/spot/order",
                         Json{{"symbol", "AVGO"}, {"action", "SELL"}, {"order_type", "MKT"}, {"quantity", 50}, {"tif", "DAY"}},
                         hdr, m4capi::idem("r2-p25-sell"))
                    .status == 200);
        const std::string sl1_id = put1.json["rules"][1]["id"].get<std::string>();
        Json sl1_keep = sl_rule("SL1", 100.0, 100);
        sl1_keep["id"] = sl1_id;
        auto put2 = rig.call("PUT", "/api/position-protections/AVGO",
                             Json{{"rules", Json::array({tp1_edit, sl1_keep})},
                                  {"expected_updated_at", rev1},
                                  {"removed_ids", Json::array()}}
                                 .dump(),
                             hdr);
        REQUIRE(put2.status == 200);
        CHECK(put2.json["base_shares"] == 100);
    }

    TEST_CASE("Audit R2 P2-1, P2-2, P2-4: -rem comp chaining, skip empty broker_order_id OCO, user cancel stops pending chase") {
        // 1) R2 P2-1: follow {comp-pprot-...}-rem chain when original comp executes partially
        Env tw(core::BrokerType::ShioajiTwLive, tpe("2026-12-07", 10, 0), false);
        set_quote(tw, "2330", "1050");
        seed_manual_pos(tw, "2330", 1000, "1040");
        auto plan = engine::save_position_protection_plan(
            *tw.ctx, "2330", Json{{"rules", Json::array({sl_rule("SL1", 1000.0, 100)})}});
        const std::string rid = plan.rules[0].id;
        const std::string cid = "comp-pprot-" + rid + "-0";

        storage::QueuedCompensationOrder c1;
        c1.id = cid;
        c1.intent_id = cid;
        c1.source = storage::CompSource::Spot;
        c1.bot_name = "持倉止盈止損";
        c1.symbol = "2330";
        c1.action = core::Action::Sell;
        c1.order_type = storage::OrderKind::Lmt;
        c1.leg_type = storage::LegType::Spot;
        c1.quantity = Shares::of(1000);
        c1.status = core::CompStatus::Executed;
        c1.created_at = tw.ctx->now_iso();
        tw.ledger->save_compensation_order(c1, tw.ctx->now_iso());

        storage::QueuedCompensationOrder c_rem = c1;
        c_rem.id = cid + "-rem";
        c_rem.quantity = Shares::of(400);
        c_rem.status = core::CompStatus::Queued;
        tw.ledger->save_compensation_order(c_rem, tw.ctx->now_iso());

        storage::OrderRecord o_leg;
        o_leg.id = "ord-comp-leg-1"; o_leg.broker_order_id = "TWB-C1"; o_leg.broker_type = core::BrokerType::ShioajiTwLive;
        o_leg.leg_type = storage::LegType::Spot; o_leg.comp_id = cid; o_leg.symbol = "2330";
        o_leg.action = core::Action::Sell; o_leg.order_type = storage::OrderKind::Lmt; o_leg.tif = storage::TifType::Rod;
        o_leg.quantity = Shares::of(600); o_leg.filled_quantity = Shares::of(600);
        o_leg.limit_price = px("990"); o_leg.fill_price = px("990");
        o_leg.cum_filled_value_usd = engine::notional_4dp(px("990"), Shares::of(600));
        o_leg.status = core::OrderStatus::Filled; o_leg.created_at = tw.ctx->now_iso();
        tw.ledger->save_order(o_leg);

        plan.rules[0].status = engine::ProtectionStatus::Triggered;
        plan.rules[0].target_shares = Shares::of(1000);
        plan.rules[0].linked_comp_id = cid;
        tw.ledger->set_kv("pos_prot:2330", storage::codec::dump_json(engine::encode_protection_plan(plan)), tw.ctx->now_iso());

        (void)engine::reconcile_position_protections(*tw.ctx, "2330");
        const auto after_rem = engine::get_position_protection(*tw.ctx, "2330");
        REQUIRE(after_rem.has_value());
        CHECK(after_rem->rules[0].status == engine::ProtectionStatus::Triggered);
        CHECK(after_rem->rules[0].linked_comp_id == std::optional<std::string>(cid + "-rem"));
        CHECK(after_rem->rules[0].filled_shares == Shares::of(600));

        // 2) R2 P2-2: OCO skips PendingSubmit order with empty broker_order_id -> zero sync_calls hammering
        Env e2(core::BrokerType::ShioajiLive, ny("2026-12-07", 10, 30), false);
        set_quote(e2, "NFLX", "700.00");
        seed_manual_pos(e2, "NFLX", 50, "680.00");
        auto p2 = engine::save_position_protection_plan(
            *e2.ctx, "NFLX",
            Json{{"rules", Json::array({tp_rule("TP1", 720.0, 100), sl_rule("SL1", 650.0, 100)})}});
        storage::OrderRecord unk;
        unk.id = "ord-tp-no-brk-id";
        unk.broker_type = core::BrokerType::ShioajiLive;
        unk.leg_type = storage::LegType::Spot;
        unk.symbol = "NFLX";
        unk.action = core::Action::Sell;
        unk.order_type = storage::OrderKind::Lmt;
        unk.tif = storage::TifType::Day;
        unk.quantity = Shares::of(50);
        unk.limit_price = px("715.00");
        unk.status = core::OrderStatus::PendingSubmit;
        unk.created_at = e2.ctx->now_iso();
        e2.ledger->save_order(unk);
        p2.rules[0].status = engine::ProtectionStatus::Triggered;
        p2.rules[0].linked_order_ids = {unk.id};
        e2.ledger->set_kv("pos_prot:NFLX", storage::codec::dump_json(engine::encode_protection_plan(p2)), e2.ctx->now_iso());

        set_quote(e2, "NFLX", "640.00");
        (void)engine::evaluate_position_protections(*e2.ctx, *e2.gw, "NFLX");
        CHECK(e2.mock->sync_calls == 0);
        CHECK(e2.mock->cancel_calls == 0);

        // 3) R2 P2-4: explicit user cancel during pending chase must terminate as Cancelled (not re-arm)
        Env e3(core::BrokerType::ShioajiLive, ny("2026-12-07", 10, 30), false);
        set_quote(e3, "CRM", "300.00");
        seed_manual_pos(e3, "CRM", 40, "290.00");
        auto p3 = engine::save_position_protection_plan(
            *e3.ctx, "CRM", Json{{"rules", Json::array({sl_rule("SL1", 280.0, 100, "protective_lmt")})}});
        set_quote(e3, "CRM", "278.00");
        (void)engine::evaluate_position_protections(*e3.ctx, *e3.gw, "CRM");
        e3.clock.set_utc_ms(ny("2026-12-07", 10, 30) + 50'000);
        set_quote(e3, "CRM", "270.00");
        (void)engine::evaluate_position_protections(*e3.ctx, *e3.gw, "CRM");
        auto p3_chase = engine::get_position_protection(*e3.ctx, "CRM");
        REQUIRE(p3_chase->rules[0].chase_reprice_pending == true);
        auto co = e3.ledger->get_order_by_id(p3_chase->rules[0].linked_order_ids[0]);
        REQUIRE(co.has_value());
        co->status = core::OrderStatus::Cancelled;
        co->user_cancel_requested = true;
        e3.ledger->save_order(*co);
        (void)engine::reconcile_position_protections(*e3.ctx, "CRM");
        CHECK(engine::get_position_protection(*e3.ctx, "CRM")->rules[0].status == engine::ProtectionStatus::Cancelled);
    }
}
