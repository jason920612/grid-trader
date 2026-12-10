// M4-Fix-2 red-team audit wave 2 regressions - orders / money group:
//   P1-15 a restart after 13:30 no longer forgets that today WAS a confirmed TW open day: the open / closed facts are
//         persisted (ledger kv `tw_open_facts`, newest 60 dates) and reloaded; a date with no record but with this
//         ledger's broker-accepted orders / fills is confirmed open once the session is over, so the close-out expires
//         the day's resting legs (incl. a Tier-3 exit) instead of leaving them to vanish into NeedsReview next morning
//   P1-16 a broker cancel error is clipped to 200 code points (Python [:200]) and never cut mid UTF-8 character; one
//         order whose cancel throws never aborts the kill sweep of the remaining live orders (reported as failed)
//   P1-21 manual spot orders honour TW disposition stocks: a direct buy is queued (`disposition_buy_hold`), a direct
//         sell reserves the stock first (failure = nothing sent, Python _DispositionReserveFailed text), a queued
//         manual sell reserves first too (failure = re-queued 2 min, `disposition_reserve_failed`)
//   P1-22 a queued manual SELL trimmed by the TW T+0 lock sends the free part AND leaves the locked rest as the
//         deterministic `{id}-rem` queued row (never silently "executed" in full)
#include "m4b_support.hpp"

#include "core/text.hpp"
#include "engine/close_out.hpp"
#include "engine/comp_exec.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/disposition.hpp"
#include "engine/order_cancel.hpp"
#include "engine/spot_orders.hpp"
#include "engine/t1_lock.hpp"
#include "engine/typhoon.hpp"

using namespace m4b;
using core::Action;
using core::CompStatus;
using core::OrderStatus;

namespace {

const core::CivilDate kDay = *core::parse_iso_date("2026-12-08");

void manual_pos(Env& e, const char* sym, std::int64_t shares, const char* avg) {
    storage::ManualPosition p;
    p.symbol = sym;
    p.shares = Shares::of(shares);
    p.avg_cost = px(avg);
    p.total_cost_basis = core::notional(px(avg), Shares::of(shares));
    e.ledger->save_manual_position(p, e.ctx->now_iso());
}

storage::OrderRecord working_order(Env& e, const std::string& id, std::int64_t created_ms, Action a = Action::Buy,
                                   const std::optional<std::string>& bot_id = std::nullopt) {
    storage::OrderRecord o;
    o.id = id;
    o.broker_order_id = "B-" + id;
    o.broker_type = e.settings.broker_type;
    o.leg_type = storage::LegType::Spot;
    o.bot_id = bot_id;
    o.symbol = "2330";
    o.action = a;
    o.order_type = storage::OrderKind::Lmt;
    o.tif = storage::TifType::Rod;
    o.quantity = Shares::of(1000);
    o.limit_price = px("950");
    o.status = OrderStatus::Submitted;
    o.submitted_et_date = "2026-12-08";
    o.created_at = core::format_iso_utc(created_ms);
    o.updated_at = o.created_at;
    return e.ledger->save_order(o);
}

storage::QueuedCompensationOrder spot_sell_row(Env& e, const std::string& id, std::int64_t qty, const char* floor) {
    storage::QueuedCompensationOrder c;
    c.id = id;
    c.intent_id = id;
    c.intent_max_days = 30;
    c.source = storage::CompSource::Spot;
    c.bot_name = "手動現股交易";
    c.symbol = "2330";
    c.action = Action::Sell;
    c.order_type = storage::OrderKind::Lmt;
    c.leg_type = storage::LegType::Spot;
    c.tif = storage::TifType::Rod;
    c.quantity = Shares::of(qty);
    c.original_trigger_price = px(floor);
    c.min_sell_floor_price = px(floor);
    c.target_et_date = std::string("2026-12-08");
    c.intent_origin_date = c.target_et_date;
    c.created_at = e.ctx->now_iso();
    return e.ledger->save_compensation_order(c, e.ctx->now_iso());
}

broker::DispositionInfo prepay_disposition() {
    broker::DispositionInfo info;
    info.level = 1;
    info.match_interval_min = 5;
    info.prepay_ratio = Ratio::from_units(1);
    return info;
}

std::optional<market::TwOpenState> open_state(Env& e, const std::string& day) {
    const auto& st = e.ctx->runtime().tw_open_states;
    const auto it = st.find(day);
    return it == st.end() ? std::nullopt : std::optional<market::TwOpenState>(it->second);
}

std::size_t code_points(const std::string& s) {
    std::size_t n = 0;
    for (const char ch : s) {
        if ((static_cast<unsigned char>(ch) & 0xC0U) != 0x80U) ++n;
    }
    return n;
}

std::string long_cjk_error() {
    std::string msg = "x";  // one ASCII byte first: a 600-byte cut then lands INSIDE a 3-byte character
    for (int i = 0; i < 300; ++i) msg += "撤";
    return msg;
}

}  // namespace

