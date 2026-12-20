// Regression tests for the 2026-12-18 audit, run through the live order, cash and dashboard paths.
#include "m4b_support.hpp"
#include "m4c_api_support.hpp"
#include "native_broker_fixture.hpp"

#include "api/dashboard_live.hpp"
#include "broker/native/native_protocol.hpp"
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"
#include "engine/etf/etf_bot_plan.hpp"
#include "engine/etf/etf_bot_queue.hpp"
#include "engine/etf/etf_comp.hpp"
#include "engine/etf/etf_crud.hpp"
#include "engine/order_sync.hpp"
#include "engine/order_updates.hpp"
#include "engine/reconcile.hpp"
#include "engine/trailing_exit.hpp"

#include <chrono>
#include <thread>

#include <doctest/doctest.h>

using namespace gt;
using broker::FeedJson;
using core::Action;
using core::BrokerType;
using core::Money;
using core::OrderStatus;
using core::Shares;
using m4a::money;
using m4a::ny;
using m4a::px;
using m4a::ratio;
using m4a::tpe;

namespace {

storage::BotConfig make_etf_bot(m4a::Env& e, const std::string& eid, std::int64_t t3_planned = 10) {
    storage::BotConfig b;
    b.id = "bot-etf-t3";
    b.name = "ETF T3 Bot";
    b.symbol = "MYETF";
    b.custom_etf_id = eid;
    b.broker_mode = e.ctx->account();
    b.strategy_type = storage::StrategyType::WideGrid;
    b.status = core::BotStatus::Trailing;
    b.trailing_armed = true;
    b.trailing_high_price = px("110");
    b.trailing_stop_pct = ratio("10");
    b.budget_usd = money("100000");
    b.total_shares = Shares::of(t3_planned);
    storage::EtfConstituent ec{};
    ec.symbol = "2330";
    ec.target_weight_pct = ratio("100");
    ec.shares = Shares::of(t3_planned);
    ec.avg_cost = px("100");
    ec.total_cost_basis = money("1000");
    b.etf_constituents.push_back(ec);
    storage::TakeProfitTierState t3{};
    t3.tier = 3;
    t3.status = core::TierStatus::Submitted;
    t3.etf_basket_id = "bsk-t3";
    t3.etf_fired_date = "2026-12-18";
    t3.etf_fired_nav = px("100");
    t3.planned_shares = Shares::of(t3_planned);
    storage::EtfBasketLeg leg{};
    leg.symbol = "2330";
    leg.target_weight_pct = ratio("100");
    leg.est_price = px("100");
    leg.planned_shares = Shares::of(t3_planned);
    t3.etf_legs.push_back(leg);
    storage::TakeProfitTierState t1{}, t2{};
    t1.tier = 1;
    t2.tier = 2;
    b.tp_tiers = {t1, t2, t3};
    e.ledger->save_bot(b, e.ctx->now_iso());
    return b;
}

broker::BrokerAccountBalance make_bal(const std::string& ccy, Money avail, std::optional<Money> total, bool verified,
                                      bool prefunded = false) {
    broker::BrokerAccountBalance bal;
    bal.currency = ccy;
    bal.available_cash = avail;
    bal.total_cash = total;
    bal.settlement_verified = verified;
    bal.buy_settlements_prefunded = prefunded;
    return bal;
}

// A formal buy report without executions. `filled` shares carry the average price `avg`.
broker::BrokerTradeStatus report(const std::string& bid, const std::string& sym, broker::TradeStatus status, int ordered,
                                 std::int64_t order_ms, int filled = 0, const char* avg = "0") {
    broker::BrokerTradeStatus s;
    s.broker_order_id = bid;
    s.symbol = sym;
    s.action = Action::Buy;
    s.has_action = true;
    s.status = status;
    s.order_qty = Shares::of(ordered);
    s.order_datetime_ms = order_ms;
    if (filled > 0) {
        s.filled_qty = Shares::of(filled);
        s.exact_filled_qty = ratio(std::to_string(filled).c_str());
        s.avg_fill_price = px(avg);
        s.exact_avg_fill_price = s.raw_avg_fill_price = ratio(avg);
    }
    return s;
}

// Lists the dated executions {shares, time} behind `s`, all at its average price.
void list_deals(broker::BrokerTradeStatus& s, const std::vector<std::pair<int, std::int64_t>>& rows) {
    for (const auto& [qty, ms] : rows) {
        s.deals.push_back({Shares::of(qty), *s.avg_fill_price, *s.exact_avg_fill_price,
                           "d" + std::to_string(s.deals.size() + 1), ms, 0, ratio(std::to_string(qty).c_str())});
    }
    s.deals_qty = s.filled_qty;
    s.priced_filled_qty = *s.exact_filled_qty;
}

broker::BrokerOrderResult pending_submit_res(const std::string& bid, const std::string& sym, int qty, std::int64_t dt_ms) {
    broker::BrokerOrderResult r;
    r.status = broker::OrderOutcome::Submitted;
    r.broker_order_id = bid;
    r.message = "pending submit";
    r.initial_trade = report(bid, sym, broker::TradeStatus::Unknown, qty, dt_ms);
    r.initial_trade->status_detail = broker::kPendingSubmit;
    return r;
}

// A live US buy already at the broker under "BRK-<id>".
storage::OrderRecord save_us_order(m4a::Env& e, const std::string& id, const std::string& sym, int qty, const char* limit,
                                   OrderStatus status = OrderStatus::Submitted) {
    auto o = m4a::draft(sym, Action::Buy, qty, limit);
    o.id = id;
    o.broker_order_id = "BRK-" + id;
    o.broker_type = BrokerType::ShioajiLive;
    o.status = status;
    o.submitted_et_date = o.effective_et_date = "2026-12-17";
    e.ledger->save_order(o);
    return o;
}

// 0.08% up to the monthly cap, then 1% with a $10 minimum.
void set_us_fees(m4a::Env& e, const char* monthly_cap) {
    e.set_cash(money("50000"));
    e.settings.monthly_fee_cap_usd = money(monthly_cap);
    e.settings.fee_rate_pct = ratio("0.08");
    e.settings.overflow_fee_rate_pct = ratio("1");
    e.settings.overflow_min_fee_usd = money("10");
}

}  // namespace

