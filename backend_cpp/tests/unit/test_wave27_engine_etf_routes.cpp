// Wave R27, Track 3B — Engine, Accounting, ClassicGrid, ETF, Routes & Storage regression tests.
#include <doctest/doctest.h>

#include "native_order_book.hpp"
#include "m4b_support.hpp"
#include "m4c_api_support.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/etf/etf_bot_exit.hpp"
#include "engine/etf/etf_comp.hpp"
#include "engine/etf/etf_plan.hpp"
#include "engine/etf/etf_trade.hpp"
#include "engine/order_updates.hpp"
#include "engine/position_protections.hpp"
#include "engine/reverse_fill.hpp"
#include "engine/spot_orders.hpp"
#include "engine/tentative_price.hpp"
#include "engine/us_fee_timeline.hpp"
#include "storage/fill_attribution.hpp"
#include "storage/schema.hpp"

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

    void promo(const char* cap) {
        settings.monthly_fee_cap_usd = money(cap);
        settings.fee_rate_pct = ratio("0.08");
        settings.overflow_fee_rate_pct = ratio("1");
    }

    storage::CustomEtf basket(int held = 0) {
        storage::CustomEtf fund;
        fund.id = "fund";
        fund.name = "Wave 27";
        fund.ticker = "R27ETF";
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

    storage::BotConfig make_bot(bool basket_bot = false, bool classic = false, int held = 0) {
        storage::BotConfig bot;
        bot.id = "bot";
        bot.name = "R27";
        bot.broker_mode = ctx->account();
        bot.symbol = ctx->profile().tw() ? "2317" : "NVDA";
        bot.strategy_type = classic ? storage::StrategyType::ClassicGrid : storage::StrategyType::WideGrid;
        bot.status = BotStatus::Monitoring;
        bot.auto_reset_cycle = !classic;
        bot.budget_usd = money("200000");
        bot.reference_high = px("120");
        bot.skim_ratio_pct = {};
        if (basket_bot) {
            const auto fund = basket(held);
            bot.custom_etf_id = fund.id;
            bot.etf_constituents = fund.constituents;
            bot.total_shares = Shares::of(held);
            bot.total_cost_basis = fund.constituents.front().total_cost_basis;
            if (held > 0) bot.avg_cost = px("90");
        }
        if (classic) {
            auto& cg = bot.classic_grid.emplace();
            cg.lower_price = px("100");
            cg.upper_price = px("110");
            cg.grid_count = 2;
            cg.grid_prices = {cg.lower_price, px("105"), cg.upper_price};
            cg.initial_buy_done = true;
            cg.per_grid_shares = Shares::of(10);
            for (std::size_t i = 0; i < 2; ++i) {
                storage::ClassicGridLevel lv;
                lv.index = static_cast<std::int64_t>(i);
                lv.buy_price = cg.grid_prices[i];
                lv.sell_price = cg.grid_prices[i + 1];
                cg.levels.push_back(lv);
            }
        }
        ledger->save_bot(bot, ctx->now_iso());
        return bot;
    }

    OrderRecord leg(const std::string& id, int qty, Action side, int level = -1, const std::string& symbol = {}) {
        auto o = add(id, qty, side == Action::Buy ? "110" : "90", OrderStatus::Submitted, side, "bot");
        o.cycle_count = ledger->get_bot("bot")->cycle_count;
        if (ctx->profile().tw()) {
            o.symbol = "2317";
            o.tif = storage::TifType::Rod;
        }
        if (!symbol.empty()) o.symbol = symbol;
        if (level >= 0) {
            o.leg_type = side == Action::Buy ? LegType::Tranche : LegType::TpTier;
            o.leg_index = level;
        }
        ledger->save_order(o);
        return o;
    }

    void fill(const OrderRecord& o, int qty, const char* price, bool provisional = false, std::optional<Money> fee = {}) {
        const auto status = o.quantity == Shares::of(qty) ? TradeStatus::Filled : TradeStatus::PartiallyFilled;
        (void)engine::process_single_order_update(*ctx, echo(o, status, qty, price, provisional), fee);
        REQUIRE(current(o).filled_quantity == Shares::of(qty));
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

    Json queue(EtfTradeAction action) {
        etf::TradeRequest req;
        req.action = action;
        req.queue_for_open = true;
        req.idempotency_key = "wave27-queue";
        if (action == EtfTradeAction::Buy) req.budget = money("5000");
        if (action == EtfTradeAction::Sell) req.sell_ratio_pct = ratio("100");
        return etf::trade_custom_etf(*ctx, *gw, "fund", req);
    }
};

TEST_SUITE("wave27.engine_etf_routes") {
TEST_CASE("Chief-R26-P1-01 normal TW bot split has no synthetic message") {
    m4capi::Rig rig;
    const auto mock = std::make_shared<m4a::MockBroker>(BrokerType::PaperTw);
    mock->clock = &rig.srv->context().clock;
    mock->quotes["2317"] = px("100");
    mock->refs["2317"] = px("100");
    mock->limits = {px("90"), px("110")};
    mock->results.push_back(m4a::result(OrderOutcome::Submitted, "lot"));
    mock->results.push_back(m4a::result(OrderOutcome::Submitted, "odd"));
    (void)rig.srv->manager().actor(BrokerType::PaperTw).post_sync([mock](engine::EngineContext& e, engine::OrderGateway&) {
        e.replace_broker(mock);
        storage::BotConfig bot;
        bot.broker_mode = e.account();
        bot.id = "r27bot";
        bot.symbol = "2317";
        bot.name = "TW";
        bot.status = BotStatus::Monitoring;
        bot.budget_usd = money("200000");
        bot.total_shares = Shares::of(1100);
        bot.total_cost_basis = money("110000");
        bot.avg_cost = px("100");
        e.db().save_bot(bot, e.now_iso());
        return 0;
    });
    const auto r = rig.post("/api/bots/r27bot/manual-order", {{"action", "SELL"}, {"quantity", 1100}},
                            "paper_tw", m4capi::idem("r27-clean"));
    REQUIRE_MESSAGE(r.status == 200, r.raw.body);
    REQUIRE_MESSAGE(r.json.value("split_legs_count", 0) == 2, r.raw.body);
    CHECK(r.json.at("sent_quantity") == 1100);
    CHECK(r.json.at("uncertain_quantity") == 0);
    CHECK(r.json.at("failed_quantity") == 0);
    CHECK_FALSE(r.json.contains("message"));
    CHECK(mock->place_calls == 2);
}

TEST_CASE("Chief-R26-P1-02 replay separates live, uncertain and terminal quantities at HTTP boundary") {
    m4capi::Rig rig;
    int index = 0;
    for (auto status : {OrderStatus::PendingSubmit, OrderStatus::Unknown, OrderStatus::NeedsReview,
                        OrderStatus::Cancelled, OrderStatus::Expired, OrderStatus::Rejected}) {
        const std::string key = "wave27-replay-" + std::to_string(++index);
        const bool uncertain = !is_terminal(status);
        const int booked = status == OrderStatus::Cancelled || status == OrderStatus::Expired ? 35 : 0;
        (void)rig.srv->manager().actor(BrokerType::PaperTw).post_sync([=](engine::EngineContext& e, engine::OrderGateway&) {
            for (int i = 0; i < 2; ++i) {
                auto o = m4a::draft("2317", Action::Sell, i ? 100 : 1000, "100");
                o.id = key + std::to_string(i);
                o.idempotency_key = key + "|twleg|" + std::to_string(i);
                o.status = i ? status : OrderStatus::Submitted;
                o.bot_id = "r27bot";
                o.leg_type = LegType::ManualBot;
                o.broker_type = e.account();
                o.filled_quantity = Shares::of(i ? booked : 0);
                o.created_at = e.now_iso();
                o.updated_at = o.created_at;
                e.db().save_order(o);
            }
            return 0;
        });
        const auto r = rig.post("/api/bots/r27bot/manual-order", {{"action", "SELL"}, {"quantity", 1100}},
                                "paper_tw", m4capi::idem(key));
        INFO(r.raw.body);
        REQUIRE(r.status == (uncertain ? 400 : 200));
        CHECK(r.json.at("unknown") == uncertain);
        CHECK(r.json.at("sent_quantity") == 1000 + booked);
        CHECK(r.json.at("uncertain_quantity") == (uncertain ? 100 : 0));
        CHECK(r.json.at("failed_quantity") == (uncertain ? 0 : 100 - booked));
        CHECK(r.json.at("split_orders").size() == 2);
        if (uncertain) {
            CHECK(r.json.at("event") == "order_unknown");
            CHECK(r.json.at("order").at("id") == key + "1");
            CHECK(r.header("x-order-outcome") == "unknown");
            CHECK_FALSE(r.json.at("partial_failure").get<bool>());
        }
    }
}

TEST_CASE("R24-P1-15 basket flat boundary includes buys in every constituent, even if A never reopens") {
    for (bool reopen_a : {false, true}) {
        Account e;
        e.make_bot(true);
        const auto start = e.clock.now_utc_ms();
        e.fill(e.leg("open", 10, Action::Buy), 10, "100", false, Money{});
        const auto sale = e.leg("late", 10, Action::Sell);
        e.clock.advance_ms(2000);
        if (reopen_a) e.confirm(e.leg("newA", 10, Action::Buy), {deal(10, "101", start + 2000, "B")}, Money{});
        e.clock.advance_ms(1000);
        e.confirm(e.leg("newB", 1, Action::Buy, -1, "AVGO"), {deal(1, "100", start + 3000, "C")}, Money{});
        e.reopen();
        const auto before = e.ledger->get_bot("bot").value();
        const auto cash = e.cash();
        e.confirm(sale, {deal(10, "105", start + 1000, "A")}, Money{});
        REQUIRE(e.current(sale).status == OrderStatus::Filled);
        CHECK(e.current(sale).cycle_count == before.cycle_count);
        REQUIRE(e.ledger->list_order_fills(sale.id).size() == 1);
        const auto entries = e.ledger->list_ledger();
        REQUIRE(entries.size() == 1);
        CHECK(entries.front().cycle_count == before.cycle_count);
        CHECK(entries.front().realized_profit_usd == money("50"));
        CHECK(e.cash() == cash + money("1050"));
        const auto after = e.ledger->get_bot("bot").value();
        CHECK(after.cycle_count == before.cycle_count + 1);
        CHECK(after.realized_profit_usd == money("50"));
        CHECK(after.total_shares == Shares::of(reopen_a ? 11 : 1));
        CHECK(after.total_cost_basis == money(reopen_a ? "1110" : "100"));
        CHECK(after.etf_constituents.front().shares == Shares::of(reopen_a ? 10 : 0));
        CHECK(after.etf_constituents.back().shares == Shares::of(1));
        CHECK(e.ledger->get_order_by_id("newB")->cycle_count == after.cycle_count);
        if (reopen_a) CHECK(e.ledger->get_order_by_id("newA")->cycle_count == after.cycle_count);
    }
}

TEST_CASE("R25-P1-01 closed sale receives two formal executions without changing the next buy") {
    for (bool basket : {false, true}) {
        Account e;
        e.make_bot(basket);
        e.promo("100000");
        const auto start = e.clock.now_utc_ms();
        e.fill(e.leg("old", 10, Action::Buy), 10, "100", false, Money{});
        e.clock.advance_ms(3000);
        const auto sale = e.leg("sale", 10, Action::Sell);
        e.fill(sale, 10, "105", true);
        REQUIRE(e.ledger->get_bot("bot")->cycle_count == 2);
        REQUIRE(e.current(sale).tentative_fill_price);
        const auto prior_fee = e.current(sale).booked_fee_usd;
        e.clock.advance_ms(2000);
        const auto next = e.leg("new", 10, Action::Buy);
        e.fill(next, 10, "110");
        e.reopen();
        const auto cash = e.cash();
        const auto before = e.ledger->get_bot("bot").value();
        for (int i = 0; i < 2; ++i) {
            e.confirm(sale, {deal(5, "105", start + 1000, "1"), deal(5, "107", start + 2000, "2")});
            const auto settled = e.current(sale);
            INFO(settled.note);
            REQUIRE(settled.status == OrderStatus::Filled);
            CHECK_FALSE(settled.tentative_fill_price);
            CHECK(settled.cycle_count == 1);
            CHECK(settled.fill_price == px("106"));
            CHECK(settled.booked_fee_usd == money("0.85"));
            CHECK(settled.booked_realized_profit_usd == money("59.15"));
            const auto rows = e.ledger->list_order_fills(sale.id);
            REQUIRE(rows.size() == 2);
            CHECK(rows.front().created_at == format_iso_utc(start + 1000));
            CHECK(rows.back().fill_price == px("107"));
            CHECK(Json::parse(e.ledger->get_kv("cycle_close:bot").value()).at("fill") == rows.back().id);
            CHECK(rows.front().fee_usd + rows.back().fee_usd == settled.booked_fee_usd);
            const auto after = e.ledger->get_bot("bot").value();
            CHECK(after.cycle_count == 2);
            CHECK(after.total_shares == Shares::of(10));
            CHECK(after.total_cost_basis == before.total_cost_basis);
            CHECK(after.avg_cost == before.avg_cost);
            CHECK(after.realized_profit_usd == money("59.15"));
            CHECK(e.cash() == cash + money("10") + prior_fee - settled.booked_fee_usd);
            CHECK(e.current(next).fill_price == px("110"));
        }
    }
}

TEST_CASE("S2-NEW-P1-01 each partial keeps its own quota in live, reserved and historical calculations") {
    for (bool drop : {true, false}) {
        Account e;
        e.promo(drop ? "100" : "0");
        const auto buy = e.add("multi", 2);
        e.fill(buy, 1, "100");
        const auto first = drop ? money("0.08") : money("1");
        REQUIRE(e.current(buy).booked_fee_usd == first);
        e.promo(drop ? "0" : "200");
        e.reopen();
        e.clock.advance_ms(2000);
        CHECK(engine::booked_us_promo(*e.ctx, e.current(buy), e.settings.monthly_fee_cap_usd) ==
              (drop ? money("100") : Money{}));
        e.fill(buy, 2, "100");
        const auto order = e.current(buy);
        const auto rows = e.ledger->list_order_fills(order.id);
        REQUIRE(rows.size() == 2);
        REQUIRE(order.booked_fee_usd == money("1.08"));
        CHECK(rows.front().fee_usd == first);
        CHECK(rows.back().fee_usd == money("1.08") - first);
        CHECK(e.cash() == money("999798.92"));
        CHECK(e.ledger->get_manual_position(order.symbol)->total_cost_basis == money("201.08"));
        const auto history = engine::us_fee_history(*e.ctx, rows);
        const auto plan = engine::corrected_us_fees(*e.ctx, order, rows, history, money("200"), {}, e.settings, true);
        CHECK(plan.total == order.booked_fee_usd);
        CHECK(plan.marginal.front() == first);
        CHECK(plan.marginal.back() == rows.back().fee_usd);
    }
}

void checkpoint(Account& e) {
    const auto bot = e.ledger->get_bot("bot").value();
    engine::save_cg_edit_checkpoint(*e.ctx, bot.id, bot.cycle_count, e.ledger->max_order_fill_rowid(),
                                    bot.classic_grid->levels, engine::load_cg_lv_basis(*e.ctx, bot.id));
}

TEST_CASE("S2-NEW-P1-02 earlier quota consumer reprices a closed grid sale, never a recycled index") {
    Account e;
    e.make_bot(false, true);
    e.promo("100");
    auto earlier = e.add("earlier", 1);
    earlier.symbol = "AVGO";
    e.ledger->save_order(earlier);
    const auto start = e.clock.now_utc_ms();
    e.clock.advance_ms(2000);
    const auto buy = e.leg("old", 1, Action::Buy, 0);
    e.fill(buy, 1, "100");
    REQUIRE(e.current(buy).booked_fee_usd == money("0.08"));
    e.clock.advance_ms(1000);
    const auto sell = e.leg("sale", 1, Action::Sell, 0);
    e.fill(sell, 1, "105");
    checkpoint(e);
    e.clock.advance_ms(1000);
    e.fill(e.leg("new", 1, Action::Buy, 0), 1, "101");
    const auto before = e.ledger->get_bot("bot").value();
    const auto realized = e.current(sell).booked_realized_profit_usd;
    REQUIRE(before.total_shares == Shares::of(1));
    e.reopen();
    e.confirm(earlier, {deal(1, "100", start + 1000, "1")});
    REQUIRE(e.current(earlier).status == OrderStatus::Filled);
    REQUIRE(e.current(buy).booked_fee_usd == money("1"));
    const auto after = e.ledger->get_bot("bot").value();
    CHECK(after.total_cost_basis == before.total_cost_basis);
    CHECK(after.pure_cost == before.pure_cost);
    CHECK(after.classic_grid->levels.front().entry_fee_usd == before.classic_grid->levels.front().entry_fee_usd);
    CHECK(after.realized_profit_usd == before.realized_profit_usd - money("0.92"));
    CHECK(after.classic_grid->realized_grid_profit_usd == before.classic_grid->realized_grid_profit_usd - money("0.92"));
    CHECK(e.current(sell).booked_realized_profit_usd == realized - money("0.92"));
}

TEST_CASE("S2-NEW-P1-03 post-edit grid replay uses the new level allocation and execution chronology") {
    Account e;
    e.make_bot(false, true);
    e.fill(e.leg("old-open", 1, Action::Buy, 0), 1, "100", false, Money{});
    e.clock.advance_ms(1000);
    e.fill(e.leg("old-exit", 1, Action::Sell, 0), 1, "100", false, Money{});
    checkpoint(e);
    e.clock.advance_ms(1000);
    const auto start = e.clock.now_utc_ms();
    e.fill(e.leg("opening", 10, Action::Buy, 0), 10, "100", false, Money{});
    const auto sale = e.leg("late", 10, Action::Sell, 0);
    e.clock.advance_ms(2000);
    e.fill(e.leg("later", 5, Action::Buy, 1), 5, "105", false, Money{});
    e.reopen();
    e.confirm(sale, {deal(10, "105", start + 1000, "1")}, Money{});
    INFO(e.current(sale).note);
    REQUIRE(e.current(sale).status == OrderStatus::Filled);
    const auto bot = e.ledger->get_bot("bot").value();
    CHECK(bot.total_shares == Shares::of(5));
    CHECK(bot.total_cost_basis == money("525"));
    CHECK(bot.realized_profit_usd == money("50"));
    CHECK(bot.classic_grid->levels[0].holding_shares == Shares{});
    CHECK(bot.classic_grid->levels[1].holding_shares == Shares::of(5));
}

TEST_CASE("R24-P2-01 reverse a manual BUY only if the restored shares cover nonoverlapping commitments") {
    for (int path : {0, 1, 2, 3}) {
        CAPTURE(path);
        Account e(BrokerType::Paper);
        e.fill(e.add("prior", 10), 10, "100");
        e.clock.advance_ms(1000);
        const auto appended = e.add("append", 5);
        auto request = e.review(appended);
        request.fill_price = px("100");
        request.filled_quantity = appended.quantity;
        request.idempotency_key = "r27-append";
        REQUIRE(engine::resolve_review_order(*e.ctx, request).at("ok") == true);
        e.clock.advance_ms(1000);
        engine::PositionProtectionPlan plan;
        plan.symbol = "NVDA";
        plan.base_shares = Shares::of(15);
        plan.base_avg_cost = px("100");
        engine::PositionProtectionRule rule;
        rule.id = "guard";
        rule.status = engine::ProtectionStatus::Triggered;
        rule.qty_mode = engine::ProtectionQtyMode::Shares;
        rule.trigger_price = px("120");
        rule.target_shares = rule.qty_shares = Shares::of(path == 0 ? 5 : 10);
        rule.filled_shares = Shares::of(path == 0 ? 0 : 1);
        if (path != 0) {
            auto child = e.add("child", 4, "90", OrderStatus::Submitted, Action::Sell);
            child.comp_id = "protect";
            e.ledger->save_order(child);
            rule.linked_order_ids = {child.id, child.broker_order_id};
            if (path == 1 || path == 2) {
                storage::QueuedCompensationOrder c;
                c.id = "protect";
                c.action = Action::Sell;
                c.symbol = "NVDA";
                c.quantity = Shares::of(8);
                c.original_trigger_price = px("100");
                c.status = CompStatus::Processing;
                e.ledger->save_compensation_order(c, e.ctx->now_iso());
                rule.linked_comp_id = c.id;
            }
            // One separate share fits exactly. Two shares expose both alias
            // double-counting and under-counting an unsubmitted remainder.
            (void)e.add("extra", path == 1 ? 1 : 2, "90", OrderStatus::Submitted, Action::Sell);
        }
        plan.rules.push_back(rule);
        e.ledger->set_kv("pos_prot:NVDA", engine::encode_protection_plan(plan).dump(), e.ctx->now_iso());
        REQUIRE(engine::get_position_protection(*e.ctx, "NVDA").has_value());
        const auto revision = engine::review_revision(e.current(appended));
        if (path <= 1) {
            CHECK(engine::reverse_manual_fill(*e.ctx, appended.id, "", revision).at("ok") == true);
            CHECK(e.ledger->get_manual_position("NVDA")->shares == Shares::of(10));
        } else {
            CHECK_THROWS_AS(engine::reverse_manual_fill(*e.ctx, appended.id, "", revision), engine::EngineError);
            CHECK(e.ledger->get_manual_position("NVDA")->shares == Shares::of(15));
        }
    }
}

TEST_CASE("S2-NEW-P1-04 S3-NEW-P1-01/P2-05 queued split cancellation survives reopen and keeps broker attribution") {
    for (bool cancel : {false, true}) {
        CAPTURE(cancel);
        Account e(BrokerType::PaperTw);
        e.basket(1100);
        const auto receipt = e.queue(EtfTradeAction::Sell);
        REQUIRE(receipt.at("queued_count") == 1);
        const auto basket = receipt.at("etf_basket_id").get<std::string>();
        const auto parent = e.ledger->list_compensation_orders_by_basket(basket).front();
        e.mock->results.push_back(m4a::result(OrderOutcome::Unknown, "uncertain", "timeout", BrokerErrorCode::OutcomeUnknown));
        (void)etf::process_custom_etf_compensations(*e.ctx, *e.gw, true);
        REQUIRE(e.mock->place_calls == 1);
        const auto children = e.ledger->find_orders_by_comp_id(parent.id);
        REQUIRE(children.size() == 1);
        const auto child = children.front();
        REQUIRE(child.quantity == Shares::of(1000));
        CHECK(child.etf_basket_id == basket);
        REQUIRE(e.ledger->get_compensation_order(parent.id)->wait_code == "unknown_reconcile");
        if (cancel) {
            auto sibling = parent;
            sibling.id = "sibling";
            sibling.symbol = "2330";
            sibling.quantity = Shares::of(1);
            e.ledger->save_compensation_order(sibling, e.ctx->now_iso());
            CHECK(etf::cancel_custom_etf_compensations(*e.ctx, "fund").at("cancelled_count") == 1);
            CHECK(etf::cancel_custom_etf_compensations(*e.ctx, "fund").at("cancelled_count") == 0);
            CHECK(e.ledger->get_compensation_order(parent.id)->status == CompStatus::Failed);
        }
        e.reopen();
        CHECK(e.ledger->get_kv("comp_rem_cancelled:" + parent.id).has_value() == cancel);
        e.fill(child, 1000, "100");
        (void)engine::reconcile_unknown_comps(*e.ctx);
        (void)engine::reconcile_unknown_comps(*e.ctx);
        CHECK(e.ledger->get_compensation_order(parent.id)->status == CompStatus::Executed);
        const auto rem = e.ledger->get_compensation_order(parent.id + "-rem");
        if (cancel) {
            CHECK_FALSE(rem.has_value());
            (void)etf::process_custom_etf_compensations(*e.ctx, *e.gw, true);
            CHECK(e.mock->place_calls == 1);
        } else {
            REQUIRE(rem.has_value());
            CHECK(rem->quantity == Shares::of(100));
            CHECK(rem->etf_basket_id == basket);
        }
    }
}

TEST_CASE("S3-NEW-P1-02 a rejected odd lot leaves the first Submitted lot visible on send and replay") {
    Account e(BrokerType::PaperTw);
    const auto bot = e.make_bot(true, false, 1100);
    e.mock->results.push_back(m4a::result(OrderOutcome::Submitted, "live"));
    e.mock->results.push_back(m4a::result(OrderOutcome::Rejected, "reject", "券商拒單"));
    for (int n = 0; n < 2; ++n) {
        const auto r = etf::place_manual_etf_bot_order(*e.ctx, *e.gw, bot, Action::Sell, 1100, {}, {}, "r27-split");
        INFO(r.dump());
        REQUIRE(r.at("legs").size() == 2);
        CHECK(r.at("submitted_count") == 1);
        CHECK(r.at("rejected_count") == 1);
        CHECK(r.at("sent_quantity") == 1000);
        CHECK(r.at("partial_failure") == true);
        for (const auto& leg : r.at("legs")) {
            if (leg.at("status") == "submitted") CHECK(leg.at("quantity") == 1000);
            else CHECK(leg.at("quantity") == 100);
        }
        CHECK(e.mock->place_calls == 2);
    }
}

TEST_CASE("S3-NEW-P2-02 stale zero-share and fully reserved constituents do not block healthy trades") {
    for (const auto action : {EtfTradeAction::Buy, EtfTradeAction::Sell}) {
        Account e;
        auto fund = e.basket(100);
        etf::TradeRequest req;
        req.action = action;
        req.idempotency_key = "r27-preview";
        if (action == EtfTradeAction::Buy) {
            req.budget = money("500");
            m4b::set_quote(e, "AVGO", "1000");
        } else {
            req.sell_ratio_pct = ratio("100");
            fund.constituents.back().shares = Shares::of(5);
            fund.constituents.back().avg_cost = px("100");
            fund.constituents.back().pure_cost = fund.constituents.back().total_cost_basis = money("500");
            e.ledger->save_custom_etf(fund, e.ctx->now_iso());
            storage::QueuedCompensationOrder c;
            c.id = "reserved";
            c.bot_id = "fund";
            c.source = storage::CompSource::CustomEtf;
            c.leg_type = LegType::CustomEtf;
            c.action = Action::Sell;
            c.symbol = "AVGO";
            c.quantity = Shares::of(5);
            c.original_trigger_price = px("100");
            c.status = CompStatus::Queued;
            e.ledger->save_compensation_order(c, e.ctx->now_iso());
        }
        auto& quote = e.mock->full_quotes.at("AVGO");
        quote.is_stale = true;
        quote.ts_utc_ms = e.clock.now_utc_ms() - 3600000;
        const auto plan = etf::plan_custom_etf_legs(*e.ctx, fund, req, nullptr, false, true);
        REQUIRE(plan.legs.size() == 2);
        CHECK_FALSE(plan.legs.back().tradable);
        CHECK(plan.legs.back().planned_shares == Shares{});
        CHECK(plan.legs.front().planned_shares.is_positive());
        CHECK_FALSE(plan.has_untradable);
        auto& active = e.mock->full_quotes.at("NVDA");
        active.is_stale = true;
        active.ts_utc_ms = quote.ts_utc_ms;
        CHECK(etf::plan_custom_etf_legs(*e.ctx, fund, req, nullptr, false, true).has_untradable);
    }
}

TEST_CASE("S3-NEW-P2-03 individual cancellation of undispatched rebalancing sell stops dependent buys only") {
    Account e;
    e.basket(100);
    const auto receipt = e.queue(EtfTradeAction::Rebalance);
    const auto basket = receipt.at("etf_basket_id").get<std::string>();
    auto comps = e.ledger->list_compensation_orders_by_basket(basket);
    REQUIRE(comps.size() == 2);
    if (comps.front().action == Action::Buy) std::swap(comps[0], comps[1]);
    auto other = comps.back();
    other.etf_basket_id = "unrelated";
    other.id = "unrelated-buy";
    e.ledger->save_compensation_order(other, e.ctx->now_iso());
    REQUIRE(e.ledger->find_orders_by_comp_id(comps[0].id).empty());
    (void)engine::cancel_compensation_order(*e.ctx, comps[0].id);
    e.reopen();
    CHECK(e.ledger->get_compensation_order(comps[0].id)->status == CompStatus::CancelledUser);
    CHECK(e.ledger->get_compensation_order(comps[1].id)->status == CompStatus::CancelledUser);
    CHECK(e.ledger->get_compensation_order(other.id)->status == CompStatus::Queued);
    CHECK(e.mock->place_calls == 0);
}

TEST_CASE("S3-NEW-P2-05 every dispatched child of a queued ETF preserves its basket ID") {
    Account e;
    e.basket();
    const auto result = e.queue(EtfTradeAction::Buy);
    const auto basket = result.at("etf_basket_id").get<std::string>();
    (void)etf::process_custom_etf_compensations(*e.ctx, *e.gw, true);
    e.reopen();
    const auto rows = e.ledger->list_compensation_orders_by_basket(basket);
    REQUIRE(rows.size() == 2);
    for (const auto& row : rows) {
        const auto orders = e.ledger->find_orders_by_comp_id(row.id);
        REQUIRE(orders.size() == 1);
        CHECK(orders.front().etf_basket_id == basket);
        CHECK(orders.front().comp_id == row.id);
    }
}

std::int64_t triggers(storage::SqliteDb& db) {
    auto q = db.prepare("SELECT COUNT(*) FROM sqlite_master WHERE type='trigger' AND tbl_name='order_fills' "
                        "AND name IN ('trg_order_fills_fee_nonneg_ins','trg_order_fills_fee_nonneg_upd')");
    REQUIRE(q.step());
    return q.col_int(0);
}

TEST_CASE("S2-NEW-P2-01 legacy-only fee triggers neither rewrite negative history nor modify the fresh schema") {
    auto fresh = storage::SqliteDb::open_memory();
    storage::apply_ledger_schema(fresh);
    storage::apply_ledger_schema(fresh);
    CHECK(triggers(fresh) == 0);
    Account e;
    const auto o = e.add("bad");
    const auto path = e.dir.path() / "old.db";
    {
        auto old = storage::SqliteDb::open(path);
        std::string ddl(storage::ledger_ddl());
        const std::string check = " CHECK (fee_usd >= 0)";
        const auto at = ddl.find(check);
        REQUIRE(at != std::string::npos);
        ddl.erase(at, check.size());
        old.exec(ddl);
        old.exec("INSERT INTO order_fills(id,order_id,broker_order_id,symbol,action,delta_qty,cum_filled_qty,"
                 "fill_price,notional_usd,fee_usd,created_at) VALUES('old','bad','BRK-bad','NVDA','BUY',1,1,100,100,-1,'2026-12-15')");
        storage::apply_ledger_schema(old);
        storage::apply_ledger_schema(old);
        CHECK(triggers(old) == 2);
        CHECK_THROWS_AS(old.exec("UPDATE order_fills SET fee_usd=-2 WHERE id='old'"), storage::SqliteError);
        CHECK_THROWS_AS(old.exec("INSERT INTO order_fills(id,order_id,broker_order_id,symbol,action,delta_qty,cum_filled_qty,"
                                 "fill_price,notional_usd,fee_usd,created_at) VALUES('new','bad','','NVDA','BUY',1,2,100,100,-1,'t')"),
                        storage::SqliteError);
    }
    storage::LedgerDb ledger(path, e.ctx->account());
    ledger.save_order(o);
    CHECK_THROWS_AS(ledger.list_order_fills(o.id), storage::codec::CodecError);
    CHECK_THROWS_AS(ledger.list_recent_order_fills("2026-01"), storage::codec::CodecError);
    CHECK_THROWS_AS(ledger.list_owner_fills_chronological("NVDA", std::nullopt), storage::codec::CodecError);
    ledger.db().exec("UPDATE order_fills SET fee_usd=0 WHERE id='old'");
    REQUIRE(ledger.list_order_fills(o.id).size() == 1);
    auto invalid = ledger.list_order_fills(o.id).front();
    invalid.fee_usd = Money::from_raw(-1);
    CHECK_FALSE(storage::valid_attribution(invalid));
    CHECK_THROWS_AS(ledger.record_order_fill(invalid), std::invalid_argument);
    CHECK_THROWS_AS(ledger.update_order_fill_amounts("old", px("100"), money("100"), invalid.fee_usd), std::invalid_argument);
    CHECK_THROWS_AS(ledger.adjust_order_fills_for_price_correction(o.id, px("100"), money("100"), invalid.fee_usd),
                    std::invalid_argument);
    CHECK_THROWS_AS(ledger.adjust_order_fills_for_price_correction(o.id, px("100"), money("100"), Money{}, {}, {invalid.fee_usd}),
                    std::invalid_argument);
    CHECK(ledger.list_order_fills(o.id).front().fee_usd == Money{});
}
}  // TEST_SUITE
}  // namespace