TEST_SUITE("m4fix2.p1_15_open_facts") {
    TEST_CASE("an observed open is persisted and reloaded by an evening restart: the close-out then expires the day's legs") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 9, 2), false);
        engine::install_typhoon_guard(*e.ctx);
        e.mock->evidence = broker::MarketOpenEvidence{"2026-12-08", true, true};  // a real print after 09:00
        CHECK(engine::update_tw_market_open_facts(*e.ctx).empty());
        CHECK(open_state(e, "2026-12-08") == std::optional<market::TwOpenState>(market::TwOpenState::Open));
        const auto kv = engine::Json::parse(e.ledger->get_kv(engine::kTwOpenFactsKv).value_or("{}"));
        CHECK(kv.value("2026-12-08", std::string()) == "open");
        const auto o = working_order(e, "ord-rest", tpe("2026-12-08", 8, 31));
        // ---- process restart at 18:00: a fresh EngineContext (empty runtime state) on the same ledger
        e.clock.set_utc_ms(tpe("2026-12-08", 18));
        e.mock->evidence.reset();
        e.rebuild();
        CHECK(e.ctx->runtime().tw_open_states.empty());
        engine::install_typhoon_guard(*e.ctx);
        REQUIRE(e.ctx->runtime().tw_open_states.count("2026-12-08") == 1);
        CHECK(open_state(e, "2026-12-08") == std::optional<market::TwOpenState>(market::TwOpenState::Open));
        CHECK_FALSE(engine::closeout_paused_for(*e.ctx, kDay));
        e.mock->set_status(o.broker_order_id, broker::TradeStatus::Submitted, 1000, 0, std::nullopt, "2330");
        engine::run_session_closeout(*e.ctx);
        CHECK(e.ledger->get_order_by_id(o.id)->status == OrderStatus::Expired);
    }

    TEST_CASE("no record after the close: the ledger's own broker-accepted order of the day confirms the open") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
        engine::install_typhoon_guard(*e.ctx);
        const auto o = working_order(e, "ord-t3", tpe("2026-12-08", 8, 31), Action::Sell);
        // during the session the pending day stays paused: an 08:30 order is never taken as proof of the open
        CHECK(engine::closeout_paused_for(*e.ctx, kDay));
        CHECK(e.ctx->runtime().tw_open_states.count("2026-12-08") == 0);
        // restart after 13:30 (nothing recorded): the accepted working order of 12-08 proves trading happened
        e.clock.set_utc_ms(tpe("2026-12-08", 18));
        e.rebuild();
        engine::install_typhoon_guard(*e.ctx);
        CHECK(engine::ledger_shows_tw_session_activity(*e.ctx, kDay));
        CHECK_FALSE(engine::closeout_paused_for(*e.ctx, kDay));
        CHECK(open_state(e, "2026-12-08") == std::optional<market::TwOpenState>(market::TwOpenState::Open));
        CHECK(e.ledger->get_kv(engine::kTwOpenFactsKv).value_or("").find("2026-12-08") != std::string::npos);
        e.mock->set_status(o.broker_order_id, broker::TradeStatus::Submitted, 1000, 0, std::nullopt, "2330", Action::Sell);
        engine::run_session_closeout(*e.ctx);
        CHECK(e.ledger->get_order_by_id(o.id)->status == OrderStatus::Expired);
    }

    TEST_CASE("after the close with no record and no activity the day stays paused; a snapshot with volume confirms it") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 18), false);
        engine::install_typhoon_guard(*e.ctx);
        CHECK_FALSE(engine::ledger_shows_tw_session_activity(*e.ctx, kDay));
        CHECK(engine::closeout_paused_for(*e.ctx, kDay));
        e.mock->probe = false;  // "no trade today" after 13:30 never registers a closure
        CHECK(engine::update_tw_market_open_facts(*e.ctx).empty());
        CHECK_FALSE(engine::is_observed_closure(*e.ctx, kDay));
        CHECK(e.ctx->runtime().tw_open_states.count("2026-12-08") == 0);
        e.clock.advance_ms(61'000);
        e.mock->probe = true;  // today's volume on the snapshot
        engine::update_tw_market_open_facts(*e.ctx);
        CHECK(open_state(e, "2026-12-08") == std::optional<market::TwOpenState>(market::TwOpenState::Open));
        CHECK_FALSE(engine::closeout_paused_for(*e.ctx, kDay));
    }

    TEST_CASE("the persisted facts are bounded to the newest 60 dates and a closure wins over a stale open on reload") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 9, 2), false);
        engine::install_typhoon_guard(*e.ctx);
        auto& st = e.ctx->runtime().tw_open_states;
        core::CivilDate d = *core::parse_iso_date("2026-08-01");
        for (int i = 0; i < 70; ++i, d = core::add_days(d, 1)) st[core::to_iso(d)] = market::TwOpenState::Open;
        e.mock->evidence = broker::MarketOpenEvidence{"2026-12-08", true, true};
        engine::update_tw_market_open_facts(*e.ctx);
        const auto kv = engine::Json::parse(e.ledger->get_kv(engine::kTwOpenFactsKv).value_or("{}"));
        CHECK(kv.size() == engine::kTwOpenFactsKeep);
        CHECK(kv.contains("2026-12-08"));
        CHECK_FALSE(kv.contains("2026-08-01"));
        // a stale "open" for a date that is an observed closure: the closure is what a restart loads
        engine::Json stale = engine::Json::object();
        stale["2026-12-04"] = "open";
        e.ledger->set_kv(engine::kTwOpenFactsKv, stale.dump(), e.ctx->now_iso());
        e.ledger->set_kv(engine::kObservedClosuresKv, R"(["2026-12-04"])", e.ctx->now_iso());
        e.rebuild();
        engine::install_typhoon_guard(*e.ctx);
        CHECK(open_state(e, "2026-12-04") == std::optional<market::TwOpenState>(market::TwOpenState::Closed));
    }
}