TEST_SUITE("audit.20261218.p1") {

TEST_CASE("P1-A: only an explicit ts=0 seq=1 row is stripped, an untimed one is counted or the report is quarantined") {
    native_broker_fixture::Fixture f;
    auto us = f.make(false);
    const broker::native::AccountSelector us_acct{"H", "9A95", "0123456", "", true};
    FeedJson active_trades = FeedJson::array();
    f.tr->handler = [&](const std::string& method, const FeedJson&) -> broker::RpcResult {
        if (method == "session.open") return native_broker_fixture::opened();
        if (method == "order.sync") return FeedJson{{"trades", active_trades}};
        return FeedJson::object();
    };
    REQUIRE(us->connect().connected);
    // `first` shares in row seq=1 and `dated` shares in row r1. `kept` rows stay, 0 quarantines the report.
    struct Case { int first, dated, dealt, ordered; std::size_t kept; };
    const std::vector<Case> untimed{{10, 30, 40, 40, 2}, {10, 30, 40, 100, 2}, {30, 30, 30, 30, 0}, {30, 30, 30, 100, 0}, {30, 10, 30, 100, 0}};
    const std::vector<Case> zero{{40, 40, 40, 40, 1}, {10, 40, 40, 100, 1}, {40, 30, 40, 40, 0}, {50, 40, 40, 100, 0}};
    int n = 0;
    for (const FeedJson& ts : {FeedJson(nullptr), FeedJson(""), FeedJson(0), FeedJson("0"), FeedJson("0.0"), FeedJson("-0.0")}) {
        const bool is_zero = !ts.is_null() && ts != "";
        for (const Case& c : is_zero ? zero : untimed) {
            CAPTURE(ts);
            CAPTURE(c.first);
            CAPTURE(c.dated);
            CAPTURE(c.ordered);
            const std::string id = "P1A-" + std::to_string(++n);
            const char* state = c.dealt == c.ordered ? "Filled" : "PartFilled";
            auto raw = native_broker_fixture::trade(false, id, state, c.dealt, 0);
            raw["order"]["quantity"] = raw["status"]["order_quantity"] = c.ordered;
            raw["order"]["price"] = "147.95";
            raw["status"]["avg_price"] = "147.85";
            raw["status"]["deals"] = FeedJson::array({
                {{"seq", "1"}, {"price", "147.85"}, {"quantity", std::to_string(c.first)}, {"ts", ts}},
                {{"seq", "r1"}, {"price", "147.85"}, {"quantity", std::to_string(c.dated)}, {"ts", "1797517927.433"}}});
            active_trades = FeedJson::array({{{"order_id", id}, {"seqno", raw["order"]["seqno"]}, {"status", state},
                                              {"deal_quantity", raw["status"]["deal_quantity"]}, {"trade", raw}}});
            const auto st = us->sync_open_orders({id}, true).at(id);
            FeedJson wire = broker::native::normalize_trade_wire(raw, {}, true);
            broker::native::enforce_cancel_evidence_on_wire(wire, raw, true, us_acct, nullptr, true);
            CHECK(st.deal_data_anomaly == (c.kept == 0));
            CHECK(wire.value("deal_data_anomaly", false) == (c.kept == 0));
            if (c.kept == 0) {
                CHECK(st.status == broker::TradeStatus::Unknown);
                CHECK(wire.at("status") == "Unknown");
                continue;
            }
            CHECK(st.status == (c.dealt == c.ordered ? broker::TradeStatus::Filled : broker::TradeStatus::PartiallyFilled));
            CHECK(st.filled_qty == Shares::of(c.dealt));
            CHECK(st.deals.size() == c.kept);
            CHECK(wire.at("status") == state);
            CHECK(wire.at("trade").at("status").at("deals").size() == c.kept);
        }
    }
}

TEST_CASE("Codex P1-02 & P3-A: real PendingSubmit cash_sync block cleared atomically by PartiallyFilled & Submitted") {
    // 1) TW live: real m4a::submit -> PendingSubmit blocks sync -> PartiallyFilled atomically clears pending_ack!
    {
        m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-18", 9, 30), false);
        e.mock->live_balance_check = true;
        e.set_cash(money("100000"));
        e.mock->quotes["2330"] = px("500");
        e.mock->results.push_back(pending_submit_res("TW-PEND-1", "2330", 100, tpe("2026-12-18", 9, 30)));
        e.mock->balance = make_bal("TWD", money("100000"), money("100000"), true);
        auto gw_out = m4a::submit(e, m4a::draft("2330", Action::Buy, 100, "500", storage::OrderKind::Lmt, storage::TifType::Rod));
        REQUIRE(gw_out.kind == engine::SubmitKind::Submitted);
        CHECK(e.ledger->get_kv("pending_ack:" + gw_out.order.id).has_value());
        CHECK_THROWS_WITH(engine::apply_broker_cash_sync(*e.ctx), doctest::Contains("尚待券商正式確認收單"));

        // Affirmative formal PartiallyFilled commits 20 shares and clears pending_ack on the FIRST partial fill (P3-A)!
        auto pf = report("TW-PEND-1", "2330", broker::TradeStatus::PartiallyFilled, 100, tpe("2026-12-18", 9, 30), 20, "500");
        list_deals(pf, {{20, tpe("2026-12-18", 9, 31)}});
        e.mock->statuses["TW-PEND-1"] = pf;
        e.mock->all_trades = {pf};
        (void)engine::sync_broker_orders(*e.ctx);
        CHECK(e.ledger->get_order_by_id(gw_out.order.id)->filled_quantity == Shares::of(20));
        CHECK_FALSE(e.ledger->get_kv("pending_ack:" + gw_out.order.id).has_value());
        CHECK_NOTHROW(engine::apply_broker_cash_sync(*e.ctx));
    }

    // 2) US live 502 fallback: genuine m4a::submit -> PendingSubmit blocks 502 cash sync -> Submitted recovers -> syncs!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-17", 10, 0), false);
        e.mock->live_balance_check = true;
        e.set_cash(money("20000"));
        e.mock->quotes["SPCX"] = px("147.85");
        e.mock->positions = std::vector<broker::BrokerPosition>{};
        auto init_ok = make_bal("USD", money("20000"), money("20000"), true, true);
        e.mock->balance = init_ok;
        e.mock->results.push_back(pending_submit_res("US-PEND-1", "SPCX", 40, ny("2026-12-17", 10, 0)));
        auto draft = m4a::draft("SPCX", Action::Buy, 40, "147.85");
        draft.tif = storage::TifType::Day;
        auto gw_out = m4a::submit(e, std::move(draft));
        REQUIRE(gw_out.kind == engine::SubmitKind::Submitted);
        REQUIRE(e.ledger->get_kv("pending_ack:" + gw_out.order.id).has_value());

        auto pend_st = *pending_submit_res("US-PEND-1", "SPCX", 40, ny("2026-12-17", 10, 0)).initial_trade;
        auto unv = make_bal("USD", money("14086"), money("20000"), false, true);
        unv.settlement_error = "502 GTRA";
        e.mock->balance = unv;
        e.mock->statuses["US-PEND-1"] = pend_st;
        e.mock->all_trades = {pend_st};
        engine::invalidate_live_balance_cache(*e.ctx, false);
        CHECK_THROWS_WITH(engine::apply_broker_cash_sync(*e.ctx), doctest::Contains("尚待券商正式確認收單"));

        // H-01: dateless zero-fill Submitted MUST NOT clear pending_ack via direct process_single_order_update!
        auto dateless_sub = pend_st;
        dateless_sub.status = broker::TradeStatus::Submitted;
        dateless_sub.status_detail.clear();
        dateless_sub.order_datetime_ms = 0;
        (void)engine::process_single_order_update(*e.ctx, dateless_sub);
        CHECK(e.ledger->get_kv("pending_ack:" + gw_out.order.id).has_value());

        pend_st.status = broker::TradeStatus::Submitted;
        pend_st.status_detail.clear();
        e.mock->statuses["US-PEND-1"] = pend_st;
        e.mock->all_trades = {pend_st};
        (void)engine::sync_broker_orders(*e.ctx);
        CHECK_FALSE(e.ledger->get_kv("pending_ack:" + gw_out.order.id).has_value());
        CHECK(e.ledger->get_order_by_id(gw_out.order.id)->status == OrderStatus::Submitted);
    }
}

