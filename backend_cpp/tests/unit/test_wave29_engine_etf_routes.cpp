// Wave R29, Track 3B — Engine, Accounting, ClassicGrid, ETF & Routes regression tests.
#include <doctest/doctest.h>

#include "native_order_book.hpp"
#include "m4b_support.hpp"
#include "m4c_api_support.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/comp_exec.hpp"
#include "engine/classic_grid_edit.hpp"
#include "engine/etf/etf_bot_queue.hpp"
#include "engine/etf/etf_rebase.hpp"
#include "engine/bot_rules.hpp"
#include "engine/cash_sync.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_sync.hpp"
#include "engine/recovery.hpp"
#include "engine/reservations.hpp"
#include "engine/review_resolution.hpp"
#include "engine/spot_orders.hpp"
#include "engine/etf/etf_bot_basket.hpp"
#include "storage/idempotency.hpp"
#include "engine/etf/etf_bot_exit.hpp"
#include "engine/etf/etf_comp.hpp"
#include "engine/etf/etf_plan.hpp"
#include "engine/etf/etf_trade.hpp"
#include "engine/order_updates.hpp"
#include "engine/reverse_fill.hpp"
#include "engine/spot_receipt.hpp"
#include "engine/tentative_price.hpp"
#include "engine/us_fee_timeline.hpp"

namespace {
using engine::Json;
using m4a::ratio;
using storage::EtfTradeAction;
using storage::LegType;
using storage::OrderRecord;
namespace etf = engine::etf;

BrokerDeal deal(int qty, const char* price, std::int64_t ms, const std::string& seq) {
    return {Shares::of(qty), px(price), ratio(price), seq, ms, 0, Ratio::from_units(qty)};
}

struct Account : Book {
    explicit Account(BrokerType mode = BrokerType::ShioajiLive) : Book(mode) {
        settings.strict_live_balance_check = false;
        settings.buy_cash_buffer_pct = {};
        settings.monthly_fee_cap_usd = money("100");
        settings.fee_rate_pct = ratio("0.08");
        settings.overflow_fee_rate_pct = ratio("1");
        set_cash(money("1000000"));
        if (ctx->profile().tw()) {
            clock.set_utc_ms(m4a::tpe("2026-12-15", 10, 0));
            mock->limits = {px("90"), px("110")};
        }
        for (const auto* sym : {"2317", "2330", "NVDA", "AVGO"}) {
            mock->refs[sym] = px("100");
            m4b::set_quote(*this, sym, "100");
        }
    }

    storage::CustomEtf basket(int held = 0) {
        storage::CustomEtf fund;
        fund.id = "fund";
        fund.name = "Wave 29";
        fund.ticker = "R29ETF";
        fund.base_prices_date = ctx->session().et_date_str;
        fund.broker_mode = ctx->account();
        const bool tw = ctx->profile().tw();
        for (const auto* sym : {tw ? "2317" : "NVDA", tw ? "2330" : "AVGO"}) {
            storage::EtfConstituent c;
            c.symbol = sym;
            c.target_weight_pct = ratio("50");
            if (fund.constituents.empty() && held > 0) {
                c.shares = Shares::of(held);
                c.avg_cost = px("90");
                c.pure_cost = c.total_cost_basis = notional(c.avg_cost, c.shares);
            }
            fund.constituents.push_back(c);
            fund.base_prices[sym] = px("100");
        }
        return ledger->save_custom_etf(fund, ctx->now_iso());
    }

    storage::BotConfig make_bot(bool classic = false, int held = 0) {
        storage::BotConfig bot;
        bot.id = "bot";
        bot.name = "R29";
        bot.broker_mode = ctx->account();
        bot.symbol = ctx->profile().tw() ? "2317" : "NVDA";
        bot.strategy_type = classic ? storage::StrategyType::ClassicGrid : storage::StrategyType::WideGrid;
        bot.status = BotStatus::Monitoring;
        bot.auto_reset_cycle = !classic;
        bot.budget_usd = money("200000");
        bot.reference_high = px("120");
        bot.skim_ratio_pct = {};
        if (!classic) {
            const auto fund = basket(held);
            bot.custom_etf_id = fund.id;
            bot.etf_constituents = fund.constituents;
            bot.total_shares = Shares::of(held);
            bot.total_cost_basis = fund.constituents.front().total_cost_basis;
            if (held > 0) bot.avg_cost = px("90");
        } else {
            auto& cg = bot.classic_grid.emplace();
            cg.lower_price = px("100");
            cg.upper_price = px("110");
            cg.grid_count = 2;
            cg.grid_prices = {cg.lower_price, px("105"), cg.upper_price};
            cg.initial_buy_done = true;
            cg.per_grid_shares = Shares::of(10);
            for (std::int64_t i = 0; i < 2; ++i) {
                storage::ClassicGridLevel lv;
                lv.index = i;
                lv.buy_price = cg.grid_prices.at(static_cast<std::size_t>(i));
                lv.sell_price = cg.grid_prices.at(static_cast<std::size_t>(i + 1));
                cg.levels.push_back(lv);
            }
        }
        return ledger->save_bot(bot, ctx->now_iso());
    }

