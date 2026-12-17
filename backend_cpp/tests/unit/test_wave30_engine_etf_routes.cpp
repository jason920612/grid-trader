// Wave R30, Track 3B. Real temporary ledgers and the production engine / HTTP handlers.
#include <doctest/doctest.h>

#include "native_order_book.hpp"
#include "m4b_support.hpp"
#include "m4c_api_support.hpp"
#include "engine/bot_legs.hpp"
#include "engine/bot_rules.hpp"
#include "engine/classic_grid.hpp"
#include "engine/classic_grid_exec.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/etf/etf_bot_exit.hpp"
#include "engine/etf/etf_bot_queue.hpp"
#include "engine/etf/etf_bot_triggers.hpp"
#include "engine/etf/etf_comp.hpp"
#include "engine/manual_orders.hpp"
#include "engine/order_updates.hpp"
#include "engine/recovery.hpp"
#include "engine/reservations.hpp"
#include "engine/spot_orders.hpp"
#include "engine/spot_receipt.hpp"
#include "storage/idempotency.hpp"
#include "storage/ledger_db_engine.hpp"

namespace {
using engine::Json;
using m4a::ratio;
using storage::LegType;
using storage::OrderRecord;
namespace etf = engine::etf;

struct Ledger : Book {
    explicit Ledger(BrokerType account = BrokerType::ShioajiLive) : Book(account) {
        settings.strict_live_balance_check = false;
        settings.buy_cash_buffer_pct = {};
        set_cash(money("1000000"));
        if (ctx->profile().tw()) {
            clock.set_utc_ms(m4a::tpe("2026-12-15", 10, 0));
            mock->limits = {px("90"), px("110")};
        }
        for (auto sym : {"2317", "2330", "NVDA", "AVGO"}) {
            mock->refs[sym] = px("100");
            m4b::set_quote(*this, sym, "100");
        }
    }

    storage::BotConfig make_bot(bool basket = false) {
        storage::BotConfig b;
        b.id = "bot";
        b.name = "R30";
        b.symbol = ctx->profile().tw() ? "2317" : "NVDA";
        b.broker_mode = ctx->account();
        b.budget_usd = money("200000");
        b.status = BotStatus::Monitoring;
        b.strategy_type = storage::StrategyType::WideGrid;
        b.auto_reset_cycle = true;
        b.reference_high = px("120");
        b.skim_ratio_pct = {};
        if (basket) {
            storage::CustomEtf fund;
            fund.id = "fund";
            fund.name = "Test";
            fund.ticker = "R30ETF";
            fund.base_prices_date = ctx->session().et_date_str;
            fund.broker_mode = ctx->account();
            for (auto sym : {b.symbol, std::string(ctx->profile().tw() ? "2330" : "AVGO")}) {
                auto& c = fund.constituents.emplace_back();
                c.symbol = sym;
                c.target_weight_pct = ratio("50");
                fund.base_prices[sym] = px("100");
            }
            ledger->save_custom_etf(fund, ctx->now_iso());
            b.custom_etf_id = fund.id;
            b.etf_constituents = fund.constituents;
        }
        return ledger->save_bot(b, ctx->now_iso());
    }

    storage::BotConfig grid() {
        auto b = make_bot();
        b.auto_reset_cycle = false;
        b.strategy_type = storage::StrategyType::ClassicGrid;
        auto& g = b.classic_grid.emplace();
        g.lower_price = px("95");
        g.upper_price = px("105");
        g.initial_buy_done = true;
        g.per_grid_shares = Shares::of(10);
        g.grid_count = 2;
        g.grid_prices = {g.lower_price, px("100"), g.upper_price};
        for (std::size_t i = 0; i < 2; ++i) {
            auto& l = g.levels.emplace_back();
            l.index = static_cast<std::int64_t>(i);
            l.buy_price = g.grid_prices[i];
            l.sell_price = g.grid_prices[i + 1];
        }
        return ledger->save_bot(b, ctx->now_iso());
    }

    storage::BotConfig two_batches() {
        auto b = make_bot(true);
        b.anchor_mode = storage::AnchorMode::DeepDip;
        for (int i : {1, 2}) {
            auto& t = b.tranches.emplace_back();
            t.index = i;
            t.trigger_price = px("150");
            t.allocated_usd = money("10000");
            t.planned_shares = Shares::of(10);
        }
        return ledger->save_bot(b, ctx->now_iso());
    }

    OrderRecord unbooked(Action side, int index) {
        auto o = add("observed", 10, "100", OrderStatus::Cancelled, side, "bot");
        o.leg_type = side == Action::Buy ? LegType::Tranche : LegType::TpTier;
        o.leg_index = index;
        ledger->save_order(o);
        ledger->set_kv("cancel_observed_qty_e8:" + o.id, "300000000", ctx->now_iso());
        REQUIRE(engine::reserved_quantity(*ctx, o) == Shares::of(3));
        return o;
    }

