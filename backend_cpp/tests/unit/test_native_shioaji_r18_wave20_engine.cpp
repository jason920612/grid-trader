// R20 Pass 2A. Only scripted broker replies, an isolated test ledger and loopback HTTP.
#include "native_broker_fixture.hpp"
#include "native_order_book.hpp"
#include "m4c_api_support.hpp"
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"
#include "engine/comp_exec.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/etf/etf_comp.hpp"
#include "engine/etf/etf_replay.hpp"
#include "engine/manual_orders.hpp"
#include "engine/order_updates.hpp"
#include "engine/previews.hpp"
#include "engine/spot_orders.hpp"
#include "engine/spot_receipt.hpp"
#include "engine/working_evidence.hpp"
#include "storage/codec_comp.hpp"

#include <algorithm>

namespace {
namespace fixture = native_broker_fixture;
namespace basket = gt::engine::etf;
using engine::Json;
using m4a::ratio;
using m4a::tpe;
using storage::CompSource;
using storage::OrderKind;
using storage::TifType;

std::size_t correction_count(const Book& e) {
    return static_cast<std::size_t>(std::count_if(e.events.begin(), e.events.end(),
        [](const auto& ev) { return ev.type == "order_price_corrected"; }));
}

FeedJson execution_wire(const std::string& state, const std::string& price, bool deals = true) {
    const int qty = state == "Filled" ? 10 : 4;
    auto raw = fixture::trade(false, "R20", state, qty, state == "Cancelled" ? 6 : 0);
    raw["status"]["avg_price"] = price;
    if (deals) raw["status"]["deals"][0]["price"] = price;
    else raw["status"]["deals"] = FeedJson::array();
    return broker::native::normalize_trade_wire(raw, {}, true);
}

// Use the real US session, order cache, cancel preflight and wire decoder under the engine.
struct Adapter {
    fixture::Fixture h;
    FeedJson wire;
    int cancels{0};
    bool change_on_next_sync{false};
    Book e{BrokerType::ShioajiSim};
    storage::OrderRecord order;