    OrderRecord leg(const std::string& id, int qty, Action side, int level = -1, const std::string& sym = "NVDA") {
        auto o = add(id, qty, side == Action::Buy ? "110" : "90", OrderStatus::Submitted, side, "bot");
        o.cycle_count = ledger->get_bot("bot")->cycle_count;
        o.symbol = sym;
        o.leg_index = level;
        if (level >= 0) {
            o.leg_type = side == Action::Buy ? LegType::Tranche : LegType::TpTier;
        }
        ledger->save_order(o);
        return o;
    }

    void fill(const OrderRecord& o, const char* price, bool provisional = false, std::optional<Money> fee = {}) {
        const auto update = echo(o, TradeStatus::Filled, static_cast<int>(o.quantity.count()), price, provisional);
        (void)engine::process_single_order_update(*ctx, update, fee);
        REQUIRE(current(o).filled_quantity == o.quantity);
    }

    void confirm(const OrderRecord& o, std::vector<BrokerDeal> deals, std::optional<Money> fee = {}) {
        auto u = echo(o, TradeStatus::Filled, static_cast<int>(o.quantity.count()));
        u.deals = std::move(deals);
        const auto cost = engine::prefix_deals_cost(u.deals, o.quantity).value();
        u.avg_fill_price = cost.avg_price;
        u.exact_avg_fill_price = cost.exact_avg;
        u.exact_cum_gross = cost.exact_gross;
        u.exact_cum_value = cost.exact_cum;
        u.deals_qty = o.quantity;
        u.priced_filled_qty = Ratio::from_units(o.quantity.count());
        (void)engine::process_single_order_update(*ctx, u, fee);
    }
};

void edit_grid(Account& e, int levels = 3) {
    auto bot = e.ledger->get_bot("bot").value();
    bot.is_paused = true;
    bot.status = BotStatus::Paused;
    e.ledger->save_bot(bot, e.ctx->now_iso());
    engine::ClassicGridEditParams req;
    req.lower_price = px("90");
    req.upper_price = px("135");
    req.grid_count = levels;
    req.idempotency_key = "wave29-edit-" + std::to_string(levels);
    REQUIRE(engine::edit_classic_grid_bot(*e.ctx, *e.gw, bot.id, req).at("applied") == true);
}

std::shared_ptr<m4a::MockBroker> tw_bot(m4capi::Rig& rig, int today, int held = 1100) {
    const auto mock = std::make_shared<m4a::MockBroker>(BrokerType::PaperTw);
    mock->clock = &rig.srv->context().clock;
    mock->quotes["2317"] = px("100");
    mock->refs["2317"] = px("100");
    mock->limits = {px("90"), px("110")};
    (void)rig.srv->manager().actor(BrokerType::PaperTw).post_sync([=](engine::EngineContext& e, engine::OrderGateway&) {
        e.replace_broker(mock);
        storage::BotConfig bot;
        bot.broker_mode = e.account();
        bot.id = "twbot";
        bot.symbol = "2317";
        bot.name = "TW";
        bot.status = BotStatus::Monitoring;
        bot.budget_usd = money("200000");
        bot.total_shares = Shares::of(held);
        bot.total_cost_basis = notional(px("100"), bot.total_shares);
        bot.avg_cost = px("100");
        e.db().save_bot(bot, e.now_iso());
        if (today) {
            auto o = m4a::draft("2317", Action::Buy, today, "100");
            o.id = "today";
            o.broker_order_id = "bought";
            o.bot_id = bot.id;
            o.leg_type = LegType::ManualBot;
            o.cycle_count = bot.cycle_count;
            o.status = OrderStatus::Filled;
            o.broker_type = e.account();
            o.filled_quantity = o.quantity;
            o.fill_price = px("100");
            o.notional_usd = o.cum_filled_value_usd = notional(*o.fill_price, o.quantity);
            o.created_at = e.now_iso();
            o.updated_at = o.created_at;
            e.db().save_order(o);
            storage::OrderFill f{"today-fill", o.id, o.broker_order_id, o.symbol, "BUY", o.quantity, o.quantity,
                                 *o.fill_price, o.notional_usd, Money{}, o.created_at, {}, {}, {}, {}};
            REQUIRE(e.db().record_order_fill(f));
        }
        return 0;
    });
    return mock;
}
storage::BotConfig tranche(Account& e) {
    auto bot = e.make_bot(false, 10);
    storage::TrancheState t;
    t.index = 1;
    t.allocated_usd = money("10000");
    t.planned_shares = Shares::of(10);
    bot.tranches.push_back(t);
    return e.ledger->save_bot(bot, e.ctx->now_iso());
}

TEST_CASE("R29 cancelled broker exposure locks cash, both ETF owners and the remaining buy plan") {
    Account e;
    auto bot = tranche(e);
    auto& t = bot.tranches.front();
    t.etf_basket_id = "live";
    t.etf_fired_date = e.ctx->session().et_date_str;
    auto& leg = t.etf_legs.emplace_back();
    leg.symbol = "NVDA";
    leg.planned_shares = t.planned_shares;
    e.ledger->save_bot(bot, e.ctx->now_iso());
    auto o = e.leg("cancelled", 10, Action::Buy, 1);
    o.status = OrderStatus::Cancelled;
    o.etf_basket_id = "live";
    e.ledger->save_order(o);
    e.ledger->set_kv("cancel_observed_qty:" + o.id, "3", e.ctx->now_iso());
    e.ledger->set_kv("cancel_observed_qty_e8:" + o.id, "300000000", e.ctx->now_iso());
    CHECK(e.ledger->list_reserved_orders_safe().valid.empty());
    REQUIRE(e.ledger->list_reserved_orders_safe(true).valid.size() == 1);
    CHECK(engine::remaining_tranche_shares(*e.ctx, bot, t) == Shares::of(7));
    const auto b = etf::find_basket(bot, LegType::Tranche, 1);
    REQUIRE(b);
    CHECK(etf::etf_missing(*b, leg, etf::etf_inflight(*e.ctx, bot.id)) == Shares::of(7));
    broker::BrokerAccountBalance bal;
    bal.currency = std::string(e.ctx->profile().currency());
    bal.available_cash = e.cash() - money("300");
    bal.total_cash = bal.available_cash;
    bal.settlement_verified = true;
    CHECK_THROWS_WITH_AS(engine::apply_verified_balance_sync(*e.ctx, bal, {}, true, true),
                         "尚有已撤餘但成交明細待補齊之委託，待系統自動補帳完成後將自動恢復同步", engine::EngineError);
    CHECK(e.cash() == money("1000000"));
    auto sell = e.leg("sell", 10, Action::Sell);
    sell.status = OrderStatus::Cancelled;
    e.ledger->save_order(sell);
    e.ledger->set_kv("cancel_observed_qty:" + sell.id, "3", e.ctx->now_iso());
    CHECK(etf::free_etf_bot_shares(*e.ctx, bot, "NVDA") == Shares::of(7));
    auto fund = e.ledger->get_custom_etf("fund").value();
    auto custom = e.add("custom", 10, "90", OrderStatus::Cancelled, Action::Sell, fund.id);
    custom.leg_type = LegType::CustomEtf;
    e.ledger->save_order(custom);
    const auto key = "cancel_observed_qty:" + custom.id;
    e.ledger->set_kv(key, "3", e.ctx->now_iso());
    CHECK(etf::free_sell_shares(*e.ctx, fund, "NVDA") == Shares::of(7));
    etf::TradeRequest req;
    req.action = EtfTradeAction::Rebalance;
    CHECK_THROWS_AS(etf::trade_custom_etf(*e.ctx, *e.gw, fund.id, req), engine::EngineError);
    e.ledger->set_kv(key, "broken", e.ctx->now_iso());
    CHECK(etf::free_sell_shares(*e.ctx, fund, "NVDA") == Shares{});
    CHECK(engine::reserved_quantity(*e.ctx, custom) == custom.quantity);
    e.ledger->set_kv(key, "3", e.ctx->now_iso());
    custom.filled_quantity = Shares::of(3);
    custom.fill_price = px("100");
    custom.tentative_fill_price = true;
    e.ledger->save_order(custom);
    CHECK(etf::reserved_orders(*e.ctx, fund.id).empty());
    CHECK_THROWS_AS(etf::trade_custom_etf(*e.ctx, *e.gw, fund.id, req), engine::EngineError);
    CHECK(e.mock->place_calls == 0);
}

TEST_CASE("R29 RetryCancel persists an ordinary tranche hold before retrying") {
    Account e;
    auto bot = tranche(e);
    bot.custom_etf_id.reset();
    bot.etf_constituents.clear();
    e.ledger->save_bot(bot, e.ctx->now_iso());
    const auto o = e.leg("retry", 10, Action::Buy, 1);
    auto req = e.review(o, engine::ReviewAction::RetryCancel);
    (void)engine::resolve_review_order(*e.ctx, req);
    e.reopen();
    CHECK(e.current(o).user_cancel_requested);
    CHECK(e.ledger->get_bot(bot.id)->tranches.front().user_hold_date == e.ctx->session().et_date_str);
}

TEST_CASE("R29 cancelling the resumed ETF odd lot retires its executed parent and intent") {
    Account e(BrokerType::PaperTw);
    const auto fund = e.basket(1100);
    etf::TradeRequest req;
    req.action = EtfTradeAction::Sell;
    req.sell_ratio_pct = ratio("100");
    req.queue_for_open = true;
    req.idempotency_key = "r29-rem";
    const auto receipt = etf::trade_custom_etf(*e.ctx, *e.gw, fund.id, req);
    const auto basket_id = receipt.at("etf_basket_id").get<std::string>();
    const auto parent = e.ledger->list_compensation_orders_by_basket(basket_id).front();
    e.mock->results.push_back(m4a::result(OrderOutcome::Unknown, "pending", "timeout", BrokerErrorCode::OutcomeUnknown));
    (void)etf::process_custom_etf_compensations(*e.ctx, *e.gw, true);
    const auto children = e.ledger->find_orders_by_comp_id(parent.id);
    REQUIRE(children.size() == 1);
    const auto child = children.front();
    REQUIRE(child.quantity == Shares::of(1000));
    REQUIRE(e.ledger->get_compensation_order(parent.id)->wait_code == "unknown_reconcile");
    e.reopen();
    (void)engine::process_single_order_update(*e.ctx, e.echo(child, TradeStatus::Submitted));
    (void)engine::reconcile_unknown_comps(*e.ctx);
    REQUIRE(e.ledger->get_compensation_order(parent.id)->status == CompStatus::Executed);
    REQUIRE(parent.intent_id == "r29-rem|leg:01");
    REQUIRE(e.ledger->get_compensation_order(parent.id + "-rem")->quantity == Shares::of(100));
    CHECK(etf::cancel_custom_etf_compensations(*e.ctx, fund.id).at("cancelled_count") == 1);
    CHECK(e.ledger->get_kv("comp_rem_cancelled:" + parent.id));
    CHECK(e.ledger->get_kv("comp_rem_cancelled:" + *parent.intent_id));
    e.reopen();
    auto reject = e.echo(child, TradeStatus::Rejected);
    reject.message = "系統維護中";
    (void)engine::process_single_order_update(*e.ctx, reject);
    REQUIRE(e.current(child).status == OrderStatus::Rejected);
    (void)engine::reconcile_unknown_comps(*e.ctx);
    CHECK_FALSE(e.ledger->get_compensation_order(parent.id + "-retry"));
    CHECK(e.ledger->list_compensation_orders("queued").empty());
}

TEST_CASE("R29 changed US tier never skips an unsafe downstream booking silently") {
    for (int fault : {0, 1, 2, 3}) {
        CAPTURE(fault);
        Account e;
        auto a = e.add("first", 1);
        a.symbol = "AVGO";
        e.ledger->save_order(a);
        const auto start = e.clock.now_utc_ms();
        e.clock.advance_ms(2000);
        auto later = e.add("later", 1);
        e.confirm(later, {deal(1, "100", start + 2000, "2")});
        later = e.current(later);
        REQUIRE(later.booked_fee_usd == money("0.08"));
        if (fault == 0) later.manual_fill_reversed = true;
        if (fault == 1) later.fill_price.reset();
        if (fault == 2) later.notional_usd += money("1");
        e.ledger->save_order(later);
        if (fault == 3) e.ledger->db().exec("UPDATE orders SET data='{}' WHERE id='later'");
        e.confirm(a, {deal(1, "100", start + 1000, "1")});
        CHECK(e.saw("us_fee_needs_review"));
        e.reopen();
        const auto pending = e.ledger->get_kv("us_fee_review:" + later.id);
        REQUIRE(pending);
        const auto doc = Json::parse(*pending);
        CHECK(doc.at("expected_fee_usd") == 1);
        CHECK(doc.at("origin_order_id") == a.id);
        CHECK(e.ledger->list_order_fills(later.id).front().fee_usd == money("0.08"));
    }
}

TEST_CASE("R29 reversing a fee cascade restores the entire pre-edit grid checkpoint") {
    Account e;
    e.settings.monthly_fee_cap_usd = money("1090");
    e.make_bot(true);
    auto source = e.add("source", 10);
    source.symbol = "AVGO";
    e.ledger->save_order(source);
    e.fill(source, "100", true);
    e.clock.advance_ms(2000);
    auto downstream = e.leg("grid", 1, Action::Buy, 0);
    e.confirm(downstream, {deal(1, "100", e.clock.now_utc_ms(), "grid-execution")});
    edit_grid(e);
    const auto prior = e.ledger->get_kv("cg_edit_ckpt:bot");
    REQUIRE(prior);
    const auto old_fee = e.current(downstream).booked_fee_usd;
    auto req = e.review(source);
    req.fill_price = px("98");
    req.filled_quantity = source.quantity;
    req.idempotency_key = "r29-edit";
    REQUIRE(engine::resolve_review_order(*e.ctx, req).at("ok") == true);
    REQUIRE(e.current(downstream).booked_fee_usd != old_fee);
    CHECK(e.ledger->get_kv("cg_edit_ckpt:bot") != prior);
    e.reopen();
    REQUIRE(engine::reverse_manual_fill(*e.ctx, source.id, "", engine::review_revision(e.current(source))).at("ok") == true);
    CHECK(e.ledger->get_kv("cg_edit_ckpt:bot") == prior);
    CHECK(e.current(downstream).booked_fee_usd == old_fee);
}

TEST_CASE("R29 historical liquidation retires migrated working buys, never migrates tentative buys") {
    for (const bool tentative : {false, true}) {
        CAPTURE(tentative);
        Account e;
        const auto bot = e.make_bot();
        const auto start = e.clock.now_utc_ms();
        e.fill(e.leg("open", 10, Action::Buy), "100", false, Money{});
        const auto sale = e.leg("late", 10, Action::Sell);
        e.clock.advance_ms(2000);
        const auto a = e.leg("working", 20, Action::Buy, -1, "AVGO");
        auto u = e.echo(a, TradeStatus::PartiallyFilled, 10, "100", tentative);
        if (!tentative) u.deals = {deal(10, "100", start + 2000, "3")};
        (void)engine::process_single_order_update(*e.ctx, u, Money{});
        REQUIRE(e.current(a).filled_quantity == Shares::of(10));
        REQUIRE(e.current(a).tentative_fill_price == tentative);
        e.mock->statuses[a.broker_order_id] = u;
        e.confirm(sale, {deal(10, "105", start + 1000, "2")}, Money{});
        const std::string marker = "cycle_cancel_pending:" + bot.id;
        if (tentative) {
            CHECK(e.current(sale).status == OrderStatus::NeedsReview);
            CHECK(e.current(a).cycle_count == bot.cycle_count);
            CHECK_FALSE(e.ledger->get_kv(marker));
            continue;
        }
        REQUIRE(e.current(sale).status == OrderStatus::Filled);
        CHECK(e.current(a).cycle_count == bot.cycle_count + 1);
        CHECK(e.mock->last_cancel_id == a.broker_order_id);
        REQUIRE(e.ledger->get_kv(marker));
        CHECK(Json::parse(*e.ledger->get_kv(marker)).at(0) == a.id);
        e.reopen();
        e.clock.advance_ms(400000);
        e.mock->statuses[a.broker_order_id] = e.echo(a, TradeStatus::Cancelled, 10, "100");
        (void)engine::sync_broker_orders(*e.ctx);
        CHECK(e.current(a).status == OrderStatus::Cancelled);
        CHECK_FALSE(e.ledger->get_kv(marker));
        CHECK(e.ledger->get_bot(bot.id)->total_shares == Shares::of(10));
    }
}

TEST_CASE("R29 a new-cycle BUY cannot move ahead of the preceding liquidation, even in the same millisecond") {
    Account e;
    e.make_bot();
    const auto start = e.clock.now_utc_ms();
    e.fill(e.leg("open", 10, Action::Buy), "100", false, Money{});
    const auto sale = e.leg("close", 10, Action::Sell);
    e.clock.advance_ms(1000);
    e.confirm(sale, {deal(10, "105", start + 1000, "3")}, Money{});
    REQUIRE(e.ledger->get_bot("bot")->cycle_count == 2);
    e.clock.advance_ms(1000);
    auto buy = e.leg("second", 10, Action::Buy, -1, "AVGO");
    e.fill(buy, "100", true);
    const auto cash = e.cash();
    e.confirm(buy, {deal(10, "99", start + 1000, "2")});
    CHECK(e.current(buy).status == OrderStatus::NeedsReview);
    CHECK(e.current(buy).notional_usd == money("1000"));
    CHECK(e.cash() == cash);
}

TEST_CASE("R29 initial ClassicGrid fill conserves both levels and reprices principal to 990") {
    Account e;
    auto bot = e.make_bot(true);
    bot.classic_grid->initial_buy_done = false;
    bot.classic_grid->per_grid_shares = Shares::of(5);
    e.ledger->save_bot(bot, e.ctx->now_iso());
    const auto initial = e.leg("base", 10, Action::Buy);
    const auto start = e.clock.now_utc_ms();
    e.clock.advance_ms(3000);
    e.fill(initial, "100", true);
    const auto alloc = engine::load_cg_init_alloc(*e.ctx, initial.id);
    REQUIRE(alloc.size() == 2);
    REQUIRE(e.current(initial).notional_usd == money("1000"));
    const auto cash = e.cash();
    const auto fee = e.current(initial).booked_fee_usd;
    e.reopen();
    e.confirm(initial, {deal(5, "100", start + 1000, "1"), deal(5, "98", start + 2000, "2")});
    const auto settled = e.current(initial);
    REQUIRE(settled.status == OrderStatus::Filled);
    CHECK_FALSE(settled.tentative_fill_price);
    CHECK(settled.notional_usd == money("990"));
    CHECK(e.cash() == cash + money("10") + fee - settled.booked_fee_usd);
    const auto parts = engine::load_cg_init_fill_allocs(*e.ctx, initial.id);
    REQUIRE(parts.size() == 2);
    CHECK(parts.at(5).at(1) == 5);
    CHECK(parts.at(10).at(0) == 5);
    CHECK(engine::load_cg_init_alloc(*e.ctx, initial.id) == alloc);
    CHECK(e.ledger->get_bot(bot.id)->total_cost_basis == money("990") + settled.booked_fee_usd);
}

TEST_CASE("R29 HTTP timeout classifies the unpersisted odd lot exactly once") {
    Account e(BrokerType::PaperTw);
    auto leg = e.add("first", 1000);
    leg.idempotency_key = "timeout|twleg|0";
    e.ledger->save_order(leg);
    const auto r = engine::saved_spot_receipt(*e.ledger, "timeout", Shares::of(1100));
    REQUIRE(r);
    CHECK(r->at("sent_quantity") == 1000);
    CHECK(r->at("execution_summary").at("unknown_shares") == 100);
    CHECK(r->at("execution_summary").at("unsent_shares") == 0);
    CHECK(r->at("failed_quantity") == 0);
    CHECK(r->at("partial_failure") == false);
}

TEST_CASE("R29 disposition block before placement returns the exact gaps and cancellation survives a trading day") {
    Account e(BrokerType::PaperTw);
    const auto bot = tranche(e);
    for (const auto& c : bot.etf_constituents) e.mock->dispositions[c.symbol].status_unknown = true;
    std::string cancelled;
    for (int pass = 0; pass < 2; ++pass) {
        const auto r = etf::place_manual_etf_bot_order(*e.ctx, *e.gw, bot, Action::Buy, {}, {}, {}, "r29-gap");
        REQUIRE(r.at("queued") == true);
        CHECK(r.at("etf_basket") == true);
        CHECK(r.at("queued_comp_ids").size() == 2);
        CHECK(r.at("queued_shares").get<int>() > 0);
        CHECK_FALSE(r.at("message").get<std::string>().empty());
        CHECK(e.mock->place_calls == 0);
        cancelled = r.at("queued_comp_ids").at(0).get<std::string>();
        e.reopen();
    }
    const auto gap = e.ledger->get_compensation_order(cancelled).value();
    CHECK(gap.intent_id == "r29-gap|gap:" + gap.symbol);
    (void)engine::cancel_compensation_order(*e.ctx, gap.id);
    e.clock.advance_ms(core::kMsPerDay);
    e.reopen();
    e.mock->dispositions.clear();
    (void)etf::queue_etf_gaps(*e.ctx, bot.id);
    const auto active = e.ledger->list_compensation_orders("queued");
    REQUIRE(active.size() == 1);
    CHECK(active.front().symbol != gap.symbol);
    auto fresh = e.ledger->get_bot(bot.id).value();
    const auto b = etf::find_basket(fresh, LegType::Tranche, 1);
    REQUIRE(b);
    for (const auto& l : b->legs()) {
        if (l.symbol == gap.symbol) CHECK(etf::etf_missing(*b, l, etf::etf_inflight(*e.ctx, bot.id)) == Shares{});
    }
}

TEST_CASE("R29 blocked manual ETF fire returns a replayable HTTP 200 before any placement") {
    Account e(BrokerType::PaperTw);
    const auto bot = tranche(e);
    auto fund = e.ledger->get_custom_etf("fund").value();
    m4capi::Rig rig;
    const auto mock = std::make_shared<m4a::MockBroker>(BrokerType::PaperTw);
    mock->clock = &rig.srv->context().clock;
    mock->limits = {px("90"), px("110")};
    for (const auto& c : fund.constituents) {
        mock->quotes[c.symbol] = mock->refs[c.symbol] = px("100");
        mock->dispositions[c.symbol].status_unknown = true;
    }
    (void)rig.srv->manager().actor(BrokerType::PaperTw).post_sync([&](engine::EngineContext& ctx, engine::OrderGateway&) {
        ctx.replace_broker(mock);
        ctx.save_pools(e.ctx->pools());
        fund.base_prices_date = ctx.session().et_date_str;
        ctx.db().save_custom_etf(fund, ctx.now_iso());
        ctx.db().save_bot(bot, ctx.now_iso());
        return 0;
    });
    Json ids;
    for (int pass = 0; pass < 2; ++pass) {
        const auto r = rig.post("/api/bots/bot/manual-order", {{"action", "BUY"}}, "paper_tw", m4capi::idem("r29-http"));
        REQUIRE_MESSAGE(r.status == 200, r.raw.body);
        CHECK(r.json.at("etf_basket") == true);
        CHECK(r.json.at("queued") == true);
        CHECK(r.json.at("queued_comp_ids").size() == 2);
        CHECK(r.json.at("queued_shares").get<int>() > 0);
        CHECK_FALSE(r.json.at("message").get<std::string>().empty());
        if (pass == 0) ids = r.json.at("queued_comp_ids");
        else CHECK(ids == r.json.at("queued_comp_ids"));
        CHECK(mock->place_calls == 0);
    }
}

TEST_CASE("R29 close between trigger and gateway leaves no overnight ETF buy") {
    Account e(BrokerType::PaperTw);
    e.settings.enforce_rth_in_paper = true;
    const auto bot = tranche(e);
    e.ctx->before_place_hook = [&](const OrderRecord&) { e.clock.set_utc_ms(m4a::tpe("2026-12-15", 14, 0)); };
    CHECK_THROWS_AS(etf::place_manual_etf_bot_order(*e.ctx, *e.gw, bot, Action::Buy, {}, {}, {}, "close"), engine::EngineError);
    e.reopen();
    CHECK(e.mock->place_calls == 0);
    const auto t = e.ledger->get_bot(bot.id)->tranches.front();
    CHECK(t.status == core::TrancheStatus::Waiting);
    CHECK_FALSE(t.etf_basket_id);
    CHECK_FALSE(t.etf_fired_date);
    CHECK_FALSE(t.etf_fired_nav);
    e.clock.set_utc_ms(m4a::tpe("2026-12-16", 10, 0));
    CHECK(etf::queue_etf_gaps(*e.ctx, bot.id).empty());
    CHECK(e.ledger->list_compensation_orders().empty());
}

TEST_CASE("R29 late permanent rejection halts only the failed constituent") {
    Account e(BrokerType::PaperTw);
    const auto bot = tranche(e);
    (void)etf::place_manual_etf_bot_order(*e.ctx, *e.gw, bot, Action::Buy, {}, {}, {}, "late-reject");
    const auto orders = e.ledger->list_open_orders();
    REQUIRE(orders.size() == 2);
    auto rejection = e.echo(orders.front(), TradeStatus::Rejected);
    rejection.message = "券商拒單";
    (void)engine::process_single_order_update(*e.ctx, rejection);
    const auto after = e.ledger->get_bot(bot.id).value();
    for (const auto& l : after.tranches.front().etf_legs) {
        if (l.symbol == rejection.symbol) CHECK(l.halt_reason == etf::kHaltRejectPermanent);
        else CHECK(l.halt_reason.empty());
    }
    CHECK(etf::queue_etf_gaps(*e.ctx, bot.id).empty());
}

TEST_CASE("R29 pending first sell has the full durable plan before dispatch and resumes both exits once") {
    for (const auto& [status, restart] : {std::pair{TradeStatus::Submitted, false}, {TradeStatus::Submitted, true},
                                          {TradeStatus::PartiallyFilled, false}, {TradeStatus::Filled, false},
                                          {TradeStatus::Rejected, false}, {TradeStatus::Cancelled, false}}) {
        CAPTURE(restart);
        m4capi::Rig rig;
        const auto mock = tw_bot(rig, 1000, 2100);
        const std::string key = "wave29-exit";
        const auto actor = [&](auto fn) { return rig.srv->manager().actor(BrokerType::PaperTw).post_sync(fn); };
        bool durable = false;
        (void)actor([&](engine::EngineContext& e, engine::OrderGateway&) {
            e.before_place_hook = [&](const OrderRecord& o) {
                const auto plan = e.db().get_kv("deferred_t1_plan:" + o.id);
                if (!plan || e.db().get_order_by_id(o.id)->status != OrderStatus::PendingSubmit) return;
                const auto j = Json::parse(*plan);
                durable = j.at("idempotency_key") == key && j.at("bot_id") == "twbot" &&
                          j.at("today_rem_qty") == 100 && j.at("t1_rem_qty") == 1000 && j.at("limit_price") > 0;
            };
            return 0;
        });
        mock->results.push_back(m4a::result(OrderOutcome::Unknown, "unknown", "timeout", BrokerErrorCode::OutcomeUnknown));
        const auto post = [&] {
            return rig.post("/api/bots/twbot/manual-order", {{"action", "SELL"}, {"quantity", 2100}},
                            "paper_tw", m4capi::idem(key));
        };
        REQUIRE(post().status == 400);
        REQUIRE(durable);
        const bool accepted = status != TradeStatus::Rejected && status != TradeStatus::Cancelled;
        (void)actor([&](engine::EngineContext& e, engine::OrderGateway& gw) {
            e.before_place_hook = {};
            const auto first = e.db().get_order_by_broker_id("unknown").value();
            REQUIRE(e.db().list_compensation_orders().empty());
            BrokerTradeStatus u;
            u.broker_order_id = first.broker_order_id;
            u.symbol = first.symbol;
            u.order_qty = first.quantity;
            u.has_action = true;
            u.action = Action::Sell;
            u.order_datetime_ms = e.now_ms();
            u.status = status;
            if (status == TradeStatus::PartiallyFilled || status == TradeStatus::Filled) {
                u.filled_qty = status == TradeStatus::Filled ? first.quantity : Shares::of(75);
                u.avg_fill_price = px("100");
            }
            if (restart) {
                // Stop immediately after persisting the first ACK, before advancing to the odd lot.
                auto ack = first;
                ack.status = OrderStatus::Submitted;
                e.db().save_order(ack);
                mock->statuses[ack.broker_order_id] = u;
                (void)engine::run_startup_recovery(e);
            }
            for (int n = 0; n < 2; ++n) (void)engine::process_single_order_update(e, u);
            CHECK_FALSE(e.db().get_kv("deferred_t1_plan:" + first.id));
            const auto rows = e.db().list_compensation_orders("queued");
            REQUIRE(rows.size() == (accepted ? 2U : 0U));
            if (!accepted) return 0;
            REQUIRE(storage::get_idempotency_result(e.db(), key + "|today_rem"));
            REQUIRE(storage::get_idempotency_result(e.db(), key + "|t1"));
            if (status == TradeStatus::Filled) {
                e.set_recovery_complete(true);
                for (int n = 0; n < 2; ++n) (void)engine::process_compensation_queue(e, gw, true);
                REQUIRE(mock->placed.size() == 2);
                CHECK(mock->placed.back().quantity == Shares::of(100));
                CHECK(mock->placed.back().action == Action::Sell);
                CHECK(e.db().list_compensation_orders("queued").size() == 1);
            }
            for (const auto& row : rows) {
                if (row.intent_id == key + "|today_rem") {
                    CHECK(row.quantity == Shares::of(100));
                    CHECK(row.target_et_date == e.session().et_date_str);
                } else {
                    CHECK(row.intent_id == key + "|t1");
                    CHECK(row.quantity == Shares::of(1000));
                    CHECK(row.target_et_date > e.session().et_date_str);
                    (void)engine::cancel_compensation_order(e, row.id);
                }
            }
            return 0;
        });
        if (accepted) {
            const auto replay = post();
            REQUIRE_MESSAGE(replay.status == 200, replay.raw.body);
            CHECK(replay.json.at("t1_queued_quantity") == 0);
            CHECK(replay.json.at("t1_compensation").at("status") == "cancelled_user");
            CHECK(replay.json.at("today_queued_quantity") == (status == TradeStatus::Filled ? 0 : 100));
        }
        CHECK(mock->place_calls == (status == TradeStatus::Filled ? 2 : 1));
    }
}

TEST_CASE("R29 synchronous TW exit sends both lots and leaves only one T+1") {
    m4capi::Rig rig;
    const auto mock = tw_bot(rig, 1000, 2100);
    const auto post = [&] {
        return rig.post("/api/bots/twbot/manual-order", {{"action", "SELL"}, {"quantity", 2100}},
                        "paper_tw", m4capi::idem("sync-exit"));
    };
    const auto reply = post();
    REQUIRE_MESSAGE(reply.status == 200, reply.raw.body);
    CHECK(reply.json.at("t1_queued_quantity") == 1000);
    (void)rig.srv->manager().actor(BrokerType::PaperTw).post_sync([](engine::EngineContext& e, engine::OrderGateway&) {
        CHECK(e.db().list_kv_prefix("deferred_t1_plan:").empty());
        const auto rows = e.db().list_compensation_orders("queued");
        REQUIRE(rows.size() == 1);
        auto row = rows.at(0);
        CHECK(row.intent_id == "sync-exit|t1");
        row.status = CompStatus::Executed;
        e.db().save_compensation_order(row, e.now_iso());
        return 0;
    });
    const auto replay = post();
    CHECK(replay.json.at("t1_compensation").at("status") == "executed");
    CHECK(replay.json.at("t1_queued_quantity") == 0);
    CHECK(mock->place_calls == 2);
}

TEST_CASE("R29 preopen ROD ETF uses the contract reference without a print for either side") {
    for (const auto side : {Action::Buy, Action::Sell}) {
        Account e(BrokerType::ShioajiTwLive);
        const auto fund = e.basket(1000);
        etf::TradeRequest req;
        req.action = side == Action::Buy ? EtfTradeAction::Buy : EtfTradeAction::Sell;
        req.queue_for_open = true;
        req.tif = storage::TifType::Rod;
        req.slippage_limit_pct = Ratio{};
        if (side == Action::Buy) req.budget = money("10000");
        else req.sell_ratio_pct = ratio("100");
        req.idempotency_key = "r29-open";
        (void)etf::trade_custom_etf(*e.ctx, *e.gw, fund.id, req);
        e.clock.set_utc_ms(m4a::tpe("2026-12-16", 8, 30));
        for (const auto& c : fund.constituents) {
            e.mock->quotes[c.symbol] = Px{};
            e.mock->full_quotes.erase(c.symbol);
            e.mock->refs[c.symbol] = px("99");
        }
        REQUIRE(e.ctx->session().is_preopen_auction);
        (void)engine::process_compensation_queue(*e.ctx, *e.gw);
        REQUIRE_FALSE(e.mock->placed.empty());
        for (const auto& order : e.mock->placed) {
            CHECK(order.limit_or_zero() == px("99"));
            CHECK(order.action == side);
        }
    }
}

TEST_CASE("R29 exact one share deviations enter both rebalance branches") {
    Account e;
    e.settings.fee_rate_pct = Ratio{};
    const auto fund = e.basket(2);
    etf::TradeRequest req;
    req.action = EtfTradeAction::Rebalance;
    req.slippage_limit_pct = Ratio{};
    const auto plan = etf::plan_custom_etf_legs(*e.ctx, fund, req, nullptr, false, true);
    const auto legs = plan.executable();
    REQUIRE(legs.size() == 2);
    CHECK(legs.front()->action == "SELL");
    CHECK(legs.front()->planned_shares == Shares::of(1));
    CHECK(legs.back()->action == "BUY");
    CHECK(legs.back()->planned_shares == Shares::of(1));
}

}  // namespace
