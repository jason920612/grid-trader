// M5-Fix group ORDERS regressions (P1-C P2-11 + the ETF queue guard: broker-app cancel roll guard, kill-sweep isolation).
#include "m5fix_orders_support.hpp"

// >>> M5-Fix P1-C
namespace m5fix_p1c {
using namespace m5fix_orders;
TEST_CASE("M5-Fix P1-C: a broker-app cancel made while GridTrader was offline never auto-rolls into a next-day BUY") {
    Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 9, 5), false);
    const auto o = place_intent_buy(e);  // manual LMT ROD BUY submitted at 09:05
    REQUIRE(e.mock->place_calls == 1);
    CHECK(seen_stamp(e, o.id).has_value());  // alive at submission
    SUBCASE("last seen working 09:30, offline until 18:00: the intent ends with an alert, never -d1") {
        broker_sync_at(e, o, broker::TradeStatus::Submitted, tpe("2026-12-08", 9, 30));
        CHECK(seen_stamp(e, o.id) == std::optional<std::string>(core::format_iso_utc(tpe("2026-12-08", 9, 30))));
        // the user cancels in the broker app at ~10:00 while GridTrader is down; it is back at 18:00
        broker_sync_at(e, o, broker::TradeStatus::Cancelled, tpe("2026-12-08", 18));
        const auto row = *e.ledger->get_order_by_id(o.id);
        CHECK(row.status == core::OrderStatus::Cancelled);
        CHECK(row.user_cancel_requested);  // the intent is over for every later path as well
        CHECK(row.note.find(kUnprovenNeedle) != std::string::npos);
        CHECK_FALSE(day1_row(e, o).has_value());
        CHECK(e.ledger->list_compensation_orders(std::string("queued")).empty());
        CHECK_FALSE(e.saw("manual_intent_rolled"));
        CHECK(notified_with(e, "order_cancelled", kUnprovenNeedle));  // pushed to Telegram, not only the UI
        CHECK_FALSE(seen_stamp(e, o.id).has_value());                 // swept with its terminal order
        CHECK(engine::sync_intent_orders(*e.ctx).empty());
        e.clock.set_utc_ms(tpe("2026-12-09", 8, 30));  // next trading day 08:30: no BUY goes out
        (void)engine::process_compensation_queue(*e.ctx, *e.gw);
        CHECK(e.mock->place_calls == 1);
    }
    SUBCASE("still seen working at 13:29:30 (within 60 s of the 13:30 close): the 18:00 cancel rolls into -d1") {
        broker_sync_at(e, o, broker::TradeStatus::Submitted, tpe("2026-12-08", 13, 29) + 30'000);
        broker_sync_at(e, o, broker::TradeStatus::Cancelled, tpe("2026-12-08", 18));
        const auto d1 = day1_row(e, o);
        REQUIRE(d1.has_value());
        CHECK(d1->status == core::CompStatus::Queued);
        CHECK(d1->quantity == Shares::of(1000));
        CHECK(d1->target_et_date == std::optional<std::string>("2026-12-09"));
        CHECK(e.saw("manual_intent_rolled"));
        CHECK_FALSE(e.ledger->get_order_by_id(o.id)->user_cancel_requested);
        CHECK_FALSE(notified_with(e, "order_cancelled", kUnprovenNeedle));
        CHECK_FALSE(seen_stamp(e, o.id).has_value());
    }
    CHECK(wording_violations(event_texts(e.events), core::Market::TW).empty());
}
}  // namespace m5fix_p1c
// <<< M5-Fix P1-C

