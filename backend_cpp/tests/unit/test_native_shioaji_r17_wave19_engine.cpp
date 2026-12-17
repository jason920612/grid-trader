// R19 Pass 2A. Synthetic trades and in-memory broker observations only.
#include "native_order_book.hpp"
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"
#include "engine/close_out.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/etf/etf_comp.hpp"
#include "engine/etf/etf_replay.hpp"
#include "engine/previews.hpp"
#include "engine/reservations.hpp"
#include "engine/reverse_fill.hpp"
#include "engine/working_evidence.hpp"
#include "m4c_api_support.hpp"
#include "storage/codec_comp.hpp"
#include "storage/codec_order.hpp"
#include "storage/idempotency.hpp"

namespace {
using namespace gt;
using namespace gt::broker;
using namespace gt::core;
using m4a::ratio;
using engine::Json;
namespace basket = engine::etf;

BrokerTradeStatus priced(Book& e, const storage::OrderRecord& o, TradeStatus status, int qty, const char* price) {
    auto t = e.echo(o, status, qty, price);
    t.exact_avg_fill_price = t.raw_avg_fill_price = ratio(price);
    t.priced_filled_qty = Ratio::from_units(qty);
    t.deals_qty = t.filled_qty;
    t.exact_cum_value = engine::notional_4dp(px(price), t.filled_qty);
    t.exact_cum_gross = engine::r2(*t.exact_cum_value);
    return t;
}

BrokerDeal execution(int qty, const char* price) {
    BrokerDeal d;
    d.qty = Shares::of(qty);
    d.exact_qty = Ratio::from_units(qty);
    d.exact_price = ratio(price);
    d.price = px(price);
    return d;
}

void post(Book& e, const BrokerTradeStatus& t) {
    (void)engine::process_single_order_update(*e.ctx, t, Money{});
}

std::size_t corrections(const Book& e) {
    return static_cast<std::size_t>(std::count_if(e.events.begin(), e.events.end(),
        [](const auto& ev) { return ev.type == "order_price_corrected"; }));
}

struct TwBook : Book {
    explicit TwBook(BrokerType type = BrokerType::ShioajiTwSim, int hour = 10) : Book(type) {
        clock.set_utc_ms(m4a::tpe("2026-12-08", hour, 40));
        set_cash(money("1000000"));
        settings.max_buy_gap_chase_pct = ratio("5");
        mock->limits = {px("90"), px("110")};
        for (const char* sym : {"2317", "2330"}) {
            mock->refs[sym] = px("100");
            m4b::set_quote(*this, sym, "100", hour >= 9);
        }
    }
    storage::OrderRecord order(const std::string& id, int qty, const char* limit, Action side = Action::Buy) {
        auto o = add(id, qty, limit, OrderStatus::Submitted, side);
        o.symbol = "2317";
        o.tif = storage::TifType::Rod;
        return ledger->save_order(o);
    }
    std::string create() {
        basket::CreateEtfRequest c;
        c.ticker = "WAVE";
        c.name = "測試籃子";
        c.constituents = {{"2317", ratio("50"), "", ""}, {"2330", ratio("50"), "", ""}};
        return basket::create_custom_etf(*ctx, c).at("id").get<std::string>();
    }
    storage::QueuedCompensationOrder enqueue(const std::string& id, int qty, int retries = 0) {
        storage::QueuedCompensationOrder c;
        c.id = "comp-r19-01";
        c.source = storage::CompSource::CustomEtf;
        c.bot_id = id;
        c.leg_type = storage::LegType::CustomEtf;
        c.symbol = "2317";
        c.etf_basket_id = "r19";
        c.action = Action::Buy;
        c.original_trigger_price = px("100");
        c.budget_cap_usd = money("125000");
        c.basket_budget_usd = c.budget_cap_usd;
        c.quantity = Shares::of(qty);
        c.tif = storage::TifType::Rod;
        c.retry_count = retries;
        return ledger->save_compensation_order(c, ctx->now_iso());
    }
    void flush() {
        (void)engine::reconcile_unknown_comps(*ctx);
        (void)basket::process_custom_etf_compensations(*ctx, *gw, true);
    }
};

BrokerAccountBalance bank() {
    BrokerAccountBalance b;
    b.currency = "TWD";
    b.available_cash = money("1000000");
    b.total_cash = b.available_cash;
    b.settlement_verified = true;
    b.raw_status = "verified_empty";
    return b;
}

TEST_SUITE("native_shioaji_r17_wave19_engine") {

TEST_CASE("H01 the unpriced suffix remains reserved across missing polls and settles exactly once") {
    Book e;
    e.set_cash(money("500000"));
    const auto o = e.add("volume", 2000, "110");
    post(e, priced(e, o, TradeStatus::PartiallyFilled, 1000, "90"));
    const auto first = e.ledger->list_order_fills(o.id).at(0);
    auto missing = e.echo(o, TradeStatus::Filled, 2000, "90");
    missing.raw_avg_fill_price = ratio("90");
    missing.priced_filled_qty = Ratio::from_units(1000);
    missing.deals_qty = Shares::of(1000);
    missing.unpriced_deals_present = true;
    post(e, missing);
    REQUIRE(e.current(o).filled_quantity == o.quantity);
    CHECK(e.current(o).notional_usd == money("200000"));
    CHECK(e.current(o).tentative_fill_price);
    CHECK(e.cash() == money("300000"));
    CHECK(e.ledger->get_manual_position(o.symbol)->shares == o.quantity);
    CHECK(engine::order_json(e.current(o)).at("review_kind") == "tentative_price");
    const auto done = [&] {
        auto t = priced(e, o, TradeStatus::Filled, 2000, "95");
        t.deals = {execution(1000, "90"), execution(1000, "100")};
        return t;
    }();
    e.reopen();
    missing.exact_avg_fill_price = ratio("90");
    missing.exact_cum_value = missing.exact_cum_gross = money("180000");
    post(e, missing);
    missing.unpriced_deals_present = false;
    missing.deals_qty = {};
    missing.priced_filled_qty = {};
    post(e, missing);
    REQUIRE(e.current(o).tentative_fill_price);
    e.clock.advance_ms(48 * core::kMsPerHour);
    (void)engine::sync_broker_orders(*e.ctx, true);
    CHECK(e.ledger->get_kv("deals_gross_pending:" + o.id));
    CHECK(e.current(o).tentative_fill_price);
    CHECK(e.cash() == money("300000"));
    post(e, done);
    post(e, done);
    CHECK_FALSE(e.current(o).tentative_fill_price);
    CHECK_FALSE(e.ledger->get_kv("deals_gross_pending:" + o.id));
    CHECK(e.current(o).notional_usd == money("190000"));
    CHECK(e.current(o).fill_price == px("95"));
    CHECK(e.ledger->get_manual_position(o.symbol)->total_cost_basis == money("190000"));
    CHECK(e.cash() == money("310000"));
    const auto rows = e.ledger->list_order_fills(o.id);
    REQUIRE(rows.size() == 2);
    CHECK(rows.front().id == first.id);
    CHECK(rows.front().notional_usd == money("90000"));
    CHECK(rows.back().notional_usd == money("100000"));
    CHECK(corrections(e) == 1);
}

TEST_CASE("H01 display average, fallback or partial deal coverage cannot finalize a fill") {
    for (int mode = 0; mode < 3; ++mode) {
        CAPTURE(mode);
        Book e;
        const auto o = e.add("stale");
        auto t = priced(e, o, TradeStatus::Filled, 10, "98");
        if (mode == 0) t.exact_avg_fill_price.reset();
        if (mode == 1) t.avg_price_is_fallback = true;
        if (mode == 2) t.priced_filled_qty = ratio("9.5");
        post(e, t);
        REQUIRE(e.current(o).tentative_fill_price);
        REQUIRE(e.ledger->get_kv("deals_gross_pending:" + o.id));
        CHECK(e.current(o).filled_quantity == o.quantity);
        CHECK(e.cash() == money("48900"));
        auto complete = priced(e, o, TradeStatus::Filled, 10, "99");
        post(e, complete);
        CHECK(e.cash() == money("49010"));
        CHECK_FALSE(e.current(o).tentative_fill_price);
    }
}

TEST_CASE("H02 M10 Rule 6 keeps price conflict locked through restart until a coherent same-day poll") {
    for (bool full : {true, false}) {
        Book e;
        auto o = e.add("conflict");
        const int n = full ? 10 : 4;
        const auto status = full ? TradeStatus::Filled : TradeStatus::PartiallyFilled;
        post(e, priced(e, o, status, n, "100"));
        if (!full) {
            auto pending = e.current(o);
            pending.user_cancel_requested = true;
            e.ledger->save_order(pending);
        }
        auto clean = priced(e, o, status, n, "99");
        auto bad = clean;
        bad.price_conflict = bad.deal_conflict = true;
        bad.status = TradeStatus::Unknown;
        bad.avg_fill_price.reset();
        bad.exact_avg_fill_price.reset();
        const auto cash = e.cash();
        post(e, bad);
        e.reopen();
        REQUIRE(e.current(o).status == OrderStatus::NeedsReview);
        CHECK(engine::order_json(e.current(o)).at("review_kind") == "price_conflict");
        CHECK_FALSE(e.ledger->get_kv("unverified_cancel:" + o.id));
        if (!full) CHECK(engine::request_cancel_order(*e.ctx, o.id, "等待確價").pending);
        post(e, clean);
        CHECK(e.cash() == cash);
        CHECK(e.ledger->get_kv("price_conflict:" + o.id));
        clean.price_corroborated = true;
        auto inconsistent = clean;
        inconsistent.exact_cum_gross = Money::from_units(n * 98);
        post(e, inconsistent);
        CHECK(e.cash() == cash);
        CHECK(e.ledger->get_kv("price_conflict:" + o.id));
        auto invalid = clean;
        invalid.unverified_cancel = true;
        post(e, invalid);
        CHECK(e.cash() == cash);
        CHECK(e.current(o).status == OrderStatus::NeedsReview);
        // An independent cancellation conflict needs a terminal cancellation.
        if (!full) clean.status = TradeStatus::Cancelled;
        for (int i = 0; i != 3; ++i) post(e, clean);
        CHECK(e.current(o).status == (full ? OrderStatus::Filled : OrderStatus::Cancelled));
        CHECK_FALSE(e.current(o).tentative_fill_price);
        CHECK_FALSE(e.ledger->get_kv("price_conflict:" + o.id));
        CHECK_FALSE(engine::order_json(e.current(o)).contains("review_kind"));
        CHECK(e.cash() == cash + Money::from_units(n));
        CHECK(corrections(e) == 1);
    }
}

TEST_CASE("H02 corroboration releases a pending cancel without another price correction") {
    Book e;
    auto o = e.add("pending");
    post(e, priced(e, o, TradeStatus::PartiallyFilled, 4, "100"));
    o = e.current(o);
    o.user_cancel_requested = true;
    e.ledger->save_order(o);
    auto t = priced(e, o, TradeStatus::PartiallyFilled, 4, "99");
    t.price_conflict = true;
    post(e, t);
    t.price_conflict = false;
    t.price_corroborated = true;
    post(e, t);
    post(e, t);
    CHECK(e.current(o).status == OrderStatus::CancelPending);
    CHECK(e.current(o).next_cancel_retry_at.has_value());
    CHECK(corrections(e) == 1);
}

TEST_CASE("H01 a quarantined unpriced execution still requires full priced coverage on subsequent polls") {
    Book e;
    const auto o = e.add("unpriced-conflict");
    auto t = e.echo(o, TradeStatus::Unknown, 10);
    t.unpriced_deals_present = t.deal_conflict = true;
    post(e, t);
    e.reopen();
    REQUIRE(e.current(o).status == OrderStatus::NeedsReview);
    REQUIRE(e.current(o).pricing_requires_deals);
    auto stale = e.echo(o, TradeStatus::Filled, 10, "90");
    stale.exact_avg_fill_price = stale.raw_avg_fill_price = ratio("90");
    post(e, stale);
    CHECK(e.current(o).tentative_fill_price);
    CHECK(e.current(o).notional_usd == money("1100"));
    post(e, priced(e, o, TradeStatus::Filled, 10, "95"));
    CHECK_FALSE(e.current(o).tentative_fill_price);
    CHECK_FALSE(e.current(o).pricing_requires_deals);
    CHECK(e.current(o).notional_usd == money("950"));
}

TEST_CASE("H02 a price-only cancel observation can recover to a verified working order") {
    Book e;
    const auto o = e.add("cancel-and-recover");
    post(e, priced(e, o, TradeStatus::PartiallyFilled, 4, "100"));
    auto& outcome = e.mock->cancel_observation.emplace();
    outcome.dispatch = CancelDispatchState::Unsent;
    outcome.observed_trade = priced(e, o, TradeStatus::Unknown, 4, "99");
    outcome.observed_trade->price_conflict = true;
    outcome.price_conflict = true;
    (void)engine::request_cancel_order(*e.ctx, o.id, "測試");
    REQUIRE(e.current(o).status == OrderStatus::NeedsReview);
    auto t = priced(e, o, TradeStatus::PartiallyFilled, 4, "99");
    t.price_corroborated = true;
    post(e, t);
    CHECK(e.current(o).status == OrderStatus::CancelPending);
    CHECK(e.current(o).next_cancel_retry_at.has_value());
    CHECK_FALSE(e.ledger->get_kv("price_conflict:" + o.id));
    CHECK(e.current(o).notional_usd == money("396"));
}

TEST_CASE("M01 no chronological slice is required for limit enforcement on either side") {
    for (const auto side : {Action::Buy, Action::Sell}) {
        Book e;
        const auto o = e.add("extrema", 10, "100", OrderStatus::Submitted, side);
        auto t = priced(e, o, TradeStatus::Filled, 10, "100");
        t.deal_max_price = ratio("100.00000001");
        t.deal_min_price = ratio("99.99999999");
        REQUIRE(t.deals.empty());
        post(e, t);
        CHECK(e.current(o).status == OrderStatus::NeedsReview);
        CHECK(e.ledger->list_order_fills(o.id).empty());
        CHECK(e.cash() == money("50000"));
    }
}

TEST_CASE("M05 M10 malformed deals preserve the observed quantity floor separately from cancel verification") {
    for (bool cancel : {false, true}) {
        Book e;
        auto o = e.add("anomaly");
        o.user_cancel_requested = cancel;
        e.ledger->save_order(o);
        auto bad = e.echo(o, TradeStatus::Unknown, 3);
        bad.deal_data_anomaly = bad.deal_conflict = true;
        bad.unverified_cancel = true;
        post(e, bad);
        e.reopen();
        REQUIRE(e.current(o).status == OrderStatus::NeedsReview);
        CHECK(engine::order_json(e.current(o)).at("review_kind") == (cancel ? "cancel_unverified" : "deal_anomaly"));
        CHECK(e.ledger->get_kv("unverified_cancel:" + o.id).has_value() == cancel);
        CHECK(e.ledger->list_reserved_orders().size() == 1);
        CHECK(e.ledger->list_order_fills(o.id).empty());
        post(e, e.echo(o, TradeStatus::Submitted));
        CHECK(e.current(o).status == OrderStatus::NeedsReview);
        post(e, priced(e, o, TradeStatus::PartiallyFilled, 3, "100"));
        CHECK(e.current(o).filled_quantity == Shares::of(3));
        CHECK(e.current(o).status == (cancel ? OrderStatus::NeedsReview : OrderStatus::PartiallyFilled));
        if (!cancel) {
            CHECK_FALSE(engine::outstanding_evidence(*e.ctx, e.current(o)));
            CHECK_FALSE(engine::order_json(e.current(o)).contains("review_kind"));
        }
    }
}

TEST_CASE("H04 statutory reserve is independent of polling increments and uses the original lot") {
    for (int pieces : {1, 4}) {
        TwBook e(BrokerType::ShioajiTwLive);
        const auto odd = e.order("odd", 500, "100");
        for (int i = 1; i <= pieces; ++i)
            post(e, priced(e, odd, i == pieces ? TradeStatus::Filled : TradeStatus::PartiallyFilled, i * 500 / pieces, "100"));
        REQUIRE(e.ledger->list_order_fills(odd.id).size() == static_cast<std::size_t>(pieces));
        const auto p = engine::tw_combined_payable(*e.ctx, bank(), {});
        CHECK(p.recorded == money("50000"));
        CHECK(p.statutory == money("50071"));
        CHECK(p.net_for_reconcile_statutory == money("-50071"));
        const auto common = e.order("regular", 1000, "100");
        post(e, priced(e, common, TradeStatus::PartiallyFilled, 5, "100"));
        const auto q = engine::tw_combined_payable(*e.ctx, bank(), {});
        CHECK(q.recorded - p.recorded == money("500"));
        CHECK(q.statutory - p.statutory == money("520"));
    }
}

TEST_CASE("H05 a negative TW sell survives empty bank sync and reverses with the original fill") {
    TwBook e(BrokerType::ShioajiTwLive);
    auto o = e.order("payable", 1, "2", Action::Sell);
    storage::ManualPosition pos;
    pos.symbol = o.symbol;
    pos.shares = Shares::of(1);
    pos.avg_cost = px("2");
    pos.total_cost_basis = pos.pure_cost.emplace(money("2"));
    e.ledger->save_manual_position(pos, e.ctx->now_iso());
    auto req = e.review(o);
    req.fill_price = px("2");
    req.filled_quantity = o.quantity;
    req.fee = money("4");
    req.idempotency_key = "r19-signed-sale";
    const auto before = e.cash();
    REQUIRE(engine::resolve_review_order(*e.ctx, req).at("ok") == true);
    CHECK(e.cash() == before - money("2"));
    CHECK(e.ledger->total_manual_realized_pnl() == money("-4"));
    const auto rows = e.ledger->list_order_fills(o.id);
    REQUIRE(rows.size() == 1);
    CHECK(rows.front().notional_usd - rows.front().fee_usd == money("-2"));
    auto b = bank();
    auto check = [&] {
        const auto t = engine::tw_combined_payable(*e.ctx, b, b.pending_payable);
        CHECK(t.statutory == money("2"));
        CHECK(t.recorded == money("2"));
        CHECK(t.net_for_reconcile == money("-2"));
        CHECK(t.net_for_reconcile_statutory == money("-2"));
        CHECK(t.unposted_sell_only.is_zero());
        CHECK(t.has_reconcile_net);
    };
    check();
    b.settlement_rows.push_back({"2026-12-10", {}, 2, "TWD"});
    check();
    b.pending_payable = money("2");
    b.pending_settlement = b.settlement_rows.front().amount = money("-2");
    check();
    b = bank();
    const auto synced = engine::apply_verified_balance_sync(*e.ctx, b, std::nullopt, true, true);
    CHECK(synced.at("new_broker_cash_usd") == 999998);
    CHECK(e.cash() == before - money("2"));
    e.reopen();
    REQUIRE(engine::reverse_manual_fill(*e.ctx, o.id, "", engine::review_revision(e.current(o))).at("ok") == true);
    CHECK(e.cash() == before);
    CHECK(e.ledger->list_order_fills(o.id).empty());
    CHECK(e.ledger->get_manual_position(o.symbol)->shares == o.quantity);
    CHECK(engine::tw_combined_payable(*e.ctx, b, {}).net_for_reconcile.is_zero());
}

TEST_CASE("H03 TW open price is tick-aligned before size, and every split fits its net cap") {
    for (const char* open : {"100", "100.5"}) {
        CAPTURE(open);
        TwBook e;
        const auto id = e.create();
        basket::TradeRequest buy;
        buy.tif = storage::TifType::Rod;
        buy.budget = money("201200");
        buy.slippage_limit_pct = ratio("0.1");
        buy.idempotency_key = "r19-budget";
        buy.queue_for_open = true;
        const auto receipt = basket::trade_custom_etf(*e.ctx, *e.gw, id, buy);
        REQUIRE(receipt.at("queued_count") == 2);
        REQUIRE(e.mock->placed.empty());
        const auto expected = px(open) == px("100") ? px("100.5") : px("101");
        for (const char* sym : {"2317", "2330"}) m4b::set_quote(e, sym, open, true);
        e.reopen();
        e.flush();
        REQUIRE(e.mock->placed.size() == 2);
        Money total;
        for (const auto& item : e.ledger->list_compensation_orders()) {
            CHECK(item.basket_budget_usd == buy.budget);
            Money cost;
            const auto orders = engine::orders_for_comp(*e.ctx, item.id);
            REQUIRE_FALSE(orders.empty());
            for (const auto& o : orders) {
                CHECK(o.limit_price == expected);
                CHECK(o.quantity.count() >= 980);
                engine::FeeArgs fa;
                fa.actual_lot = engine::tw_lot_for(o.quantity);
                cost += e.ctx->calc_fees(o.action, o.quantity, o.limit_price, o.symbol, fa).net_settlement;
                auto t = priced(e, o, TradeStatus::Filled, static_cast<int>(o.quantity.count()),
                                expected == px("101") ? "101" : "100.5");
                (void)engine::process_single_order_update(*e.ctx, t);
            }
            CHECK(cost <= item.budget_cap_usd);
            total += cost;
        }
        CHECK(total <= *buy.budget);
        CHECK(total == money("1000000") - e.cash());
    }
}

TEST_CASE("H03 basket remainder restricts a later buy even when its own cap is higher") {
    TwBook e;
    const auto id = e.create();
    auto a = e.enqueue(id, 1000);
    a.basket_budget_usd = money("105000");
    a.max_chase_pct = ratio("5");
    a.created_at = e.ctx->now_iso();
    e.ledger->save_compensation_order(a, a.created_at);
    auto b = a;
    b.id = "comp-r19-02";
    b.symbol = "2330";
    b.leg_index = 1;
    b.quantity = Shares::of(500);
    b.created_at = core::format_iso_utc(e.ctx->now_ms() + 1);
    e.ledger->save_compensation_order(b, b.created_at);
    e.flush();
    const auto a_after = e.ledger->get_compensation_order(a.id).value();
    const auto b_after = e.ledger->get_compensation_order(b.id).value();
    CAPTURE(a_after.resolution_note);
    CAPTURE(b_after.resolution_note);
    CAPTURE(b_after.wait_code);
    REQUIRE(e.mock->placed.size() == 2);
    CHECK(e.mock->placed[0].quantity == Shares::of(1000));
    CHECK(e.mock->placed[1].quantity.count() >= 40);
    CHECK(e.mock->placed[1].quantity.count() < 50);
    Money cost;
    for (const auto& o : e.ledger->list_orders(10))
        cost += e.ctx->calc_fees(o.action, o.quantity, o.limit_price, o.symbol).net_settlement;
    CHECK(cost <= *a.basket_budget_usd);
}

TEST_CASE("M03 M09 a permanent second-leg rejection never becomes an unsent remainder") {
    for (const int mode : {0, 1, 2}) {
        const bool deferred = mode != 0;
        const bool partial = mode == 2;
        CAPTURE(mode);
        TwBook e;
        const auto c = e.enqueue(e.create(), 1200);
        auto first = m4a::filled_result("first", c.symbol, Action::Buy, Shares::of(1000), px("100"), e.ctx->now_ms());
        first.initial_trade->exact_avg_fill_price = ratio("100");
        first.initial_trade->priced_filled_qty = Ratio::from_units(1000);
        first.initial_trade->deals_qty = Shares::of(1000);
        first.initial_trade->exact_cum_gross = first.initial_trade->exact_cum_value = money("100000");
        e.mock->results.push_back(first);
        e.mock->results.push_back(m4a::result(deferred ? OrderOutcome::Unknown : OrderOutcome::Rejected, "last", "insufficient funds"));
        e.flush();
        REQUIRE(e.mock->placed.size() == 2);
        REQUIRE(e.mock->placed.back().quantity == Shares::of(200));
        if (deferred) {
            const auto o = e.ledger->get_order_by_broker_id("last").value();
            auto rejection = partial ? priced(e, o, TradeStatus::Rejected, 50, "100") : e.echo(o, TradeStatus::Rejected);
            rejection.message = "insufficient funds";
            post(e, rejection);
        }
        e.reopen();
        e.flush();
        CHECK(e.ledger->get_order_by_broker_id("last")->reject_category == RejectCategory::CashOrQuotaLimit);
        CHECK(e.ledger->get_order_by_broker_id("first")->filled_quantity == Shares::of(1000));
        CHECK_FALSE(e.ledger->get_compensation_order(c.id + "-rem"));
        CHECK_FALSE(e.ledger->get_compensation_order(c.id + "-retry"));
        CHECK(e.ledger->get_order_by_broker_id("last")->filled_quantity == Shares::of(partial ? 50 : 0));
        CHECK(e.ledger->get_compensation_order(c.id)->resolution_note.find(partial ? "150" : "200") != std::string::npos);
        CHECK(e.mock->placed.size() == 2);
    }
}

TEST_CASE("M09 forced sweeps and restarts respect both immediate and deferred retry cooldowns") {
    for (bool deferred : {true, false}) {
        for (int prior : {2, 3}) {
            TwBook e;
            const auto c = e.enqueue(e.create(), 10, prior);
            e.mock->results.push_back(m4a::result(deferred ? OrderOutcome::Unknown : OrderOutcome::Rejected,
                                                  "rate", "rate limit"));
            e.flush();
            REQUIRE(e.mock->placed.size() == 1);
            if (deferred) {
                const auto o = e.ledger->get_order_by_broker_id("rate").value();
                auto t = e.echo(o, TradeStatus::Rejected);
                t.message = "rate limit";
                post(e, t);
                (void)engine::reconcile_unknown_comps(*e.ctx);
            }
            e.reopen();
            e.flush();
            CHECK(e.mock->placed.size() == 1);
            const auto queued = e.ledger->list_compensation_orders(std::string("queued"));
            if (prior == 3) {
                CHECK(queued.empty());
            } else {
                REQUIRE(queued.size() == 1);
                CHECK(queued.front().retry_count == 3);
                CHECK(queued.front().next_retry_at == core::format_iso_utc(e.ctx->now_ms() + 60'000));
                CHECK(engine::rejection_cooling_down(*e.ctx, queued.front()));
                e.clock.advance_ms(60'001);
                m4b::set_quote(e, "2317", "100", true);
                e.flush();
                CHECK(e.mock->placed.size() == 2);
            }
        }
    }
}

TEST_CASE("M03 M09 M11 a retryable second leg waits, then replay tracks its live remainder exactly once") {
    TwBook e;
    const auto id = e.create();
    const auto original = e.enqueue(id, 1200, 2);
    e.mock->on_place = [&](const BrokerOrderRequest&) {
        if (e.mock->place_calls == 2) e.mock->results.push_back(m4a::result(OrderOutcome::Rejected, "band", "rate limit"));
    };
    e.flush();
    const auto rem = e.ledger->get_compensation_order(original.id + "-rem").value();
    CHECK(rem.quantity == Shares::of(200));
    CHECK(rem.retry_count == 3);
    e.reopen();
    e.flush();
    REQUIRE(e.mock->placed.size() == 2);
    e.clock.advance_ms(60'001);
    m4b::set_quote(e, "2317", "100", true);
    e.flush();
    REQUIRE(e.mock->placed.size() == 3);
    CHECK(e.mock->placed.back().quantity == Shares::of(200));
    const auto o = e.ledger->find_orders_by_comp_id(rem.id).at(0);
    post(e, priced(e, o, TradeStatus::PartiallyFilled, 50, "99"));
    const Json saved{{"etf_basket_id", "r19"}, {"action", "BUY"},
        {"legs", Json::array({Json{{"symbol", o.symbol}, {"action", "BUY"}, {"compensation_id", original.id}}})}};
    const auto replay = basket::build_queued_replay(*e.ctx, e.ledger->get_custom_etf(id).value(), saved, nullptr);
    CHECK(replay.at("working_count") == 2);
    CHECK(replay.at("working_shares") == 1150);
    CHECK(replay.at("filled_shares") == 50);
}

TEST_CASE("M07 reloading an active persisted stop preserves its generation") {
    Book e;
    const auto gen = e.ctx->kill().engage();
    REQUIRE(e.ctx->kill().ensure_persisted().ok);
    e.reopen();
    REQUIRE(e.ledger->kill_switch_flag());
    e.ctx->kill().restore_persisted_latch();
    CHECK(e.ctx->kill().latched());
    CHECK(e.ctx->kill().epoch() == gen);
    e.ctx->kill().release(gen);
    e.reopen();
    CHECK_FALSE(e.ctx->kill().is_active());
    CHECK(e.ctx->kill().epoch() == gen);
}

TEST_CASE("M07 an unlocked preopening basket survives a restart but a subsequent stop invalidates it") {
    for (bool invalidate : {false, true}) {
        TwBook e(BrokerType::ShioajiTwSim, 8);
        const auto gen = e.ctx->kill().engage();
        REQUIRE(e.ctx->kill().ensure_persisted().ok);
        e.ctx->kill().release(gen);
        const auto id = e.create();
        basket::TradeRequest buy;
        buy.tif = storage::TifType::Rod;
        buy.budget = money("300000");
        buy.idempotency_key = "preopen-r19";
        e.mock->results.push_back(m4a::result(OrderOutcome::Submitted, "pending"));
        (void)basket::trade_custom_etf(*e.ctx, *e.gw, id, buy);
        REQUIRE(e.ledger->get_kv("etf_resume:" + id));
        if (invalidate) e.ctx->kill().release(e.ctx->kill().engage());
        e.reopen();
        CHECK(e.ctx->kill().epoch() == gen + (invalidate ? 1U : 0U));
        const auto first = e.ledger->list_orders(10).front();
        post(e, e.echo(first, TradeStatus::Submitted));
        e.clock.set_utc_ms(m4a::tpe("2026-12-08", 9, 5));
        for (const char* sym : {"2317", "2330"}) m4b::set_quote(e, sym, "100", true);
        CHECK((basket::resume_pending_baskets(*e.ctx, *e.gw) > 0) == !invalidate);
        CHECK(basket::resume_pending_baskets(*e.ctx, *e.gw) == 0);
    }
}

TEST_CASE("M06 M10 HTTP live replay distinguishes cancellation, rejection, blocking and never attempted shares") {
    m4capi::Rig rig;
    auto& db = rig.srv->context().store.ledger(BrokerType::Paper);
    for (const std::string kind : {"canceled", "rejected", "blocked", "unsent"}) {
        const std::string key = "r19-" + kind;
        auto a = m4a::draft("NVDA", Action::Buy, 1000, "100");
        a.id = a.broker_order_id = key + "-first";
        a.idempotency_key = key + "|twleg|0";
        a.created_at = "2026-12-15T15:00:00Z";
        a.status = OrderStatus::Filled;
        a.filled_quantity = a.quantity;
        a.fill_price = px("100");
        a.notional_usd = a.cum_filled_value_usd = money("100000");
        db.save_order(a);
        if (kind == "canceled" || kind == "rejected") {
            auto b = a;
            b.id = b.broker_order_id = key + "-second";
            b.idempotency_key = key + "|twleg|1";
            b.status = kind == "canceled" ? OrderStatus::Cancelled : OrderStatus::Rejected;
            b.quantity = Shares::of(200);
            b.filled_quantity = Shares::of(50);
            b.notional_usd = b.cum_filled_value_usd = money("5000");
            db.save_order(b);
        } else if (kind == "blocked") {
            Json blocked{{"quantity", 200}, {"block_code", "insufficient_cash"}, {"reason", "資金不足"}};
            Json result{{"blocked", Json::array({blocked})}, {"message", "資金不足"}};
            storage::save_idempotency_result(db, key, Json{{"kind", "spot"}, {"result", result}}, a.created_at);
        }
        const auto response = rig.post("/api/spot/order", Json{{"symbol", "NVDA"}, {"action", "BUY"},
            {"quantity", 1200}, {"limit_price", 100}, {"idempotency_key", key}});
        REQUIRE(response.status == 200);
        const auto& summary = response.json.at("execution_summary");
        CHECK(summary.at("remaining_quantity") == 0);
        CHECK(summary.at("executed_quantity") == (kind == "canceled" || kind == "rejected" ? 1050 : 1000));
        for (const std::string column : {"canceled", "rejected", "blocked", "unsent"})
            CHECK(summary.at(column + "_shares") == (column == kind ? (column == "blocked" || column == "unsent" ? 200 : 150) : 0));
    }
    auto r = m4a::draft("NVDA", Action::Buy, 1, "100");
    r.id = "review-http";
    r.created_at = "2026-12-15T16:00:00Z";
    r.status = OrderStatus::NeedsReview;
    r.review_kind = "deal_anomaly";
    db.save_order(r);
    auto history = rig.call("GET", "/api/orders");
    REQUIRE(history.status == 200);
    bool found = false;
    for (const auto& o : history.json) {
        if (o.at("id") != r.id) continue;
        CHECK(o.at("review_kind") == "deal_anomaly");
        found = true;
    }
    CHECK(found);
}

TEST_CASE("M11 partial ETF orders have active shares in both kinds of replay") {
    TwBook e;
    const auto id = e.create();
    const auto c = e.enqueue(id, 1000);
    e.flush();
    REQUIRE(e.mock->placed.size() == 1);
    const auto o = e.ledger->list_orders(10).front();
    post(e, priced(e, o, TradeStatus::PartiallyFilled, 400, "99"));
    const auto etf = e.ledger->get_custom_etf(id).value();
    const Json saved{{"etf_basket_id", "r19"}, {"action", "BUY"},
        {"legs", Json::array({Json{{"symbol", o.symbol}, {"action", "BUY"}, {"compensation_id", c.id}}})}};
    const auto queued = basket::build_queued_replay(*e.ctx, etf, saved, nullptr);
    const auto trade = basket::build_trade_replay(*e.ctx, etf, {e.current(o)}, "BUY", "", Json::array(), Json::array(), true, nullptr);
    for (const auto& j : {trade, queued}) {
        CHECK(j.at("working_count") == 1);
        CHECK(j.at("filled_shares") == 400);
        CHECK(j.at("working_shares") == 600);
        CHECK(j.at("partially_filled_count") == 1);
        CHECK(j.at("legs").at(0).at("working_shares") == 600);
        CHECK(j.at("legs").at(0).at("filled_shares") == 400);
        CHECK(j.at("message").get<std::string>().find("建立新單") == std::string::npos);
    }
}

TEST_CASE("M12 one spot plan reserves the T+1 portion once, with or without a free portion") {
    for (int free : {0, 1000}) {
        m4a::Env e(BrokerType::PaperTw, m4a::tpe("2026-12-11", 10), true);
        e.md->set_override("2330", px("100"));
        e.set_cash(money("1000000"));
        if (free) {
            storage::ManualPosition p;
            p.symbol = "2330";
            p.shares = Shares::of(free);
            p.avg_cost = px("100");
            p.total_cost_basis = p.pure_cost.emplace(money("100000"));
            e.ledger->save_manual_position(p, e.ctx->now_iso());
        }
        engine::ManualOrderRequest r;
        r.symbol = "2330";
        r.action = Action::Buy;
        r.limit_price = px("100");
        r.quantity = Shares::of(1000);
        r.tif = storage::TifType::Day;
        (void)engine::place_spot_order(*e.ctx, *e.gw, r);
        r.action = Action::Sell;
        r.quantity = Shares::of(free + 1000);
        for (const auto tif : {storage::TifType::Ioc, storage::TifType::Fok, storage::TifType::Rod}) {
            r.tif = tif;
            r.queue_for_open = tif == storage::TifType::Rod;
            const auto no = engine::preview_spot_order(*e.ctx, r);
            CHECK(no.at("sufficient_shares") == false);
            CHECK(no.at("t1_deferred_quantity") == 0);
            CHECK_FALSE(no.at("insufficient_shares_reason").get<std::string>().empty());
            CHECK_THROWS_AS(engine::place_spot_order(*e.ctx, *e.gw, r), engine::EngineError);
        }
        CHECK(e.ledger->list_compensation_orders().empty());
        r.queue_for_open = false;
        r.idempotency_key = "tw-sell-r19";
        const auto preview = engine::preview_spot_order(*e.ctx, r);
        CHECK(preview.at("sufficient_shares") == true);
        CHECK(preview.at("sufficient_shares_now") == false);
        CHECK(preview.at("t1_deferred_quantity") == 1000);
        CHECK(preview.at("immediate_quantity") == free);
        CHECK(preview.at("scheduled_open_tw") == "2026-12-14 08:30");
        const auto receipt = engine::place_spot_order(*e.ctx, *e.gw, r);
        REQUIRE(receipt.at("compensation").at("quantity") == 1000);
        CHECK(receipt.at("t1_deferred_quantity") == 1000);
        CHECK(receipt.at("requested_quantity") == free + 1000);
        if (free) CHECK(receipt.at("sent_quantity") == free);
        CHECK(receipt.at("queued") == (free == 0));
        const auto replay = engine::place_spot_order(*e.ctx, *e.gw, r);
        CHECK(replay.at("idempotent_replay") == true);
        CHECK(replay.at("compensation").at("id") == receipt.at("compensation").at("id"));
        const auto queued = e.ledger->list_compensation_orders(std::string("queued"));
        REQUIRE(queued.size() == 1);
        CHECK(queued.front().target_et_date == "2026-12-14");
        CHECK(queued.front().min_sell_floor_price == px("100"));
        CHECK(queued.front().tif == storage::TifType::Rod);
        CHECK_THROWS_AS(engine::execute_queued_spot(*e.ctx, *e.gw, queued.front().id), engine::EngineError);
        CHECK(engine::preview_spot_order(*e.ctx, r).at("sufficient_shares") == false);
        e.clock.set_utc_ms(m4a::tpe("2026-12-14", 8, 29));
        (void)engine::process_compensation_queue(*e.ctx, *e.gw, true);
        CHECK(e.ledger->find_orders_by_comp_id(queued.front().id).empty());
        e.clock.set_utc_ms(m4a::tpe("2026-12-14", 8, 30));
        e.md->set_override("2330", px("100"));
        (void)engine::process_compensation_queue(*e.ctx, *e.gw, false);
        CHECK(e.ledger->find_orders_by_comp_id(queued.front().id).size() == 1);
    }
}

TEST_CASE("M08 prefix precision restores odd 199-share exact value across tentative delta") {
    Book e;
    e.set_cash(money("50000"));
    const auto o = e.add("m08-pref", 201, "10.00");
    auto u1 = e.echo(o, TradeStatus::PartiallyFilled, 199, "9.9999");
    u1.deals_qty = Shares::of(199); u1.priced_filled_qty = ratio("199");
    u1.exact_avg_fill_price = ratio("9.99994975");
    u1.exact_cum_value = u1.exact_cum_gross = money("1989.99");
    post(e, u1);
    auto u2 = e.echo(o, TradeStatus::Filled, 201, "10.00");
    u2.deals_qty = Shares::of(199); u2.priced_filled_qty = ratio("199"); u2.unpriced_deals_present = true;
    post(e, u2);
    auto u3 = e.echo(o, TradeStatus::Filled, 201, "10.0000");
    u3.deals_qty = Shares::of(201); u3.priced_filled_qty = ratio("201");
    u3.exact_avg_fill_price = ratio("9.99995025");
    u3.exact_cum_value = u3.exact_cum_gross = money("2009.99");
    post(e, u3);
    const auto done = *e.ledger->get_order_by_id(o.id);
    CHECK(done.status == OrderStatus::Filled);
    CHECK_FALSE(done.tentative_fill_price);
    CHECK(done.notional_usd == money("2009.99"));
}

}  // test suite
}  // namespace
