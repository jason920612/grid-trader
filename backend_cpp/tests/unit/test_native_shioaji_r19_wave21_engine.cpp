// R21 Pass 2A. Only scripted broker replies, an isolated test ledger and loopback HTTP.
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

#include "engine/etf/etf_trade.hpp"
#include "engine/order_cancel.hpp"
#include "engine/reverse_fill.hpp"
#include "engine/tw_schedule.hpp"
#include "engine/typhoon.hpp"
#include "engine/tentative_price.hpp"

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
    auto raw = fixture::trade(false, "R21", state, qty, state == "Cancelled" ? 6 : 0);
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
    bool omit_next{false};
    Book e{BrokerType::ShioajiSim};
    storage::OrderRecord order;

    explicit Adapter(const std::string& state, bool deals = true) : wire(execution_wire(state, "100", deals)) {
        h.tr->handler = [this](const std::string& method, const FeedJson&) -> RpcResult {
            if (method == "session.open") return fixture::opened();
            if (method == "order.cancel") {
                ++cancels;
                wire = execution_wire("Cancelled", "99");
                auto response = wire;
                response["cancel_dispatched"] = response["cancel_verified"] = true;
                return response;
            }
            if (method == "order.sync" && std::exchange(omit_next, false))
                return FeedJson{{"trades", FeedJson::array()}};
            return FeedJson{{"trades", FeedJson::array({wire})}};
        };
        e.broker = h.make(false);
        e.rebuild();
        REQUIRE(e.broker->connect().connected);
        e.broker->complete_strand_resync(e.broker->session_generation());
        order = e.add("adapter", 10, "180.25");
        order.symbol = "AAPL";
        order.broker_order_id = "R21";
        e.ledger->save_order(order);
        poll(false);
    }
    void poll(bool periodic = true) { (void)engine::sync_broker_orders(*e.ctx, periodic, true); }
};