namespace m5fix_p1c_more {
using namespace m5fix_orders;

TEST_CASE("M5-Fix P1-C: a US order is judged against its own close - an NYSE early close is 13:00 New York") {
    Env e(core::BrokerType::ShioajiLive, ny("2026-12-24", 10), false);
    auto o = working_order(e, "ord-us-eve", ny("2026-12-24", 9, 45));
    o.symbol = "SMH";
    o.tif = storage::TifType::Day;
    o.quantity = Shares::of(10);
    o.limit_price = px("95");
    o.submitted_et_date = "2026-12-24";
    e.ledger->save_order(o);
    SUBCASE("seen working at 12:59:30 (16:00 would make it 3 h stale): the cancel at 18:00 rolls to the next session") {
        broker_sync_at(e, o, broker::TradeStatus::Submitted, ny("2026-12-24", 12, 59) + 30'000);
        broker_sync_at(e, o, broker::TradeStatus::Cancelled, ny("2026-12-24", 18));
        const auto d1 = day1_row(e, o);
        REQUIRE(d1.has_value());
        CHECK(d1->target_et_date == std::optional<std::string>("2026-12-28"));
        CHECK_FALSE(notified_with(e, "order_cancelled", kUnprovenNeedle));
    }
    SUBCASE("last seen 12:58: the intent ends with the alert") {
        broker_sync_at(e, o, broker::TradeStatus::Submitted, ny("2026-12-24", 12, 58));
        broker_sync_at(e, o, broker::TradeStatus::Cancelled, ny("2026-12-24", 18));
        CHECK_FALSE(day1_row(e, o).has_value());
        CHECK(notified_with(e, "order_cancelled", kUnprovenNeedle));
        CHECK(e.ledger->get_order_by_id(o.id)->user_cancel_requested);
    }
    CHECK(wording_violations(event_texts(e.events), core::Market::US).empty());
}

TEST_CASE("M5-Fix P1-C: a partly filled order whose remainder the broker reports cancelled after the close needs the same proof") {
    Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 9, 5), false);
    const auto o = place_intent_buy(e);
    SUBCASE("last seen 09:30: the 400 filled are booked, the 600 remainder is NOT rolled") {
        broker_sync_at(e, o, broker::TradeStatus::Submitted, tpe("2026-12-08", 9, 30));
        broker_sync_at(e, o, broker::TradeStatus::Cancelled, tpe("2026-12-08", 18), 400);
        const auto row = *e.ledger->get_order_by_id(o.id);
        CHECK(row.filled_quantity == Shares::of(400));
        CHECK(row.status == core::OrderStatus::Cancelled);
        CHECK(row.user_cancel_requested);
        CHECK_FALSE(day1_row(e, o).has_value());  // pre-fix: the 600 remainder was re-queued for 08:30
        CHECK(notified_with(e, "order_cancelled", kUnprovenNeedle));
    }
    SUBCASE("seen working at 13:29:30: the 600 remainder rolls") {
        broker_sync_at(e, o, broker::TradeStatus::Submitted, tpe("2026-12-08", 13, 29) + 30'000);
        broker_sync_at(e, o, broker::TradeStatus::Cancelled, tpe("2026-12-08", 18), 400);  // fill + cancel in one report
        CHECK(e.ledger->get_order_by_id(o.id)->filled_quantity == Shares::of(400));
        const auto d1 = day1_row(e, o);
        REQUIRE(d1.has_value());
        CHECK(d1->quantity == Shares::of(600));
        CHECK_FALSE(notified_with(e, "order_cancelled", kUnprovenNeedle));
    }
    CHECK(wording_violations(event_texts(e.events), core::Market::TW).empty());
}

TEST_CASE("M5-Fix P1-C: rule (a) / (b) boundaries - offset-less, garbled or early times never prove the order alive") {
    Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 18), false);
    const auto o = working_order(e, "ord-rule", tpe("2026-12-08", 9, 1));  // TW close 13:30 Taipei = 05:30 UTC
    CHECK(engine::intent_seen_tracked(*e.ctx, o));
    CHECK(engine::intent_alive_at_close(*e.ctx, o, std::string("2026-12-08T05:29:30+00:00")));
    CHECK(engine::intent_alive_at_close(*e.ctx, o, std::string("2026-12-08T13:29:00+08:00")));  // exactly close - 60 s
    CHECK_FALSE(engine::intent_alive_at_close(*e.ctx, o, std::string("2026-12-08T05:28:59+00:00")));
    CHECK_FALSE(engine::intent_alive_at_close(*e.ctx, o, std::string("2026-12-08T13:29:30")));  // naive wire time
    CHECK_FALSE(engine::intent_alive_at_close(*e.ctx, o, std::string("not a time")));
    CHECK_FALSE(engine::intent_alive_at_close(*e.ctx, o, std::nullopt));  // no stamp at all
    const std::string key = std::string(engine::kIntentSeenWorkingPrefix) + o.id;
    e.ledger->set_kv(key, "garbled", e.ctx->now_iso());
    CHECK_FALSE(engine::intent_alive_at_close(*e.ctx, o, std::nullopt));
    e.ledger->set_kv(key, core::format_iso_utc(tpe("2026-12-08", 13, 29)), e.ctx->now_iso());
    CHECK(engine::intent_alive_at_close(*e.ctx, o, std::nullopt));
    auto user = o;  // a GridTrader cancel already ended the intent: never tracked
    user.user_cancel_requested = true;
    CHECK_FALSE(engine::intent_seen_tracked(*e.ctx, user));
    Env p(core::BrokerType::PaperTw, tpe("2026-12-08", 10), true);  // the paper broker expires its own orders
    CHECK_FALSE(engine::intent_seen_tracked(*p.ctx, o));
}