TEST_CASE("P1-B & P1-C: an aborted second slice keeps the price and cancel locks, the final slice releases them") {
    struct Case { const char* id; bool cancel_lock, cancelled; };
    for (const Case& c : {Case{"ord-price", false, false}, Case{"ord-dual", true, false}, Case{"ord-partial", true, true}}) {
        CAPTURE(c.id);
        const int first = c.cancelled ? 3 : 4, total = c.cancelled ? 8 : 10;
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-17", 14, 0), false);
        e.set_cash(money("20000"));
        const auto o = save_us_order(e, c.id, "SMH", 10, "120.00", OrderStatus::NeedsReview);
        e.ledger->set_kv("price_conflict:" + o.id, "corroboration", e.ctx->now_iso());
        if (c.cancel_lock) e.ledger->set_kv("unverified_cancel:" + o.id, "1", e.ctx->now_iso());

        const auto at = e.clock.now_utc_ms();
        auto live = report(o.broker_order_id, "SMH", c.cancelled ? broker::TradeStatus::Cancelled : broker::TradeStatus::Filled,
                           10, at, total, "115.00");
        list_deals(live, {{first, at}, {total - first, at + 1000}});
        live.exact_cum_value = live.exact_cum_gross = money(c.cancelled ? "920.00" : "1150.00");
        live.price_corroborated = true;
        e.mock->statuses[o.broker_order_id] = live;

        e.ledger->db().exec("CREATE TEMP TRIGGER fail_slice2 BEFORE INSERT ON order_fills WHEN NEW.cum_filled_qty=" +
                            std::to_string(total) + " BEGIN SELECT RAISE(ABORT,'slice2 boom'); END");
        (void)engine::sync_broker_orders(*e.ctx);
        const auto mid = e.ledger->get_order_by_id(o.id).value();
        CHECK(mid.filled_quantity == Shares::of(first));
        CHECK(e.ledger->get_kv("price_conflict:" + o.id) == std::optional<std::string>{"corroboration"});
        if (c.cancel_lock) {
            CHECK(mid.status == OrderStatus::NeedsReview);
            CHECK(e.ledger->get_kv("unverified_cancel:" + o.id).has_value());
        }

        e.ledger->db().exec("DROP TRIGGER fail_slice2");
        (void)engine::sync_broker_orders(*e.ctx);
        const auto done = e.ledger->get_order_by_id(o.id).value();
        CHECK(done.status == (c.cancelled ? OrderStatus::Cancelled : OrderStatus::Filled));
        CHECK(done.filled_quantity == Shares::of(total));
        CHECK(e.ledger->list_order_fills(o.id).size() == 2U);
        CHECK_FALSE(e.ledger->get_kv("price_conflict:" + o.id).has_value());
        CHECK_FALSE(e.ledger->get_kv("unverified_cancel:" + o.id).has_value());
    }
}

