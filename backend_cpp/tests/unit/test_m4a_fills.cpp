// M4-A fill settlement scenarios: partial fills, duplicate-report idempotency, exact US commission / TAF and TW
// commission / securities tax, weighted average cost, realized PnL + skim + cycle reset, sell overfill, late fill
// recovery, tentative price correction, fractional terminal fills -> needs_review, and atomic rollback.
#include "m4a_support.hpp"

#include "engine/bot_legs.hpp"
#include "engine/calculator.hpp"
#include "engine/fills.hpp"
#include "engine/order_updates.hpp"
#include "engine/reservations.hpp"

using namespace m4a;
using engine::SubmitKind;
using core::Action;
using core::OrderStatus;

namespace {

broker::BrokerTradeStatus upd(const Env& e, const std::string& id, broker::TradeStatus st, std::int64_t qty, std::int64_t filled,
                              std::optional<Px> avg, bool tentative = false) {
    broker::BrokerTradeStatus t;
    const auto& request = e.mock->placed_by_id.at(id);
    t.broker_order_id = id;
    t.symbol = request.symbol.value();
    t.action = request.action;
    t.has_action = true;
    t.order_datetime_ms = e.clock.now_utc_ms();
    t.status = st;
    t.order_qty = Shares::of(qty);
    t.filled_qty = Shares::of(filled);
    t.avg_fill_price = avg;
    if (avg && !tentative) t.exact_avg_fill_price = core::Ratio::from_raw(core::checked_mul(avg->raw(), core::Ratio::kScale / core::Px::kScale));
    t.price_is_tentative = tentative;
    return t;
}

storage::BotConfig make_bot(Env& e, const char* sym, std::int64_t shares, const char* avg, const char* basis) {
    storage::BotConfig b;
    b.id = "bot-1";
    b.name = "測試機器人";
    b.symbol = sym;
    b.broker_mode = e.settings.broker_type;
    b.budget_usd = money("1500000");
    b.reference_high = px(avg);
    b.total_shares = Shares::of(shares);
    b.avg_cost = px(avg);
    b.total_cost_basis = money(basis);
    b.status = core::BotStatus::Holding;
    engine::calc::TranchePlanInput in{b.budget_usd, b.tranche_weights, b.buy_drops_pct, b.anchor_mode, b.reference_high,
                                      px(avg), std::nullopt, Ratio::from_raw(28'500), e.ctx->market(), sym};
    b.tranches = engine::calc::compute_tranche_plan(in);
    engine::refresh_tp_tiers(*e.ctx, b, true);
    return e.ledger->save_bot(b, e.ctx->now_iso());
}

}  // namespace

TEST_SUITE("m4a.fills") {
    TEST_CASE("US partial fills: cumulative delta, duplicate replay is a no-op, exact fees + weighted average cost") {
        Env e(core::BrokerType::ShioajiSim, ny("2026-12-07", 11), false);
        e.mock->quotes["SMH"] = px("50");
        e.set_cash(money("100000"));
        const auto s = submit(e, draft("SMH", Action::Buy, 100, "51"));
        REQUIRE(s.kind == SubmitKind::Submitted);
        const std::string bid = s.order.broker_order_id;
        auto ev = engine::process_single_order_update(*e.ctx, upd(e, bid, broker::TradeStatus::PartiallyFilled, 100, 40, px("50")));
        REQUIRE(ev.has_value());
        CHECK(ev->type == "order_partial_filled");
        CHECK(e.ctx->pools().broker_cash_usd == money("97998.40"));  // 2,000 + 1.60 commission (0.08 %)
        CHECK(e.ledger->get_manual_position("SMH")->shares == Shares::of(40));
        // the same cumulative report again (push + poll race): nothing booked twice
        CHECK_FALSE(engine::process_single_order_update(*e.ctx, upd(e, bid, broker::TradeStatus::PartiallyFilled, 100, 40, px("50"))).has_value());
        CHECK(e.ctx->pools().broker_cash_usd == money("97998.40"));
        CHECK(e.ledger->list_order_fills(s.order.id).size() == 1);
        // the rest at a moving cumulative average: delta gross 5,030 - 2,000, delta fee 4.02 - 1.60
        ev = engine::process_single_order_update(*e.ctx, upd(e, bid, broker::TradeStatus::Filled, 100, 100, px("50.30")));
        REQUIRE(ev.has_value());
        CHECK(ev->type == "order_filled");
        const auto o = e.ledger->get_order_by_id(s.order.id);
        CHECK(o->status == OrderStatus::Filled);
        CHECK(o->booked_fee_usd == money("4.02"));
        CHECK(o->cum_filled_value_usd == money("5030"));
        const auto fills = e.ledger->list_order_fills(s.order.id);
        REQUIRE(fills.size() == 2);
        CHECK(fills[1].fill_price == px("50.5"));
        CHECK(fills[1].notional_usd == money("3030"));
        CHECK(fills[1].fee_usd == money("2.42"));
        const auto pos = e.ledger->get_manual_position("SMH");
        CHECK(pos->shares == Shares::of(100));
        CHECK(pos->avg_cost == px("50.30"));
        CHECK(pos->total_cost_basis == money("5034.02"));
        CHECK(e.ctx->pools().broker_cash_usd == money("94965.98"));
        CHECK(engine::buy_reservations(*e.ctx, e.settings).all == Money{});  // filled: reservation released
        // SELL realized PnL with the TAF (ceil(qty x 0.000166, cents), max 8.30)
        e.mock->results.push_back(m4a::filled_result("MOCK-SELL", "SMH", core::Action::Sell, core::Shares::of(100), px("55"), e.clock.now_utc_ms()));
        REQUIRE(submit(e, draft("SMH", Action::Sell, 100, "55")).kind == SubmitKind::Filled);
        const auto pnl = e.ledger->total_manual_realized_pnl();
        CHECK(pnl == money("461.56"));  // 5,500 - 4.40 commission - 0.02 TAF - 5,034.02 basis
        CHECK_FALSE(e.ledger->get_manual_position("SMH").has_value());
    }

    TEST_CASE("TW bot take-profit fill: commission + 0.3 % tax, pro-rata basis, skim 70 %, cycle reset") {
        Env e(core::BrokerType::ShioajiTwSim, tpe("2026-12-07", 10), false);
        e.mock->quotes["2330"] = px("1100");
        e.set_cash(money("0"));
        auto bot = make_bot(e, "2330", 1000, "1000", "1000285");
        auto o = draft("2330", Action::Sell, 1000, "1100", storage::OrderKind::Lmt, storage::TifType::Rod);
        o.bot_id = bot.id;
        o.bot_name = bot.name;
        o.leg_type = storage::LegType::TpTier;
        o.leg_index = 1;
        o.cycle_count = 1;
        e.mock->results.push_back(m4a::filled_result("TW-1", "2330", core::Action::Sell, core::Shares::of(1000), px("1100"), e.clock.now_utc_ms()));
        const auto out = submit(e, o, engine::OrderOrigin::BotTier);
        REQUIRE(out.kind == SubmitKind::Filled);
        CHECK(out.order.booked_fee_usd == money("3613"));  // floor(1.1e6 x 0.1425 % x 0.2) = 313 + tax 3,300
        const auto entry = e.ledger->list_ledger(5).front();
        CHECK(entry.realized_profit_usd == money("96102"));
        CHECK(entry.profit_skimmed_usd == money("67271.40"));
        CHECK(entry.profit_compounded_usd == money("28830.60"));
        CHECK(entry.principal_returned_usd == money("1000285"));
        const auto pools = e.ctx->pools();
        CHECK(pools.broker_cash_usd == money("1029115.60"));
        CHECK(pools.skimmed_cash_pool_usd == money("67271.40"));
        const auto after = e.ledger->get_bot(bot.id);
        CHECK(after->total_shares == Shares{});
        CHECK(after->cycle_count == 2);  // flat + auto_reset_cycle: new cycle anchored at the exit price
        CHECK(after->reference_high == px("1100"));
        CHECK(after->realized_profit_usd == money("96102"));
    }

    TEST_CASE("sell overfill is credited (never dropped), late fill on a cancelled order is recovered") {
        Env e(core::BrokerType::ShioajiTwSim, tpe("2026-12-07", 10), false);
        e.mock->quotes["2330"] = px("1000");
        e.set_cash(money("2500000"));  // leaves headroom above bot's NT$1.5M active waiting reserve for the NT$990k late-fill spot test
        auto bot = make_bot(e, "2330", 500, "1000", "500142");
        auto o = draft("2330", Action::Sell, 500, "1000", storage::OrderKind::Lmt, storage::TifType::Rod);
        o.bot_id = bot.id;
        o.leg_type = storage::LegType::ManualBot;
        o.cycle_count = 1;
        const auto s = submit(e, o, engine::OrderOrigin::ManualBot);
        REQUIRE(s.kind == SubmitKind::Submitted);
        // the bot's shares shrink meanwhile (e.g. a manual transfer): the broker then fills 500 -> 200 overfill
        auto b2 = *e.ledger->get_bot(bot.id);
        b2.total_shares = Shares::of(300);
        e.ledger->save_bot(b2, e.ctx->now_iso());
        const auto ev = engine::process_single_order_update(*e.ctx, upd(e, s.order.broker_order_id, broker::TradeStatus::Filled, 500, 500, px("1000")));
        REQUIRE(ev.has_value());
        CHECK(e.notified_type("sell_overfill_alert"));
        CHECK(e.ledger->get_bot(bot.id)->total_shares == Shares{});
        // late fill: a locally cancelled order still gets its fill settled
        const auto b = submit(e, draft("2330", Action::Buy, 1000, "990", storage::OrderKind::Lmt, storage::TifType::Rod));
        REQUIRE(b.kind == SubmitKind::Submitted);
        auto cxl_b = upd(e, b.order.broker_order_id, broker::TradeStatus::Cancelled, 1000, 0, std::nullopt);
        engine::process_single_order_update(*e.ctx, cxl_b);
        CHECK(e.ledger->get_order_by_id(b.order.id)->status == OrderStatus::Cancelled);
        const auto late = engine::process_single_order_update(*e.ctx, upd(e, b.order.broker_order_id, broker::TradeStatus::Filled, 1000, 1000, px("990")));
        REQUIRE(late.has_value());
        CHECK(e.ledger->get_order_by_id(b.order.id)->status == OrderStatus::Filled);
        CHECK(e.notified_type("late_fill_recovered"));
        CHECK(e.ledger->get_manual_position("2330")->shares == Shares::of(1000));
    }

    TEST_CASE("tentative price correction re-prices cash, basis and the fill chunks exactly once") {
        Env e(core::BrokerType::ShioajiSim, ny("2026-12-07", 11), false);
        e.mock->quotes["SMH"] = px("100");
        e.set_cash(money("10000"));
        const auto s = submit(e, draft("SMH", Action::Buy, 10, "100"));
        REQUIRE(s.kind == SubmitKind::Submitted);
        engine::process_single_order_update(*e.ctx, upd(e, s.order.broker_order_id, broker::TradeStatus::Filled, 10, 10, px("100"), true));
        CHECK(e.ctx->pools().broker_cash_usd == money("8999.20"));
        CHECK(e.ledger->get_order_by_id(s.order.id)->tentative_fill_price);
        const auto ev = engine::process_single_order_update(*e.ctx, upd(e, s.order.broker_order_id, broker::TradeStatus::Filled, 10, 10, px("99.5")));
        REQUIRE(ev.has_value());
        CHECK(ev->type == "order_price_corrected");
        CHECK(e.ctx->pools().broker_cash_usd == money("9004.20"));  // 995 + 0.80 instead of 1,000 + 0.80
        const auto o = e.ledger->get_order_by_id(s.order.id);
        CHECK_FALSE(o->tentative_fill_price);
        CHECK(o->fill_price == px("99.5"));
        CHECK(e.ledger->list_order_fills(s.order.id).front().notional_usd == money("995"));
        CHECK(e.ledger->get_manual_position("SMH")->avg_cost == px("99.5"));
        CHECK_FALSE(engine::process_single_order_update(*e.ctx, upd(e, s.order.broker_order_id, broker::TradeStatus::Filled, 10, 10, px("99.5"))).has_value());
    }

    TEST_CASE("a terminal fractional fill goes to needs_review; fills roll back atomically on any error") {
        Env e(core::BrokerType::ShioajiSim, ny("2026-12-07", 11), false);
        e.mock->quotes["SMH"] = px("100");
        e.set_cash(money("10000"));
        const auto s = submit(e, draft("SMH", Action::Buy, 10, "100"));
        auto frac = upd(e, s.order.broker_order_id, broker::TradeStatus::Filled, 10, 9, px("100"));
        frac.has_fractional_fill = true;
        frac.exact_filled_qty = ratio("9.5");
        const auto ev = engine::process_single_order_update(*e.ctx, frac);
        REQUIRE(ev.has_value());
        CHECK(ev->type == "order_needs_review");
        CHECK(e.ledger->get_order_by_id(s.order.id)->status == OrderStatus::NeedsReview);
        CHECK(e.ctx->pools().broker_cash_usd == money("10000"));  // nothing truncated into the whole-share ledger

        storage::OrderRecord o = *e.ledger->get_order_by_id(s.order.id);
        CHECK_THROWS_AS(engine::apply_spot_fill(*e.ctx, o, engine::FillDelta{Shares::of(1), px("100"), std::nullopt, std::nullopt, true},
                                                e.settings),
                        std::logic_error);  // outside LedgerDb::atomic() is refused
        CHECK_THROWS_AS(e.ledger->atomic([&] {
            (void)engine::apply_spot_fill(*e.ctx, o, engine::FillDelta{Shares::of(5), px("100"), std::nullopt, std::nullopt, true}, e.settings);
            throw std::runtime_error("injected failure after the settlement");
        }),
                        std::runtime_error);
        CHECK(e.ctx->pools().broker_cash_usd == money("10000"));
        CHECK_FALSE(e.ledger->get_manual_position("SMH").has_value());
    }
}