TEST_CASE("M5-Fix P1-C: the M4-Fix-1 P1-7 natural expiry still rolls once on arrival when the order was alive at the close") {
    Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 14, 30), false);
    const auto o = working_order(e, "ord-closecxl", tpe("2026-12-08", 9));
    e.ledger->set_kv(std::string(engine::kIntentSeenWorkingPrefix) + o.id, core::format_iso_utc(tpe("2026-12-08", 13, 29)),
                     e.ctx->now_iso());  // the proposed test_m4_audit_fix1.cpp patch line
    broker::BrokerTradeStatus t;
    t.broker_order_id = o.broker_order_id;
    t.symbol = o.symbol;
    t.action = o.action;
    t.has_action = true;
    t.trade_date_ymd = "2026-12-08";
    t.status = broker::TradeStatus::Cancelled;
    t.order_qty = o.quantity;
    const auto ev = engine::process_single_order_update(*e.ctx, t);
    REQUIRE(ev);
    CHECK(ev->payload.contains("intent_rolled"));
    const auto q = e.ledger->list_compensation_orders(std::string("queued"));
    REQUIRE(q.size() == 1);
    CHECK(q[0].id == "intent-ord-closecxl-d1");
    CHECK(engine::sync_intent_orders(*e.ctx).empty());  // never twice
}

TEST_CASE("M5-Fix P1-C: the periodic sync sweeps stamps of terminal, missing and untracked orders - none leaks") {
    Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 9, 5), false);
    const auto o = place_intent_buy(e);
    const std::string prefix(engine::kIntentSeenWorkingPrefix);
    e.ledger->set_kv(prefix + "ord-gone", core::format_iso_utc(tpe("2026-12-08", 9)), e.ctx->now_iso());
    const auto bot_leg = working_order(e, "ord-tranche", tpe("2026-12-08", 9, 1), core::Action::Buy, std::string("bot-x"),
                                       storage::LegType::Tranche);
    e.ledger->set_kv(prefix + bot_leg.id, core::format_iso_utc(tpe("2026-12-08", 9)), e.ctx->now_iso());
    broker_sync_at(e, o, broker::TradeStatus::Submitted, tpe("2026-12-08", 9, 30));
    CHECK(e.ledger->list_kv_prefix(prefix).size() == 1);  // only the working intent order keeps its stamp
    CHECK(seen_stamp(e, o.id).has_value());
    CHECK_FALSE(seen_stamp(e, bot_leg.id).has_value());  // a bot tranche is never an intent (nothing to roll)
    broker_sync_at(e, o, broker::TradeStatus::Filled, tpe("2026-12-08", 10), 1000);
    CHECK(e.ledger->get_order_by_id(o.id)->status == core::OrderStatus::Filled);
    CHECK(e.ledger->list_kv_prefix(prefix).empty());
}
}  // namespace m5fix_p1c_more