TEST_CASE("P1-D: an untimed US fill leaves its peers' fees alone, real times reprice the month in order") {
    // B ($600) is timed. A ($1,000) is not, so it is billed at the report time and crosses the $1,000 cap.
    for (const bool two_polls : {false, true}) {
        for (const bool a_first : {false, true}) {
            CAPTURE(two_polls);
            CAPTURE(a_first);
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-17", 14, 0), false);
            set_us_fees(e, "1000");
            save_us_order(e, "a", "SMH", 10, "100");
            save_us_order(e, "b", "SMH", 6, "100");
            const auto now = e.clock.now_utc_ms();
            const auto check_fees = [&](const char* a, const char* b, const char* cash) {
                CHECK(e.ledger->get_order_by_id("a")->booked_fee_usd == money(a));
                CHECK(e.ledger->get_order_by_id("b")->booked_fee_usd == money(b));
                CHECK(e.ctx->pools().broker_cash_usd == money(cash));
            };
            auto a = report("BRK-a", "SMH", broker::TradeStatus::Filled, 10, now - 5000, 10, "100");
            auto b = report("BRK-b", "SMH", broker::TradeStatus::Filled, 6, now - 5000, 6, "100");
            list_deals(b, {{6, now - 2000}});
            e.mock->statuses["BRK-b"] = b;
            if (two_polls) {
                (void)engine::sync_broker_orders(*e.ctx);
                e.mock->statuses.clear();
            }
            e.mock->statuses["BRK-a"] = a;
            (void)engine::sync_broker_orders(*e.ctx);
            check_fees("10", "0.48", "48389.52");

            // A after B confirms the fees. A before B fills the cap, so B is the order that overflows.
            const auto first = a_first ? now - 4000 : now - 1000;
            list_deals(a, {{5, first}, {5, first + 500}});
            e.mock->statuses.clear();
            e.mock->statuses["BRK-a"] = a;
            (void)engine::sync_broker_orders(*e.ctx);
            if (a_first) check_fees("0.80", "10", "48389.20");
            else check_fees("10", "0.48", "48389.52");
        }
    }
}

TEST_CASE("P1-D: untimed fills of one poll are billed past the cap by their exact gross") {
    // 50 shares at $100, then 100 at an average of $105: the last 50 cost $5,500, not $5,250. With the $100 order
    // the month reaches $10,600, past the $10,400 cap. Their order is unknown, so both pay the overflow minimum.
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-17", 14, 0), false);
    set_us_fees(e, "10400");
    save_us_order(e, "p", "SMH", 100, "110");
    save_us_order(e, "q", "NVDA", 1, "100");
    const auto now = e.clock.now_utc_ms();
    (void)engine::process_single_order_update(*e.ctx, report("BRK-p", "SMH", broker::TradeStatus::PartiallyFilled, 100, now, 50, "100"));
    REQUIRE(e.ledger->get_order_by_id("p")->notional_usd == money("5000"));
    auto p = report("BRK-p", "SMH", broker::TradeStatus::Filled, 100, now, 100, "105");
    p.exact_cum_gross = money("10500");
    e.mock->statuses["BRK-p"] = p;
    e.mock->statuses["BRK-q"] = report("BRK-q", "NVDA", broker::TradeStatus::Filled, 1, now, 1, "100");
    (void)engine::sync_broker_orders(*e.ctx);
    CHECK(e.ledger->get_order_by_id("p")->booked_fee_usd >= money("10"));
    CHECK(e.ledger->get_order_by_id("q")->booked_fee_usd == money("10"));
}

TEST_CASE("D04-P1-1 & P2-C: ETF Tier-3 actually executes 6th retry cleanly without pre-halt or 98-floor clamp") {
    m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-18", 10, 0), false);
    m4b::set_quote(e, "2330", "100");
    m4b::set_quote(e, "2317", "100");
    engine::etf::CreateEtfRequest req;
    req.ticker = "MYETF"; req.name = "T3 ETF";
    req.constituents = {{"2330", ratio("50"), "", ""}, {"2317", ratio("50"), "", ""}};
    const auto ce = engine::etf::create_custom_etf(*e.ctx, req);
    m4b::set_quote(e, "2330", "85");  // Market fell to 85 after ETF creation (< 100 * 0.98 = 98, and NAV 92.5 < stop_line 99)
    const std::string eid = ce.at("id").get<std::string>();
    storage::QueuedCompensationOrder t3c;
    t3c.id = "comp-t3-6th"; t3c.source = storage::CompSource::Bot;
    t3c.bot_id = "bot-etf-t3"; t3c.custom_etf_id = eid; t3c.etf_basket_id = "bsk-t3";
    t3c.symbol = "2330"; t3c.action = Action::Sell;
    t3c.leg_type = storage::LegType::TpTier; t3c.leg_index = 3;
    t3c.is_trailing_stop = false;  // P2-C: omitted flag still gets protective T3 pricing & retry!
    t3c.retry_count = 5; t3c.intent_max_days = 5; t3c.intent_days_used = 1;
    t3c.original_trigger_price = px("100"); t3c.max_drop_pct = ratio("2");
    t3c.tif = storage::TifType::Rod; t3c.quantity = Shares::of(10); t3c.status = core::CompStatus::Queued;
    t3c.created_at = e.ctx->now_iso();
    const auto bot = make_etf_bot(e, eid);  // halt_reason starts EMPTY (no pre-halt!)
    t3c.cycle_count = bot.cycle_count;
    e.ledger->save_compensation_order(t3c, e.ctx->now_iso());

    e.mock->results.push_back(m4a::result(broker::OrderOutcome::Rejected, "", "broker busy"));
    (void)engine::etf::process_etf_bot_compensations(*e.ctx, *e.gw, true);
    CHECK(e.mock->place_calls == 1);
    REQUIRE(e.mock->placed.size() == 1U);
    REQUIRE(e.mock->placed[0].limit_price.has_value());
    CHECK(e.mock->placed[0].limit_price->px() <= px("85"));  // P2-C: NEVER clamped up to 98!
    const auto comp_after = e.ledger->get_compensation_order("comp-t3-6th").value();
    CHECK(comp_after.status == core::CompStatus::Queued);
    CHECK(comp_after.retry_count == 6);
    CHECK(comp_after.next_retry_at.has_value());
    const auto b_after = e.ledger->get_bot("bot-etf-t3").value();
    const std::string& hr = b_after.tp_tiers[2].etf_legs[0].halt_reason;
    CHECK(hr != engine::etf::kHaltRejectPermanent);
    CHECK(hr != engine::etf::kHaltRejectCap);
}

