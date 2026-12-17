// M4-B P1 order intents + compensation queue scenarios: real-trading-day counting (observed closures excluded), the
// 30-real-trading-day manual rollover / expiry, the whole + odd `-dN` dedup, the `user_cancel_requested` guard, the
// closure re-queue, the close-out -> intent rollover hook, and compensation create / execute / shortfall remainder /
// existing-order finalization / temporary-rejection re-queue / stuck-row recovery.
#include "m4b_support.hpp"

#include "engine/comp_exec.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/comp_queue.hpp"
#include "engine/intents.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_sync.hpp"
#include "engine/spot_orders.hpp"

using namespace m4b;
using core::Action;
using core::CompStatus;
using core::OrderStatus;

namespace {

storage::QueuedCompensationOrder intent_row(Env& e, const std::string& id, const char* target, std::int64_t used, CompStatus st = CompStatus::Queued) {
    storage::QueuedCompensationOrder c;
    c.id = id;
    c.source = storage::CompSource::Spot;
    c.symbol = "2330";
    c.action = Action::Buy;
    c.leg_type = storage::LegType::Spot;
    c.quantity = Shares::of(1000);
    c.original_trigger_price = px("950");
    c.max_buy_limit_price = px("950");
    c.intent_id = id;
    c.intent_max_days = 30;
    c.intent_days_used = used;
    c.target_et_date = std::string(target);
    c.status = st;
    c.created_at = e.ctx->now_iso();
    return e.ledger->save_compensation_order(c, e.ctx->now_iso());
}

storage::OrderRecord manual_order(Env& e, const std::string& id, std::int64_t qty, OrderStatus st, const std::optional<std::string>& comp) {
    storage::OrderRecord o;
    o.id = id;
    o.broker_order_id = "B-" + id;
    o.broker_type = e.settings.broker_type;
    o.leg_type = storage::LegType::Spot;
    o.comp_id = comp;
    o.symbol = "2330";
    o.action = Action::Buy;
    o.order_type = storage::OrderKind::Lmt;
    o.tif = storage::TifType::Rod;
    o.quantity = Shares::of(qty);
    o.limit_price = px("950");
    o.status = st;
    o.submitted_et_date = "2026-12-08";
    o.created_at = core::format_iso_utc(tpe("2026-12-08", 9));
    o.updated_at = e.ctx->now_iso();
    return e.ledger->save_order(o);
}

}  // namespace