namespace m5fix_p2_11 {
using namespace m5fix_orders;
using core::OrderStatus;

constexpr const char* kDirect = "已直接向券商送出撤單";

TEST_CASE("M5-Fix P2-11: a kill-sweep order whose ledger write fails is still cancelled straight at the broker") {
    Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
    const auto a = working_order(e, "ord-k1", tpe("2026-12-08", 9, 1));
    const auto b = working_order(e, "ord-k2", tpe("2026-12-08", 9, 2));
    const auto bad = working_order(e, "ord-k3-bad", tpe("2026-12-08", 9, 3));  // swept last
    fail_order_writes(e, bad.id);
    engine::Json p;
    CHECK_NOTHROW(p = engine::engage_kill_switch(*e.ctx, "測試急停"));
    const engine::Json& sweep = p["sweep"];
    CHECK(e.mock->cancel_calls == 3);  // pre-fix: 2 - the order whose CancelPending write failed was never cancelled
    CHECK(e.mock->last_cancel_id == bad.broker_order_id);
    CHECK(sweep["failed"] == 1);  // reported: no CancelPending was recorded, so no background retry exists for it
    CHECK(sweep["cancelled"].get<std::int64_t>() + sweep["cancel_pending"].get<std::int64_t>() == 2);
    const std::string err = failed_error_of(sweep, bad.broker_order_id);
    CHECK(err.find(kDirect) != std::string::npos);
    CHECK(err.find("永豐大戶投 App") != std::string::npos);
    CHECK(e.ledger->get_order_by_id(a.id)->status == OrderStatus::CancelPending);
    CHECK(e.ledger->get_order_by_id(b.id)->status == OrderStatus::CancelPending);
    CHECK(e.ledger->get_order_by_id(bad.id)->status == OrderStatus::Submitted);  // rolled back, nothing half-written
    CHECK(e.notified_type("kill_switch_engaged"));
}

TEST_CASE("M5-Fix P2-11: a locked ledger never loses the kill cancels; after the first busy write the rest skip it") {
    Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
    const auto a = working_order(e, "ord-l1", tpe("2026-12-08", 9, 1));
    const auto b = working_order(e, "ord-l2", tpe("2026-12-08", 9, 2));
    QuickLedger q(e);
    e.ledger->db().exec("BEGIN IMMEDIATE");  // another writer holds the ledger
    const auto t0 = SteadyClock::now();
    engine::Json sweep;
    CHECK_NOTHROW(sweep = engine::emergency_cancel_all_open_orders(*e.ctx, "測試急停"));
    const std::int64_t took_us = micros_since(t0);
    e.ledger->db().exec("ROLLBACK");
    CHECK(e.mock->cancel_calls == 2);  // pre-fix: 0 - "SQLite is locked" sent no cancel at all
    CHECK(e.mock->last_cancel_id == b.broker_order_id);
    CHECK(sweep["failed"] == 2);
    CHECK(failed_error_of(sweep, a.broker_order_id).find(kDirect) != std::string::npos);
    CHECK(failed_error_of(sweep, b.broker_order_id).find(kDirect) != std::string::npos);
    CHECK(e.mock->sync_calls == 1);  // only the first order waited on the lock; the second went straight to the broker
    CHECK(took_us < 5'000'000);
    CHECK(q.db.get_order_by_id(a.id)->status == OrderStatus::Submitted);
}

TEST_CASE("M5-Fix P2-11: an unreadable order listing never aborts the kill: open orders are still cancelled and the gap reported") {
    Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
    const auto a = working_order(e, "ord-m1", tpe("2026-12-08", 9, 1));
    e.ledger->db().exec("INSERT INTO orders(id, broker_order_id, bot_id, comp_id, symbol, status, notional_usd, data, created_at) VALUES "
                        "('ord-corrupt', 'B-ord-corrupt', NULL, NULL, '2330', 'needs_review', 0, '{not json', '2026-12-08T01:00:00+00:00')");
    engine::Json p;
    CHECK_NOTHROW(p = engine::engage_kill_switch(*e.ctx, "測試急停"));  // pre-fix: threw, no sweep, no kill alert
    CHECK(e.notified_type("kill_switch_engaged"));
    CHECK(e.mock->cancel_calls == 1);
    CHECK(e.mock->last_cancel_id == a.broker_order_id);
    // D06-P1-6: row-isolated safe scan cancels healthy open orders AND reports the exact corrupt order_id
    CHECK(failed_error_of(p["sweep"], "ord-corrupt").find("損毀") != std::string::npos);
    CHECK(p["sweep"]["failed"].get<std::int64_t>() >= 1);
}

TEST_CASE("M5-Fix P2-11: pausing a bot / halting its buys isolates every order: one throwing cancel never stops the others") {
    Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
    const auto bot = holding_bot(e, "2330", 3000, "900", "1000");
    const auto bad = working_order(e, "ord-p1-bad", tpe("2026-12-08", 9, 1), core::Action::Buy, bot.id, storage::LegType::ManualBot);
    const auto good = working_order(e, "ord-p2", tpe("2026-12-08", 9, 2), core::Action::Buy, bot.id, storage::LegType::ManualBot);
    fail_order_writes(e, bad.id);
    SUBCASE("pause") { CHECK_NOTHROW((void)engine::pause_bot_resources(*e.ctx, bot.id, "測試暫停")); }
    SUBCASE("stop buying") {
        CHECK_NOTHROW((void)engine::halt_bot_buys(*e.ctx, bot.id, "測試停止加碼"));
        CHECK(e.ledger->get_bot(bot.id)->buy_paused);
    }
    CHECK(e.mock->cancel_calls == 1);  // pre-fix: 0 - the first order's throw aborted the whole loop
    CHECK(e.mock->last_cancel_id == good.broker_order_id);
    CHECK(e.ledger->get_order_by_id(good.id)->status == OrderStatus::CancelPending);
    CHECK(e.ledger->get_order_by_id(bad.id)->status == OrderStatus::Submitted);
}
}  // namespace m5fix_p2_11