TEST_CASE("D04-P1-2: healthy-broker REBALANCE SELL reaching etf_comp:206 preserves queued peer BUYs") {
    m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-18", 10, 0), false);
    e.mock->healthy = true;
    e.set_cash(money("500000"));
    m4b::set_quote(e, "2330", "100");
    m4b::set_quote(e, "2317", "100");
    engine::etf::CreateEtfRequest req;
    req.ticker = "REBTW"; req.name = "TW Rebalance ETF";
    req.constituents = {{"2330", ratio("50"), "", ""}, {"2317", ratio("50"), "", ""}};
    const auto ce = engine::etf::create_custom_etf(*e.ctx, req);
    const std::string eid = ce.at("id").get<std::string>();
    auto etf = e.ledger->get_custom_etf(eid).value();
    etf.constituents[0].shares = Shares::of(1500);
    e.ledger->save_custom_etf(etf, e.ctx->now_iso());

    // Record symbol-side rate-limit backoff while broker is HEALTHY so execution enters etf_comp.cpp:206!
    e.ctx->backoff().record("2330", Action::Sell, core::RejectCategory::RateLimited, "429 busy", e.ctx->mono_ms());

    storage::QueuedCompensationOrder sell_reb;
    sell_reb.id = "comp-reb-sell"; sell_reb.source = storage::CompSource::CustomEtf;
    sell_reb.bot_id = eid; sell_reb.custom_etf_id = eid; sell_reb.etf_basket_id = "bsk-reb";
    sell_reb.etf_trade_action = storage::EtfTradeAction::Rebalance;
    sell_reb.symbol = "2330"; sell_reb.action = Action::Sell; sell_reb.quantity = Shares::of(1500);
    sell_reb.original_trigger_price = px("100"); sell_reb.max_drop_pct = ratio("2");
    sell_reb.tif = storage::TifType::Rod; sell_reb.status = core::CompStatus::Queued;
    sell_reb.created_at = e.ctx->now_iso();
    storage::QueuedCompensationOrder buy_reb = sell_reb;
    buy_reb.id = "comp-reb-buy"; buy_reb.symbol = "2317"; buy_reb.action = Action::Buy;
    buy_reb.quantity = Shares::of(1000); buy_reb.budget_cap_usd = money("100000");
    e.ledger->save_compensation_order(sell_reb, e.ctx->now_iso());
    e.ledger->save_compensation_order(buy_reb, e.ctx->now_iso());

    (void)engine::etf::process_custom_etf_compensations(*e.ctx, *e.gw, true);
    const auto sell_after = e.ledger->get_compensation_order("comp-reb-sell").value();
    const auto buy_after = e.ledger->get_compensation_order("comp-reb-buy").value();
    CHECK(e.mock->place_calls == 0);
    CHECK(sell_after.status == core::CompStatus::Queued);
    CHECK(sell_after.next_retry_at.has_value());
    CHECK(buy_after.status == core::CompStatus::Queued);
}