TEST_SUITE("m4b.intents") {
    TEST_CASE("real trading days exclude observed closures; 30-day manual intents roll forward then expire") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
        CHECK(engine::count_trading_days(*e.ctx, "2026-12-01", "2026-12-08") == 5);
        CHECK(core::to_iso(engine::next_real_trading_date(*e.ctx, *core::parse_iso_date("2026-12-04"))) == "2026-12-07");
        e.ctx->runtime().tw_open_states["2026-12-07"] = market::TwOpenState::Closed;  // a typhoon day is not a trading day
        CHECK(engine::count_trading_days(*e.ctx, "2026-12-01", "2026-12-08") == 4);
        CHECK(core::to_iso(engine::next_real_trading_date(*e.ctx, *core::parse_iso_date("2026-12-04"))) == "2026-12-08");
        e.ctx->runtime().tw_open_states.clear();
        intent_row(e, "comp-roll", "2026-12-03", 0);
        intent_row(e, "comp-old", "2026-12-03", 28);
        const auto evs = engine::roll_queued_intents(*e.ctx, e.ctx->session());
        const auto rolled = *e.ledger->get_compensation_order("comp-roll");
        CHECK(rolled.status == CompStatus::Queued);
        CHECK(rolled.intent_days_used == 3);  // 12-03, 12-04, 12-07 passed unfilled
        CHECK(rolled.target_et_date == std::optional<std::string>("2026-12-08"));
        const auto expired = *e.ledger->get_compensation_order("comp-old");
        CHECK(expired.status == CompStatus::ExpiredUnfilled);
        CHECK(expired.resolution_note.find("30 個真實交易日") != std::string::npos);
        CHECK(has_event(evs, "manual_intent_expired"));
        CHECK(e.notified_type("manual_intent_expired"));
        CHECK(wording_violations(event_texts(e.events), core::Market::TW).empty());
    }

    TEST_CASE("whole + odd legs of ONE intent share `{intent}-dN`; a leg is rolled once; a finished day rolls into a sibling row") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 14), false);
        intent_row(e, "comp-int1", "2026-12-08", 0, CompStatus::Executed);
        auto o1 = manual_order(e, "ord-whole", 1000, OrderStatus::Expired, std::string("comp-int1"));
        auto o2 = manual_order(e, "ord-odd", 500, OrderStatus::Expired, std::string("comp-int1"));
        const auto ev1 = engine::on_order_session_expired(*e.ctx, o1);
        REQUIRE(ev1);
        CHECK(ev1->type == "manual_intent_rolled");
        auto row = *e.ledger->get_compensation_order("comp-int1-d1");
        CHECK(row.quantity == Shares::of(1000));
        CHECK(row.target_et_date == std::optional<std::string>("2026-12-09"));
        CHECK(row.scheduled_open_tw == "12/09 08:30");
        CHECK(row.intent_days_used == 1);
        CHECK(row.max_buy_limit_price == std::optional<Px>(px("950")));  // the user's limit stays the cap
        REQUIRE(engine::on_order_session_expired(*e.ctx, o2));
        row = *e.ledger->get_compensation_order("comp-int1-d1");
        CHECK(row.quantity == Shares::of(1500));
        CHECK(row.rolled_order_ids.size() == 2);
        CHECK(row.reason.find("整股＋零股") != std::string::npos);
        CHECK_FALSE(engine::on_order_session_expired(*e.ctx, o1).has_value());  // dedup per order id
        CHECK(e.ledger->get_compensation_order("comp-int1-d1")->quantity == Shares::of(1500));
        row.status = CompStatus::Executed;  // day 1 already went out
        e.ledger->save_compensation_order(row, e.ctx->now_iso());
        auto o3 = manual_order(e, "ord-late", 200, OrderStatus::Expired, std::string("comp-int1"));
        REQUIRE(engine::on_order_session_expired(*e.ctx, o3));
        CHECK(e.ledger->get_compensation_order("comp-int1-d1-ord-late")->quantity == Shares::of(200));
        // day 30 of an intent expires instead of rolling
        auto last = intent_row(e, "comp-int2", "2026-12-08", 29, CompStatus::Executed);
        auto o4 = manual_order(e, "ord-d30", 1000, OrderStatus::Expired, std::string("comp-int2"));
        const auto ev4 = engine::on_order_session_expired(*e.ctx, o4);
        REQUIRE(ev4);
        CHECK(ev4->type == "manual_intent_expired");
        CHECK(e.ledger->get_compensation_order("comp-int2-d30")->status == CompStatus::ExpiredUnfilled);
        (void)last;
    }

    TEST_CASE("user_cancel_requested ends the intent: never rolled at the close, after a closure or by the sync step") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 14), false);
        auto o = manual_order(e, "ord-usercxl", 1000, OrderStatus::Expired, std::nullopt);
        o.user_cancel_requested = true;
        e.ledger->save_order(o);
        CHECK_FALSE(engine::on_order_session_expired(*e.ctx, o).has_value());
        o.closure_cancel_date = "2026-12-08";
        o.status = OrderStatus::Cancelled;
        e.ledger->save_order(o);
        CHECK_FALSE(engine::roll_closure_cancelled_order(*e.ctx, o).has_value());
        CHECK(engine::sync_intent_orders(*e.ctx).empty());
        CHECK(e.ledger->list_compensation_orders(std::string("queued")).empty());
        // the same order WITHOUT the user cancel: an observed closure re-queues it without consuming an intent day
        auto c = manual_order(e, "ord-closure", 1000, OrderStatus::Cancelled, std::nullopt);
        c.closure_cancel_date = "2026-12-08";
        e.ledger->save_order(c);
        e.ctx->runtime().tw_open_states["2026-12-08"] = market::TwOpenState::Closed;
        const auto evs = engine::sync_intent_orders(*e.ctx);
        REQUIRE(evs.size() == 1);
        const auto row = e.ledger->get_compensation_order("intent-ord-closure-c20261208-ord-closure");
        REQUIRE(row);
        CHECK(row->wait_code == "market_closed");
        CHECK(row->target_et_date == std::optional<std::string>("2026-12-09"));
        CHECK(row->intent_days_used == 0);
        CHECK(e.ledger->get_order_by_id("ord-closure")->intent_closure_rolled.has_value());
        CHECK(engine::sync_intent_orders(*e.ctx).empty());  // never twice
    }

    TEST_CASE("session close-out expires working manual ROD orders and rolls the intent (except a user-cancelled one)") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 13), false);
        e.set_cash(money("10000000"));
        e.mock->limits = {px("900"), px("1100")};
        set_quote(e, "2330", "1000");
        engine::ManualOrderRequest r;
        r.symbol = "2330";
        r.action = Action::Buy;
        r.quantity = Shares::of(1000);
        r.limit_price = px("950");
        r.tif = storage::TifType::Rod;
        engine::place_spot_order(*e.ctx, *e.gw, r);
        engine::place_spot_order(*e.ctx, *e.gw, r);
        REQUIRE(e.mock->place_calls == 2);
        const auto open = e.ledger->list_open_orders();
        REQUIRE(open.size() == 2);
        engine::cancel_order_by_id(*e.ctx, open[1].id);  // the user ends the second intent
        for (const auto& o : open) e.mock->set_status(o.broker_order_id, broker::TradeStatus::Submitted, 1000, 0, std::nullopt, "2330");
        e.clock.set_utc_ms(tpe("2026-12-08", 13, 33));
        engine::sync_broker_orders(*e.ctx, true);
        CHECK(e.ledger->get_order_by_id(open[0].id)->status == OrderStatus::Expired);
        CHECK(e.ledger->get_order_by_id(open[1].id)->status == OrderStatus::Expired);
        const auto queued = e.ledger->list_compensation_orders(std::string("queued"));
        REQUIRE(queued.size() == 1);
        CHECK(queued.front().id == "intent-" + open[0].id + "-d1");
        CHECK(queued.front().target_et_date == std::optional<std::string>("2026-12-09"));
        CHECK(e.saw("order_expired"));
        CHECK(wording_violations(event_texts(e.events), core::Market::TW).empty());
    }
}