    void book(const OrderRecord& o, std::optional<std::int64_t> timestamp = {}) {
        auto u = echo(o, TradeStatus::Filled, 10, "100");
        if (timestamp) {
            u.deals.push_back({Shares::of(10), px("100"), ratio("100"), "1", *timestamp, 0, Ratio::from_units(10)});
            u.deals_qty = Shares::of(10);
            u.priced_filled_qty = Ratio::from_units(10);
        }
        (void)engine::process_single_order_update(*ctx, u, Money{});
    }
};

TEST_CASE("R30 ClassicGrid keeps a terminal unbooked level reserved until the ledger catches up") {
    Ledger e(BrokerType::Paper);
    const auto b = e.grid();
    const auto before = engine::active_bots_waiting_reserve(*e.ctx, e.settings);
    auto o = e.unbooked(Action::Buy, 0);
    CHECK(engine::active_bots_waiting_reserve(*e.ctx, e.settings) < before);
    (void)engine::evaluate_classic_grid_bot(*e.ctx, *e.gw, b.id);
    CHECK(e.mock->place_calls == 0);
    e.ledger->delete_kv("cancel_observed_qty_e8:" + o.id);
    (void)engine::evaluate_classic_grid_bot(*e.ctx, *e.gw, b.id);
    REQUIRE(e.mock->placed.size() == 1);
    CHECK(e.mock->placed.front().quantity == Shares::of(10));
}

TEST_CASE("R30 RetryCancel holds the ClassicGrid level across restart and releases it next session") {
    Ledger e(BrokerType::Paper);
    const auto b = e.grid();
    auto o = e.add("retry", 10, "95", OrderStatus::NeedsReview, Action::Buy, b.id);
    o.leg_type = LegType::Tranche;
    e.ledger->save_order(o);
    (void)engine::resolve_review_order(*e.ctx, e.review(o, engine::ReviewAction::RetryCancel));
    o = e.current(o);
    CHECK(o.user_cancel_requested);
    o.status = OrderStatus::Cancelled;
    e.ledger->save_order(o);
    e.reopen();
    CHECK(e.ledger->get_kv(engine::classic_level_hold_key(b, 0)) == e.ctx->session().et_date_str);
    (void)engine::evaluate_classic_grid_bot(*e.ctx, *e.gw, b.id);
    CHECK(e.mock->place_calls == 0);
    e.clock.advance_ms(kMsPerDay);
    (void)engine::evaluate_classic_grid_bot(*e.ctx, *e.gw, b.id);
    CHECK(e.mock->place_calls == 1);
}

TEST_CASE("R30 WideGrid sell tier deducts three observed shares, then only the unbooked balance") {
    Ledger e;
    auto b = e.make_bot();
    auto& t = b.tp_tiers.emplace_back();
    t.tier = 1;
    t.planned_shares = Shares::of(10);
    auto o = e.unbooked(Action::Sell, 1);
    CHECK(engine::remaining_tier_shares(*e.ctx, b, t) == Shares::of(7));
    CHECK(engine::remaining_tier_shares(*e.ctx, b, t, o.id) == Shares::of(10));
    o.filled_quantity = t.filled_shares = Shares::of(2);
    o.fill_price = px("100");
    e.ledger->save_order(o);
    CHECK(engine::remaining_tier_shares(*e.ctx, b, t) == Shares::of(7));
}

TEST_CASE("R30 TW protective exits need a matching locked book and exchange band") {
    Ledger e(BrokerType::ShioajiTwLive);
    e.mock->liveness_override = QuoteLiveness{true, std::nullopt, true, ""};
    auto q = e.mock->get_quote("2317");
    q.rth_session_ready = false;
    q.ts_utc_ms = e.ctx->now_ms();
    const auto tradable = [&] { return engine::quote_exit_tradable(*e.ctx, q, e.ctx->session()); };
    for (const bool down : {false, true}) {
        q.price = px(down ? "90" : "110");
        q.tw_limit_down_locked = q.tw_limit_up_locked = false;
        CHECK_FALSE(tradable());
        q.tw_limit_down_locked = !down;
        q.tw_limit_up_locked = down;
        CHECK_FALSE(tradable());
        q.tw_limit_down_locked = down;
        q.tw_limit_up_locked = !down;
        CHECK(tradable());
        q.price = px("100");
        CHECK_FALSE(tradable());
    }
}

TEST_CASE("R30 an ISO unverified cancel heals on clean working evidence only") {
    Ledger e;
    const auto o = e.add("uv");
    auto report = e.echo(o, TradeStatus::Unknown);
    report.unverified_cancel = true;
    (void)engine::process_single_order_update(*e.ctx, report);
    const auto key = "unverified_cancel:" + o.id;
    REQUIRE(e.ledger->get_kv(key) == e.ctx->now_iso());
    REQUIRE(e.current(o).status == OrderStatus::NeedsReview);
    report = e.echo(o, TradeStatus::Submitted);
    report.unproven_working = true;
    (void)engine::process_single_order_update(*e.ctx, report);
    CHECK(e.ledger->get_kv(key));
    report.unproven_working = false;
    report.order_datetime_ms = e.ctx->now_ms() - kMsPerDay;
    (void)engine::process_single_order_update(*e.ctx, report);
    CHECK(e.ledger->get_kv(key));
    report = e.echo(o, TradeStatus::Submitted);
    (void)engine::process_single_order_update(*e.ctx, report);
    CHECK_FALSE(e.ledger->get_kv(key));
    CHECK(e.current(o).status == OrderStatus::Submitted);
}

TEST_CASE("R30 waiting reserve protects seven shares in addition to three already reserved") {
    Ledger e(BrokerType::PaperTw);
    auto b = e.make_bot();
    auto& t = b.tranches.emplace_back();
    t.index = 1;
    t.planned_shares = Shares::of(10);
    t.trigger_price = px("100");
    t.allocated_usd = money("1000");
    e.ledger->save_bot(b, e.ctx->now_iso());
    // Each TW odd-lot reservation includes the one-dollar settlement minimum.
    CHECK(engine::active_bots_waiting_reserve(*e.ctx, e.settings).raw() == money("1001").raw());
    auto order = e.unbooked(Action::Buy, 1);
    order.symbol = b.symbol;
    e.ledger->save_order(order);
    CHECK(engine::buy_reservations(*e.ctx, e.settings).all.raw() == money("301").raw());
    CHECK(engine::active_bots_waiting_reserve(*e.ctx, e.settings).raw() == money("701").raw());
    e.ledger->set_kv("cancel_observed_qty_e8:observed", "1000000000", e.ctx->now_iso());
    CHECK(engine::active_bots_waiting_reserve(*e.ctx, e.settings).is_zero());
}

storage::QueuedCompensationOrder descendant(Ledger& e, CompStatus status) {
    e.make_bot(true);
    storage::QueuedCompensationOrder item;
    item.id = "comp-root-rem-retry-rem";
    item.intent_id = "source-intent";
    item.bot_id = "fund";
    item.source = storage::CompSource::CustomEtf;
    item.leg_type = LegType::CustomEtf;
    item.symbol = "2317";
    item.action = Action::Buy;
    item.quantity = Shares::of(1100);
    item.original_trigger_price = px("100");
    item.tif = storage::TifType::Rod;
    item.status = status;
    item.reason = "R30";
    if (status == CompStatus::Failed) item.wait_code = "unknown_reconcile";
    return e.ledger->save_compensation_order(item, e.ctx->now_iso());
}

TEST_CASE("R30 every ancestor and the intent stop a split remainder and an unknown reject retry") {
    for (const auto* retired : {"comp-root", "comp-root-rem", "comp-root-rem-retry", "source-intent"}) {
        CAPTURE(retired);
        for (bool retry : {true, false}) {
            Ledger e(BrokerType::PaperTw);
            auto c = descendant(e, retry ? CompStatus::Failed : CompStatus::Processing);
            e.ledger->set_kv(std::string("comp_rem_cancelled:") + retired, "1", e.ctx->now_iso());
            if (retry) {
                auto o = e.add("refused", 1000, "100", OrderStatus::Rejected, Action::Buy, "fund");
                o.leg_type = LegType::CustomEtf;
                o.comp_id = c.id;
                o.symbol = c.symbol;
                o.reject_category = RejectCategory::SystemMaintenance;
                e.ledger->save_order(o);
                CHECK_FALSE(storage::cancellable_etf_remainder(*e.ledger, c));
                (void)engine::reconcile_unknown_comps(*e.ctx);
            } else {
                CHECK_FALSE(engine::finalize_executed_with_shortfall(*e.ctx, c, c.quantity, Shares::of(1000), "split", false));
            }
            CHECK(e.ledger->get_compensation_order(c.id)->status == CompStatus::CancelledUser);
            CHECK_FALSE(e.ledger->get_compensation_order(c.id + "-rem"));
            CHECK_FALSE(e.ledger->get_compensation_order(c.id + "-retry"));
        }
    }
}

TEST_CASE("R30 ETF dispatch rechecks cancellation after market data and before the broker") {
    for (bool during_quote : {false, true}) {
        Ledger e(BrokerType::PaperTw);
        const auto c = descendant(e, CompStatus::Queued);
        int calls = 0;
        if (!during_quote) e.ledger->set_kv("comp_rem_cancelled:comp-root", "1", e.ctx->now_iso());
        e.mock->quote_hook = [&](const std::string&) -> std::optional<feeds::Quote> {
            ++calls;
            if (during_quote) e.ledger->set_kv("comp_rem_cancelled:source-intent", "1", e.ctx->now_iso());
            return {};
        };
        (void)etf::process_custom_etf_compensations(*e.ctx, *e.gw, true);
        CHECK((calls > 0) == during_quote);
        CHECK(e.ledger->get_compensation_order(c.id)->status == CompStatus::CancelledUser);
        CHECK(e.mock->place_calls == 0);
        CHECK(e.ledger->find_orders_by_comp_id(c.id).empty());
    }
}

TEST_CASE("R30 an exact price does not verify a wall-clock fill, dated broker deals do") {
    for (bool same_time : {false, true}) {
        Ledger e;
        auto o = e.add("clock");
        const auto when = e.ctx->now_ms();
        e.book(o);
        const auto key = "unverified_fill_time:" + o.id;
        REQUIRE(e.current(o).filled_quantity == o.quantity);
        CHECK_FALSE(e.current(o).tentative_fill_price);
        CHECK(e.ledger->get_kv(key) == "1");
        e.reopen();
        e.book(o);
        CHECK(e.ledger->get_kv(key) == "1");
        const auto confirmed = when - (same_time ? 0 : 2000);
        e.book(o, confirmed);
        CHECK_FALSE(e.ledger->get_kv(key));
        const auto fills = e.ledger->list_order_fills(o.id);
        REQUIRE(fills.size() == 1);
        CHECK(fills.front().created_at == format_iso_utc(confirmed));
    }
}

TEST_CASE("R30 historical ETF rotation requires trustworthy clocks for both the sale and every reopening buy") {
    for (int fault : {0, 1, 2}) {
        CAPTURE(fault);
        Ledger e;
        const auto b = e.make_bot(true);
        const auto start = e.ctx->now_ms();
        auto initial = e.add("initial", 10, "110", OrderStatus::Submitted, Action::Buy, b.id);
        initial.leg_index = -1;
        e.ledger->save_order(initial);
        e.book(initial, start);
        auto sale = e.add("close", 10, "90", OrderStatus::Submitted, Action::Sell, b.id);
        sale.leg_index = -1;
        e.ledger->save_order(sale);
        e.clock.advance_ms(2000);
        auto buy = e.add("reopen", 10, "110", OrderStatus::Submitted, Action::Buy, b.id);
        buy.leg_index = -1;
        buy.symbol = "AVGO";
        e.ledger->save_order(buy);
        if (fault == 1) e.book(buy);
        else e.book(buy, start + 2000);
        REQUIRE(e.current(buy).status == OrderStatus::Filled);
        REQUIRE(e.ledger->get_kv("unverified_fill_time:" + buy.id).has_value() == (fault == 1));
        if (fault == 2) e.ledger->set_kv("unverified_fill_time:" + sale.id, "1", e.ctx->now_iso());
        const auto cash_before = e.cash();
        e.book(sale, start + 1000);
        if (fault) {
            CHECK(e.current(sale).status == OrderStatus::NeedsReview);
            CHECK(e.ledger->list_order_fills(sale.id).empty());
            CHECK(e.current(buy).cycle_count == b.cycle_count);
            CHECK(e.cash() == cash_before);
        } else {
            CHECK(e.current(sale).status == OrderStatus::Filled);
            CHECK(e.current(buy).cycle_count == b.cycle_count + 1);
        }
    }
}

TEST_CASE("R30 a partial working buy can rotate only after its broker deal confirms the execution time") {
    for (bool verified : {false, true}) {
        Ledger e;
        const auto b = e.make_bot(true);
        const auto start = e.ctx->now_ms();
        auto initial = e.add("opening", 10, "110", OrderStatus::Submitted, Action::Buy, b.id);
        initial.leg_index = -1;
        e.ledger->save_order(initial);
        e.book(initial, start);
        auto sale = e.add("late", 10, "90", OrderStatus::Submitted, Action::Sell, b.id);
        sale.leg_index = -1;
        e.ledger->save_order(sale);
        e.clock.advance_ms(2000);
        auto buy = e.add("working", 20, "110", OrderStatus::Submitted, Action::Buy, b.id);
        buy.leg_index = -1;
        buy.symbol = "AVGO";
        e.ledger->save_order(buy);
        auto u = e.echo(buy, TradeStatus::PartiallyFilled, 10, "100");
        (void)engine::process_single_order_update(*e.ctx, u, Money{});
        REQUIRE(e.ledger->get_kv("unverified_fill_time:" + buy.id));
        if (verified) {
            u.deals.push_back({Shares::of(10), px("100"), ratio("100"), "1", start + 2000, 0, Ratio::from_units(10)});
            u.deals_qty = Shares::of(10);
            u.priced_filled_qty = Ratio::from_units(10);
            (void)engine::process_single_order_update(*e.ctx, u, Money{});
            CHECK_FALSE(e.ledger->get_kv("unverified_fill_time:" + buy.id));
        }
        e.mock->statuses[buy.broker_order_id] = u;
        e.book(sale, start + 1000);
        CHECK(e.current(sale).status == (verified ? OrderStatus::Filled : OrderStatus::NeedsReview));
        CHECK(e.current(buy).cycle_count == b.cycle_count + (verified ? 1 : 0));
        CHECK((e.mock->last_cancel_id == buy.broker_order_id) == verified);
    }
}

TEST_CASE("R30 cancelling every zero-fill ETF gap skips the tranche and never unlocks a deep dip") {
    Ledger e(BrokerType::PaperTw);
    auto b = e.two_batches();
    for (const auto& c : b.etf_constituents) e.mock->dispositions[c.symbol].status_unknown = true;
    const auto receipt = etf::place_manual_etf_bot_order(*e.ctx, *e.gw, b, Action::Buy, {}, {}, {}, "skip-all");
    REQUIRE(receipt.at("queued_comp_ids").size() == 2);
    for (const auto& id : receipt.at("queued_comp_ids"))
        (void)engine::cancel_compensation_order(*e.ctx, id.get<std::string>());
    e.reopen();
    e.mock->dispositions.clear();
    b = e.ledger->get_bot(b.id).value();
    REQUIRE(b.tranches[0].status == TrancheStatus::Skipped);
    CHECK_FALSE(b.tranches[0].filled_shares.is_positive());
    CHECK_FALSE(b.tranches[0].planned_shares.is_positive());
    e.clock.advance_ms(kMsPerDay);
    b.tranches[0].etf_legs.front().planned_shares = Shares::of(1);
    e.ledger->save_bot(b, e.ctx->now_iso());
    (void)etf::queue_etf_gaps(*e.ctx, b.id);
    (void)etf::evaluate_etf_bot(*e.ctx, *e.gw, b.id);
    CHECK(e.ledger->list_compensation_orders("queued").empty());
    CHECK(e.ledger->get_bot(b.id)->tranches[0].status == TrancheStatus::Skipped);
    CHECK_FALSE(e.ledger->get_bot(b.id)->tranches[1].etf_fired_date);
    CHECK(e.mock->place_calls == 0);
}

TEST_CASE("R30 the second ETF dip needs a filled first tranche, shares and the anchor") {
    for (int missing : {0, 1, 2, 3}) {
        CAPTURE(missing);
        Ledger e(BrokerType::Paper);
        auto b = e.two_batches();
        auto& first = b.tranches.front();
        first.status = missing == 1 ? TrancheStatus::Submitted : TrancheStatus::Filled;
        if (missing != 2) first.filled_shares = first.planned_shares;
        if (missing != 3) b.t1_anchor_price = px("120");
        e.ledger->save_bot(b, e.ctx->now_iso());
        (void)etf::evaluate_etf_bot(*e.ctx, *e.gw, b.id);
        const auto after = e.ledger->get_bot(b.id).value();
        CHECK(after.tranches[1].etf_fired_date.has_value() == (missing == 0));
        CHECK((e.mock->place_calls > 0) == (missing == 0));
    }
}

TEST_CASE("R30 a zero-plan sell tier stays idle instead of reporting a fictitious fill") {
    Ledger e;
    auto b = e.make_bot(true);
    auto& t = b.tp_tiers.emplace_back();
    t.tier = 1;
    t.etf_fired_date = e.ctx->session().et_date_str;
    t.etf_basket_id = "empty";
    t.etf_legs.emplace_back().symbol = "NVDA";
    t.status = TierStatus::Submitted;
    etf::refresh_basket_status(*e.ctx, b);
    CHECK(t.status == TierStatus::Waiting);
}

TEST_CASE("R30 crash before ETF leg zero recovers only the already fired tranche") {
    Ledger e(BrokerType::PaperTw);
    auto b = e.two_batches();
    auto& t = b.tranches.front();
    t.etf_basket_id = "batch";
    t.etf_fired_date = e.ctx->session().et_date_str;
    for (const auto& c : b.etf_constituents) {
        auto& l = t.etf_legs.emplace_back();
        l.symbol = c.symbol;
        l.est_price = px("100");
        l.planned_shares = Shares::of(5);
    }
    const std::string key = "fire-only";
    const Json trigger{{"bot_id", b.id}, {"basket_id", "batch"}, {"tranche_index", 1}};
    e.ledger->atomic([&] {
        e.ledger->save_bot(b, e.ctx->now_iso());
        e.ledger->set_kv("etf_manual_trigger:" + key, trigger.dump(), e.ctx->now_iso());
        e.ledger->set_kv("etf_gap_key:batch", key, e.ctx->now_iso());
    });
    e.reopen();
    for (int n = 0; n < 2; ++n) {
        const auto r = etf::place_manual_etf_bot_order(*e.ctx, *e.gw, b, Action::Buy, {}, {}, {}, key);
        CHECK(r.at("idempotent_replay") == true);
        CHECK(r.at("basket_id") == "batch");
        CHECK(r.at("tranche_index") == 1);
        CHECK(r.at("legs").size() == 2);
        CHECK(r.at("queued") == true);
        CHECK(r.at("queued_shares") == 10);
        REQUIRE(r.at("queued_comp_ids").size() == 2);
        CHECK_FALSE(e.ledger->get_bot(b.id)->tranches[1].etf_fired_date);
    }
    CHECK(e.mock->place_calls == 0);
    for (const auto& c : e.ledger->list_compensation_orders("queued")) CHECK(c.etf_basket_id == "batch");
}

struct TwRoute {
    m4capi::Rig rig;
    std::shared_ptr<m4a::MockBroker> mock = std::make_shared<m4a::MockBroker>(BrokerType::PaperTw);