TEST_CASE("D11-P1-1, P1-E & P1-F: ShioajiLive dashboard caps effective_free to $2k and clears block on recovery") {
    // 1) Mock ShioajiLive: live balance cached ($2k avail / $10k total, $10k local) -> dashboard caps effective_free at $2k!
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-18", 10, 0), false);
    e.mock->live_balance_check = true;
    e.set_cash(money("10000"));
    e.mock->positions = std::vector<broker::BrokerPosition>{};
    e.mock->balance = make_bal("USD", money("2000"), money("10000"), true, true);
    CHECK(engine::evaluate_buy_cash_gate(*e.ctx, money("100")).allowed);
    const auto d_init = api::collect_dashboard_live(*e.ctx, nullptr);
    REQUIRE(d_init.effective_free.has_value());
    CHECK(*d_init.effective_free == money("2000"));
    REQUIRE(d_init.broker_available.has_value());
    CHECK(*d_init.broker_available == money("2000"));

    // Also test last_cash_report() fallback path (when balance cache TTL elapsed / cleared) still caps to $2k!
    engine::reconcile_positions(*e.ctx);
    engine::invalidate_live_balance_cache(*e.ctx, false);
    const auto d_rep = api::collect_dashboard_live(*e.ctx, nullptr);
    REQUIRE(d_rep.effective_free.has_value());
    CHECK(*d_rep.effective_free == money("2000"));

    // H-02: expired last_cash_report() (> 30s TTL) MUST NOT expose stale $2k buying power in strict_live!
    e.clock.advance_ms(35'000);
    const auto d_stale = api::collect_dashboard_live(*e.ctx, nullptr);
    REQUIRE(d_stale.effective_free.has_value());
    CHECK(*d_stale.effective_free == money("0"));

    // H-02: settlement_fallback=true on last_cash_report() propagates settlement_verified=false (never hardcodes true).
    e.set_cash(money("2000"));
    e.mock->balance = make_bal("USD", money("2000"), money("2000"), false, true);
    engine::invalidate_live_balance_cache(*e.ctx, false);
    engine::reconcile_positions(*e.ctx);
    REQUIRE(e.ctx->last_cash_report().json.value("settlement_fallback", false));
    e.mock->balance.reset();
    engine::invalidate_live_balance_cache(*e.ctx, false);
    CHECK(api::collect_dashboard_live(*e.ctx, nullptr).effective_free == money("2000"));
    save_us_order(e, "h02-nr", "SMH", 1, "100", OrderStatus::NeedsReview);
    const auto d_fb = api::collect_dashboard_live(*e.ctx, nullptr);
    REQUIRE(d_fb.effective_free.has_value());
    CHECK(*d_fb.effective_free == money("0"));
    e.ledger->db().exec("DELETE FROM orders WHERE id='h02-nr'");
    e.set_cash(money("10000"));

    engine::invalidate_live_balance_cache(*e.ctx, false);
    e.mock->balance.reset();
    engine::CashGateOptions go;
    go.symbol = "SMH"; go.notify_on_block = true;
    const auto g_down = engine::evaluate_buy_cash_gate(*e.ctx, money("5000"), go);
    REQUIRE_FALSE(g_down.allowed);
    CHECK(g_down.block_code == engine::BlockCode::BalanceUnavailable);
    const auto d_down = api::collect_dashboard_live(*e.ctx, nullptr);
    CHECK(d_down.cash_block_active);
    CHECK(d_down.effective_free == money("0"));

    // H-03: direct BUY retry hitting InsufficientCash after broker recovers MUST clear global cash_block_active!
    e.mock->balance = make_bal("USD", money("2000"), money("10000"), true, true);
    engine::invalidate_live_balance_cache(*e.ctx, false);
    const auto g_retry = engine::evaluate_buy_cash_gate(*e.ctx, money("5000"), go);
    REQUIRE_FALSE(g_retry.allowed);
    CHECK(g_retry.block_code == engine::BlockCode::InsufficientCash);
    const auto d_rec = api::collect_dashboard_live(*e.ctx, nullptr);
    CHECK_FALSE(d_rec.cash_block_active);
    REQUIRE(d_rec.effective_free.has_value());
    CHECK(*d_rec.effective_free == money("2000"));
    REQUIRE(d_rec.cash_insufficient_orders.size() == 1U);
    CHECK(d_rec.cash_insufficient_orders[0].symbol == "SMH");

    // 2) Full HTTP GET /api/dashboard on ShioajiLive confirms DTO exports $2,000 effective_free_cash_usd (not $10,000!).
    m4capi::Rig rig;
    rig.srv->manager().actor(BrokerType::ShioajiLive).post_sync([&](engine::EngineContext& ctx, engine::OrderGateway&) {
        auto pools = ctx.pools();
        pools.broker_cash_usd = money("10000");
        ctx.save_pools(pools, true);
        ctx.balance().verified = make_bal("USD", money("2000"), money("10000"), true, true);
        ctx.balance().verified_mono_ms = ctx.mono_ms();
        ctx.balance().verified_utc_ms = ctx.now_ms();
        engine::emit_buy_cash_blocked_throttled(ctx, "SMH", "餘額查詢異常", engine::BlockCode::BalanceUnavailable, money("5000"));
        const auto g2 = engine::evaluate_buy_cash_gate(ctx, money("5000"), go);
        engine::maybe_emit_buy_cash_recovered(ctx, g2, "");
    });
    const auto dash = rig.call("GET", "/api/dashboard", {}, "shioaji_live");
    REQUIRE(dash.status == 200);
    CHECK(dash.json["anti_default_guard"]["cash_block_active"] == false);
    CHECK(dash.json["anti_default_guard"]["local_free_cash_usd"].get<double>() == doctest::Approx(10000.0));
    CHECK(dash.json["anti_default_guard"]["effective_free_cash_usd"].get<double>() == doctest::Approx(2000.0));
    REQUIRE(dash.json["anti_default_guard"]["cash_insufficient_orders"].size() == 1U);
    CHECK(dash.json["anti_default_guard"]["cash_insufficient_orders"][0]["symbol"] == "SMH");
}

TEST_CASE("2026-12-18 08:40 CST live regression: netted T+1 settlement without 0.15% hold must not mint +$4.12 phantom cash") {
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-17", 19, 40), false);
    e.settings.strict_live_balance_check = true;
    e.settings.auto_sync_broker_cash = true;
    e.settings.fee_rate_pct = ratio("0.08");
    e.settings.cash_reconcile_tolerance_usd = money("1.00");
    e.set_cash(money("18091.72"));
    e.mock->live_balance_check = true;

    const auto record = [&](const char* id, Action act, Shares qty, const char* lim, const char* px_s, const char* not_s,
                            const char* fee_s, const char* ts) {
        auto o = m4a::draft("SPCX", act, qty.count(), lim);
        o.id = id;
        o.broker_order_id = std::string("BRK-") + id;
        o.broker_type = BrokerType::ShioajiLive;
        o.status = OrderStatus::Filled;
        o.filled_quantity = qty;
        o.fill_price = px(px_s);
        o.notional_usd = money(not_s);
        o.booked_fee_usd = o.fee_usd = money(fee_s);
        o.submitted_et_date = o.effective_et_date = "2026-12-17";
        o.created_at = ts;
        o.updated_at = ts;
        e.ledger->save_order(o);
        storage::OrderFill f;
        f.id = std::string("fill-") + id;
        f.order_id = id;
        f.broker_order_id = o.broker_order_id;
        f.symbol = "SPCX";
        f.action = act == Action::Buy ? "BUY" : "SELL";
        f.delta_qty = f.cum_filled_qty = qty;
        f.fill_price = px(px_s);
        f.notional_usd = money(not_s);
        f.fee_usd = money(fee_s);
        f.created_at = ts;
        REQUIRE(e.ledger->record_order_fill(f));
    };
    record("ord-buy", Action::Buy, Shares::of(40), "147.85", "147.5341", "5901.36", "4.72", "2026-12-17T14:32:07+00:00");
    record("ord-sell", Action::Sell, Shares::of(7), "151.57", "151.57", "1060.99", "0.86", "2026-12-17T18:39:17+00:00");

    // 1) Broker netted payable (-$4,845.97 for 2026-12-18) cleared 0.15% hold: total=22937.68, avail=18091.71 -> MUST stay $18,091.72!
    broker::BrokerAccountBalance bal;
    bal.currency = "USD";
    bal.total_cash = money("22937.68");
    bal.available_cash = money("18091.71");
    bal.pending_settlement = money("-4845.97");
    bal.pending_payable = money("4845.97");
    bal.settlement_verified = true;
    bal.buy_settlements_prefunded = true;
    bal.settlement_rows = {broker::BrokerSettlement{"2026-12-18", money("-4845.97"), std::nullopt, "USD"}};
    e.mock->balance = bal;

    const auto rep = engine::build_cash_report(*e.ctx, e.settings, 0, 0);
    CHECK(rep.status == "matched");
    CHECK(rep.json.value("auto_synced", false) == false);
    CHECK(e.ctx->pools().broker_cash_usd == money("18091.72"));
    CHECK(rep.diff == money("0.01"));

    // 2) Same buys/sells while 0.15% provisional hold ($4.13) IS still present on avail -> ALSO resolves to $18,091.72 (matched)!
    bal.available_cash = money("18087.58");
    e.mock->balance = bal;
    engine::invalidate_live_balance_cache(*e.ctx);
    const auto rep_hr = engine::build_cash_report(*e.ctx, e.settings, 0, 0);
    CHECK(rep_hr.status == "matched");
    CHECK(e.ctx->pools().broker_cash_usd == money("18091.72"));

    // 3) Adding a posted $500 T-0 receivable row must NOT mint +$4.11 out of missing 0.15% headroom!
    const auto pf = engine::prefunded_settlement_inputs(*e.ctx, bal);
    const auto pn = engine::compute_prefunded_balance_net(
        money("22937.68"), money("18091.71"), Money{}, pf.payable, pf.receivable, pf.unposted_sell.value_or(Money{}),
        pf.recent_buy_fills, money("4.13"), Money{}, money("500.00"), pf.future_payable, pf.future_local_buy);
    CHECK(pn.effective_receivable == Money{});
    CHECK(pn.settled_total == money("18091.73"));
}

TEST_CASE("2026-12-18 22:32 CST regression: invalidate preserves stale fallback, kbars runs off-strand, and engine_threads >= 8") {
    CHECK(api::AppServerConfig{}.engine_threads >= 8);

    // 1. DashboardCache::invalidate clears fresh/same-version hits while preserving busy-strand get_any_stale* fallback.
    {
        api::DashboardCache cache(2'000);
        const storage::LedgerStamp stamp{7, 42, true};
        cache.put(BrokerType::ShioajiLive, 10, 1'000, api::Json{{"ok", 10}}, std::nullopt, stamp);
        cache.put_overlay(BrokerType::ShioajiLive, 10, 1'000, api::Json{{"ov", 10}}, std::nullopt, stamp);
        REQUIRE(cache.get_meta(BrokerType::ShioajiLive, 10, 1'500, stamp).has_value());
        REQUIRE(cache.get_overlay_meta(BrokerType::ShioajiLive, 10, 1'500, false, 300'000, stamp).has_value());

        cache.invalidate(BrokerType::ShioajiLive);
        CHECK_FALSE(cache.get(BrokerType::ShioajiLive, 10, 1'500).has_value());
        CHECK_FALSE(cache.get_meta(BrokerType::ShioajiLive, 10, 1'500, stamp).has_value());
        CHECK_FALSE(cache.get_stale_meta(BrokerType::ShioajiLive, 10, 1'500).has_value());
        CHECK_FALSE(cache.get_overlay_meta(BrokerType::ShioajiLive, 10, 1'500, false, 300'000, stamp).has_value());

        const auto any_stale = cache.get_any_stale(BrokerType::ShioajiLive, 5'000, 300'000);
        REQUIRE(any_stale.has_value());
        CHECK(any_stale->at("ok").get<int>() == 10);
        const auto any_meta = cache.get_any_stale_meta(BrokerType::ShioajiLive, 10, 5'000, 300'000);
        REQUIRE(any_meta.has_value());
        CHECK(any_meta->cross_version);
        const auto ov_stale = cache.get_overlay_meta(BrokerType::ShioajiLive, 10, 5'000, true, 300'000, stamp);
        REQUIRE(ov_stale.has_value());
        CHECK(ov_stale->cross_version);
        CHECK(ov_stale->stale_fallback);

        // Full eviction (Kill Switch / reset) must clear stale fallbacks completely.
        cache.invalidate_all();
        CHECK_FALSE(cache.get_any_stale(BrokerType::ShioajiLive, 5'000, 300'000).has_value());
        CHECK_FALSE(cache.get_any_stale_meta(BrokerType::ShioajiLive, 10, 5'000, 300'000).has_value());
        CHECK_FALSE(cache.get_overlay_meta(BrokerType::ShioajiLive, 10, 5'000, true, 300'000, stamp).has_value());
    }

    // 2. End-to-end AppServer: while shioaji_live strand is blocked on open burst & invalidated by order_submitted,
    //    GET /api/dashboard gracefully serves stale 200 (never 15s 503) and GET /api/market/kbars/SPCX runs off-strand!
    m4capi::Rig rig;
    auto warm_dash = rig.call("GET", "/api/dashboard", {}, "shioaji_live");
    REQUIRE(warm_dash.status == 200);
    auto warm_acct = rig.call("GET", "/api/accounts", {}, "shioaji_live");
    REQUIRE(warm_acct.status == 200);

    std::atomic<bool> in_strand{false};
    std::atomic<bool> release{false};
    struct UnblockGuard {
        std::atomic<bool>& rel;
        ~UnblockGuard() { rel.store(true, std::memory_order_release); }
    } unblock{release};

    rig.srv->manager().actor(BrokerType::ShioajiLive).post_async([&](engine::EngineContext&, engine::OrderGateway&) {
        in_strand.store(true, std::memory_order_release);
        while (!release.load(std::memory_order_acquire)) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    });
    const auto spin_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!in_strand.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < spin_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(in_strand.load(std::memory_order_acquire));

    // Simulate order_submitted -> on_engine_event -> dashboards_->invalidate(ShioajiLive) mid-burst.
    rig.srv->context().dashboards->invalidate(BrokerType::ShioajiLive);

    const auto t_kbar0 = std::chrono::steady_clock::now();
    auto kb = rig.call("GET", "/api/market/kbars/SPCX?days=120&range=6m", {}, "shioaji_live");
    const auto kbar_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t_kbar0).count();
    CHECK(kb.status == 200);
    CHECK(kb.json.value("symbol", std::string()) == "SPCX");
    CHECK(kbar_ms < 2000);

    auto busy_dash = rig.call("GET", "/api/dashboard", {}, "shioaji_live");
    CHECK(busy_dash.status == 200);
    CHECK(busy_dash.json["summary"].value("valuation_stale", false));
}

TEST_CASE("2026-12-18 Targeted Audit P1 regressions: D06-P1-01 off-lock RPC & D12-P1-02 TW no-band non-ETF carryover") {
    // D06-P1-01: try_lock_for_guard respects timeout under contention, and collect_dashboard_live
    // completes pre-fetching (quotes, yd_map, settlement fallback, split sync) with LedgerDb::mutex_ unlocked.
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-18", 10, 0), false);
        e.set_cash(money("20000"));
        e.mock->quotes["SPCX"] = px("50");
        e.mock->live_balance_check = true;
        broker::BrokerAccountBalance unv;
        unv.currency = "USD";
        unv.available_cash = money("20000");
        unv.total_cash = money("20000");
        unv.buy_settlements_prefunded = true;
        unv.settlement_verified = false;
        e.mock->balance = unv;
        e.mock->positions = std::vector<broker::BrokerPosition>{};
        e.ctx->balance().unverified = unv;
        e.ctx->balance().fail_until_mono_ms = e.ctx->mono_ms() + 30'000;

        storage::OrderRecord mkt_ord = save_us_order(e, "ord-mkt-nolmt", "SPCX", 2, "0.00", OrderStatus::Submitted);
        mkt_ord.order_type = storage::OrderKind::Mkt;
        mkt_ord.tif = storage::TifType::Day;
        mkt_ord.submitted_et_date = mkt_ord.effective_et_date = "2026-12-18";
        mkt_ord.notional_usd = money("100");
        e.ledger->save_order(mkt_ord);

        std::atomic<bool> holding{false}, release_hold{false};
        std::thread locker([&] {
            e.ledger->atomic([&] {
                holding.store(true, std::memory_order_release);
                while (!release_hold.load(std::memory_order_acquire)) std::this_thread::sleep_for(std::chrono::milliseconds(5));
            });
        });
        while (!holding.load(std::memory_order_acquire)) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        CHECK_FALSE(e.ledger->try_lock_for_guard(15).owns_lock());
        release_hold.store(true, std::memory_order_release);
        locker.join();
        CHECK(e.ledger->try_lock_for_guard(50).owns_lock());

        const auto dl = api::collect_dashboard_live(*e.ctx, nullptr, nullptr, nullptr, e.ctx->mono_ms() + 5'000);
        CHECK_FALSE(dl.reservation_degraded);
        CHECK(dl.staged_buy_reserved == money("100.08"));
        CHECK(dl.broker_available == money("20000.00"));
        CHECK(dl.effective_free == money("19899.92"));
        CHECK(e.mock->list_trades_calls >= 1);
        CHECK(e.mock->list_positions_calls >= 1);
    }

    // D12-P1-02: TW non-ETF IPO (first 5 trading days: contract_ready, !limit_down && !limit_up) keeps 08:30 Tier-3 exit carryover.
    {
        m4a::Env tw(BrokerType::ShioajiTwLive, tpe("2026-12-18", 8, 35), false);
        tw.set_cash(money("50000"));
        tw.mock->limits = {std::nullopt, std::nullopt};  // verified no-band contract
        tw.mock->refs["6999"] = px("100");
        tw.mock->quotes["6999"] = px("100");
        tw.mock->positions = std::vector<broker::BrokerPosition>{
            broker::BrokerPosition{"6999", Shares::of(1000), px("110"), px("100"), core::Ratio{}, Shares::of(1000)}};

        storage::BotConfig b;
        b.id = "bot-ipo-6999";
        b.name = "IPO 6999";
        b.symbol = "6999";
        b.broker_mode = BrokerType::ShioajiTwLive;
        b.strategy_type = storage::StrategyType::WideGrid;
        b.budget_usd = money("110000");
        b.status = core::BotStatus::Trailing;
        b.trailing_armed = true;
        b.trailing_high_price = px("120");
        b.trailing_stop_pct = ratio("10");  // stop line 108 >= ref_today 100
        b.total_shares = Shares::of(1000);
        b.avg_cost = px("110");
        b.total_cost_basis = money("110000");
        storage::TakeProfitTierState t1, t2, t3;
        t1.tier = 1; t1.status = core::TierStatus::Filled;
        t2.tier = 2; t2.status = core::TierStatus::Filled;
        t3.tier = 3; t3.status = core::TierStatus::Exiting; t3.exit_active = true;
        t3.planned_shares = Shares::of(1000); t3.target_price = px("108");
        b.tp_tiers = {t1, t2, t3};
        tw.ledger->save_bot(b, tw.ctx->now_iso());

        const auto sess = tw.ctx->session();
        const auto evs = engine::tw_preopen_exit_carryover(*tw.ctx, *tw.gw, b.id, sess);
        CHECK_FALSE(evs.empty());
        REQUIRE(tw.mock->placed.size() == 1);
        CHECK(tw.mock->placed[0].symbol.value() == "6999");
        CHECK(tw.mock->placed[0].limit_price.has_value());
        CHECK(tw.mock->placed[0].limit_price->px() < px("100"));  // protective slip below 100 ref_today
    }
}

}  // TEST_SUITE
