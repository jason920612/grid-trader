// Wave R28, Track 3B — Engine, Accounting, ClassicGrid, ETF & Routes regression tests.
#include <doctest/doctest.h>

#include "native_order_book.hpp"
#include "m4b_support.hpp"
#include "m4c_api_support.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/classic_grid_edit.hpp"
#include "engine/etf/etf_bot_queue.hpp"
#include "engine/etf/etf_rebase.hpp"
#include "notify/format.hpp"
#include "storage/idempotency.hpp"
#include "engine/etf/etf_bot_exit.hpp"
#include "engine/etf/etf_comp.hpp"
#include "engine/etf/etf_plan.hpp"
#include "engine/etf/etf_trade.hpp"
#include "engine/order_updates.hpp"
#include "engine/position_protections.hpp"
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
        fund.name = "Wave 28";
        fund.ticker = "R28ETF";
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
        bot.name = "R28";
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
        if (level >= 0) {
            o.leg_type = side == Action::Buy ? LegType::Tranche : LegType::TpTier;
            o.leg_index = level;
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

TEST_SUITE("wave28.engine_etf_routes") {
TEST_CASE("Chief-R27-NEW-P1-01 missing target quote blocks BUY and REBALANCE before dispatch") {
    for (const auto action : {EtfTradeAction::Buy, EtfTradeAction::Rebalance}) {
        Account e;
        auto fund = e.basket(100);
        e.mock->quotes.erase("AVGO");
        e.mock->full_quotes.erase("AVGO");
        e.mock->refs.erase("AVGO");
        etf::TradeRequest req;
        req.action = action;
        if (action == EtfTradeAction::Buy) req.budget = money("5000");
        req.idempotency_key = "r28-missing";
        const auto plan = etf::plan_custom_etf_legs(*e.ctx, fund, req, nullptr, false, true);
        REQUIRE(plan.legs.size() == 2);
        CHECK_FALSE(plan.legs.back().current_price.is_positive());
        CHECK(plan.has_untradable);
        CHECK(plan.legs.back().skipped_reason.find("報價") != std::string::npos);
        CHECK(plan.legs.back().skipped_reason.find("配額") == std::string::npos);
        CHECK_THROWS_AS(etf::trade_custom_etf(*e.ctx, *e.gw, fund.id, req), engine::EngineError);
        CHECK(e.mock->place_calls == 0);
    }
}

TEST_CASE("S2-R24-P1-15 late close reassigns both new holdings and retires prior compensation exactly once") {
    Account e;
    const auto bot = e.make_bot();
    const auto start = e.clock.now_utc_ms();
    e.fill(e.leg("open", 10, Action::Buy), "100", false, Money{});
    const auto sale = e.leg("late", 10, Action::Sell);
    e.clock.advance_ms(2000);
    const auto a = e.leg("newA", 10, Action::Buy);
    e.confirm(a, {deal(10, "101", start + 2000, "B")}, Money{});
    e.clock.advance_ms(1000);
    const auto b = e.leg("newB", 1, Action::Buy, -1, "AVGO");
    e.confirm(b, {deal(1, "100", start + 3000, "C")}, Money{});
    storage::QueuedCompensationOrder c;
    c.id = "prior";
    c.bot_id = bot.id;
    c.cycle_count = bot.cycle_count;
    c.symbol = "NVDA";
    c.action = Action::Buy;
    c.quantity = Shares::of(1);
    c.original_trigger_price = px("100");
    c.status = CompStatus::Queued;
    e.ledger->save_compensation_order(c, e.ctx->now_iso());
    for (int pass = 0; pass < 2; ++pass) {
        e.reopen();
        e.confirm(sale, {deal(10, "105", start + 1000, "A")}, Money{});
        REQUIRE(e.current(sale).status == OrderStatus::Filled);
        const auto now = e.ledger->get_bot(bot.id).value();
        CHECK(now.cycle_count == bot.cycle_count + 1);
        CHECK(e.current(sale).cycle_count == bot.cycle_count);
        CHECK(e.current(a).cycle_count == now.cycle_count);
        CHECK(e.current(b).cycle_count == now.cycle_count);
        CHECK(now.total_cost_basis == money("1110"));
        CHECK(now.realized_profit_usd == money("50"));
        CHECK(now.etf_constituents[0].shares == Shares::of(10));
        CHECK(now.etf_constituents[0].avg_cost == px("101"));
        CHECK(now.etf_constituents[1].shares == Shares::of(1));
        CHECK(e.cash() == money("998940"));
        CHECK(e.ledger->list_ledger().size() == 1);
        CHECK(e.ledger->get_compensation_order(c.id)->status != CompStatus::Queued);
    }
}

TEST_CASE("S3-NEW-P2-02 REBALANCE ignores stale priced HOLD with zero shares but values held stock") {
    Account e;
    auto fund = e.basket(100);
    m4b::set_quote(e, "AVGO", "10000");
    auto& quote = e.mock->full_quotes.at("AVGO");
    quote.is_stale = true;
    quote.ts_utc_ms = e.clock.now_utc_ms() - 3600000;
    etf::TradeRequest req;
    req.action = EtfTradeAction::Rebalance;
    req.idempotency_key = "wave28-priced";
    const auto plan = etf::plan_custom_etf_legs(*e.ctx, fund, req, nullptr, false, true);
    REQUIRE(plan.legs.size() == 2);
    CHECK_FALSE(plan.legs.back().tradable);
    CHECK(plan.legs.back().action == "HOLD");
    CHECK_FALSE(plan.has_untradable);
    fund.constituents.back().shares = Shares::of(1);
    CHECK(etf::plan_custom_etf_legs(*e.ctx, fund, req, nullptr, false, true).has_untradable);
    CHECK_NOTHROW(etf::trade_custom_etf(*e.ctx, *e.gw, fund.id, req));
    CHECK(e.mock->place_calls == 1);
}

TEST_CASE("S2-R27-P1-01 S3-R27-P2-01 lone unresolved remainder is cancellable once and late rejection stays cancelled") {
    for (const bool cancel : {false, true}) {
        CAPTURE(cancel);
        Account e(BrokerType::PaperTw);
        const auto fund = e.basket(1100);
        etf::TradeRequest req;
        req.action = EtfTradeAction::Sell;
        req.sell_ratio_pct = ratio("100");
        req.queue_for_open = true;
        req.idempotency_key = "r28-rem";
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
        const auto controls = [&](bool shown) {
            const auto preview = etf::preview_custom_etf_trade(*e.ctx, fund.id, req);
            CHECK(preview.at("queued_comps_count") == 0);
            CHECK(preview.at("has_cancellable_remainder") == shown);
            CHECK(etf::enrich_custom_etf(*e.ctx, fund).at("has_cancellable_remainder") == shown);
        };
        controls(true);
        if (cancel) {
            for (int expected : {1, 0}) {
                const auto result = etf::cancel_custom_etf_compensations(*e.ctx, fund.id);
                CHECK(result.at("cancelled_count") == 0);
                CHECK(result.at("cancelled_remainder_count") == expected);
                CHECK(result.at("cancelled") == expected);
                controls(false);
            }
        }
        e.reopen();
        (void)engine::process_single_order_update(*e.ctx, e.echo(child, TradeStatus::Submitted));
        (void)engine::reconcile_unknown_comps(*e.ctx);
        REQUIRE(e.ledger->get_compensation_order(parent.id)->status == CompStatus::Executed);
        e.reopen();
        auto reject = e.echo(child, TradeStatus::Rejected);
        reject.message = "系統維護中";
        (void)engine::process_single_order_update(*e.ctx, reject);
        REQUIRE(e.current(child).status == OrderStatus::Rejected);
        (void)engine::reconcile_unknown_comps(*e.ctx);
        CHECK(e.ledger->get_compensation_order(parent.id + "-retry").has_value() == !cancel);
        CHECK(e.ledger->get_compensation_order(parent.id + "-rem").has_value() == !cancel);
        CHECK(e.mock->place_calls == 1);
    }
}

void edit_grid(Account& e, int levels = 3) {
    auto bot = e.ledger->get_bot("bot").value();
    bot.is_paused = true;
    bot.status = BotStatus::Paused;
    e.ledger->save_bot(bot, e.ctx->now_iso());
    engine::ClassicGridEditParams req;
    req.lower_price = px("90");
    req.upper_price = px("135");
    req.grid_count = levels;
    req.idempotency_key = "wave28-edit-" + std::to_string(levels);
    REQUIRE(engine::edit_classic_grid_bot(*e.ctx, *e.gw, bot.id, req).at("applied") == true);
}

TEST_CASE("S2-R27-P1-02 a quota shift reprices a pre-edit BUY and the carried basis, even after a sale") {
    for (int path : {0, 1, 2}) {
        CAPTURE(path);
        Account e;
        e.make_bot(true);
        auto earlier = e.add("earlier", 1);
        earlier.symbol = "AVGO";
        e.ledger->save_order(earlier);
        const auto start = e.clock.now_utc_ms();
        e.clock.advance_ms(2000);
        const auto buy = e.leg("pre-edit", 1, Action::Buy, 0);
        e.confirm(buy, {deal(1, "100", start + 2000, "pre")});
        REQUIRE(e.current(buy).booked_fee_usd == money("0.08"));
        edit_grid(e);
        const auto ckpt = engine::load_cg_edit_checkpoint(*e.ctx, "bot", 1);
        REQUIRE(ckpt);
        REQUIRE(ckpt->levels.size() == 1);
        const auto index = ckpt->levels.begin()->first;
        REQUIRE(index != 0);
        if (path == 1) {
            e.clock.advance_ms(1000);
            e.fill(e.leg("exit", 1, Action::Sell, static_cast<int>(index)), "105", false, Money{});
        }
        if (path == 2) {
            auto broken = Json::parse(*e.ledger->get_kv("cg_edit_ckpt:bot"));
            broken["levels"][std::to_string(index)]["shares"] = 2;
            e.ledger->set_kv("cg_edit_ckpt:bot", broken.dump(), e.ctx->now_iso());
        }
        const auto cash = e.cash();
        e.reopen();
        e.confirm(earlier, {deal(1, "100", start + 1000, "first")});
        REQUIRE(e.current(earlier).status == OrderStatus::Filled);
        const auto bot = e.ledger->get_bot("bot").value();
        const auto pending = e.ledger->get_kv("us_fee_review:" + buy.id);
        if (path == 2) {
            REQUIRE(pending.has_value());
            CHECK(Json::parse(*pending).at("status") == "needs_review");
            CHECK(e.current(buy).booked_fee_usd == money("0.08"));
            CHECK(bot.total_cost_basis == money("100.08"));
            continue;
        }
        CHECK_FALSE(pending.has_value());
        CHECK(e.current(buy).booked_fee_usd == money("1"));
        CHECK(e.ledger->list_order_fills(buy.id).front().fee_usd == money("1"));
        CHECK(e.cash() == cash - money("100.08") - money("0.92"));
        const auto checkpoint = engine::load_cg_edit_checkpoint(*e.ctx, "bot", 1);
        REQUIRE(checkpoint);
        CHECK(checkpoint->levels.at(index).fee == money("1"));
        if (path == 0) {
            CHECK(bot.total_cost_basis == money("101"));
            CHECK(bot.pure_cost == money("100"));
            CHECK(bot.classic_grid->levels.at(static_cast<std::size_t>(index)).entry_fee_usd == money("1"));
        } else {
            CHECK(bot.total_cost_basis == Money{});
            CHECK(bot.realized_profit_usd == money("4"));
            CHECK(bot.classic_grid->realized_grid_profit_usd == money("4"));
            CHECK(e.ledger->get_order_by_id("exit")->booked_realized_profit_usd == money("4"));
        }
    }
}

TEST_CASE("S2-R27-P1-03 reslicing a provisional sale replaces the old cumulative allocation") {
    Account e;
    e.make_bot(true);
    e.fill(e.leg("base", 10, Action::Buy, 0), "100", false, Money{});
    edit_grid(e);
    const auto checkpoint = engine::load_cg_edit_checkpoint(*e.ctx, "bot", 1);
    REQUIRE(checkpoint);
    REQUIRE(checkpoint->levels.size() == 1);
    const auto index = checkpoint->levels.begin()->first;
    const auto sale = e.leg("tentative", 10, Action::Sell, static_cast<int>(index));
    const auto start = e.clock.now_utc_ms();
    e.clock.advance_ms(3000);
    e.fill(sale, "105", true);
    REQUIRE(e.current(sale).tentative_fill_price);
    REQUIRE(engine::load_cg_sell_fill_allocs(*e.ctx, sale.id).at(10).at(index) == 10);
    const auto cash = e.cash();
    const auto old_fee = e.current(sale).booked_fee_usd;
    for (int pass = 0; pass < 2; ++pass) {
        e.reopen();
        e.confirm(sale, {deal(5, "105", start + 1000, "1"), deal(5, "107", start + 2000, "2")});
        const auto settled = e.current(sale);
        REQUIRE(settled.status == OrderStatus::Filled);
        CHECK_FALSE(settled.tentative_fill_price);
        CHECK(settled.notional_usd == money("1060"));
        CHECK(e.cash() == cash + money("10") + old_fee - settled.booked_fee_usd);
        const auto rows = e.ledger->list_order_fills(sale.id);
        REQUIRE(rows.size() == 2);
        const auto parts = engine::load_cg_sell_fill_allocs(*e.ctx, sale.id);
        REQUIRE(parts.size() == 2);
        CHECK(parts.at(5).at(index) == 5);
        CHECK(parts.at(10).at(index) == 5);
        CHECK(engine::load_cg_sell_alloc(*e.ctx, sale.id).at(index) == 10);
        CHECK(e.ledger->get_bot("bot")->total_shares == Shares{});
    }
}

TEST_CASE("S2-R24-P2-01 legacy one-rule commitments block reversal and deduplicate child aliases") {
    for (int qty : {10, 11}) {
        Account e(BrokerType::Paper);
        e.fill(e.add("prior", 10), "100");
        e.clock.advance_ms(1000);
        const auto added = e.add("added", 5);
        auto request = e.review(added);
        request.fill_price = px("100");
        request.filled_quantity = added.quantity;
        request.idempotency_key = "r28-append";
        REQUIRE(engine::resolve_review_order(*e.ctx, request).at("ok") == true);
        e.clock.advance_ms(1000);
        const auto child = e.add("child", 3, "90", OrderStatus::Submitted, Action::Sell);
        const Json guard{{"symbol", "NVDA"}, {"status", "triggered"}, {"quantity", qty}, {"order_id", child.id},
                         {"linked_order_ids", Json::array({child.broker_order_id})}};
        e.ledger->set_kv("spot_protection:old-rule", guard.dump(), e.ctx->now_iso());
        const auto rev = engine::review_revision(e.current(added));
        if (qty == 10) CHECK(engine::reverse_manual_fill(*e.ctx, added.id, "", rev).at("ok") == true);
        else CHECK_THROWS_AS(engine::reverse_manual_fill(*e.ctx, added.id, "", rev), engine::EngineError);
        CHECK(e.ledger->get_manual_position("NVDA")->shares == Shares::of(qty == 10 ? 10 : 15));
    }
}

TEST_CASE("Chief-R27-NEW-P2-01 uncertain spot quantity is outside the failed count") {
    Account e;
    auto live = e.add("live", 1000);
    auto pending = e.add("pending", 100, "110", OrderStatus::Unknown);
    pending.filled_quantity = Shares::of(35);
    const auto r = engine::execution_receipt(e.ctx.get(), {live, pending}, Shares::of(1100), Json::array(), true);
    CHECK(r.at("sent_quantity") == 1035);
    CHECK(r.at("execution_summary").at("unknown_shares") == 65);
    CHECK(r.at("failed_quantity") == 0);
    CHECK(r.at("partial_failure") == false);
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

TEST_CASE("S2-R27-P2-02 partial fill and immediate cancellation of leg two matches HTTP replay") {
    m4capi::Rig rig;
    const auto mock = tw_bot(rig, 0);
    mock->results.push_back(m4a::result(OrderOutcome::Submitted, "lot"));
    auto odd = m4a::result(OrderOutcome::Submitted, "odd");
    auto& t = odd.initial_trade.emplace();
    t.symbol = "2317";
    t.action = Action::Sell;
    t.has_action = true;
    t.broker_order_id = "odd";
    t.order_qty = Shares::of(100);
    t.filled_qty = Shares::of(35);
    t.avg_fill_price = px("100");
    t.status = TradeStatus::Cancelled;
    t.order_datetime_ms = mock->clock->now_utc_ms();
    mock->results.push_back(odd);
    for (int pass = 0; pass < 2; ++pass) {
        const auto r = rig.post("/api/bots/twbot/manual-order", {{"action", "SELL"}, {"quantity", 1100}},
                                "paper_tw", m4capi::idem("r28-partial"));
        INFO(r.raw.body);
        REQUIRE(r.status == 200);
        CHECK(r.json.at("sent_quantity") == 1035);
        CHECK(r.json.at("failed_quantity") == 65);
        CHECK(r.json.at("uncertain_quantity") == 0);
        CHECK(r.json.at("partial_failure") == true);
        CHECK(mock->place_calls == 2);
    }
}

TEST_CASE("S3-R27-P1-04 unknown TW exit durably restores T+1 on acceptance only") {
    for (int path : {0, 1, 2, 3, 4, 5, 6, 7}) {
        CAPTURE(path);
        m4capi::Rig rig;
        const int quantity = path == 6 ? 1200 : 1100;
        const auto mock = tw_bot(rig, 100, quantity);
        if (path == 6) mock->results.push_back(m4a::result(OrderOutcome::Submitted, "lot"));
        mock->results.push_back(m4a::result(OrderOutcome::Unknown, "pending", "timeout", BrokerErrorCode::OutcomeUnknown));
        const std::string key = "wave28-t1-" + std::to_string(path);
        const auto res = rig.post("/api/bots/twbot/manual-order", {{"action", "SELL"}, {"quantity", quantity}},
                                  "paper_tw", m4capi::idem(key));
        REQUIRE_MESSAGE(res.status == 400, res.raw.body);
        const bool should_queue = path < 3 || path == 6;
        (void)rig.srv->manager().actor(BrokerType::PaperTw).post_sync([=](engine::EngineContext& e, engine::OrderGateway&) {
            const auto stored = e.db().get_order_by_broker_id("pending");
            REQUIRE(stored);
            auto o = *stored;
            const auto marker = "deferred_t1_plan:" + o.id;
            REQUIRE(e.db().get_kv(marker));
            CHECK(e.db().list_compensation_orders().empty());
            if (path == 7) {
                auto reduced = e.db().get_bot("twbot").value();
                reduced.total_shares = o.quantity;
                e.db().save_bot(reduced, e.now_iso());
            }
            if (path == 5) {
                o.user_cancel_requested = true;
                e.db().save_order(o);
            }
            BrokerTradeStatus update;
            update.broker_order_id = o.broker_order_id;
            update.symbol = o.symbol;
            update.action = Action::Sell;
            update.has_action = true;
            update.order_qty = o.quantity;
            update.order_datetime_ms = e.now_ms();
            update.status = path == 1 ? TradeStatus::PartiallyFilled : path == 2 ? TradeStatus::Filled :
                            path == 3 ? TradeStatus::Rejected : path == 4 ? TradeStatus::Cancelled : TradeStatus::Submitted;
            if (path == 1 || path == 2) {
                update.filled_qty = path == 1 ? Shares::of(35) : o.quantity;
                update.avg_fill_price = px("100");
            }
            for (int n = 0; n < 2; ++n) (void)engine::process_single_order_update(e, update);
            CHECK_FALSE(e.db().get_kv(marker));
            const auto active = e.db().list_compensation_orders("queued");
            REQUIRE(active.size() == (should_queue ? 1U : 0U));
            CHECK(storage::get_idempotency_result(e.db(), key + "|t1").has_value() == should_queue);
            if (should_queue) {
                CHECK(active.front().wait_code == "t1_locked");
                CHECK(active.front().quantity == Shares::of(100));
                CHECK(active.front().bot_id == o.bot_id);
                CHECK(active.front().target_et_date > e.session().et_date_str);
            }
            return 0;
        });
        if (should_queue) {
            const auto replay = rig.post("/api/bots/twbot/manual-order", {{"action", "SELL"}, {"quantity", quantity}},
                                         "paper_tw", m4capi::idem(key));
            REQUIRE_MESSAGE(replay.status == 200, replay.raw.body);
            CHECK(replay.json.at("t1_queued_quantity") == 100);
            CHECK(mock->place_calls == (path == 6 ? 2 : 1));
        }
    }
}

TEST_CASE("S3-NEW-P1-02 queued TW basket reports each broker leg and the actual gap") {
    Account e(BrokerType::PaperTw);
    auto bot = e.make_bot(false, 1100);
    storage::TakeProfitTierState tier;
    tier.tier = 1;
    tier.etf_basket_id = "wave28-queue";
    tier.etf_fired_date = e.ctx->session().et_date_str;
    tier.planned_shares = Shares::of(1100);
    storage::EtfBasketLeg leg;
    leg.symbol = "2317";
    leg.est_price = px("100");
    leg.planned_shares = tier.planned_shares;
    tier.etf_legs.push_back(leg);
    bot.tp_tiers.push_back(tier);
    e.ledger->save_bot(bot, e.ctx->now_iso());
    const auto basket = etf::find_basket(bot, LegType::TpTier, 1);
    REQUIRE(basket);
    auto item = etf::new_etf_comp(*e.ctx, bot, *basket, Action::Sell, leg, leg.planned_shares,
                                  e.ctx->session(), "預約賣出", true);
    item.next_retry_at.reset();
    e.ledger->save_compensation_order(item, e.ctx->now_iso());
    e.mock->results.push_back(m4a::result(OrderOutcome::Submitted, "lot"));
    e.mock->results.push_back(m4a::result(OrderOutcome::Rejected, "odd", "系統維護中"));
    const auto events = etf::process_etf_bot_compensations(*e.ctx, *e.gw, true);
    const auto sent = std::find_if(events.begin(), events.end(), [](const auto& ev) { return ev.type == "etf_bot_basket_sent"; });
    REQUIRE(sent != events.end());
    auto payload = sent->payload;
    INFO(payload.dump());
    REQUIRE(payload.at("legs").size() == 2);
    CHECK(payload.at("planned_count") == 2);
    CHECK(payload.at("submitted_count") == 1);
    CHECK(payload.at("rejected_count") == 1);
    CHECK(payload.at("sent_quantity") == 1000);
    CHECK(payload.at("partial_failure") == true);
    CHECK(payload.at("legs")[0].at("quantity") == 1000);
    CHECK(payload.at("legs")[1].at("quantity") == 100);
    CHECK(payload.at("message").get<std::string>().find("未送出 100 股") != std::string::npos);
    const auto rem = e.ledger->get_compensation_order(item.id + "-rem");
    REQUIRE(rem);
    CHECK(rem->quantity == Shares::of(100));
    CHECK(rem->status == CompStatus::Queued);
    payload["account_id"] = "shioaji_tw_live";
    const auto html = notify::format_event_telegram_html(payload).value();
    CHECK(html.find("[已送出]") != std::string::npos);
    CHECK(html.find("[拒單待補]") != std::string::npos);
}

TEST_CASE("S3-R27-P3-01 cancelled, partial and unqueued rejections use the actual Chinese status") {
    Account e(BrokerType::PaperTw);
    const auto bot = e.make_bot(false, 1100);
    e.mock->results.push_back(m4a::result(OrderOutcome::Submitted, "lot"));
    e.mock->results.push_back(m4a::result(OrderOutcome::Rejected, "odd", "永久拒單"));
    auto receipt = etf::place_manual_etf_bot_order(*e.ctx, *e.gw, bot, Action::Sell, 1100, {}, {}, "r28-manual");
    receipt["account_id"] = "shioaji_tw_live";
    const auto manual = notify::format_event_telegram_html(receipt).value();
    CHECK(manual.find("[券商拒單]") != std::string::npos);
    CHECK(manual.find("拒單待補") == std::string::npos);
    receipt["legs"][0]["status"] = "partially_filled";
    receipt["legs"][1]["status"] = "cancelled";
    const auto cancelled = notify::format_event_telegram_html(receipt).value();
    CHECK(cancelled.find("[部分成交]") != std::string::npos);
    CHECK(cancelled.find("[已撤銷]") != std::string::npos);
}

TEST_CASE("S3-R27-P1-03 manual next tranche returns its active gap IDs and replays without placing orders") {
    Account e(BrokerType::PaperTw);
    auto bot = e.make_bot();
    storage::TrancheState tr;
    tr.index = 1;
    tr.planned_shares = Shares::of(10);
    tr.allocated_usd = money("10000");
    bot.tranches.push_back(tr);
    e.ledger->save_bot(bot, e.ctx->now_iso());
    SUBCASE("account maintenance prevents leg two and both queued gaps are returned over HTTP") {
        m4capi::Rig rig;
        const auto mock = std::make_shared<m4a::MockBroker>(BrokerType::PaperTw);
        mock->clock = &rig.srv->context().clock;
        mock->limits = {px("90"), px("110")};
        auto fund = e.ledger->get_custom_etf("fund").value();
        for (const auto& c : fund.constituents) {
            mock->quotes[c.symbol] = px("100");
            mock->refs[c.symbol] = px("100");
        }
        mock->results.push_back(m4a::result(OrderOutcome::Rejected, "one", "系統維護中"));
        (void)rig.srv->manager().actor(BrokerType::PaperTw).post_sync([&](engine::EngineContext& ctx, engine::OrderGateway&) {
            ctx.replace_broker(mock);
            ctx.save_pools(e.ctx->pools());
            fund.base_prices_date = ctx.session().et_date_str;
            ctx.db().save_custom_etf(fund, ctx.now_iso());
            ctx.db().save_bot(bot, ctx.now_iso());
            return 0;
        });
        for (int pass = 0; pass < 2; ++pass) {
            const auto r = rig.post("/api/bots/bot/manual-order", {{"action", "BUY"}}, "paper_tw", m4capi::idem("r28-http"));
            REQUIRE_MESSAGE(r.status == 200, r.raw.body);
            CHECK(r.json.at("queued") == true);
            CHECK(r.json.at("queued_comp_ids").size() == 2);
            CHECK(r.json.at("queued_shares").get<int>() > 0);
            CHECK(r.json.at("rejected_count") == 1);
            CHECK(mock->place_calls == 1);
        }
    }
    SUBCASE("permanent refusals do not schedule another buy") {
        for (const auto* id : {"one", "two"})
            e.mock->results.push_back(m4a::result(OrderOutcome::Rejected, id, "券商拒單"));
        CHECK_THROWS_AS(etf::place_manual_etf_bot_order(*e.ctx, *e.gw, bot, Action::Buy, {}, {}, {}, "r28-stop"), engine::EngineError);
        CHECK(e.mock->place_calls == 2);
        CHECK(e.ledger->list_compensation_orders("queued").empty());
    }
    SUBCASE("transient refusals report the queued shares and IDs") {
        e.mock->results.push_back(m4a::result(OrderOutcome::Rejected, "one", "超出漲跌停價格範圍"));
        e.mock->results.push_back(m4a::result(OrderOutcome::Rejected, "two", "系統維護中"));
        for (int pass = 0; pass < 2; ++pass) {
            const auto receipt = etf::place_manual_etf_bot_order(*e.ctx, *e.gw, bot, Action::Buy, {}, {}, {}, "r28-next");
            INFO(receipt.dump());
            REQUIRE(receipt.at("queued") == true);
            CHECK(receipt.at("rejected_count") == 2);
            CHECK(receipt.at("sent_quantity") == 0);
            REQUIRE(receipt.at("queued_comp_ids").size() == 2);
            Shares total;
            for (const auto& id : receipt.at("queued_comp_ids")) {
                const auto c = e.ledger->get_compensation_order(id.get<std::string>());
                REQUIRE(c);
                CHECK(c->is_gap_fill);
                CHECK(c->status == CompStatus::Queued);
                total = total + c->quantity;
            }
            CHECK(receipt.at("queued_shares") == total.count());
            const auto msg = receipt.at("message").get<std::string>();
            CHECK(msg.find("已自動排入 2 筆補償續買") != std::string::npos);
            CHECK(msg.find("超出漲跌停價格範圍") != std::string::npos);
            CHECK(msg.find("系統維護中") != std::string::npos);
            CHECK(e.mock->place_calls == 2);
            e.reopen();
        }
    }
}

TEST_CASE("S2-R27-P1-02 two edits split the fee delta across one sold and one retained share") {
    Account e;
    e.make_bot(true);
    auto earlier = e.add("other-first", 1);
    earlier.symbol = "AVGO";
    e.ledger->save_order(earlier);
    const auto start = e.clock.now_utc_ms();
    e.clock.advance_ms(2000);
    const auto buy = e.leg("two", 2, Action::Buy, 0);
    e.confirm(buy, {deal(2, "100", start + 2000, "pre")});
    REQUIRE(e.current(buy).booked_fee_usd == money("1.08"));
    edit_grid(e);
    const auto first = engine::load_cg_edit_checkpoint(*e.ctx, "bot", 1);
    REQUIRE(first);
    REQUIRE(first->levels.size() == 1);
    e.clock.advance_ms(1000);
    const auto sale = e.leg("half", 1, Action::Sell, static_cast<int>(first->levels.begin()->first));
    e.fill(sale, "105", false, Money{});
    edit_grid(e, 4);
    const Money cash = e.cash();
    e.reopen();
    e.confirm(earlier, {deal(1, "100", start + 1000, "other")});
    const auto bot = e.ledger->get_bot("bot").value();
    CHECK(e.current(buy).booked_fee_usd == money("2"));
    CHECK(e.current(sale).booked_realized_profit_usd == money("4"));
    CHECK(bot.total_cost_basis == money("101"));
    CHECK(bot.realized_profit_usd == money("4"));
    CHECK(e.cash() == cash - money("101"));
}

}  // TEST_SUITE
}  // namespace