    template<class F>
    void account(F fn) {
        (void)rig.srv->manager().actor(BrokerType::PaperTw).post_sync([&](engine::EngineContext& ctx, engine::OrderGateway&) {
            fn(ctx);
            return 0;
        });
    }

    explicit TwRoute(int locked, int shares = 2100, bool basket = false) {
        mock->clock = &rig.srv->context().clock;
        mock->limits = {px("90"), px("110")};
        for (auto sym : {"2317", "2330"}) mock->quotes[sym] = mock->refs[sym] = px("100");
        Ledger seed(BrokerType::PaperTw);
        auto b = basket ? seed.two_batches() : seed.make_bot();
        account([&](engine::EngineContext& e) {
            e.replace_broker(mock);
            e.save_pools(seed.ctx->pools());
            if (basket) {
                auto fund = seed.ledger->get_custom_etf("fund").value();
                fund.base_prices_date = e.session().et_date_str;
                e.db().save_custom_etf(fund, e.now_iso());
            }
            b.total_shares = Shares::of(shares);
            b.avg_cost = shares ? px("100") : Px{};
            b.total_cost_basis = notional(b.avg_cost, b.total_shares);
            e.db().save_bot(b, e.now_iso());
            if (!locked) return;
            auto o = m4a::draft(b.symbol, Action::Buy, locked, "100");
            o.broker_type = e.account();
            o.id = "same-day";
            o.broker_order_id = "today";
            o.status = OrderStatus::Filled;
            o.bot_id = b.id;
            o.leg_type = LegType::ManualBot;
            o.cycle_count = b.cycle_count;
            o.filled_quantity = o.quantity;
            o.fill_price = b.avg_cost;
            o.notional_usd = o.cum_filled_value_usd = notional(b.avg_cost, o.quantity);
            o.created_at = e.now_iso();
            o.updated_at = o.created_at;
            e.db().save_order(o);
            storage::OrderFill f{"same-day-fill", o.id, o.broker_order_id, b.symbol, "BUY", o.quantity, o.quantity,
                                 b.avg_cost, o.notional_usd, Money{}, o.created_at, {}, {}, {}, {}};
            REQUIRE(e.db().record_order_fill(f));
        });
    }
    auto sell(const std::string& key) {
        return rig.post("/api/bots/bot/manual-order", {{"action", "SELL"}, {"quantity", 2100}}, "paper_tw", m4capi::idem(key));
    }
};

TEST_CASE("R30 HTTP ETF retry before receipt save replays the precise basket and live gaps") {
    TwRoute r(0, 0, true);
    const std::string key = "trigger-restart";
    std::string basket;
    bool before_first = false;
    r.account([&](engine::EngineContext& e) {
        e.before_place_hook = [&](const OrderRecord& o) {
            if (r.mock->place_calls) return;
            const auto raw = e.db().get_kv("etf_manual_trigger:" + key);
            if (!raw) return;
            const auto fire = Json::parse(*raw);
            basket = fire.at("basket_id").get<std::string>();
            before_first = fire.at("bot_id") == "bot" && fire.at("tranche_index") == 1 &&
                o.etf_basket_id == basket && e.db().get_bot("bot")->tranches.front().etf_basket_id == basket;
        };
    });
    for (auto id : {"one", "two"}) r.mock->results.push_back(m4a::result(OrderOutcome::Rejected, id, "系統維護中"));
    const auto post = [&] { return r.rig.post("/api/bots/bot/manual-order", {{"action", "BUY"}}, "paper_tw", m4capi::idem(key)); };
    const auto first = post();
    REQUIRE_MESSAGE(first.status == 200, first.raw.body);
    REQUIRE(before_first);
    const auto initial_calls = r.mock->place_calls;
    REQUIRE(initial_calls > 0);
    const auto ids = first.json.at("queued_comp_ids");
    REQUIRE(ids.size() == 2);
    r.account([&](engine::EngineContext& e) {
        e.before_place_hook = {};
        // Lose only the last write, after a transient rejection left both legs queued.
        e.db().delete_kv(storage::idempotency_kv_key(key));
    });
    const auto replay = post();
    REQUIRE_MESSAGE(replay.status == 200, replay.raw.body);
    CHECK(replay.json.at("basket_id") == basket);
    CHECK(replay.json.at("tranche_index") == 1);
    CHECK(replay.json.at("etf_basket") == true);
    CHECK(replay.json.at("queued") == true);
    CHECK(replay.json.at("queued_comp_ids") == ids);
    CHECK(replay.json.at("queued_shares") == first.json.at("queued_shares"));
    std::int64_t left = 0;
    r.account([&](engine::EngineContext& e) {
        storage::save_idempotency_result(e.db(), key, {{"kind", "manual_bot"}, {"result", first.json}}, e.now_iso());
        (void)engine::cancel_compensation_order(e, ids.at(0).get<std::string>());
        left = e.db().get_compensation_order(ids.at(1).get<std::string>())->quantity.count();
        CHECK_FALSE(e.db().get_bot("bot")->tranches[1].etf_fired_date);
    });
    const auto partial = post();
    CHECK(partial.json.at("queued_comp_ids") == Json::array({ids.at(1)}));
    CHECK(partial.json.at("queued_shares") == left);
    r.account([&](engine::EngineContext& e) {
        (void)engine::cancel_compensation_order(e, ids.at(1).get<std::string>());
    });
    const auto done = post();
    CHECK(done.json.at("queued") == false);
    CHECK(done.json.at("queued_comp_ids").empty());
    CHECK(done.json.at("queued_shares") == 0);
    CHECK(r.mock->place_calls == initial_calls);
}

TEST_CASE("R30 second-leg refusal or pre-gate block preserves 1000 T+1 and reports exactly 100 failed") {
    for (bool gate : {false, true}) {
        CAPTURE(gate);
        TwRoute r(1000);
        const std::string key = "exit-two";
        std::string accepted;
        bool anchored = false;
        r.account([&](engine::EngineContext& e) {
            e.before_place_hook = [&](const OrderRecord& o) {
                if (accepted.empty()) {
                    accepted = o.id;
                    return;
                }
                const auto raw = e.db().get_kv("deferred_t1_plan:" + accepted);
                if (!raw) return;
                const auto plan = Json::parse(*raw);
                anchored = plan.at("today_rem_qty") == 0 && plan.at("today_receipt").is_null() &&
                    plan.at("t1_rem_qty") == 1000 && !e.db().get_kv("deferred_t1_plan:" + o.id);
            };
        });
        r.mock->results.push_back(m4a::result(OrderOutcome::Submitted, "common"));
        if (gate) {
            r.mock->on_place = [&](const BrokerOrderRequest&) { r.mock->dispositions["2317"].status_unknown = true; };
        } else {
            r.mock->results.push_back(m4a::result(OrderOutcome::Rejected, "odd", "永久拒單"));
        }
        std::string cid;
        for (int attempt = 0; attempt < 2; ++attempt) {
            const auto reply = r.sell(key);
            REQUIRE_MESSAGE(reply.status == 200, reply.raw.body);
            CHECK(reply.json.at("failed_quantity") == 100);
            CHECK(reply.json.at("sent_quantity") == 1000);
            CHECK(reply.json.at("t1_queued_quantity") == 1000);
            const auto& c = reply.json.at("t1_compensation");
            CHECK(c.at("intent_id") == key + "|t1");
            CHECK(c.at("quantity") == 1000);
            if (attempt == 0) cid = c.at("id").get<std::string>();
            CHECK(c.at("id") == cid);
            CHECK_FALSE(reply.json.contains("today_compensation"));
        }
        if (!gate) CHECK(anchored);
        CHECK(r.mock->place_calls == (gate ? 1 : 2));
        r.account([&](engine::EngineContext& e) {
            CHECK(e.db().list_kv_prefix("deferred_t1_plan:").empty());
            CHECK_FALSE(storage::get_idempotency_result(e.db(), key + "|today_rem"));
            CHECK_FALSE(storage::get_idempotency_result(e.db(), key + "|today"));
            CHECK(e.db().list_compensation_orders("queued").size() == 1);
        });
    }
}

TEST_CASE("R30 unknown common lot preserves both portable children and a crash after fill recovers them once") {
    TwRoute r(1000);
    const std::string key = "exit-crash";
    r.mock->results.push_back(m4a::result(OrderOutcome::Unknown, "lost", "timeout", BrokerErrorCode::OutcomeUnknown));
    const auto response = r.sell(key);
    REQUIRE(response.status == 400);
    r.account([&](engine::EngineContext& e) {
        auto o = e.db().get_order_by_broker_id("lost").value();
        const auto marker = "deferred_t1_plan:" + o.id;
        auto plan = Json::parse(e.db().get_kv(marker).value());
        for (const auto* field : {"bot_id", "symbol", "key", "idempotency_key", "target_et_date", "reason", "order_type",
                                  "tif", "limit_price", "min_sell_floor_price"}) CHECK(plan.contains(field));
        CHECK(plan.at("key") == key);
        CHECK(plan.at("today_intent_id") == key + "|today_rem");
        CHECK(plan.at("intent_id") == key + "|t1");
        CHECK(plan.at("today_rem_qty") == 100);
        CHECK(plan.at("t1_rem_qty") == 1000);
        CHECK(plan.at("today_receipt").at("compensation").at("quantity") == 100);
        CHECK(plan.at("receipt").at("compensation").at("quantity") == 1000);
        CHECK(e.db().list_compensation_orders().empty());
        // Simulate a synchronous ACK and fill committed before the next route leg.
        o.status = OrderStatus::Submitted;
        e.db().save_order(o);
        BrokerTradeStatus u;
        u.broker_order_id = o.broker_order_id;
        u.status = TradeStatus::Filled;
        u.action = o.action;
        u.has_action = true;
        u.order_qty = u.filled_qty = o.quantity;
        u.symbol = o.symbol;
        u.order_datetime_ms = e.now_ms();
        u.avg_fill_price = px("100");
        (void)engine::process_single_order_update(e, u);
        REQUIRE(e.db().get_order_by_id(o.id)->status == OrderStatus::Filled);
        REQUIRE(e.db().get_kv(marker));
        r.mock->statuses[o.broker_order_id] = u;
        (void)engine::run_startup_recovery(e);
        (void)engine::run_startup_recovery(e);
        CHECK_FALSE(e.db().get_kv(marker));
        CHECK(e.db().list_compensation_orders("queued").size() == 2);
        CHECK(storage::get_idempotency_result(e.db(), key + "|today_rem"));
        CHECK(storage::get_idempotency_result(e.db(), key + "|t1"));
    });
}

TEST_CASE("R30 flat Python sale plans decode without nested receipts and respect legacy today keys") {
    for (bool legacy : {false, true}) {
        Ledger e(BrokerType::PaperTw);
        auto b = e.make_bot();
        b.total_shares = Shares::of(2100);
        b.avg_cost = px("100");
        b.total_cost_basis = money("210000");
        e.ledger->save_bot(b, e.ctx->now_iso());
        const std::string key = "python-sale";
        auto o = e.add("accepted", 1000, "98", OrderStatus::Submitted, Action::Sell, b.id);
        o.symbol = b.symbol;
        o.idempotency_key = key + "|twleg|0";
        e.ledger->save_order(o);
        Json plan{{"key", key}, {"bot_id", b.id}, {"symbol", b.symbol}, {"intent_id", key + "|t1"},
                  {"today_intent_id", key + (legacy ? "|today" : "|today_rem")}, {"target_et_date", "2026-12-16"},
                  {"reason", "Python T+1"}, {"order_type", "LMT"}, {"tif", "ROD"}, {"limit_price", 98},
                  {"min_sell_floor_price", 97}, {"today_rem_qty", 100}, {"t1_rem_qty", 1000}};
        if (legacy) storage::save_idempotency_result(*e.ledger, key + "|today", {{"kind", "manual_bot"}}, e.ctx->now_iso());
        for (int attempt = 0; attempt < 2; ++attempt) {
            e.ledger->set_kv("deferred_t1_plan:" + o.id, plan.dump(), e.ctx->now_iso());
            e.ledger->atomic([&] { engine::settle_manual_sale(*e.ctx, o, false); });
        }
        const auto rows = e.ledger->list_compensation_orders("queued");
        REQUIRE(rows.size() == (legacy ? 1U : 2U));
        for (const auto& c : rows) {
            CHECK(c.bot_id == b.id);
            CHECK(c.symbol == b.symbol);
            CHECK(c.min_sell_floor_price == px("97"));
            CHECK(c.tif == storage::TifType::Rod);
            if (c.intent_id == key + "|t1") {
                CHECK(c.quantity == Shares::of(1000));
                CHECK(c.target_et_date == "2026-12-16");
                CHECK(c.reason == "Python T+1");
                CHECK(c.wait_code == "t1_locked");
            } else {
                CHECK(c.intent_id == key + "|today_rem");
                CHECK(c.quantity == Shares::of(100));
                CHECK(c.target_et_date == e.ctx->session().et_date_str);
            }
        }
        CHECK_FALSE(e.ledger->get_kv("deferred_t1_plan:" + o.id));
    }
}

TEST_CASE("R30 a wholly deferred TW sell replays the live compensation after cancellation") {
    TwRoute r(2100);
    const std::string key = "all-deferred";
    const auto first = r.sell(key);
    REQUIRE_MESSAGE(first.status == 200, first.raw.body);
    const auto id = first.json.at("compensation").at("id").get<std::string>();
    r.account([&](engine::EngineContext& e) { (void)engine::cancel_compensation_order(e, id); });
    const auto replay = r.sell(key);
    REQUIRE_MESSAGE(replay.status == 200, replay.raw.body);
    CHECK(replay.json.at("compensation").at("id") == id);
    CHECK(replay.json.at("compensation").at("status") == "cancelled_user");
    CHECK(replay.json.at("queued") == false);
    CHECK(r.mock->place_calls == 0);
}

TEST_CASE("R30 timeout counts an unattempted odd lot as unknown and partially sent requires sent shares") {
    for (bool partial : {false, true}) {
        Ledger e(BrokerType::PaperTw);
        auto o = e.add("refused", 1000, "100", OrderStatus::Cancelled);
        o.idempotency_key = "timeout|twleg|0";
        if (partial) {
            o.filled_quantity = Shares::of(30);
            o.fill_price = px("100");
        }
        e.ledger->save_order(o);
        const auto receipt = engine::saved_spot_receipt(*e.ledger, "timeout", Shares::of(1100));
        REQUIRE(receipt);
        CHECK(receipt->at("execution_summary").at("unknown_shares") == 100);
        CHECK(receipt->at("sent_quantity") == (partial ? 30 : 0));
        CHECK(receipt->at("failed_quantity") == (partial ? 970 : 1000));
        CHECK(receipt->at("partial_failure") == true);
        CHECK(receipt->at("partially_sent") == partial);
    }
}
}  // namespace