TEST_SUITE("m4fix2.p1_16_cancel") {
    TEST_CASE("a long CJK broker cancel error is clipped to 200 code points, never mid-character") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
        const auto o = working_order(e, "ord-cxl", tpe("2026-12-08", 9, 30));
        e.mock->cancel_result = {false, long_cjk_error()};
        const auto r = engine::request_cancel_order(*e.ctx, o.id, "測試撤單");
        CHECK(r.failed);
        const auto err = e.ledger->get_order_by_id(o.id)->last_cancel_error.value_or("");
        CHECK(core::text::valid_utf8(err));
        CHECK(code_points(err) == 200);
        CHECK(err.rfind("x撤撤", 0) == 0);
        // the background retry path clips the same way
        auto cur = *e.ledger->get_order_by_id(o.id);
        cur.next_cancel_retry_at = core::format_iso_utc(tpe("2026-12-08", 9));
        e.ledger->save_order(cur);
        e.mock->cancel_result = {false, long_cjk_error() + "尾"};
        std::map<std::string, broker::BrokerTradeStatus> upd;
        broker::BrokerTradeStatus t;
        t.broker_order_id = o.broker_order_id;
        t.status = broker::TradeStatus::Submitted;
        t.order_qty = Shares::of(1000);
        upd[o.broker_order_id] = t;
        engine::retry_stuck_cancels(*e.ctx, upd);
        const auto err2 = e.ledger->get_order_by_id(o.id)->last_cancel_error.value_or("");
        CHECK(core::text::valid_utf8(err2));
        CHECK(code_points(err2) == 200);
    }

    TEST_CASE("one order whose cancel throws never aborts the kill sweep: the other live orders are still cancelled") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
        // a corrupt bot row makes the leg bookkeeping of ITS order throw inside request_cancel_order
        e.ledger->db().exec(
            "INSERT INTO bots(id, symbol, status, data, created_at, updated_at) VALUES "
            "('bot-corrupt', '2330', 'active', '{not json', '2026-12-01T00:00:00+00:00', '2026-12-01T00:00:00+00:00')");
        const auto bad = working_order(e, "ord-a-bad", tpe("2026-12-08", 9, 1), Action::Buy, std::string("bot-corrupt"));
        const auto good1 = working_order(e, "ord-b-good", tpe("2026-12-08", 9, 2));
        const auto good2 = working_order(e, "ord-c-good", tpe("2026-12-08", 9, 3));
        engine::Json out;
        CHECK_NOTHROW(out = engine::emergency_cancel_all_open_orders(*e.ctx, "測試急停"));
        CHECK(out["failed"] == 1);
        CHECK(out["cancelled"].get<std::int64_t>() + out["cancel_pending"].get<std::int64_t>() == 2);
        REQUIRE(out["failed_details"].size() == 1);
        CHECK(out["failed_details"][0]["order_id"] == bad.broker_order_id);
        CHECK(out["failed_details"][0]["error"].get<std::string>().find("撤單流程異常") != std::string::npos);
        // M5-Fix P2-11: even when bad's corrupt bot row makes request_cancel_order throw, the kill sweep still fires a
        // direct best-effort broker cancel for bad alongside good1 and good2 (3 broker cancel calls total).
        CHECK(e.mock->cancel_calls == 3);
        CHECK(e.ledger->get_order_by_id(good1.id)->status == OrderStatus::CancelPending);
        CHECK(e.ledger->get_order_by_id(good2.id)->status == OrderStatus::CancelPending);
        CHECK(e.ledger->get_order_by_id(bad.id)->status == OrderStatus::Submitted);  // rolled back, nothing half-written
    }
}