TEST_SUITE("native_shioaji_r19_wave21_engine") {
TEST_CASE("R19-01 a gap or a cold cancel preflight compares the first 99 with the booked 100") {
    // Cross both cache states with a first 99 seen either by settlement sync or by cancel preflight.
    for (int mode = 0; mode < 4; ++mode) {
        CAPTURE(mode);
        const bool cold = mode % 2 != 0;
        Adapter a("PartFilled");
        auto& e = a.e;
        const auto& o = a.order;
        REQUIRE(e.current(o).notional_usd == money("400"));
        if (cold) {
            e.broker = a.h.make(false);
            e.reopen();
            REQUIRE(e.broker->connect().connected);
            e.broker->complete_strand_resync(e.broker->session_generation());
        } else {
            a.omit_next = true;
            a.poll(false);
        }
        a.omit_next = mode >= 2;
        a.wire = execution_wire("PartFilled", "99");
        const auto pending = engine::cancel_order_by_id(*e.ctx, o.id);
        CHECK(pending.at("cancel_dispatch_state") == "unsent");
        CHECK(e.current(o).user_cancel_requested);
        CHECK(e.current(o).status == OrderStatus::NeedsReview);
        CHECK(e.current(o).notional_usd == money("400"));
        CHECK(e.ledger->get_kv("price_conflict:" + o.id) == "corroboration");
        CHECK(e.ledger->get_kv("evidence_pending:" + o.id));
        CHECK_FALSE(e.ledger->get_kv("unverified_cancel:" + o.id));
        CHECK(a.cancels == 0);
        a.poll();
        a.poll();
        CHECK(correction_count(e) == 1);
        CHECK(a.cancels == 1);
        CHECK(e.current(o).status == OrderStatus::Cancelled);
        CHECK(e.current(o).filled_quantity == Shares::of(4));
        CHECK(e.current(o).notional_usd == money("396"));
        CHECK_FALSE(e.ledger->get_kv("price_conflict:" + o.id));
        CHECK_FALSE(e.ledger->get_kv("evidence_pending:" + o.id));
    }
}

TEST_CASE("R19-01 an Unsent preflight with only raw evidence still latches price and keeps cancel intent") {
    Book e;
    auto o = e.add("raw");
    auto u = e.echo(o, TradeStatus::PartiallyFilled, 4, "100");
    (void)engine::process_single_order_update(*e.ctx, u);
    o = e.current(o);
    o.user_cancel_requested = true;
    BrokerCancelOutcome co{false, "preflight", CancelDispatchState::Unsent};
    u.avg_fill_price.reset();
    u.raw_avg_fill_price = ratio("99");
    co.observed_trade = u;
    std::vector<engine::EngineEvent> events;
    REQUIRE(engine::record_cancel_evidence(*e.ctx, o, co, events));
    CHECK(e.current(o).user_cancel_requested);
    CHECK(e.ledger->get_kv("price_conflict:" + o.id));
    CHECK(e.ledger->get_kv("evidence_pending:" + o.id));
    CHECK_FALSE(e.ledger->get_kv("unverified_cancel:" + o.id));
}

TEST_CASE("R19-02 two identical unsequenced deals cannot double the observed floor or block a later cancel") {
    Book e;
    const auto o = e.add("duplicates");
    auto bad = e.echo(o, TradeStatus::Unknown, 4, "100");
    bad.exact_filled_qty = ratio("4");
    bad.deals_qty = Shares::of(8);
    bad.priced_filled_qty = ratio("8");
    bad.deal_conflict = bad.deal_data_anomaly = true;
    bad.deals = {{Shares::of(4), px("100"), ratio("100"), "", 0, 0, ratio("4")},
                 {Shares::of(4), px("100"), ratio("100"), "", 0, 0, ratio("4")}};
    SUBCASE("the adapter retained the cumulative quantity") { CHECK(bad.filled_qty == Shares::of(4)); }
    SUBCASE("even a legacy inflated whole count is bounded by the explicit cumulative evidence") {
        bad.filled_qty = Shares::of(8);
    }
    CHECK(engine::observed_execution_quantity(bad) == ratio("4"));
    (void)engine::process_single_order_update(*e.ctx, bad);
    CHECK(engine::cancel_fill_floor(*e.ctx, e.current(o)) <= ratio("4"));
    auto clean = e.echo(o, TradeStatus::PartiallyFilled, 4, "100");
    clean.exact_filled_qty = clean.priced_filled_qty = ratio("4");
    clean.deals_qty = Shares::of(4);
    clean.exact_avg_fill_price = clean.raw_avg_fill_price = ratio("100");
    clean.exact_cum_gross = money("400");
    clean.deals = {bad.deals.front()};
    (void)engine::process_single_order_update(*e.ctx, clean);
    REQUIRE(e.current(o).status == OrderStatus::PartiallyFilled);
    CHECK(e.current(o).notional_usd == money("400"));
    e.mock->statuses[o.broker_order_id] = clean;
    clean.status = TradeStatus::Cancelled;
    auto& co = e.mock->cancel_observation.emplace(true, "verified", CancelDispatchState::Dispatched);
    co.observed_trade = clean;
    (void)engine::cancel_order_by_id(*e.ctx, o.id);
    CHECK(e.mock->cancel_calls == 1);
    CHECK(e.current(o).status == OrderStatus::Cancelled);
    CHECK(e.current(o).quantity - e.current(o).filled_quantity == Shares::of(6));
}

TEST_CASE("R19-11 the direct average shortcut accepts only a plain average") {
    Book e;
    auto u = e.echo(e.add("plain"), TradeStatus::PartiallyFilled, 4, "100");
    REQUIRE(engine::plain_direct_avg(u));
    SUBCASE("quantity") { u.exact_filled_qty = ratio("4"); }
    SUBCASE("gross") { u.exact_cum_gross = money("400"); }
    SUBCASE("deal quantity") { u.deals_qty = Shares::of(4); }
    SUBCASE("deal rows") { u.deals.emplace_back(); }
    CHECK_FALSE(engine::plain_direct_avg(u));
}

// Keep all timestamps identical. The fill rowid, including the later chunk of A, breaks ties.
struct Us : Book {
    Us() {
        set_cash(money("100000"));
        settings.monthly_fee_cap_usd = money("50000");
        settings.fee_rate_pct = ratio("0.08");
        settings.overflow_fee_rate_pct = ratio("1");
        fill(buy("prior", "MSFT", 490), 490);
        REQUIRE(ctx->monthly_volume() == money("49000"));
    }
    storage::OrderRecord buy(const std::string& id, const std::string& symbol, int qty = 10) {
        // The ledger's indexed symbol is immutable after the first insert.
        auto row = m4a::draft(symbol, Action::Buy, qty, "110");
        row.id = id;
        row.broker_order_id = "BRK-" + id;
        row.broker_type = ctx->account();
        row.status = OrderStatus::Submitted;
        row.submitted_et_date = row.effective_et_date = ctx->session().et_date_str;
        row.created_at = ctx->now_iso();
        row.updated_at = row.created_at;
        ledger->save_order(row);
        return row;
    }
    void fill(const storage::OrderRecord& o, int qty) {
        const auto status = o.quantity == Shares::of(qty) ? TradeStatus::Filled : TradeStatus::PartiallyFilled;
        (void)engine::process_single_order_update(*ctx, echo(o, status, qty, "100"));
        REQUIRE(current(o).filled_quantity == Shares::of(qty));
    }
};

TEST_CASE("R19-06 price correction refunds A at its historical tier and re-prices eligible B only") {
    for (int protection = 0; protection < 3; ++protection) {
        CAPTURE(protection);
        Us e;
        auto a = e.buy("a", "NVDA");
        auto b = e.buy("b", "AAPL");
        e.fill(a, 10);
        e.fill(b, 10);
        a = e.current(a);
        b = e.current(b);
        REQUIRE(a.booked_fee_usd == money("0.80"));
        REQUIRE(b.booked_fee_usd == money("10"));
        if (protection == 1) b.fee_manually_verified = true;
        if (protection == 2) b.manual_fill_snapshot_json = Json{{"fee_only_manual", true}}.dump();
        e.ledger->save_order(b);
        const auto before = e.cash();
        const auto ev = engine::apply_tentative_price_correction(*e.ctx, a, px("99"));
        REQUIRE(ev);
        CHECK(ev->payload.at("cash_delta_usd") == engine::money_json(money("10.01")));
        e.reopen();
        CHECK(e.current(a).booked_fee_usd == money("0.79"));
        CHECK(e.ledger->get_manual_position(a.symbol)->total_cost_basis == money("990.79"));
        const auto fee = money(protection ? "10" : "9.91");
        CHECK(e.current(b).booked_fee_usd == fee);
        CHECK(e.ledger->list_order_fills(b.id).at(0).fee_usd == fee);
        CHECK(e.ledger->get_manual_position(b.symbol)->total_cost_basis == money("1000") + fee);
        CHECK(e.cash() - before == money(protection ? "10.01" : "10.10"));
        CHECK(e.ctx->monthly_volume() == money("50990"));
    }
}

TEST_CASE("R19-06 A1 B A2 consume quota in sequence and sum raw commissions before one order minimum") {
    Us e;
    auto a = e.buy("a", "NVDA");
    const auto b = e.buy("b", "AAPL", 5);
    e.fill(a, 5);
    e.fill(b, 5);
    e.reopen();
    e.fill(a, 10);
    const auto rows = e.ledger->list_order_fills(a.id);
    REQUIRE(rows.size() == 2);
    CHECK(rows[0].fee_usd == money("0.40"));
    CHECK(rows[1].fee_usd == money("5"));
    CHECK(e.current(b).booked_fee_usd == money("0.40"));
    CHECK(e.current(a).booked_fee_usd + e.current(b).booked_fee_usd == money("5.80"));
    a = e.current(a);
    REQUIRE(engine::apply_tentative_price_correction(*e.ctx, a, px("99")));
    // 495 + 500 consumes 995 of the available 1000. A2 has 5 promo and 490 overflow.
    CHECK(e.current(a).booked_fee_usd == money("5.30"));
    CHECK(e.ledger->list_order_fills(a.id).at(1).fee_usd == money("4.90"));
}

TEST_CASE("R19-06 an overflow minimum is shared by all slices of the same order") {
    Us e;
    e.settings.overflow_min_fee_usd = money("8");
    const auto a = e.buy("minimum", "NVDA", 11);
    e.fill(a, 5);
    e.fill(e.buy("between", "AAPL", 5), 5);
    auto projection = e.current(a);
    projection.limit_price = px("100");
    CHECK(engine::estimated_remaining_settlement(*e.ctx, projection) == money("607.60"));
    e.fill(a, 10);
    e.fill(a, 11);
    const auto rows = e.ledger->list_order_fills(a.id);
    REQUIRE(rows.size() == 3);
    CHECK(rows[0].fee_usd == money("0.40"));
    CHECK(rows[1].fee_usd == money("7.60"));
    CHECK(rows[2].fee_usd == Money{});
    CHECK(e.current(a).booked_fee_usd == money("8"));
}

TEST_CASE("R19-06 reversing the earlier manual fill restores B's quota, cash and cost basis") {
    Us e;
    const auto a = e.buy("manual", "NVDA");
    auto req = e.review(a);
    req.fill_price = px("100");
    req.filled_quantity = a.quantity;
    req.idempotency_key = "r21-manual-review";
    REQUIRE(engine::resolve_review_order(*e.ctx, req).at("ok") == true);
    const auto b = e.buy("later", "AAPL");
    e.fill(b, 10);
    REQUIRE(e.current(b).booked_fee_usd == money("10"));
    const auto before = e.cash();
    REQUIRE(engine::reverse_manual_fill(*e.ctx, a.id, "", engine::review_revision(e.current(a))).at("ok") == true);
    e.reopen();
    CHECK(e.ledger->list_order_fills(a.id).empty());
    CHECK(e.current(b).booked_fee_usd == money("0.80"));
    CHECK(e.ledger->list_order_fills(b.id).at(0).fee_usd == money("0.80"));
    CHECK(e.ledger->get_manual_position(b.symbol)->total_cost_basis == money("1000.80"));
    CHECK(e.cash() - before == money("1010"));
    CHECK(e.ctx->monthly_volume() == money("50000"));
}

TEST_CASE("R19-06 a failed downstream write rolls the entire price and fee correction back") {
    Us e;
    auto a = e.buy("first", "NVDA");
    const auto b = e.buy("later", "AAPL");
    e.fill(a, 10);
    e.fill(b, 10);
    a = e.current(a);
    const auto before = e.cash();
    e.ledger->db().exec("CREATE TEMP TRIGGER reject_fee BEFORE UPDATE ON order_fills WHEN OLD.order_id='later' "
                        "BEGIN SELECT RAISE(ABORT,'test rollback'); END");
    CHECK_THROWS_AS(engine::apply_tentative_price_correction(*e.ctx, a, px("99")), storage::SqliteError);
    e.reopen();
    CHECK(e.cash() == before);
    CHECK(e.ledger->list_order_fills(a.id).at(0).notional_usd == money("1000"));
    CHECK(e.current(a).booked_fee_usd == money("0.80"));
    CHECK(e.current(b).booked_fee_usd == money("10"));
    CHECK(e.ledger->get_manual_position(a.symbol)->total_cost_basis == money("1000.80"));
}

struct Tw : Book {
    explicit Tw(BrokerType type = BrokerType::ShioajiTwSim) : Book(type) {
        clock.set_utc_ms(tpe("2026-12-15", 10, 30));
        set_cash(money("1000000"));
        settings.tw_fee_discount = ratio("0.2");
        settings.buy_cash_buffer_pct = {};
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
        r.idempotency_key = "r21-manual-0001";
        return r;
    }
    storage::QueuedCompensationOrder comp(int qty = 1200) {
        storage::QueuedCompensationOrder c;
        c.id = "comp-wave21-original";
        c.intent_id = "wave21-intent";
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
        c.etf_basket_id = "wave21";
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

TEST_CASE("R19-07 basket trims the statutory excess before the first commit, including queued legs") {
    for (const bool queue : {false, true}) {
        Tw e(BrokerType::PaperTw);
        e.set_cash(money("100100"));
        const auto c = e.basket_comp(500);
        basket::TradeRequest req;
        req.tif = TifType::Rod;
        req.budget = money("100100");
        req.slippage_limit_pct = Ratio{};
        req.queue_for_open = queue;
        req.idempotency_key = "r21-etf-trim";
        const auto p = basket::preview_custom_etf_trade(*e.ctx, *c.bot_id, req);
        REQUIRE(p.at("executable_legs_count") == 2);
        CHECK(p.at("total_buy_net_usd") == 99928);
        CHECK(p.at("buy_cash_reserve_usd") == 100042);
        CHECK(p.at("sufficient_funds") == true);
        (void)basket::trade_custom_etf(*e.ctx, *e.gw, *c.bot_id, req);
        if (queue) {
            const auto children = e.ledger->list_compensation_orders();
            REQUIRE(children.size() == 2);
            CHECK(children[0].budget_cap_usd + children[1].budget_cap_usd == money("100042"));
            CHECK(e.mock->place_calls == 0);
        } else {
            REQUIRE(e.mock->placed.size() == 2);
            CHECK(e.mock->placed[0].quantity + e.mock->placed[1].quantity == Shares::of(999));
            CHECK(engine::buy_reservations(*e.ctx, e.settings).all == money("100042"));
        }
    }
}

TEST_CASE("R19-07 an intervening cash hold persists the second leg cursor until it is affordable again") {
    Tw e(BrokerType::PaperTw);
    const auto c = e.basket_comp(500);
    basket::TradeRequest req;
    req.tif = TifType::Rod;
    req.budget = money("100100");
    req.slippage_limit_pct = Ratio{};
    req.idempotency_key = "r21-etf-resume";
    const auto marker = "etf_resume:" + *c.bot_id;
    e.mock->on_place = [&](const BrokerOrderRequest&) {
        if (e.mock->place_calls == 1) e.set_cash(money("90000"));
    };
    const auto p = basket::trade_custom_etf(*e.ctx, *e.gw, *c.bot_id, req);
    REQUIRE(e.mock->place_calls == 1);
    CHECK(p.at("skipped_count") == 1);
    CHECK(e.ledger->get_kv(marker) == req.idempotency_key);
    e.reopen();
    CHECK(basket::resume_pending_baskets(*e.ctx, *e.gw) == 0);
    CHECK(e.ledger->get_kv(marker) == req.idempotency_key);
    e.set_cash(money("100100"));
    REQUIRE(basket::resume_pending_baskets(*e.ctx, *e.gw) == 1);
    CHECK_FALSE(e.ledger->get_kv(marker));
    CHECK(basket::resume_pending_baskets(*e.ctx, *e.gw) == 0);
    REQUIRE(e.mock->placed.size() == 2);
    CHECK(e.mock->placed[0].symbol.value() != e.mock->placed[1].symbol.value());
}

TEST_CASE("R19-08 local only counts the unabsorbed fee exactly once on both sides of completion") {
    Tw e(BrokerType::ShioajiTwLive);
    e.mock->live_balance_check = true;
    e.settings.strict_live_balance_check = false;
    e.set_cash(money("50115"));
    auto o = e.add("local", 500, "100");
    o.symbol = "2317";
    o.tif = TifType::Rod;
    e.ledger->save_order(o);
    const auto check = [&] {
        const auto gate = engine::evaluate_buy_cash_gate(*e.ctx, money("101"));
        CHECK(gate.balance_source == "local_only");
        CHECK(gate.effective_free == money("44"));
        CHECK_FALSE(gate.allowed);
    };
    (void)engine::process_single_order_update(*e.ctx, e.echo(o, TradeStatus::PartiallyFilled, 250, "100"));
    check();
    (void)engine::process_single_order_update(*e.ctx, e.echo(o, TradeStatus::Filled, 500, "100"));
    REQUIRE(e.cash() == money("101"));
    e.reopen();
    check();
    const auto info = engine::compute_safe_withdrawable(*e.ctx);
    CHECK(info.at("local_free_cash_usd") == 44);
    CHECK(info.at("unabsorbed_fee_usd") == 57);
    CHECK(info.at("broker_verified") == false);
    const auto second = engine::place_spot_order(*e.ctx, *e.gw, e.request(Action::Buy, 1));
    CHECK(second.at("execution_summary").at("blocked_shares") == 1);
    CHECK(e.mock->place_calls == 0);
    const auto fees = engine::load_tw_fee_rebate_state(*e.ctx, e.settings, nullptr);
    REQUIRE(engine::consume_tw_fee_rebate_budget(*e.ctx, money("57"), fees));
    e.set_cash(money("44"));
    check();
}

TEST_CASE("R19-19 buy preview separates the discounted estimate and the statutory requirement") {
    Tw e(BrokerType::PaperTw);
    const auto p = engine::preview_spot_order(*e.ctx, e.request(Action::Buy, 500));
    CHECK(p.at("buy_cash_reserve_usd") == 50071);
    CHECK(p.at("fees").at("net_settlement_usd") == 50014);
}

TEST_CASE("R19-21 remaining budget pays the one-share odd-lot minimum on both rem and retry") {
    for (const bool retry : {false, true}) {
        Tw e;
        e.mock->limits = {px("9"), px("11")};
        e.mock->refs["2317"] = px("10");
        m4b::set_quote(e, "2317", "10", true);
        auto c = e.basket_comp(1001);
        c.budget_cap_usd = money("10031");
        c.basket_budget_usd = c.budget_cap_usd;
        c.original_trigger_price = px("10");
        c.max_buy_limit_price = px("10");
        if (!retry) c.status = CompStatus::Processing;
        e.ledger->save_compensation_order(c, c.created_at);
        if (!retry) {
            auto sent = e.add("common", 1000, "10");
            sent.symbol = c.symbol;
            sent.comp_id = c.id;
            e.ledger->save_order(sent);
            (void)engine::finalize_executed_with_shortfall(*e.ctx, c, c.quantity, sent.quantity, "拆單", false);
        } else {
            e.flush();
            const auto legs = e.ledger->find_orders_by_comp_id(c.id);
            REQUIRE(legs.size() == 2);
            const auto& odd = legs[0].quantity == Shares::of(1) ? legs[0] : legs[1];
            auto t = e.echo(odd, TradeStatus::Rejected);
            t.message = "rate limit";
            e.mock->statuses[odd.broker_order_id] = t;
            (void)engine::sync_broker_orders(*e.ctx, true, true);
        }
        const auto child = e.ledger->get_compensation_order(c.id + (retry ? "-retry" : "-rem"));
        REQUIRE(child);
        CHECK(child->quantity == Shares::of(1));
        CHECK(child->budget_cap_usd == money("11"));
        const auto count = e.mock->placed.size();
        e.clock.advance_ms(60'001);
        m4b::set_quote(e, "2317", "10", true);
        e.flush();
        REQUIRE(e.mock->placed.size() == count + 1);
        CHECK(e.mock->placed.back().quantity == Shares::of(1));
    }
}

void intraday(market::MarketSessionInfo& s) {
    s.is_rth = s.can_execute_rth_now = true;
    s.is_closing_auction = s.is_preopen_auction = false;
}

TEST_CASE("R19-09 canonical split confirmation rejects ambiguity before dispatch and reports plan drift") {
    m4capi::Rig rig;
    auto mock = std::make_shared<m4a::MockBroker>(BrokerType::PaperTw);
    mock->quotes["2317"] = px("100");
    mock->limits = {px("90"), px("110")};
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
    req["idempotency_key"] = "r21-http-split-0001";
    req["expected_immediate_shares"] = 1000;
    req["expected_deferred_shares"] = 1000;
    req["expected_deferred_trade_date"] = plan.json.at("target_et_date");
    for (int mode = 0; mode < 7; ++mode) {
        auto invalid = req;
        if (mode == 0) invalid.erase("expected_immediate_shares");
        if (mode == 1) invalid.erase("expected_deferred_shares");
        if (mode == 2) invalid.erase("expected_deferred_trade_date");
        if (mode == 3) invalid["expected_immediate_quantity"] = 0;
        if (mode == 4) invalid["expected_t1_deferred_quantity"] = 0;
        if (mode == 5) invalid["expected_target_et_date"] = "2000-01-01";
        if (mode == 6) invalid["expected_deferred_trade_date"] = "2000-01-01";
        const auto res = rig.post("/api/spot/order", invalid, "paper_tw");
        CHECK(res.status == (mode == 6 ? 409 : 400));
        if (mode == 6) {
            CHECK(res.json.at("code") == "split_plan_changed");
            CHECK(res.json.at("detail").is_string());
        }
        CHECK(db.list_compensation_orders().empty());
        CHECK(mock->place_calls == 0);
    }
    req["expected_immediate_quantity"] = 1000;
    req["expected_t1_deferred_quantity"] = 1000;
    req["expected_target_et_date"] = plan.json.at("target_et_date");
    CHECK(rig.post("/api/spot/order", req, "paper_tw").status == 200);
    CHECK(mock->place_calls == 1);
    CHECK(db.list_compensation_orders().size() == 1);
}

TEST_CASE("R19-10 R19-15 duplicate processing and admission refusal have distinct HTTP semantics") {
    m4capi::Rig rig;
    const auto account = BrokerType::PaperTw;
    auto& guard = rig.srv->write_guard();
    auto slot = guard.acquire(account, "r21-http-busy-0001");
    Json req{{"symbol", "2317"}, {"action", "BUY"}, {"quantity", 1}, {"limit_price", 100}, {"tif", "ROD"},
             {"idempotency_key", "r21-http-busy-0001"}};
    const auto duplicate = rig.post("/api/spot/order", req, "paper_tw");
    CHECK(duplicate.status == 409);
    CHECK(duplicate.header("x-idempotency-state") == "processing");
    CHECK_FALSE(duplicate.json.contains("definitely_unsent"));
    std::vector<std::shared_ptr<api::WriteGuard::Slot>> rest;
    while (guard.inflight(account) < api::kMaxInflightPerAccount) rest.push_back(guard.acquire(account, {}));
    req["idempotency_key"] = "r21-http-busy-0002";
    const auto refused = rig.post("/api/spot/order", req, "paper_tw");
    CHECK(refused.status == 503);
    CHECK(refused.header("retry-after") == "1");
    CHECK(refused.json.at("definitely_unsent") == true);
    CHECK(refused.json.at("detail").is_string());
}

TEST_CASE("R19-13 close or a new trading date after T+1 reservation keeps only the deferred child") {
    for (const bool next : {false, true}) {
        Tw e(BrokerType::PaperTw);
        inventory(*e.ctx, 2000, 1000);
        auto r = e.request(Action::Sell, 2000);
        e.ctx->before_place_hook = [&](const auto&) {
            e.clock.set_utc_ms(next ? tpe("2026-12-16", 10, 30) : tpe("2026-12-15", 15, 0));
        };
        const auto res = engine::place_spot_order(*e.ctx, *e.gw, r);
        CHECK(res.at("definitely_unsent") == true);
        CHECK(res.at("execution_summary").at("blocked_shares") == 1000);
        CHECK(res.contains("compensation"));
        CHECK(e.ledger->list_compensation_orders().size() == 1);
        CHECK(e.mock->place_calls == 0);
    }
}

TEST_CASE("R19-14 R19-16 unpriced immediate MKT plus deferred sell has no zero estimate and waits for 09:00") {
    Tw e(BrokerType::PaperTw);
    inventory(*e.ctx, 2000, 1000);
    auto r = e.request(Action::Sell, 2000);
    r.order_type = OrderKind::Mkt;
    r.limit_price.reset();
    const auto res = engine::place_spot_order(*e.ctx, *e.gw, r);
    CHECK(res.at("execution_summary").at("estimate_unavailable") == true);
    CHECK(res.at("compensation").at("scheduled_open_tw") == "2026-12-16 09:00");
    auto c = e.ledger->list_compensation_orders().at(0);
    CHECK(engine::tw_comp_open_time(c) == "09:00");
    c.order_type = OrderKind::Lmt;
    c.min_sell_floor_price = px("100");
    CHECK(engine::tw_comp_open_time(c) == "08:30");
    c.id += "-lmt";
    e.ledger->save_compensation_order(c, e.ctx->now_iso());
    REQUIRE(engine::roll_forward_queued_reservations(*e.ctx, {2026, 12, 16}).first == 2);
    for (const auto& row : e.ledger->list_compensation_orders()) {
        CHECK(row.target_et_date == "2026-12-17");
        CHECK(row.scheduled_open_tw.find(row.id == c.id ? "08:30" : "09:00") != std::string::npos);
    }
}

TEST_CASE("R19-17 R19-18 a signed US sell preview and actual PnL include the acquisition fee") {
    Book e(BrokerType::Paper);
    e.settings.monthly_fee_cap_usd = {};
    e.settings.overflow_min_fee_usd = money("5");
    e.settings.taf_fee_per_share_usd = ratio("0.000166");
    e.settings.taf_max_fee_usd = money("8.30");
    m4b::set_quote(e, "NVDA", "2", true);
    storage::ManualPosition pos;
    pos.symbol = "NVDA";
    pos.shares = Shares::of(1);
    pos.avg_cost = px("2");
    pos.pure_cost = money("2");
    pos.total_cost_basis = money("2.50");
    e.ledger->save_manual_position(pos, e.ctx->now_iso());
    engine::ManualOrderRequest r;
    r.symbol = pos.symbol;
    r.quantity = pos.shares;
    r.action = Action::Sell;
    r.limit_price = px("2");
    r.idempotency_key = "r21-negative-sell";
    const auto p = engine::preview_spot_order(*e.ctx, r);
    CHECK(p.at("buy_cash_reserve_usd").is_null());
    CHECK(p.at("fees").at("net_settlement_usd") == engine::money_json(money("-3.01")));
    CHECK(p.at("fees").at("cash_delta_usd") == engine::money_json(money("-3.01")));
    CHECK(p.at("estimated_realized_pnl_usd") == engine::money_json(money("-5.51")));
    const auto o = e.add("negative", 1, "2", OrderStatus::Submitted, Action::Sell);
    const auto before = e.cash();
    (void)engine::process_single_order_update(*e.ctx, e.echo(o, TradeStatus::Filled, 1, "2"));
    CHECK(e.cash() - before == money("-3.01"));
    CHECK(e.ledger->total_manual_realized_pnl() == money("-5.51"));
}
}  // TEST_SUITE
}  // namespace