    explicit Adapter(const std::string& state, bool deals = true) : wire(execution_wire(state, "100", deals)) {
        h.tr->handler = [this, deals](const std::string& method, const FeedJson&) -> RpcResult {
            if (method == "session.open") return fixture::opened();
            if (method == "order.cancel") {
                ++cancels;
                wire = execution_wire("Cancelled", "99");
                auto response = wire;
                response["cancel_dispatched"] = response["cancel_verified"] = true;
                return response;
            }
            FeedJson response{{"trades", FeedJson::array({wire})}};
            if (method == "order.sync" && change_on_next_sync) {
                change_on_next_sync = false;
                wire = execution_wire("PartFilled", "99", deals);
            }
            return response;
        };
        e.broker = h.make(false);
        e.rebuild();
        REQUIRE(e.broker->connect().connected);
        e.broker->complete_strand_resync(e.broker->session_generation());
        order = e.add("adapter", 10, "180.25");
        order.symbol = "AAPL";
        order.broker_order_id = "R20";
        e.ledger->save_order(order);
        poll(false);
    }
    void poll(bool periodic = true) { (void)engine::sync_broker_orders(*e.ctx, periodic, true); }
};

TEST_SUITE("native_shioaji_r18_wave20_engine") {
TEST_CASE("P1-01 preflight only disputes price, retry cancels once after the second 99") {
    for (const bool deals : {true, false}) {
        Adapter a("PartFilled", deals);
        auto& e = a.e;
        const auto& o = a.order;
        REQUIRE(e.current(o).notional_usd == money("400"));
        // request_cancel_order first performs one ordinary settlement poll at 100.
        a.change_on_next_sync = true;
        const auto pending = engine::request_cancel_order(*e.ctx, o.id, "測試撤單");
        CHECK(pending.dispatch == CancelDispatchState::Unsent);
        CHECK(pending.pending);
        CHECK(a.cancels == 0);
        CHECK(e.ledger->get_kv("price_conflict:" + o.id) == "corroboration");
        CHECK_FALSE(e.ledger->get_kv("unverified_cancel:" + o.id));
        CHECK(e.current(o).next_cancel_retry_at.has_value());
        CHECK(e.current(o).notional_usd == money("400"));
        a.poll();
        a.poll();
        CHECK(a.cancels == 1);
        CHECK(e.current(o).status == OrderStatus::Cancelled);
        CHECK(e.current(o).filled_quantity == Shares::of(4));
        CHECK(e.current(o).notional_usd == money("396"));
        CHECK_FALSE(e.ledger->get_kv("price_conflict:" + o.id));
        CHECK_FALSE(e.ledger->get_kv("unverified_cancel:" + o.id));
        CHECK(correction_count(e) == 1);
        CHECK(e.ledger->list_order_fills(o.id).size() == 1);
    }
}

TEST_CASE("P1-02 a clean same-day Filled order remains visible to ordinary sync after restart") {
    Adapter a("Filled");
    auto& e = a.e;
    const auto& o = a.order;
    REQUIRE(e.current(o).status == OrderStatus::Filled);
    REQUIRE_FALSE(e.ledger->get_kv("deals_gross_pending:" + o.id));
    const auto before = e.cash();
    e.reopen();
    a.wire = execution_wire("Filled", "99");
    const auto calls = a.h.tr->syncs.load();
    a.poll();
    CHECK(a.h.tr->syncs.load() > calls);
    CHECK(e.current(o).status == OrderStatus::NeedsReview);
    CHECK(e.cash() == before);
    a.poll();
    a.poll();
    CHECK(e.current(o).status == OrderStatus::Filled);
    CHECK(e.current(o).notional_usd == money("990"));
    CHECK(e.cash() == before + money("10"));
    CHECK(correction_count(e) == 1);
    CHECK(e.ledger->list_order_fills(o.id).size() == 1);
    CHECK_FALSE(e.ledger->get_kv("deals_gross_pending:" + o.id));
    e.clock.advance_ms(core::kMsPerDay);
    const auto done = a.h.tr->syncs.load();
    a.poll();
    CHECK(a.h.tr->syncs.load() == done);
}

TEST_CASE("P1-02 the watch rotates in bounded pages and a pushed ID takes precedence only on its own day") {
    Book e;
    const auto today = e.ctx->session().et_date_str;
    for (int i = 1000; i < 1140; ++i) {
        auto o = e.add(std::to_string(i), 1);
        if (i == 1138) {
            auto t = e.echo(o, TradeStatus::Filled, 1, "100");
            t.deals_qty = t.filled_qty;
            t.exact_cum_gross = money("100");
            (void)engine::process_single_order_update(*e.ctx, t);
            engine::handle_broker_order_callback(*e.ctx, t);
            continue;
        }
        o.status = OrderStatus::Filled;
        o.filled_quantity = o.quantity;
        o.fill_price = px("100");
        o.notional_usd = o.cum_filled_value_usd = money("100");
        if (i == 1137) o.manually_filled = true;
        if (i == 1139) o.submitted_et_date = o.effective_et_date = "2026-12-14";
        e.ledger->save_order(o);
    }
    const auto page = e.ledger->filled_broker_ids_on(today);
    REQUIRE(page.size() == 128);
    CHECK(page.back() == "BRK-1127");
    auto& state = e.ctx->runtime();
    BrokerTradeStatus hint;
    hint.broker_order_id = "foreign";
    engine::handle_broker_order_callback(*e.ctx, hint);
    CHECK(state.pushed_fill_ids.contains("foreign"));
    REQUIRE(state.pushed_fill_ids.contains("BRK-1138"));
    state.pushed_fill_ids.insert("BRK-1139");
    const auto first = e.ledger->filled_broker_ids_on(today, {}, state.pushed_fill_ids);
    REQUIRE(first.front() == "BRK-1138");
    e.mock->sync_throws = true;
    (void)engine::sync_broker_orders(*e.ctx, true);
    CHECK(state.filled_watch_cursor.empty());
    e.mock->sync_throws = false;
    (void)engine::sync_broker_orders(*e.ctx, true);
    CHECK(state.pushed_fill_ids.empty());
    CHECK(state.filled_watch_cursor == "BRK-1126");
    const auto next = e.ledger->filled_broker_ids_on(today, state.filled_watch_cursor);
    CHECK(next.front() == "BRK-1127");
    CHECK(std::find(next.begin(), next.end(), "BRK-1137") == next.end());
    CHECK(std::find(next.begin(), next.end(), "BRK-1139") == next.end());
}

TEST_CASE("P1-03 initial unpriced executions survive incomplete placement, restart and average-only reports") {
    for (const std::string state : {"PendingSubmit", "Unknown", "Submitted", "Rejected"}) {
        CAPTURE(state);
        fixture::Fixture h;
        auto raw = fixture::trade(false, "initial", state, 2);
        raw["status"]["avg_price"] = "90";
        raw["status"]["deals"] = FeedJson::array({{{"seq", "A"}, {"quantity", 1}, {"price", "90"}},
                                                  {{"seq", "B"}, {"quantity", 1}, {"price", nullptr}}});
        const auto wire = broker::native::normalize_trade_wire(raw, {}, true);
        h.tr->handler = [&](const std::string& method, const FeedJson&) -> RpcResult {
            if (method == "session.open") return fixture::opened();
            return wire;
        };
        auto adapter = h.make(false);
        REQUIRE(adapter->connect().connected);
        const auto reply = adapter->place_order(fixture::request(false));
        REQUIRE(reply.initial_trade);
        REQUIRE(reply.initial_trade->unpriced_deals_present);
        Book e;
        e.mock->quotes["AAPL"] = px("180.25");
        e.mock->results.push_back(reply);
        engine::SubmitIntent in;
        in.draft = m4a::draft("AAPL", Action::Buy, 10, "180.25");
        const auto o = e.gw->submit(in).order;
        e.reopen();
        REQUIRE(e.current(o).pricing_requires_deals);
        CHECK(engine::cancel_fill_floor(*e.ctx, e.current(o)) == ratio("2"));
        CHECK(e.ledger->get_kv("deals_gross_pending:" + o.id));
        auto stale = e.echo(o, TradeStatus::PartiallyFilled, 2, "90");
        stale.raw_avg_fill_price = stale.exact_avg_fill_price = ratio("90");
        (void)engine::process_single_order_update(*e.ctx, stale);
        CHECK(e.current(o).pricing_requires_deals);
        CHECK(e.current(o).tentative_fill_price);
        stale.deals_qty = Shares::of(2);
        stale.priced_filled_qty = ratio("2");
        stale.exact_cum_gross = stale.exact_cum_value = money("180");
        (void)engine::process_single_order_update(*e.ctx, stale);
        CHECK_FALSE(e.current(o).pricing_requires_deals);
        CHECK(e.current(o).notional_usd == money("180"));
    }
}

TEST_CASE("P1-03 an ID-less pending echo retains the execution floor only for the matching order") {
    for (bool match : {true, false}) {
        Book e;
        engine::SubmitIntent in;
        in.draft = m4a::draft("NVDA", Action::Buy, 10, "100");
        auto reply = m4a::result(OrderOutcome::Unknown, "", "pending");
        auto& t = reply.initial_trade.emplace(e.echo(in.draft, TradeStatus::Unknown, 1));
        t.unpriced_deals_present = true;
        t.deals_qty = Shares::of(2);
        if (!match) t.symbol = "AAPL";
        e.mock->results.push_back(reply);
        const auto order = e.gw->submit(in).order;
        e.reopen();
        CHECK(e.current(order).pricing_requires_deals == match);
        CHECK(engine::cancel_fill_floor(*e.ctx, e.current(order)) == (match ? ratio("2") : Ratio{}));
        if (match) CHECK(e.ledger->get_kv("deals_gross_pending:" + order.id));
    }
}

TEST_CASE("P1-03 a zero-fill ID-less refusal needs matching symbol, side and order quantity") {
    for (int mode = 0; mode < 5; ++mode) {
        Book e;
        engine::SubmitIntent in;
        in.draft = m4a::draft("NVDA", Action::Buy, 10, "100");
        auto reply = m4a::result(OrderOutcome::Rejected, "", "insufficient funds");
        auto& t = reply.initial_trade.emplace(e.echo(in.draft, TradeStatus::Rejected));
        if (mode == 1) t.symbol = "AAPL";
        if (mode == 2) t.action = Action::Sell;
        if (mode == 3) t.order_qty = Shares::of(9);
        if (mode == 4) t.unpriced_deals_present = true;
        e.mock->results.push_back(reply);
        const auto out = e.gw->submit(in);
        CHECK(out.kind == (mode == 0 ? engine::SubmitKind::Rejected : engine::SubmitKind::Unknown));
        CHECK(out.order.status == (mode == 0 ? OrderStatus::Rejected : OrderStatus::NeedsReview));
        if (mode == 0) CHECK_FALSE(engine::outstanding_evidence(*e.ctx, out.order));
    }
}

TEST_CASE("P2-01 direct averages are bare and full-quantity SDK aggregates require coherent deals") {
    Book e;
    auto o = e.add("vector");
    const auto plain = e.echo(o, TradeStatus::Filled, 10, "100");
    for (int mode = 0; mode < 8; ++mode) {
        auto t = plain;
        auto row = o;
        if (mode == 1) t.deals_qty = t.filled_qty;
        if (mode == 2) t.exact_cum_gross = money("1000");
        if (mode == 3) t.exact_cum_value = money("1000");
        if (mode == 4) t.sdk_deal_avg = ratio("100");
        if (mode == 5) t.deal_min_price = ratio("100");
        if (mode == 6) t.deal_max_price = ratio("100");
        if (mode == 7) t.deals.push_back({Shares::of(2), px("100"), ratio("100"), "1", 0, 0, ratio("2")});
        engine::normalize_fill_price(t, row, false);
        CHECK(t.price_is_tentative == (mode != 0));
    }
    auto t = plain;
    t.deals_qty = t.filled_qty;
    t.exact_cum_gross = money("1000");
    t.deals = {{Shares::of(4), px("97"), ratio("97"), "1", 0, 0, ratio("4")}};
    CHECK_FALSE(engine::proven_fill_price(t));
    t.deals.push_back({Shares::of(6), px("102"), ratio("102"), "2", 0, 0, ratio("6")});
    CHECK(engine::proven_fill_price(t));
    t.deals.back().exact_price = ratio("102.01");
    CHECK_FALSE(engine::proven_fill_price(t));
    t.exact_avg_fill_price = ratio("100");
    CHECK_FALSE(engine::proven_fill_price(t));
}

struct Tw : Book {
    explicit Tw(BrokerType type = BrokerType::ShioajiTwSim) : Book(type) {
        clock.set_utc_ms(tpe("2026-12-15", 10, 30));
        set_cash(money("1000000"));
        mock->limits = {px("90"), px("110")};
        for (const auto* sym : {"2317", "2330"}) {
            mock->refs[sym] = px("100");
            m4b::set_quote(*this, sym, "100", true);
        }
    }
    engine::ManualOrderRequest request(Action side, int qty, const char* limit = "100") {
        engine::ManualOrderRequest r;
        r.symbol = "2317";
        r.quantity = Shares::of(qty);
        r.action = side;
        r.tif = TifType::Rod;
        r.limit_price = px(limit);
        r.idempotency_key = "r20-manual-0001";
        return r;
    }
    storage::QueuedCompensationOrder comp(int qty = 1200) {
        storage::QueuedCompensationOrder c;
        c.id = "comp-wave20-original";
        c.intent_id = "wave20-intent";
        c.symbol = "2317";
        c.original_trigger_price = px("100");
        c.max_buy_limit_price = px("101");
        c.budget_cap_usd = money("125000");
        c.quantity = Shares::of(qty);
        c.tif = TifType::Rod;
        c.created_at = ctx->now_iso();
        return c;
    }
    storage::QueuedCompensationOrder basket_comp(int qty) {
        basket::CreateEtfRequest req;
        req.ticker = "WAVE";
        req.name = "測試籃子";
        req.constituents = {{"2317", ratio("50"), "", ""}, {"2330", ratio("50"), "", ""}};
        auto c = comp(qty);
        c.source = CompSource::CustomEtf;
        c.bot_id = basket::create_custom_etf(*ctx, req).at("id").get<std::string>();
        c.leg_type = storage::LegType::CustomEtf;
        c.etf_basket_id = "wave20";
        c.basket_budget_usd = c.budget_cap_usd;
        return c;
    }
    void flush() { (void)basket::process_custom_etf_compensations(*ctx, *gw, true); }
};

void inventory(engine::EngineContext& ctx, int qty, int locked, const char* price = "100") {
    storage::ManualPosition p;
    p.symbol = "2317";
    p.shares = Shares::of(qty);
    p.avg_cost = px(price);
    p.total_cost_basis = p.pure_cost.emplace(engine::notional_2dp(p.avg_cost, p.shares));
    ctx.db().save_manual_position(p, ctx.now_iso());
    if (locked) engine::record_manual_t0_transfer_lock(ctx, p.symbol, Shares::of(locked));
}

TEST_CASE("P1-07 each exchange order reserves the higher commission before rebates, including mixed lots") {
    Tw e(BrokerType::PaperTw);
    e.settings.tw_common_lot_min_fee_twd = money("1");
    e.settings.tw_fee_discount = ratio("1");
    e.mock->limits = {px("9"), px("11")};
    m4b::set_quote(e, "2317", "10", true);
    const auto r = e.request(Action::Buy, 1000, "10");
    e.set_cash(money("10019"));
    const auto preview = engine::preview_spot_order(*e.ctx, r);
    CHECK(preview.at("fees").at("net_settlement_usd") == 10014);
    CHECK(preview.at("effective_required_usd") == 10020);
    CHECK(preview.at("remaining_cash_after_usd") == -1);
    CHECK(preview.at("sufficient_funds") == false);
    CHECK(preview.at("max_buyable_shares") == 999);
    const auto blocked = engine::place_spot_order(*e.ctx, *e.gw, r);
    CHECK(blocked.at("execution_summary").at("blocked_shares") == 1000);
    CHECK(e.mock->place_calls == 0);
    e.set_cash(money("10020"));
    REQUIRE(engine::place_spot_order(*e.ctx, *e.gw, r).at("submitted") == true);
    CHECK(engine::buy_reservations(*e.ctx, e.settings).all == money("10020"));
    e.settings.tw_fee_discount = ratio("0.2");
    const auto reserve = [&](int qty, const char* price) {
        return engine::buy_cash_reserve_net(*e.ctx, Shares::of(qty), px(price), "2317", {}, e.settings);
    };
    CHECK(reserve(1000, "100") == money("100142"));
    CHECK(reserve(1001, "10") == money("10031"));
    e.settings.tw_common_lot_min_fee_twd = money("31");
    CHECK(reserve(1000, "10") == money("10031"));
}

TEST_CASE("P2-03 TW 125/500 at 100 retains the fee difference 71 - 17, including the rounding dollar") {
    Tw e(BrokerType::ShioajiTwLive);
    e.settings.tw_fee_discount = ratio("1");
    auto o = e.add("partial-reserve", 500, "100");
    o.symbol = "2317";
    o.tif = TifType::Rod;
    e.ledger->save_order(o);
    (void)engine::process_single_order_update(*e.ctx, e.echo(o, TradeStatus::PartiallyFilled, 125, "100"));
    o = e.current(o);
    REQUIRE(o.booked_fee_usd == money("17"));
    CHECK(engine::estimated_remaining_settlement(*e.ctx, o) == money("37554"));
    const auto open = engine::buy_reservations(*e.ctx, e.settings);
    CHECK(open.all == money("37554"));
    CHECK(open.open_buy_gross == money("37500"));
    BrokerAccountBalance b;
    b.currency = "TWD";
    b.available_cash = money("1000000");
    b.total_cash = b.available_cash;
    b.settlement_verified = true;
    b.raw_status = "verified_empty";
    CHECK(engine::tw_combined_payable(*e.ctx, b, {}).statutory + open.all == money("50071"));
}

TEST_CASE("P2-04 negative sell proceeds stay signed in aggregate, actual lot, note and realized PnL") {
    Tw e(BrokerType::PaperTw);
    e.settings.tw_odd_lot_min_fee_twd = money("4");
    e.mock->limits = {px("1.8"), px("2.2")};
    m4b::set_quote(e, "2317", "2", true);
    inventory(*e.ctx, 1, 0, "2");
    engine::FeeArgs fa;
    fa.actual_lot = core::OrderLot::IntradayOdd;
    CHECK(e.ctx->calc_fees(Action::Sell, Shares::of(1), px("2"), "2317", fa).net_settlement == money("-2"));
    const auto r = e.request(Action::Sell, 1, "2");
    const auto p = engine::preview_spot_order(*e.ctx, r);
    CHECK(p.at("fees").at("net_settlement_usd") == -2);
    CHECK(p.at("fees").at("cash_delta_usd") == -2);
    CHECK(p.at("estimated_realized_pnl_usd") == -4);
    CHECK(p.at("remaining_cash_after_usd") == 999998);
    const auto result = engine::place_spot_order(*e.ctx, *e.gw, r);
    CHECK(result.at("order").at("note").get<std::string>().find("實扣") != std::string::npos);
}

void intraday(market::MarketSessionInfo& s) {
    s.is_rth = s.can_execute_rth_now = true;
    s.is_closing_auction = s.is_preopen_auction = false;
}

TEST_CASE("P1-08 P2-05 HTTP validates the preview before either child and replays a saved T+1 plus unknown") {
    m4capi::Rig rig;
    auto mock = std::make_shared<m4a::MockBroker>(BrokerType::PaperTw);
    mock->quotes["2317"] = px("100");
    mock->limits = {px("90"), px("110")};
    mock->results.push_back(m4a::result(OrderOutcome::Unknown, "unclear", "timeout"));
    (void)rig.srv->manager().actor(BrokerType::PaperTw).post_sync([&](engine::EngineContext& ctx, engine::OrderGateway&) {
        ctx.replace_broker(mock);
        ctx.set_recovery_complete(true);
        ctx.runtime().session_overlay = intraday;
        inventory(ctx, 2000, 1000);
        return 0;
    });
    auto& db = rig.srv->context().store.ledger(BrokerType::PaperTw);
    Json req{{"symbol", "2317"}, {"action", "SELL"}, {"quantity", 2000}, {"limit_price", 100}, {"tif", "ROD"}};
    const auto plan = rig.post("/api/spot/preview", req, "paper_tw");
    REQUIRE(plan.status == 200);
    REQUIRE(plan.json.at("immediate_quantity") == 1000);
    req["expected_immediate_quantity"] = plan.json.at("immediate_quantity");
    req["expected_t1_deferred_quantity"] = plan.json.at("t1_deferred_quantity");
    req["expected_target_et_date"] = plan.json.at("target_et_date");
    req["idempotency_key"] = "r20-http-split-0001";
    for (int mode = 0; mode < 5; ++mode) {
        Json stale = req;
        if (mode == 0) stale["expected_immediate_quantity"] = 0;
        if (mode == 1) stale["expected_t1_deferred_quantity"] = 0;
        if (mode == 2) stale["expected_target_et_date"] = "2001-01-01";
        if (mode == 3) stale.erase("expected_target_et_date");
        if (mode == 4) stale.erase("expected_immediate_quantity");
        const auto refusal = rig.post("/api/spot/order", stale, "paper_tw");
        CHECK(refusal.status == (mode < 3 ? 409 : 400));
        if (mode < 3) CHECK(refusal.json.at("code") == "split_plan_changed");
        CHECK(refusal.detail().find("重新整理") != std::string::npos);
        CHECK(db.list_compensation_orders().empty());
        CHECK(db.list_orders(10).empty());
        CHECK(mock->place_calls == 0);
    }
    auto invalid = req;
    invalid["expected_immediate_quantity"] = -1;
    CHECK(rig.post("/api/spot/order", invalid, "paper_tw").status == 422);
    for (int repeat = 0; repeat < 2; ++repeat) {
        const auto res = rig.post("/api/spot/order", req, "paper_tw");
        REQUIRE(res.status == 400);
        CHECK(res.header("x-order-outcome") == "unknown");
        CHECK_FALSE(res.json.contains("definitely_unsent"));
        CHECK(res.json.at("compensation").at("quantity") == 1000);
        CHECK(res.json.at("execution_summary").at("unknown_shares") == 1000);
        CHECK(res.json.at("execution_summary").at("unsent_shares") == 0);
        CHECK(res.json.at("requested_quantity") == 2000);
        CHECK(mock->place_calls == 1);
        CHECK(db.list_compensation_orders().size() == 1);
    }
}

TEST_CASE("P2-05 a market close during planning leaves no deferred order") {
    Tw e(BrokerType::PaperTw);
    inventory(*e.ctx, 2000, 1000);
    e.mock->quote_hook = [&](const std::string&) -> std::optional<feeds::Quote> {
        e.clock.set_utc_ms(tpe("2026-12-15", 13, 31));
        return std::nullopt;
    };
    const auto req = e.request(Action::Sell, 2000);
    CHECK_THROWS_AS(engine::place_spot_order(*e.ctx, *e.gw, req), engine::ConflictError);
    CHECK(e.ledger->list_compensation_orders().empty());
    CHECK(e.mock->place_calls == 0);
}

TEST_CASE("P2-05 a failure after the durable pre-write returns all saved legs without resubmission") {
    for (bool deferred : {true, false}) {
        Tw e(BrokerType::PaperTw);
        inventory(*e.ctx, 1500, deferred ? 500 : 0);
        const auto req = e.request(Action::Sell, 1500);
        e.ctx->before_place_hook = [&](const auto& o) {
            if (deferred || o.quantity == Shares::of(500)) throw std::runtime_error("interrupted");
        };
        for (int i = 0; i < 2; ++i) {
            const auto receipt = engine::place_spot_order(*e.ctx, *e.gw, req);
            CHECK(receipt.at("unknown") == true);
            CHECK(receipt.contains("compensation") == deferred);
            CHECK(receipt.at("execution_summary").at("unknown_shares") == (deferred ? 1000 : 500));
            CHECK(receipt.at("execution_summary").at("remaining_quantity") == (deferred ? 0 : 1000));
            CHECK(e.mock->place_calls == (deferred ? 0 : 1));
            e.reopen();
        }
    }
}

TEST_CASE("P2-05 a timeout snapshot keeps the deferred sell and treats unstarted legs as in flight") {
    Tw e(BrokerType::PaperTw);
    inventory(*e.ctx, 2000, 500);
    const auto req = e.request(Action::Sell, 2000);
    std::optional<Json> snapshot;
    e.ctx->before_place_hook = [&](const auto&) {
        if (!snapshot) snapshot = engine::saved_spot_receipt(*e.ledger, req.idempotency_key, req.quantity);
    };
    const auto result = engine::place_spot_order(*e.ctx, *e.gw, req);
    REQUIRE(snapshot);
    CHECK(snapshot->at("compensation").at("id") == result.at("compensation").at("id"));
    CHECK(snapshot->at("execution_summary").at("unknown_shares") == 1500);
    CHECK(snapshot->at("execution_summary").at("unsent_shares") == 0);
    CHECK(result.at("execution_summary").at("remaining_quantity") == 1500);
    CHECK(e.mock->place_calls == 2);
}

TEST_CASE("P2-07 HTTP marks a single blocked order definitely unsent and leaves the key retryable") {
    m4capi::Rig rig;
    auto mock = std::make_shared<m4a::MockBroker>(BrokerType::ShioajiSim);
    mock->healthy = false;
    auto& actor = rig.srv->manager().actor(BrokerType::ShioajiSim);
    (void)actor.post_sync([&](engine::EngineContext& ctx, engine::OrderGateway&) {
        ctx.replace_broker(mock);
        ctx.runtime().session_overlay = intraday;
        ctx.set_recovery_complete(true);
        auto& q = mock->full_quotes["NVDA"];
        q.symbol = "NVDA";
        q.price = q.prev_close = px("100");
        q.rth_session_ready = true;
        q.source = feeds::QuoteSource::ShioajiUs;
        q.origin = feeds::QuoteOrigin::StreamTick;
        q.ts_utc_ms = ctx.now_ms();
        auto pools = ctx.pools();
        pools.broker_cash_usd = money("50000");
        ctx.save_pools(pools, true);
        return 0;
    });
    const Json req{{"symbol", "NVDA"}, {"quantity", 10}, {"action", "BUY"}, {"limit_price", 100},
                   {"idempotency_key", "r20-offline-order"}};
    const auto response = rig.post("/api/spot/order", req, "shioaji_sim");
    REQUIRE(response.status == 503);
    CHECK(response.json.at("definitely_unsent") == true);
    CHECK(response.json.at("execution_summary").at("blocked_shares") == 10);
    CHECK(response.header("x-order-outcome").empty());
    CHECK(mock->place_calls == 0);
    mock->healthy = true;
    const auto retry = rig.post("/api/spot/order", req, "shioaji_sim");
    CHECK(retry.status == 200);
    CHECK(mock->place_calls == 1);
}


TEST_CASE("P2-02 basket budget includes an executed sibling older than the newest 100 rows") {
    Tw e;
    auto a = e.basket_comp(1000);
    a.basket_budget_usd = money("105000");
    e.ledger->save_compensation_order(a, a.created_at);
    e.flush();
    REQUIRE(e.mock->placed.size() == 1);
    REQUIRE(e.mock->placed.front().quantity == Shares::of(1000));
    for (int i = 1; i <= 110; ++i) {
        auto filler = e.comp(1);
        filler.id = "unrelated-" + std::to_string(i);
        filler.created_at = core::format_iso_utc(e.ctx->now_ms() + i);
        filler.status = CompStatus::Executed;
        e.ledger->save_compensation_order(filler, filler.created_at);
    }
    auto b = a;
    b.id = "comp-wave20-later";
    b.symbol = "2330";
    b.leg_index = 1;
    b.quantity = Shares::of(500);
    b.created_at = core::format_iso_utc(e.ctx->now_ms() + 111);
    e.ledger->save_compensation_order(b, b.created_at);
    CHECK(e.ledger->list_compensation_orders_by_basket("wave20").size() == 2);
    e.flush();
    REQUIRE(e.mock->placed.size() == 2);
    CHECK(e.mock->placed.back().quantity.count() >= 40);
    CHECK(e.mock->placed.back().quantity.count() < 50);
}

TEST_CASE("P2-08 spot, bot and custom ETF apply the same retry policy to split remainders") {
    for (const auto source : {CompSource::Spot, CompSource::Bot, CompSource::CustomEtf}) {
        for (int mode = 0; mode < 4; ++mode) {
            CAPTURE(mode);
            Tw e;
            auto c = e.comp();
            c.source = source;
            c.retry_count = mode == 2 ? 3 : 2;
            c.status = CompStatus::Processing;
            if (source != CompSource::Spot) c.bot_id = "bot-wave20";
            e.ledger->save_compensation_order(c, c.created_at);
            auto sent = e.add("sent", 1000);
            sent.symbol = c.symbol;
            sent.comp_id = c.id;
            e.ledger->save_order(sent);
            auto rejected = e.add("last", 200);
            rejected.symbol = c.symbol;
            rejected.comp_id = c.id;
            rejected.status = mode == 3 ? OrderStatus::Cancelled : OrderStatus::Rejected;
            if (mode == 3) rejected.filled_quantity = Shares::of(50);
            rejected.reject_category = mode == 1 || mode == 2 ? RejectCategory::RateLimited : RejectCategory::CashOrQuotaLimit;
            e.ledger->save_order(rejected);
            (void)engine::finalize_executed_with_shortfall(*e.ctx, c, c.quantity,
                    sent.quantity + rejected.filled_quantity, "拆單", false);
            REQUIRE(e.ledger->get_compensation_order(c.id)->status == CompStatus::Executed);
            const auto rem = e.ledger->get_compensation_order(c.id + "-rem");
            REQUIRE(rem.has_value() == (mode == 1));
            if (rem) {
                CHECK(rem->quantity == Shares::of(200));
                CHECK(rem->retry_count == 3);
                CHECK(rem->intent_id == c.intent_id);
                CHECK(rem->max_buy_limit_price == c.max_buy_limit_price);
                CHECK(engine::rejection_cooling_down(*e.ctx, *rem));
            }
        }
    }
}

TEST_CASE("P2-08 a real queued spot split cannot recover a permanently refused second child as unsent") {
    Tw e;
    auto c = e.comp();
    e.ledger->save_compensation_order(c, c.created_at);
    e.mock->on_place = [&](const BrokerOrderRequest&) {
        if (e.mock->place_calls == 2) e.mock->results.push_back(m4a::result(OrderOutcome::Rejected, "denied", "insufficient funds"));
    };
    (void)engine::process_compensation_queue(*e.ctx, *e.gw, true);
    REQUIRE(e.mock->placed.size() == 2);
    CHECK(e.ledger->get_compensation_order(c.id)->status == CompStatus::Executed);
    e.reopen();
    (void)engine::process_compensation_queue(*e.ctx, *e.gw, true);
    CHECK_FALSE(e.ledger->get_compensation_order(c.id + "-rem"));
    CHECK(e.mock->placed.size() == 2);
}

TEST_CASE("P2-09 a late ETF refusal retries just the rejected leg within its budget and cooldown, once") {
    Tw e;
    auto c = e.basket_comp(1200);
    c.retry_count = 2;
    e.ledger->save_compensation_order(c, c.created_at);
    e.flush();
    REQUIRE(e.ledger->get_compensation_order(c.id)->status == CompStatus::Executed);
    const auto legs = e.ledger->find_orders_by_comp_id(c.id);
    REQUIRE(legs.size() == 2);
    const auto& odd = legs[0].quantity == Shares::of(200) ? legs[0] : legs[1];
    REQUIRE(odd.status == OrderStatus::Submitted);
    auto t = e.echo(odd, TradeStatus::Rejected);
    t.message = "rate limit";
    e.mock->statuses[odd.broker_order_id] = t;
    (void)engine::sync_broker_orders(*e.ctx, true, true);
    REQUIRE(e.current(odd).status == OrderStatus::Rejected);
    e.reopen();
    (void)engine::process_single_order_update(*e.ctx, t);
    const auto retry = e.ledger->get_compensation_order(c.id + "-retry").value();
    CHECK(retry.quantity == Shares::of(200));
    CHECK(retry.retry_count == 3);
    const auto& common = legs[0].quantity == Shares::of(1000) ? legs[0] : legs[1];
    const auto committed = engine::buy_cash_reserve_net(*e.ctx, common.quantity, common.limit_price, common.symbol, {}, e.settings);
    CHECK(retry.budget_cap_usd == c.budget_cap_usd - committed);
    CHECK(retry.basket_budget_usd == c.basket_budget_usd);
    CHECK(retry.max_buy_limit_price == c.max_buy_limit_price);
    CHECK(retry.intent_id == c.intent_id);
    CHECK(retry.etf_basket_id == c.etf_basket_id);
    REQUIRE_FALSE(retry.rolled_order_ids.empty());
    CHECK(retry.rolled_order_ids.back() == odd.id);
    CHECK(retry.next_retry_at == core::format_iso_utc(e.ctx->now_ms() + 60'000));
    e.flush();
    CHECK(e.mock->placed.size() == 2);
    e.clock.advance_ms(60'001);
    m4b::set_quote(e, "2317", "100", true);
    e.flush();
    e.flush();
    REQUIRE(e.mock->placed.size() == 3);
    CHECK(e.mock->placed.back().quantity == Shares::of(200));
    CHECK(e.ledger->list_compensation_orders_by_basket("wave20").size() == 2);
    CHECK(e.ledger->get_compensation_order(retry.id)->status == CompStatus::Executed);
}

TEST_CASE("P2-09 late zero-fill spot refusal retains limits and honors cancellation, cap and category") {
    for (int mode = 0; mode < 4; ++mode) {
        Tw e;
        auto c = e.comp(200);
        c.status = CompStatus::Executed;
        c.retry_count = mode == 1 ? 3 : 0;
        e.ledger->save_compensation_order(c, c.created_at);
        auto o = e.add("accepted", 200);
        o.symbol = c.symbol;
        o.comp_id = c.id;
        o.user_cancel_requested = mode == 3;
        e.ledger->save_order(o);
        auto t = e.echo(o, TradeStatus::Rejected);
        t.message = mode == 2 ? "insufficient funds" : "rate limit";
        (void)engine::process_single_order_update(*e.ctx, t);
        (void)engine::process_single_order_update(*e.ctx, t);
        const auto retry = e.ledger->get_compensation_order(c.id + "-retry");
        REQUIRE(retry.has_value() == (mode == 0));
        if (retry) {
            CHECK(retry->max_buy_limit_price == c.max_buy_limit_price);
            CHECK(retry->budget_cap_usd == c.budget_cap_usd);
            CHECK(retry->quantity == c.quantity);
            CHECK(retry->retry_count == 1);
        }
    }
}

TEST_CASE("P2-12 TW deferred LMT ROD can enter the auction, MKT waits until the regular open") {
    for (const bool market_order : {false, true}) {
        Tw e(BrokerType::PaperTw);
        inventory(*e.ctx, 1000, 1000);
        auto r = e.request(Action::Sell, 1000);
        if (market_order) {
            r.order_type = OrderKind::Mkt;
            r.limit_price.reset();
        }
        const auto scheduled = market_order ? "2026-12-16 09:00" : "2026-12-16 08:30";
        auto plan = engine::preview_spot_order(*e.ctx, r);
        CHECK(plan.at("scheduled_open_tw") == scheduled);
        auto receipt = engine::place_spot_order(*e.ctx, *e.gw, r);
        CHECK(receipt.at("compensation").at("scheduled_open_tw") == scheduled);
        CHECK(receipt.at("execution_summary").at("unsent_shares") == 0);
        const auto id = receipt.at("compensation").at("id").get<std::string>();
        const auto c = e.ledger->get_compensation_order(id).value();
        auto sweep = [&](int h, int m) {
            e.clock.set_utc_ms(tpe("2026-12-16", h, m));
            m4b::set_quote(e, "2317", "100", true);
            (void)engine::process_compensation_queue(*e.ctx, *e.gw, true);
        };
        sweep(8, 29);
        CHECK(engine::before_deferred_exit(*e.ctx, c));
        CHECK(e.mock->placed.empty());
        sweep(8, 30);
        CHECK(engine::before_deferred_exit(*e.ctx, c) == market_order);
        CHECK(e.mock->placed.size() == (market_order ? 0 : 1));
        sweep(9, 5);
        CHECK_FALSE(engine::before_deferred_exit(*e.ctx, c));
        CHECK(e.mock->placed.size() == 1);
    }
}
}  // TEST_SUITE
}  // namespace