TEST_SUITE("m4fix2.p1_21_disposition_spot") {
    TEST_CASE("a direct manual TW buy of a prepay disposition stock is queued (disposition_buy_hold), never sent") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
        e.set_cash(money("10000000"));
        e.mock->limits = {px("900"), px("1100")};
        set_quote(e, "2330", "1000");
        e.mock->dispositions["2330"] = prepay_disposition();
        engine::ManualOrderRequest req;
        req.symbol = "2330";
        req.action = Action::Buy;
        req.quantity = Shares::of(1000);
        req.limit_price = px("1000");
        req.tif = storage::TifType::Rod;
        const auto r = engine::place_spot_order(*e.ctx, *e.gw, req);
        CHECK(e.mock->place_calls == 0);
        REQUIRE(r.value("queued", false));
        CHECK(r.value("wait_code", std::string()) == "disposition_buy_hold");
        CHECK(e.mock->place_calls == 0);
        CHECK(e.mock->reserves.empty());
        const auto id = r["compensation"]["id"].get<std::string>();
        CHECK(e.ledger->get_compensation_order(id)->wait_code == "disposition_buy_hold");
    }

    TEST_CASE("a direct manual TW sell reserves the stock first; a failed reservation sends nothing") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
        e.mock->limits = {px("900"), px("1100")};
        set_quote(e, "2330", "1000");
        manual_pos(e, "2330", 2000, "900");
        e.mock->dispositions["2330"] = prepay_disposition();
        e.mock->reserve_result = {false, "券商圈券額度不足"};
        engine::ManualOrderRequest req;
        req.symbol = "2330";
        req.action = Action::Sell;
        req.quantity = Shares::of(1000);
        req.limit_price = px("1000");
        req.tif = storage::TifType::Rod;
        std::string msg;
        try {
            engine::place_spot_order(*e.ctx, *e.gw, req);
        } catch (const std::exception& ex) {
            msg = ex.what();
        }
        CHECK(msg == "2330 為處置股，賣出前預收券（reserve_stock）失敗，委託未送出：券商圈券額度不足");
        CHECK(e.mock->place_calls == 0);
        REQUIRE(e.mock->reserves.size() == 1);
        // the reservation succeeds -> the sell goes out, reserved exactly once for its quantity
        e.mock->reserve_result = {true, "預收券成功"};
        const auto ok = engine::place_spot_order(*e.ctx, *e.gw, req);
        CHECK_FALSE(ok.value("queued", false));
        CHECK(e.mock->place_calls == 1);
        REQUIRE(e.mock->reserves.size() == 2);
        CHECK(e.mock->reserves[1] == std::make_pair(std::string("2330"), std::int64_t{1000}));
    }

    TEST_CASE("a queued manual TW sell reserves first: a failure re-queues the intent for 2 minutes, then it executes") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
        e.mock->limits = {px("900"), px("1100")};
        set_quote(e, "2330", "1000");
        manual_pos(e, "2330", 2000, "900");
        e.mock->dispositions["2330"] = prepay_disposition();
        e.mock->reserve_result = {false, "券商圈券額度不足"};
        const auto c = spot_sell_row(e, "comp-disp-sell", 1000, "1000");
        engine::process_compensation_queue(*e.ctx, *e.gw);
        auto row = *e.ledger->get_compensation_order(c.id);
        CHECK(row.status == CompStatus::Queued);
        CHECK(row.wait_code == "disposition_reserve_failed");
        CHECK(row.next_retry_at.has_value());
        CHECK(row.resolution_note.find("賣出前預收券（reserve_stock）失敗，委託未送出：券商圈券額度不足（意圖保留，2 分鐘後自動重試）") !=
              std::string::npos);
        CHECK(e.mock->place_calls == 0);
        // before the retry time nothing happens; after it (reservation OK) the sell is sent
        e.mock->reserve_result = {true, "預收券成功"};
        engine::process_compensation_queue(*e.ctx, *e.gw);
        CHECK(e.mock->place_calls == 0);
        e.clock.advance_ms(121'000);
        engine::process_compensation_queue(*e.ctx, *e.gw);
        CHECK(e.mock->place_calls == 1);
        CHECK(e.ledger->get_compensation_order(c.id)->status == CompStatus::Executed);
        REQUIRE_FALSE(e.mock->reserves.empty());
        CHECK(e.mock->reserves.back() == std::make_pair(std::string("2330"), std::int64_t{1000}));
        CHECK(wording_violations(event_texts(e.events), core::Market::TW).empty());
    }
}