namespace m5fix_etf_queue {
using namespace m5fix_orders;

TEST_CASE("M5-Fix ETF queue guard: a queued gap-fill row honours the kill switch, a kill halt and a user leg hold") {
    Env e(core::BrokerType::ShioajiSim, ny("2026-12-07", 11), false);
    const auto bot0 = etf_bot_firing_now(e);
    etf_tick(e, bot0.id);
    REQUIRE(e.mock->place_calls == 2);  // the T1 basket: NVDA + AVGO
    report_status(e, open_order_of(e, "AVGO").value(), broker::TradeStatus::Cancelled);  // cancelled in the broker app
    (void)engine::evaluate_bot(*e.ctx, *e.gw, bot0.id);
    const auto gap = queued_gap_row(e, "AVGO");
    REQUIRE(gap.has_value());  // the same-day refill row, due now
    SUBCASE("kill latched while the row waits: closed + the leg halted, no surprise buy after the unlock") {
        (void)engine::engage_kill_switch(*e.ctx, "急停測試");
        (void)engine::etf::process_etf_bot_compensations(*e.ctx, *e.gw, true);
        CHECK_FALSE(queued_gap_row(e, "AVGO").has_value());  // pre-fix: only deferred, still queued
        CHECK(e.ledger->get_compensation_order(gap->id)->status == core::CompStatus::CancelledUser);
        CHECK(t1_leg(*e.ledger->get_bot(bot0.id), "AVGO").halt_reason == engine::etf::kHaltKill);
        engine::unlock_kill_switch(*e.ctx);
    }
    SUBCASE("kill engaged and released between two queue passes: the leg's kill halt still stops the row") {
        (void)engine::engage_kill_switch(*e.ctx, "急停測試");
        engine::unlock_kill_switch(*e.ctx);
    }
    SUBCASE("a user hold set after the row was queued keeps it waiting for the day") {
        auto b = *e.ledger->get_bot(bot0.id);
        REQUIRE(engine::etf::hold_leg_after_user_cancel(*e.ctx, b, storage::LegType::Tranche, b.tranches.at(0).index, "AVGO",
                                                        "2026-12-07"));
        etf_tick(e, bot0.id);
        CHECK(placed_count(e, "AVGO") == 1);  // pre-fix: the queued refill re-bought the held constituent
        CHECK(queued_gap_row(e, "AVGO").has_value());  // waits (the hold is for today only), never dropped
        return;
    }
    set_quote(e, "NVDA", "105");  // NAV back above the T1 line: no fresh trigger
    set_quote(e, "AVGO", "210");
    e.clock.advance_ms(600'000);  // any retry back-off has elapsed
    for (int i = 0; i < 2; ++i) etf_tick(e, bot0.id);
    CHECK(placed_count(e, "AVGO") == 1);  // pre-fix: the queued refill went out right after the unlock
    CHECK_FALSE(queued_gap_row(e, "AVGO").has_value());
}
}  // namespace m5fix_etf_queue