TEST_SUITE("m4b.comp") {
    TEST_CASE("create -> execute through the gateway -> finalize executed (paper US)") {
        Env e(core::BrokerType::Paper, ny("2026-12-07", 11), true);
        e.md->set_override("SMH", px("99"));
        e.set_cash(money("10000"));
        engine::CompRequest r;
        r.symbol = "SMH";
        r.quantity = Shares::of(10);
        r.limit_price = px("100");
        const auto c = engine::enqueue_compensation(*e.ctx, r);
        CHECK(c.status == CompStatus::Queued);
        CHECK(c.intent_max_days == 30);
        CHECK(c.max_buy_limit_price == std::optional<Px>(px("100")));
        CHECK(e.saw("compensation_queued"));
        CHECK(engine::queue_summary(*e.ctx)["queued"] == 1);
        const auto evs = engine::process_compensation_queue(*e.ctx, *e.gw);
        CHECK(has_event(evs, "compensation_executed"));
        const auto done = *e.ledger->get_compensation_order(c.id);
        CHECK(done.status == CompStatus::Executed);
        CHECK(e.ledger->get_manual_position("SMH")->shares == Shares::of(10));
        const auto linked = engine::orders_for_comp(*e.ctx, c.id);
        REQUIRE(linked.size() == 1);
        CHECK(linked.front().idempotency_key == std::optional<std::string>("comp:" + c.id));
        CHECK(linked.front().fill_price == std::optional<Px>(px("99")));
        // a re-run never re-sends an executed row
        engine::process_compensation_queue(*e.ctx, *e.gw);
        CHECK(engine::orders_for_comp(*e.ctx, c.id).size() == 1);
        CHECK(wording_violations(event_texts(e.events), core::Market::US).empty());
    }

    TEST_CASE("TW split partially sent: executed + ONE `-rem` remainder row in the same transaction") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
        e.set_cash(money("10000000"));
        e.mock->limits = {px("900"), px("1100")};
        set_quote(e, "2330", "1000");
        engine::CompRequest r;
        r.symbol = "2330";
        r.quantity = Shares::of(1500);
        r.limit_price = px("1000");
        const auto c = engine::enqueue_compensation(*e.ctx, r);
        e.mock->results.push_back(result(broker::OrderOutcome::Submitted, "TW-1"));
        e.mock->results.push_back(result(broker::OrderOutcome::Rejected, "", "零股價格超出漲跌停限制"));
        const auto evs = engine::process_compensation_queue(*e.ctx, *e.gw);
        REQUIRE(e.mock->placed.size() == 2);
        CHECK(e.mock->placed[0].quantity == Shares::of(1000));
        CHECK(e.mock->placed[1].quantity == Shares::of(500));
        CHECK(e.mock->placed[0].limit_or_zero() == px("1000"));  // the gap rests AT the user's cap
        CHECK(e.ledger->get_compensation_order(c.id)->status == CompStatus::Executed);
        const auto rem = e.ledger->get_compensation_order(c.id + "-rem");
        REQUIRE(rem);
        CHECK(rem->status == CompStatus::Queued);
        CHECK(rem->quantity == Shares::of(500));
        CHECK(has_event(evs, "compensation_partial_shortfall"));
        CHECK(wording_violations(event_texts(e.events), core::Market::TW).empty());
    }

    TEST_CASE("an existing unclear order fails the row (never re-sent); a temporary rejection re-queues; a stuck row recovers") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
        e.set_cash(money("10000000"));
        e.mock->limits = {px("900"), px("1100")};
        set_quote(e, "2330", "1000");
        intent_row(e, "comp-unk", "2026-12-08", 0);
        auto o = manual_order(e, "ord-unk", 1000, OrderStatus::Unknown, std::string("comp-unk"));
        (void)o;
        engine::process_compensation_queue(*e.ctx, *e.gw);
        CHECK(e.ledger->get_compensation_order("comp-unk")->status == CompStatus::Failed);
        CHECK(e.notified_type("compensation_failed"));
        CHECK(e.mock->place_calls == 0);
        // temporary broker rejection (maintenance): the intent stays queued with a retry time, the row is detached
        intent_row(e, "comp-tmp", "2026-12-08", 0);
        e.mock->results.push_back(result(broker::OrderOutcome::Rejected, "", "系統維護中，暫停受理", broker::BrokerErrorCode::SystemMaintenance));
        engine::process_compensation_queue(*e.ctx, *e.gw);
        const auto tmp = *e.ledger->get_compensation_order("comp-tmp");
        CHECK(tmp.status == CompStatus::Queued);
        CHECK(tmp.retry_count == 1);
        CHECK(tmp.next_retry_at.has_value());
        bool detached = false;
        for (const auto& ord : e.ledger->list_orders(20)) {
            if (ord.idempotency_key && ord.idempotency_key->rfind("rej1:comp:comp-tmp", 0) == 0) detached = !ord.comp_id.has_value();
        }
        CHECK(detached);
        // an interrupted run left `processing` without any order: repaired to queued, never sent
        auto stuck = intent_row(e, "comp-stuck", "2026-12-08", 0, CompStatus::Processing);
        (void)stuck;
        const auto rec = engine::recover_stuck_processing(*e.ctx);
        CHECK(has_event(rec, "compensation_recovered"));
        CHECK(e.ledger->get_compensation_order("comp-stuck")->status == CompStatus::Queued);
        // the user may cancel a queued intent
        CHECK(engine::cancel_queued_compensation(*e.ctx, "comp-stuck").status == CompStatus::CancelledUser);
    }

    TEST_CASE("intent views derive the lifecycle state") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 14), false);
        intent_row(e, "comp-a", "2026-12-09", 1);
        intent_row(e, "comp-b", "2026-12-08", 30, CompStatus::ExpiredUnfilled);
        const auto views = engine::list_intents(*e.ctx);
        REQUIRE(views.size() == 2);
        for (const auto& v : views) {
            if (v.intent_id == "comp-a") CHECK(v.state == engine::IntentState::Pending);
            if (v.intent_id == "comp-b") CHECK(v.state == engine::IntentState::Expired);
            CHECK(v.to_json()["max_days"] == 30);
        }
    }

    TEST_CASE("off-hours US Shioaji BUY MKT queues BestOpen, executes as marketable LMT, and rejects direct in-session BUY MKT") {
        // US after-hours (17:00 NY)
        Env e(core::BrokerType::ShioajiLive, ny("2026-12-08", 17), false);
        e.set_cash(money("5000"));
        e.mock->live_balance_check = true;
        e.mock->balance = broker::BrokerAccountBalance{};
        e.mock->balance->currency = "USD";
        e.mock->balance->available_cash = money("5000");
        e.mock->balance->total_cash = money("5000");
        e.mock->balance->settlement_verified = true;
        set_quote(e, "NVDA", "120", false);

        engine::ManualOrderRequest req;
        req.symbol = "NVDA";
        req.action = Action::Buy;
        req.quantity = Shares::of(10);
        req.order_type = storage::OrderKind::Mkt;
        req.tif = storage::TifType::Day;
        req.idempotency_key = "cpp-us-offhours-mkt-1";
        const auto qres = engine::place_spot_order(*e.ctx, *e.gw, req);
        CHECK(qres["queued"] == true);
        CHECK(qres["compensation"]["cap_mode"] == "best_open");
        CHECK(qres["compensation"]["order_type"] == "MKT");

        // Next morning RTH open (10:00 NY) with +6% gap (127.20): executes as marketable LMT (never raw BUY MKT!)
        e.clock.set_utc_ms(ny("2026-12-09", 10));
        set_quote(e, "NVDA", "127.20", true);
        engine::process_compensation_queue(*e.ctx, *e.gw);
        REQUIRE(e.mock->placed.size() == 1);
        CHECK(e.mock->placed[0].action == Action::Buy);
        CHECK(e.mock->placed[0].order_type == core::OrderType::Lmt);
        REQUIRE(e.mock->placed[0].limit_price.has_value());
        CHECK(e.mock->placed[0].limit_price->px() == px("127.52"));
        CHECK(wording_violations(event_texts(e.events), core::Market::US).empty());

        // Direct in-session US Shioaji BUY MKT MUST still be rejected!
        req.idempotency_key = "cpp-us-rth-mkt-reject";
        CHECK_THROWS_AS(engine::place_spot_order(*e.ctx, *e.gw, req), engine::EngineError);
    }

    TEST_CASE("off-hours TW pre-open MKT waits for 09:00, uses L1 ask1, trims BUY qty on gap-up, reprices safely, and rolls EOD as BestOpen") {
        // TW pre-open 08:40 Taipei
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 8, 40), false);
        e.set_cash(money("105000"));
        e.mock->live_balance_check = true;
        e.mock->balance = broker::BrokerAccountBalance{};
        e.mock->balance->currency = "TWD";
        e.mock->balance->available_cash = money("105000");
        e.mock->balance->total_cash = money("105000");
        e.mock->balance->settlement_verified = true;
        e.mock->limits = {px("90"), px("110")};
        e.mock->refs["2317"] = px("100");
        set_quote(e, "2317", "100", false);

        engine::ManualOrderRequest req;
        req.symbol = "2317";
        req.action = Action::Buy;
        req.quantity = Shares::of(1000);
        req.order_type = storage::OrderKind::Mkt;
        req.tif = storage::TifType::Rod;  // this test expects a resting odd-lot after a cash trim
        req.idempotency_key = "cpp-tw-preopen-mkt-1";
        const auto qres = engine::place_spot_order(*e.ctx, *e.gw, req);
        CHECK(qres["queued"] == true);
        CHECK(qres["wait_code"] == "preopen_wait");
        CHECK(qres["compensation"]["cap_mode"] == "best_open");
        const std::string cid = qres["compensation"]["id"].get<std::string>();

        // Pre-open pass does NOT submit MKT before 09:00
        engine::process_compensation_queue(*e.ctx, *e.gw);
        CHECK(e.mock->placed.empty());

        // 09:05 RTH open at 107.0 with fresh L1 ask1 = 108.0 -> trims qty safely below 1,000 to fit NT$105,000!
        e.clock.set_utc_ms(tpe("2026-12-08", 9, 5));
        set_quote(e, "2317", "107", true);
        e.mock->best_bid_asks["2317"] = broker::BestBidAsk{px("106.5"), px("108"), std::int64_t{2000}};
        engine::process_compensation_queue(*e.ctx, *e.gw);
        REQUIRE(e.mock->placed.size() == 1);
        CHECK(e.mock->placed[0].order_type == core::OrderType::Lmt);
        CHECK(e.mock->placed[0].tif == storage::TifType::Rod);
        CHECK(e.mock->placed[0].quantity.count() > 0);
        CHECK(e.mock->placed[0].quantity.count() < 1000);
        CHECK(e.mock->placed[0].limit_price->px() == px("108"));

        // Reprice loop: advance 60s past 30s cooldown, move market up to 109.0 (ask1=109.5) -> async cancel first
        const auto ord0 = e.ledger->list_orders(10).front();
        CHECK(ord0.mkt_reprice_anchor_price == std::optional<Px>(px("107")));
        e.clock.set_utc_ms(tpe("2026-12-08", 9, 6));
        set_quote(e, "2317", "109", true);
        e.mock->best_bid_asks["2317"] = broker::BestBidAsk{px("108.5"), px("109.5"), std::int64_t{1000}};
        e.mock->set_status(ord0.broker_order_id, broker::TradeStatus::Submitted, ord0.quantity.count(), 0, std::nullopt, "2317", Action::Buy);
        (void)engine::drive_open_mkt_reprices(*e.ctx, *e.gw);
        CHECK(e.mock->placed.size() == 1);  // Async cancel not yet confirmed -> 0 replacement!
        auto o_pend = *e.ledger->get_order_by_id(ord0.id);
        CHECK(o_pend.status == OrderStatus::CancelPending);
        CHECK(o_pend.mkt_reprice_requested);

        // Broker confirms cancel with partial fill of 200 shares -> Phase A submits replacement for remainder only!
        e.mock->set_status(ord0.broker_order_id, broker::TradeStatus::Cancelled, ord0.quantity.count(), 200, px("108"), "2317", Action::Buy);
        (void)engine::sync_broker_orders(*e.ctx, true);
        const auto rp_evs = engine::drive_open_mkt_reprices(*e.ctx, *e.gw);
        CHECK(has_event(rp_evs, "open_mkt_repriced"));
        REQUIRE(e.mock->placed.size() == 2);
        CHECK(e.mock->placed[1].quantity.count() <= ord0.quantity.count() - 200);
        // Running again is strictly idempotent (zero duplicate order!)
        (void)engine::drive_open_mkt_reprices(*e.ctx, *e.gw);
        CHECK(e.mock->placed.size() == 2);

        // EOD rollover preserves order_type=MKT and cap_mode=BestOpen
        auto rp_ord = e.ledger->list_orders(10).front();
        rp_ord.status = OrderStatus::Expired;
        rp_ord.submitted_et_date = "2026-12-08";
        rp_ord.effective_et_date = "2026-12-08";
        e.ledger->save_order(rp_ord);
        const auto roll_ev = engine::on_order_session_expired(*e.ctx, rp_ord);
        REQUIRE(roll_ev);
        const auto rolled = *e.ledger->get_compensation_order(cid + "-d1");
        CHECK(rolled.order_type == storage::OrderKind::Mkt);
        CHECK(rolled.cap_mode == storage::CapMode::BestOpen);
        CHECK_FALSE(rolled.max_buy_limit_price.has_value());
        CHECK(wording_violations(event_texts(e.events), core::Market::TW).empty());
    }

    TEST_CASE("Audit P1-1: Phase B with two BestOpen orders never overwrites fills booked during earlier cancel sync") {
        Env e(core::BrokerType::ShioajiLive, ny("2026-12-08", 17), false);
        e.set_cash(money("20000"));
        e.mock->live_balance_check = true;
        e.mock->balance = broker::BrokerAccountBalance{};
        e.mock->balance->currency = "USD";
        e.mock->balance->available_cash = money("20000");
        e.mock->balance->total_cash = money("20000");
        e.mock->balance->settlement_verified = true;
        set_quote(e, "MSFT", "100", false);
        set_quote(e, "AAPL", "200", false);

        engine::ManualOrderRequest r1;
        r1.symbol = "MSFT";
        r1.action = Action::Buy;
        r1.quantity = Shares::of(10);
        r1.order_type = storage::OrderKind::Mkt;
        r1.tif = storage::TifType::Day;
        r1.idempotency_key = "p1-1-msft";
        REQUIRE(engine::place_spot_order(*e.ctx, *e.gw, r1)["queued"] == true);

        engine::ManualOrderRequest r2 = r1;
        r2.symbol = "AAPL";
        r2.idempotency_key = "p1-1-aapl";
        REQUIRE(engine::place_spot_order(*e.ctx, *e.gw, r2)["queued"] == true);

        e.clock.set_utc_ms(ny("2026-12-09", 10, 0));
        set_quote(e, "MSFT", "100", true);
        set_quote(e, "AAPL", "200", true);
        engine::process_compensation_queue(*e.ctx, *e.gw);
        REQUIRE(e.mock->placed.size() == 2);

        const auto orders = e.ledger->list_open_orders();
        REQUIRE(orders.size() == 2);
        const auto ord_a = orders[0].symbol == "MSFT" ? orders[0] : orders[1];
        const auto ord_b = orders[0].symbol == "AAPL" ? orders[0] : orders[1];

        // Advance past 30s cooldown, move both prices up, and mark ord_b partially filled at broker so ord_a's
        // cancel sync books ord_b's 4-share fill BEFORE iteration 2 touches ord_b!
        e.clock.set_utc_ms(ny("2026-12-09", 10, 2));
        set_quote(e, "MSFT", "101", true);
        set_quote(e, "AAPL", "202", true);
        e.mock->set_status(ord_a.broker_order_id, broker::TradeStatus::Submitted, 10, 0, std::nullopt, "MSFT", Action::Buy);
        e.mock->set_status(ord_b.broker_order_id, broker::TradeStatus::PartiallyFilled, 10, 4, px("199.90"), "AAPL", Action::Buy);

        (void)engine::drive_open_mkt_reprices(*e.ctx, *e.gw);
        const auto fresh_b = *e.ledger->get_order_by_id(ord_b.id);
        CHECK(fresh_b.filled_quantity == Shares::of(4));
        const auto pos_b = e.ledger->get_manual_position("AAPL");
        REQUIRE(pos_b.has_value());
        CHECK(pos_b->shares == Shares::of(4));

        // Full-fill race during cancel: if broker fills ord_b completely while cancel runs, 0 replacement is sent!
        const std::size_t placed_before = e.mock->placed.size();
        e.mock->set_status(ord_b.broker_order_id, broker::TradeStatus::Filled, 10, 10, px("199.95"), "AAPL", Action::Buy);
        (void)engine::sync_broker_orders(*e.ctx, true);
        (void)engine::drive_open_mkt_reprices(*e.ctx, *e.gw);
        CHECK(e.mock->placed.size() == placed_before);
        CHECK(e.ledger->get_order_by_id(ord_b.id)->status == OrderStatus::Filled);
    }

    TEST_CASE("Audit P1-2 & P2: cancelled-awaiting-replacement stopped by user cancel / kill / next-day rollover and in-session queue_for_open US BUY MKT rejected") {
        Env e(core::BrokerType::ShioajiLive, ny("2026-12-08", 17), false);
        e.set_cash(money("20000"));
        e.mock->live_balance_check = true;
        e.mock->balance = broker::BrokerAccountBalance{};
        e.mock->balance->currency = "USD";
        e.mock->balance->available_cash = money("20000");
        e.mock->balance->total_cash = money("20000");
        e.mock->balance->settlement_verified = true;
        set_quote(e, "NVDA", "100", false);

        engine::ManualOrderRequest req;
        req.symbol = "NVDA";
        req.action = Action::Buy;
        req.quantity = Shares::of(10);
        req.order_type = storage::OrderKind::Mkt;
        req.tif = storage::TifType::Day;
        req.idempotency_key = "p1-2-nvda";
        const auto qres = engine::place_spot_order(*e.ctx, *e.gw, req);
        const std::string cid = qres["compensation"]["id"].get<std::string>();

        e.clock.set_utc_ms(ny("2026-12-09", 10, 0));
        set_quote(e, "NVDA", "100", true);
        engine::process_compensation_queue(*e.ctx, *e.gw);
        REQUIRE(e.mock->placed.size() == 1);

        // P2: in-session US Shioaji BUY MKT MUST be rejected even with queue_for_open = true!
        engine::ManualOrderRequest qfo = req;
        qfo.queue_for_open = true;
        qfo.idempotency_key = "p2-us-qfo-reject";
        CHECK_THROWS_AS(engine::place_spot_order(*e.ctx, *e.gw, qfo), engine::EngineError);

        // P1-2 Case A: user cancel stops cancelled-awaiting-replacement order
        auto o = e.ledger->list_orders(10).front();
        o.status = OrderStatus::Cancelled;
        o.mkt_reprice_requested = true;
        o.mkt_reprice_done = false;
        e.ledger->save_order(o);
        const auto cres = engine::cancel_order_by_id(*e.ctx, o.id, "stop reprice");
        CHECK(cres["ok"] == true);
        CHECK(cres["cancelled_confirmed"] == true);
        auto after_c = *e.ledger->get_order_by_id(o.id);
        CHECK(after_c.user_cancel_requested);
        CHECK_FALSE(after_c.mkt_reprice_requested);
        CHECK(after_c.mkt_reprice_done);
        (void)engine::drive_open_mkt_reprices(*e.ctx, *e.gw);
        CHECK(e.mock->placed.size() == 1);

        // P1-2 Case B: kill sweep disarms cancelled-awaiting-replacement order
        after_c.user_cancel_requested = false;
        after_c.mkt_reprice_requested = true;
        after_c.mkt_reprice_done = false;
        e.ledger->save_order(after_c);
        (void)engine::emergency_cancel_all_open_orders(*e.ctx, "kill sweep");
        auto after_k = *e.ledger->get_order_by_id(o.id);
        CHECK(after_k.user_cancel_requested);
        CHECK_FALSE(after_k.mkt_reprice_requested);
        CHECK(after_k.mkt_reprice_done);
        (void)engine::drive_open_mkt_reprices(*e.ctx, *e.gw);
        CHECK(e.mock->placed.size() == 1);

        // P1-2 Case C: trading-day bound — Phase A next day hands remainder to on_order_session_expired
        after_k.user_cancel_requested = false;
        after_k.mkt_reprice_requested = true;
        after_k.mkt_reprice_done = false;
        after_k.submitted_et_date = "2026-12-09";
        after_k.effective_et_date = "2026-12-09";
        e.ledger->save_order(after_k);
        e.clock.set_utc_ms(ny("2026-12-10", 10, 0));
        set_quote(e, "NVDA", "101", true);
        const auto next_evs = engine::drive_open_mkt_reprices(*e.ctx, *e.gw);
        CHECK(e.mock->placed.size() == 1);  // zero silent direct send!
        CHECK(has_event(next_evs, "manual_intent_rolled"));
        const auto rolled = e.ledger->get_compensation_order(cid + "-d1");
        REQUIRE(rolled.has_value());
        CHECK(rolled->status == core::CompStatus::Queued);
        CHECK(rolled->cap_mode == storage::CapMode::BestOpen);
    }
}