TEST_SUITE("m4fix2.p1_22_t0_remainder") {
    TEST_CASE("a queued 3,000-share manual sell with 1,000 bought today sends 2,000 and queues `{id}-rem` for 1,000") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
        e.set_cash(money("10000000"));
        e.mock->limits = {px("900"), px("1100")};
        set_quote(e, "2330", "1000");
        manual_pos(e, "2330", 2000, "900");
        e.mock->results.push_back(result(broker::OrderOutcome::Filled, "TW-F1", "成交", broker::BrokerErrorCode::None, px("1000")));
        REQUIRE(submit(e, draft("2330", Action::Buy, 1000, "1000", storage::OrderKind::Lmt, storage::TifType::Rod)).kind ==
                engine::SubmitKind::Filled);
        REQUIRE(e.ledger->get_manual_position("2330")->shares == Shares::of(3000));
        REQUIRE(engine::manual_sell_lock(*e.ctx, "2330").sellable == Shares::of(2000));  // 1,000 T+0 locked
        const auto c = spot_sell_row(e, "comp-t0", 3000, "1000");
        const auto evs = engine::process_compensation_queue(*e.ctx, *e.gw);
        REQUIRE(e.mock->placed.size() == 2);  // the buy + ONE 2,000-share sell
        CHECK(e.mock->placed[1].action == Action::Sell);
        CHECK(e.mock->placed[1].quantity == Shares::of(2000));
        const auto done = *e.ledger->get_compensation_order(c.id);
        CHECK(done.status == CompStatus::Executed);
        CHECK(done.resolution_note.find("comp-t0-rem") != std::string::npos);
        const auto rem = e.ledger->get_compensation_order("comp-t0-rem");
        REQUIRE(rem);
        CHECK(rem->status == CompStatus::Queued);
        CHECK(rem->quantity == Shares::of(1000));
        CHECK(rem->action == Action::Sell);
        CHECK(has_event(evs, "compensation_partial_shortfall"));
        // the remainder waits for the next session (today's free shares are all committed): nothing more is sent
        engine::process_compensation_queue(*e.ctx, *e.gw);
        CHECK(e.mock->placed.size() == 2);
        CHECK(e.ledger->get_compensation_order("comp-t0-rem")->wait_code == "t1_locked");
        CHECK(wording_violations(event_texts(e.events), core::Market::TW).empty());
    }

    TEST_CASE("crash recovery of a T+0-trimmed manual sell also keeps the locked rest as `{id}-rem`") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
        storage::ManualPosition pos;
        pos.symbol = "2330";
        pos.shares = Shares::of(3000);
        pos.avg_cost = px("1000");
        pos.total_cost_basis = money("3000000");
        e.ledger->save_manual_position(pos, e.ctx->now_iso());
        auto c = spot_sell_row(e, "comp-rec", 3000, "1000");
        c.status = CompStatus::Processing;
        c.planned_exec_qty = Shares::of(2000);
        c = e.ledger->save_compensation_order(c, e.ctx->now_iso());
        auto o = working_order(e, "ord-rec", tpe("2026-12-08", 9, 30), Action::Sell);
        o.quantity = Shares::of(2000);
        o.comp_id = c.id;
        e.ledger->save_order(o);
        engine::finalize_with_existing_order(*e.ctx, c, o);
        CHECK(e.ledger->get_compensation_order(c.id)->status == CompStatus::Executed);
        const auto rem = e.ledger->get_compensation_order("comp-rec-rem");
        REQUIRE(rem);
        CHECK(rem->quantity == Shares::of(1000));
    }
}
