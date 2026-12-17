// Wave R26, Track 3B — Engine Accounting, Replay, Fee Timeline & Custom ETF tests.
#include <doctest/doctest.h>

#include "native_order_book.hpp"
#include "m4b_support.hpp"
#include "engine/downstream_snapshot.hpp"
#include "engine/etf/etf_comp.hpp"
#include "engine/etf/etf_rebase.hpp"
#include "engine/etf/etf_replay.hpp"
#include "engine/order_updates.hpp"
#include "engine/reverse_fill.hpp"
#include "engine/sync_slices.hpp"
#include "engine/tentative_price.hpp"
#include "storage/idempotency.hpp"

namespace {
using engine::Json;
using m4a::ratio;
using storage::EtfTradeAction;
using storage::LegType;
using storage::OrderRecord;
namespace etf = engine::etf;

BrokerDeal execution(int qty, const char* price, std::int64_t ms, const std::string& seq) {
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
        for (const auto* s : {"2317", "2330", "NVDA", "AVGO", "AAPL"}) {
            mock->refs[s] = px("100");
            m4b::set_quote(*this, s, "100");
        }
    }

    void rates(const char* cap, const char* minimum) {
        settings.monthly_fee_cap_usd = money(cap);
        settings.fee_rate_pct = ratio("0.08");
        settings.overflow_fee_rate_pct = ratio("1");
        settings.overflow_min_fee_usd = money(minimum);
    }

    OrderRecord order(const std::string& id, int qty, Action side = Action::Buy,
                      const std::string& owner = {}, const std::string& symbol = {}) {
        auto o = add(id, qty, side == Action::Buy ? "110" : "90", OrderStatus::Submitted, side, owner);
        if (ctx->profile().tw()) {
            o.symbol = "2317";
            o.tif = storage::TifType::Rod;
        }
        if (!symbol.empty()) o.symbol = symbol;
        if (owner == "fund") o.leg_type = LegType::CustomEtf;
        ledger->save_order(o);
        return o;
    }

    void book(const OrderRecord& o, int qty, const char* price, bool tentative = false, std::optional<Money> fee = {}) {
        const auto status = o.quantity == Shares::of(qty) ? TradeStatus::Filled : TradeStatus::PartiallyFilled;
        (void)engine::process_single_order_update(*ctx, echo(o, status, qty, price, tentative), fee);
        REQUIRE(current(o).filled_quantity == Shares::of(qty));
    }

    BrokerTradeStatus formal(const OrderRecord& o, std::vector<BrokerDeal> deals) {
        auto u = echo(o, TradeStatus::Filled, static_cast<int>(o.quantity.count()));
        u.deals = std::move(deals);
        const auto cost = engine::prefix_deals_cost(u.deals, o.quantity).value();
        u.avg_fill_price = cost.avg_price;
        u.exact_avg_fill_price = cost.exact_avg;
        u.exact_cum_gross = cost.exact_gross;
        u.exact_cum_value = cost.exact_cum;
        u.deals_qty = o.quantity;
        u.priced_filled_qty = Ratio::from_units(o.quantity.count());
        return u;
    }

    void sync(const BrokerTradeStatus& u, bool batch) {
        if (batch) {
            std::vector<engine::EngineEvent> updates;
            REQUIRE(engine::apply_sync_batch(*ctx, {&u}, updates));
        } else (void)engine::process_single_order_update(*ctx, u);
    }

    storage::CustomEtf basket(int sellers = 0) {
        storage::CustomEtf fund;
        fund.id = "fund";
        fund.name = "Wave 26";
        fund.ticker = "WAVE26";
        fund.broker_mode = ctx->account();
        const auto names = ctx->profile().tw() ? std::vector<std::string>{"2317", "2330"} :
            sellers == 2 ? std::vector<std::string>{"NVDA", "AAPL", "AVGO"} : std::vector<std::string>{"NVDA", "AVGO"};
        for (const auto& symbol : names) {
            storage::EtfConstituent c;
            c.symbol = symbol;
            c.target_weight_pct = ratio(sellers == 2 && symbol != "AVGO" ? "25" : "50");
            if (sellers && symbol != "AVGO") {
                c.shares = Shares::of(100);
                c.avg_cost = px("90");
                c.pure_cost = c.total_cost_basis = money("9000");
            }
            fund.constituents.push_back(c);
            fund.base_prices[symbol] = px("100");
        }
        return ledger->save_custom_etf(fund, ctx->now_iso());
    }

    void make_bot(bool basket_bot, bool reset) {
        storage::BotConfig bot;
        bot.id = "bot";
        bot.name = "Cycle";
        bot.broker_mode = ctx->account();
        bot.symbol = ctx->profile().tw() ? "2317" : "NVDA";
        bot.strategy_type = storage::StrategyType::WideGrid;
        bot.status = BotStatus::Monitoring;
        bot.auto_reset_cycle = reset;
        bot.budget_usd = money("100000");
        bot.reference_high = px("120");
        bot.skim_ratio_pct = ratio("40");
        if (basket_bot) {
            const auto fund = basket();
            bot.custom_etf_id = fund.id;
            bot.etf_constituents = fund.constituents;
        }
        ledger->save_bot(bot, ctx->now_iso());
    }
};

TEST_CASE("R24-P1-10 advancing tentative prefix restores monthly priority before the increment") {
    for (bool batch : {false, true}) for (bool same_price : {false, true}) {
        CAPTURE(batch);
        CAPTURE(same_price);
        Account e;
        e.rates("100", "10");
        const auto start = e.clock.now_utc_ms();
        const auto a = e.order("a", 2);
        const auto b = e.order("b", 1, Action::Buy, {}, "AVGO");
        e.clock.advance_ms(2000);
        e.book(b, 1, "20");
        e.clock.advance_ms(1000);
        e.book(a, 1, same_price ? "90" : "100", true);
        REQUIRE(e.current(a).tentative_fill_price);
        REQUIRE(e.current(b).booked_fee_usd == money("0.02"));
        const auto first = e.ledger->list_order_fills(a.id).front();
        const auto rate = e.ledger->get_kv("fill_us_fee_settings:" + first.id);
        e.reopen();
        e.clock.advance_ms(1000);
        const auto u = e.formal(a, {execution(1, "110", start + 4000, "4"), execution(1, "90", start + 1000, "1")});
        e.sync(u, batch);
        const auto rows = e.ledger->list_order_fills(a.id);
        REQUIRE(rows.size() == 2);
        CHECK(rows[0].id == first.id);
        CHECK(rows[0].notional_usd == money("90"));
        CHECK(rows[0].created_at == format_iso_utc(start + 1000));
        CHECK(rows[0].deal_seq == "1");
        CHECK(rows[1].created_at == format_iso_utc(start + 4000));
        CHECK(rows[1].deal_seq == "4");
        CHECK(rows[1].notional_usd == money("110"));
        CHECK(e.ledger->get_kv("fill_us_fee_settings:" + rows[0].id) == rate);
        CHECK(e.current(a).booked_fee_usd == money("10"));
        CHECK(e.current(b).booked_fee_usd == money("10"));
        CHECK(e.ledger->get_manual_position("AVGO")->total_cost_basis == money("30"));
        CHECK(e.cash() == money("999760"));
        e.reopen();
        e.sync(u, batch);
        CHECK(e.cash() == money("999760"));
        CHECK(e.ledger->list_order_fills(a.id).size() == 2);
    }
}

TEST_CASE("R24-P1-10 formal rows can cross an old billing boundary and inherit its own historical rates") {
    for (bool batch : {false, true}) {
        Account e;
        e.rates("0", "0");
        e.settings.overflow_fee_rate_pct = ratio("2");
        const auto now = e.clock.now_utc_ms();
        const auto a = e.order("split", 4);
        e.clock.advance_ms(3000);
        e.book(a, 2, "100", true);
        const auto rate = e.ledger->get_kv("order_us_fee_settings:" + a.id);
        REQUIRE(rate);
        e.settings.overflow_fee_rate_pct = ratio("1");
        const auto u = e.formal(a, {execution(1, "90", now + 1000, "1"), execution(2, "100", now + 2000, "2"),
                                    execution(1, "110", now + 4000, "4")});
        e.sync(u, batch);
        const auto rows = e.ledger->list_order_fills(a.id);
        REQUIRE(rows.size() == 4);
        CHECK(rows[0].created_at == format_iso_utc(now + 1000));
        CHECK(rows[1].created_at == format_iso_utc(now + 2000));
        CHECK(rows[2].created_at == rows[1].created_at);
        CHECK(rows[2].deal_seq == rows[1].deal_seq);
        CHECK(rows[3].created_at == format_iso_utc(now + 4000));
        CHECK(e.ledger->get_kv("fill_us_fee_settings:" + rows[1].id) == rate);
        CHECK(e.ledger->get_kv("fill_us_fee_settings:" + rows[2].id) != rate);
        CHECK(rows[0].fee_usd == money("1.8"));
        CHECK(rows[1].fee_usd == money("2"));
        CHECK(e.current(a).booked_fee_usd == money("4"));
        CHECK(e.cash() == money("999596"));
    }
}

TEST_CASE("R24-P1-10 US and TW owner replay prices a sale between the recovered prefix and the new buy") {
    for (const auto mode : {BrokerType::ShioajiLive, BrokerType::PaperTw}) for (bool basket : {false, true}) {
        CAPTURE(static_cast<int>(mode));
        CAPTURE(basket);
        Account e(mode);
        e.make_bot(basket, false);
        const auto start = e.clock.now_utc_ms();
        e.book(e.order("opening", 10, Action::Buy, "bot"), 10, "100", false, Money{});
        const auto a = e.order("purchase", 2, Action::Buy, "bot");
        e.clock.advance_ms(2000);
        const auto sale = e.order("sale", 5, Action::Sell, "bot");
        e.book(sale, 5, "105", false, Money{});
        e.clock.advance_ms(1000);
        e.book(a, 1, "100", true, Money{});
        const auto u = e.formal(a, {execution(1, "90", start + 1000, "1"), execution(1, "110", start + 4000, "4")});
        (void)engine::process_single_order_update(*e.ctx, u, Money{});
        REQUIRE(e.current(a).status == OrderStatus::Filled);
        CHECK(e.current(sale).booked_realized_profit_usd == money("29.55"));
        CHECK(e.ledger->get_bot("bot")->total_cost_basis == money("704.55"));
        CHECK(e.ledger->get_bot("bot")->skimmed_profit_usd == money("11.82"));
        CHECK(e.ledger->list_order_fills(a.id).front().created_at == format_iso_utc(start + 1000));
    }
}

TEST_CASE("R24-P1-12 every dated deal must belong to the effective local trading day before the first write") {
    for (auto mode : {BrokerType::ShioajiLive, BrokerType::PaperTw}) for (int path : {0, 1, 2, 3}) {
        CAPTURE(static_cast<int>(mode));
        CAPTURE(path);
        Account e(mode);
        const bool tw = e.ctx->profile().tw();
        const auto start = tw ? m4a::tpe("2026-12-01", 1, 0) : ny("2026-12-01", 19, 30);
        e.clock.set_utc_ms(start);
        auto o = e.order("day", path == 1 ? 2 : 1);
        if (path == 0) o.effective_et_date.reset();
        if (path == 2) o.submitted_et_date = "2026-11-30";
        if (path == 3) { o.effective_et_date.reset(); o.submitted_et_date.reset(); }
        e.ledger->save_order(o);
        auto good = execution(1, "100", start, "1");
        auto bad = execution(1, "100", start + (path == 1 ? kMsPerDay : -kMsPerDay), "2");
        auto u = path == 1 ? e.formal(o, {good, bad}) : e.formal(o, {bad});
        const auto cash = e.cash();
        e.sync(u, path == 1);
        CHECK(e.current(o).status == OrderStatus::NeedsReview);
        CHECK(e.current(o).note.find("成交時間與委託交易日不符") != std::string::npos);
        CHECK(e.ledger->list_order_fills(o.id).empty());
        CHECK(e.cash() == cash);
        e.reopen();
        u.deals.back().ts_utc_ms = start + 1000;
        e.sync(u, path == 1);
        CHECK(e.current(o).status == OrderStatus::Filled);
        CHECK(e.current(o).filled_quantity == o.quantity);
        CHECK_FALSE(e.ledger->get_kv("evidence_pending:" + o.id));
    }
}

TEST_CASE("R24-P1-12 a bad date on an advancing prefix quarantines both pieces and preserves the provisional debit") {
    Account e;
    const auto a = e.order("prefix", 2);
    e.book(a, 1, "100", true);
    const auto cash = e.cash();
    const auto now = e.clock.now_utc_ms();
    const auto u = e.formal(a, {execution(1, "90", now - kMsPerDay, "1"), execution(1, "110", now + 1000, "2")});
    e.sync(u, true);
    REQUIRE(e.current(a).status == OrderStatus::NeedsReview);
    const auto rows = e.ledger->list_order_fills(a.id);
    REQUIRE(rows.size() == 1);
    CHECK(rows.front().notional_usd == money("100"));
    CHECK(rows.front().created_at == format_iso_utc(now));
    CHECK(e.cash() == cash);
}

TEST_CASE("R24-P1-15 WideGrid and BasketBot cannot merge cycles across an earlier flat sale") {
    for (auto mode : {BrokerType::ShioajiLive, BrokerType::PaperTw}) for (bool basket : {false, true})
        for (bool reset : {false, true}) {
            CAPTURE(static_cast<int>(mode));
            CAPTURE(basket);
            CAPTURE(reset);
            Account e(mode);
            e.make_bot(basket, reset);
            const auto start = e.clock.now_utc_ms();
            e.book(e.order("opening", 10, Action::Buy, "bot"), 10, "100", false, Money{});
            const auto sale = e.order("close", 10, Action::Sell, "bot");
            e.clock.advance_ms(2000);
            e.book(e.order("next", 10, Action::Buy, "bot"), 10, "101", false, Money{});
            e.reopen();
            const auto cash = e.cash();
            const auto u = e.formal(sale, {execution(10, "105", start + 1000, "1")});
            (void)engine::process_single_order_update(*e.ctx, u, Money{});
            const auto bot = e.ledger->get_bot("bot").value();
            CHECK(bot.cycle_count == 1);
            if (reset) {
                CHECK(e.current(sale).status == OrderStatus::NeedsReview);
                CHECK(e.ledger->list_order_fills(sale.id).empty());
                CHECK(e.ledger->list_ledger().empty());
                CHECK(bot.total_shares == Shares::of(20));
                CHECK(bot.total_cost_basis == money("2010"));
                CHECK(bot.realized_profit_usd == Money{});
                CHECK(e.ctx->pools().skimmed_cash_pool_usd == Money{});
                CHECK(e.cash() == cash);
            } else {
                CHECK(e.current(sale).status == OrderStatus::Filled);
                CHECK(bot.total_shares == Shares::of(10));
                CHECK(bot.total_cost_basis == money("1010"));
                CHECK(bot.realized_profit_usd == money("50"));
            }
        }
}

// Python serializes numeric rates in sorted field order without an order-level KV.
void python_version(Account& e, const OrderRecord& o) {
    const auto row = e.ledger->list_order_fills(o.id).front();
    e.ledger->delete_kv("fill_us_fee_settings:" + row.id);
    e.ledger->delete_kv("order_us_fee_settings:" + o.id);
    e.ledger->set_kv("us_fee_settings:" + row.id,
        R"({"fee_rate_pct":0.08,"monthly_fee_cap_usd":100.0,"overflow_fee_rate_pct":2.0,"overflow_min_fee_usd":0.0,)"
        R"("sec_fee_rate_per_million":0.0,"taf_fee_per_share_usd":0.000166,"taf_max_fee_usd":8.30})", e.ctx->now_iso());
}

TEST_CASE("R24-P1-13 reversal reprices a restored downstream snapshot after an intervening historical fill") {
    for (int conflict : {0, 1, 2}) {
        CAPTURE(conflict);
        Account e;
        e.rates("1100", "0");
        const auto start = e.clock.now_utc_ms();
        const auto a = e.order("source", 10);
        const auto c = e.order("intervening", 1, Action::Buy, {}, "AAPL");
        e.book(a, 10, "100", true);
        e.clock.advance_ms(2000);
        const auto b = e.order("downstream", 1, Action::Buy, {}, "AVGO");
        e.book(b, 1, "110");
        REQUIRE(e.current(b).booked_fee_usd == money("0.18"));
        e.clock.advance_ms(1000);
        auto req = e.review(a);
        req.fill_price = px("98");
        req.filled_quantity = a.quantity;
        req.idempotency_key = "wave26-price";
        REQUIRE(engine::resolve_review_order(*e.ctx, req).at("ok") == true);
        REQUIRE(e.current(b).booked_fee_usd == money("0.09"));
        e.sync(e.formal(c, {execution(1, "10", start + 1000, "C")}), false);
        REQUIRE(e.current(c).status == OrderStatus::Filled);
        REQUIRE(e.current(b).booked_fee_usd == money("0.09"));
        const auto row = e.ledger->list_order_fills(b.id).at(0);
        e.settings.overflow_fee_rate_pct = ratio("3");
        e.reopen();
        const auto cash = e.cash();
        const auto rev = engine::review_revision(e.current(a));
        if (conflict) {
            if (conflict == 1) e.ledger->set_kv("fill_us_fee_settings:" + row.id, "{}", e.ctx->now_iso());
            else {
                // This mismatch is detected after the downstream snapshot and fee rewrite.
                auto held = e.ledger->get_manual_position(a.symbol).value();
                held.total_cost_basis += money("1");
                e.ledger->save_manual_position(held, e.ctx->now_iso());
            }
            CHECK_THROWS_AS(engine::reverse_manual_fill(*e.ctx, a.id, "", rev), engine::EngineError);
            e.reopen();
            CHECK(e.cash() == cash);
            CHECK(e.current(a).notional_usd == money("980"));
            CHECK_FALSE(e.current(a).manual_fill_reversed);
            CHECK(e.current(b).booked_fee_usd == money("0.09"));
            CHECK(e.ledger->list_order_fills(b.id).front().fee_usd == money("0.09"));
            CHECK(e.ledger->get_manual_position("AVGO")->total_cost_basis == money("110.09"));
            continue;
        }
        REQUIRE(engine::reverse_manual_fill(*e.ctx, a.id, "", rev).at("ok") == true);
        e.reopen();
        CHECK(e.current(a).notional_usd == money("1000"));
        CHECK(e.current(b).booked_fee_usd == money("0.27"));
        CHECK(e.ledger->list_order_fills(b.id).front().fee_usd == money("0.27"));
        CHECK(e.ledger->get_manual_position("AVGO")->total_cost_basis == money("110.27"));
        CHECK(e.cash() == money("998878.92"));
        CHECK_THROWS_AS(engine::reverse_manual_fill(*e.ctx, a.id, "", rev), engine::EngineError);
    }
}

TEST_CASE("R24-P1-14 Python fee version works for insertion, strict history and split provisional fills") {
    for (bool split : {false, true}) {
        Account e;
        e.rates("100", "0");
        e.settings.overflow_fee_rate_pct = ratio("2");
        const auto start = e.clock.now_utc_ms();
        const auto a = e.order("earlier", 1);
        const auto b = e.order("python", split ? 3 : 1, Action::Buy, {}, "AVGO");
        e.clock.advance_ms(3000);
        e.book(b, split ? 2 : 1, "100", split);
        python_version(e, b);
        e.settings.overflow_fee_rate_pct = ratio("1");
        e.reopen();
        e.sync(e.formal(a, {execution(1, "100", start + 1000, "A")}), false);
        REQUIRE(e.current(a).status == OrderStatus::Filled);
        CHECK(e.current(b).booked_fee_usd == (split ? money("4") : money("2")));
        if (split) {
            e.sync(e.formal(b, {execution(1, "100", start + 2000, "B1"), execution(1, "100", start + 2500, "B2"),
                                execution(1, "100", start + 4000, "B3")}), true);
            REQUIRE(e.current(b).status == OrderStatus::Filled);
            const auto rows = e.ledger->list_order_fills(b.id);
            REQUIRE(rows.size() == 3);
            CHECK(rows[0].fee_usd == money("2"));
            CHECK(rows[1].fee_usd == money("2"));
            CHECK(rows[2].fee_usd == Money{});
            CHECK(e.ledger->get_kv("fill_us_fee_settings:" + rows[1].id).has_value());
        }
        const auto history = engine::us_fee_history(*e.ctx, e.ledger->list_order_fills(a.id));
        CHECK_NOTHROW(engine::verify_downstream_us_fees(*e.ctx, a.id, history));
    }
}

etf::TradeRequest trade(EtfTradeAction action, bool queue = false) {
    etf::TradeRequest req;
    req.action = action;
    req.queue_for_open = queue;
    req.idempotency_key = std::string("wave26-") + std::string(storage::enum_name(action));
    if (action == EtfTradeAction::Buy) req.budget = money("5000");
    if (action == EtfTradeAction::Sell) req.sell_ratio_pct = ratio("100");
    return req;
}

Json submit(Account& e, const etf::TradeRequest& req) {
    return etf::trade_custom_etf(*e.ctx, *e.gw, "fund", req);
}

Json cached(Account& e, const etf::TradeRequest& req) {
    return storage::get_idempotency_result(*e.ledger, req.idempotency_key).value();
}

void halt_on_recheck(Account& e, const std::string& symbol) {
    auto q = e.mock->get_quote(symbol);
    q.is_halted = true;
    e.mock->quote_hook = [symbol, q, calls = 0](const std::string& s) mutable -> std::optional<feeds::Quote> {
        if (s == symbol && ++calls > 1) return q;
        return std::nullopt;
    };
}

TEST_CASE("R24-P1-04 a halted SELL at the gateway cannot finance any BUY, including on retry") {
    for (int path : {0, 1, 2}) {
        CAPTURE(path);
        Account e;
        e.basket(path == 1 ? 2 : 1);
        const auto req = trade(EtfTradeAction::Rebalance, path == 2);
        if (path == 1) {
            e.mock->on_place = [&](const auto&) { e.mock->healthy = false; };
            (void)submit(e, req);
            REQUIRE(e.ledger->get_kv("etf_resume:fund") == req.idempotency_key);
            REQUIRE(e.mock->placed.size() == 1);
            CHECK(e.mock->placed.front().action == Action::Sell);
            e.mock->on_place = {};
            e.mock->healthy = true;
            halt_on_recheck(e, "AAPL");
            CHECK(etf::resume_pending_baskets(*e.ctx, *e.gw) == 0);
        } else if (path == 2) {
            REQUIRE(submit(e, req).at("queued_count") == 2);
            halt_on_recheck(e, "NVDA");
            (void)etf::process_custom_etf_compensations(*e.ctx, *e.gw, true);
        } else {
            halt_on_recheck(e, "NVDA");
            const auto r = submit(e, req);
            CHECK(r.at("aborted_reason") == "rebalance_sell_failed");
            CHECK(r.at("cancelled") == true);
        }
        e.mock->quote_hook = {};
        e.reopen();
        CHECK_FALSE(e.ledger->get_kv("etf_resume:fund"));
        CHECK(etf::resume_pending_baskets(*e.ctx, *e.gw) == 0);
        const auto saved = cached(e, req);
        REQUIRE(saved.at("result").at("aborted_reason") == "rebalance_sell_failed");
        const auto replay = submit(e, req);
        CHECK(replay.at("idempotent_replay") == true);
        CHECK(replay.at("legs").back().at("status") == "cancelled");
        CHECK(replay.at("resumable") == false);
        (void)etf::process_custom_etf_compensations(*e.ctx, *e.gw, true);
        CHECK(e.mock->place_calls == (path == 1 ? 1 : 0));
        for (const auto& o : e.mock->placed) CHECK(o.action == Action::Sell);
    }
}

TEST_CASE("R24-P1-18 a queued sibling sale survives cancellation of only dependent buys") {
    Account e;
    e.basket(2);
    const auto req = trade(EtfTradeAction::Rebalance, true);
    const auto receipt = submit(e, req);
    const auto basket = receipt.at("etf_basket_id").get<std::string>();
    auto comps = e.ledger->list_compensation_orders_by_basket(basket);
    REQUIRE(comps.size() == 3);
    const auto find = [&](const std::string& sym) {
        const auto it = std::find_if(comps.begin(), comps.end(), [&](const auto& c) { return c.symbol == sym; });
        REQUIRE(it != comps.end());
        return *it;
    };
    auto first = find("NVDA");
    const auto sibling = find("AAPL");
    const auto buy = find("AVGO");
    first.status = CompStatus::ExpiredUnfilled;
    e.ledger->save_compensation_order(first, e.ctx->now_iso());
    etf::cancel_rebalance_buys(*e.ctx, first, CompStatus::ExpiredUnfilled);
    REQUIRE(e.ledger->get_compensation_order(sibling.id)->status == CompStatus::Queued);
    CHECK(e.ledger->get_compensation_order(buy.id)->status == CompStatus::ExpiredUnfilled);
    e.reopen();
    const auto saved = cached(e, req);
    CHECK(saved.at("cancelled") == false);
    for (const auto& r : {saved.at("result"), submit(e, req)}) {
        CHECK(r.at("cancelled") == false);
        CHECK(r.at("event") == "custom_etf_queued");
        CHECK(r.at("queued_count") == 1);
        CHECK(r.at("queued") == true);
        CHECK(r.at("cancelled_count") == 2);
        for (const auto& l : r.at("legs")) {
            if (l.at("symbol") == "AAPL") CHECK(l.at("status") == "queued");
            if (l.at("symbol") == "AVGO") CHECK(l.at("status") == "cancelled");
        }
    }
    (void)etf::process_custom_etf_compensations(*e.ctx, *e.gw, true);
    REQUIRE(e.mock->placed.size() == 1);
    CHECK(e.mock->placed.front().symbol.value() == "AAPL");
    CHECK(e.mock->placed.front().action == Action::Sell);
    CHECK(submit(e, req).at("queued_count") == 0);
}

OrderRecord pause_unknown(Account& e, const etf::TradeRequest& req) {
    e.mock->results.push_back(m4a::result(OrderOutcome::Unknown, "uncertain", "timeout", BrokerErrorCode::OutcomeUnknown));
    const auto result = submit(e, req);
    REQUIRE(result.at("unknown") == true);
    REQUIRE(e.ledger->get_kv("etf_resume:fund") == req.idempotency_key);
    return e.ledger->get_order_by_broker_id("uncertain").value();
}

TEST_CASE("R24-P1-18/19 and P2-04 cancelling unsent work leaves the Unknown child visible and reserved") {
    for (bool extra_queue : {false, true}) {
        Account e;
        e.basket();
        const auto req = trade(EtfTradeAction::Buy);
        const auto child = pause_unknown(e, req);
        if (extra_queue) {
            storage::QueuedCompensationOrder item;
            item.id = "comp-extra";
            item.bot_id = "fund";
            item.leg_type = LegType::CustomEtf;
            item.source = storage::CompSource::CustomEtf;
            item.action = Action::Buy;
            item.symbol = "AVGO";
            item.quantity = Shares::of(1);
            item.original_trigger_price = px("100");
            item.status = CompStatus::Queued;
            e.ledger->save_compensation_order(item, e.ctx->now_iso());
        }
        const auto response = etf::cancel_custom_etf_compensations(*e.ctx, "fund");
        CHECK(response.at("cancelled_count") == (extra_queue ? 1 : 0));
        CHECK(response.at("cancelled") == (extra_queue ? 2 : 1));
        CHECK(response.at("resume_cancelled") == true);
        CHECK(e.current(child).status == OrderStatus::Unknown);
        CHECK_FALSE(e.ledger->get_kv("etf_resume:fund"));
        e.reopen();
        const auto again = etf::cancel_custom_etf_compensations(*e.ctx, "fund");
        CHECK(again.at("cancelled_count") == 0);
        CHECK(again.at("cancelled") == 0);
        CHECK(again.at("resume_cancelled") == false);
        const auto saved = cached(e, req);
        CHECK(saved.at("cancelled") == false);
        for (const auto& result : {saved.at("result"), submit(e, req)}) {
            CHECK(result.at("event") == "custom_etf_traded");
            CHECK(result.at("unknown") == true);
            CHECK(result.at("unknown_count") == 1);
            CHECK(result.at("cancelled") == false);
            CHECK(result.at("cancelled_count") == 1);
            CHECK(result.at("resumable") == false);
            CHECK(result.at("legs").front().at("status") == "unknown");
            CHECK(result.at("legs").back().at("status") == "cancelled");
            CHECK(result.at("etf").at("has_pending_resume") == false);
        }
        e.sync(e.echo(child, TradeStatus::Submitted), false);
        CHECK(e.current(child).status == OrderStatus::Submitted);
        CHECK(etf::resume_pending_baskets(*e.ctx, *e.gw) == 0);
        const auto replay = submit(e, req);
        CHECK(replay.at("unknown") == false);
        CHECK(replay.at("legs").back().at("status") == "cancelled");
        CHECK(e.mock->place_calls == 1);
    }
}

TEST_CASE("R24-P2-03 session, kill or fingerprint changes atomically retire the receipt across restart") {
    for (int path : {0, 1, 2}) {
        CAPTURE(path);
        Account e;
        e.basket();
        const auto req = trade(EtfTradeAction::Buy);
        const auto child = pause_unknown(e, req);
        if (path == 0) e.clock.advance_ms(kMsPerDay);
        if (path == 1) e.settings.kill_switch = true;
        if (path == 2) e.settings.buy_cash_buffer_pct = ratio("1");
        CHECK(etf::resume_pending_baskets(*e.ctx, *e.gw) == 0);
        CHECK_FALSE(e.ledger->get_kv("etf_resume:fund"));
        e.reopen();
        const auto saved = cached(e, req);
        CHECK(saved.at("resume_from") == saved.at("planned_legs").size());
        CHECK(saved.at("waiting").is_null());
        CHECK(saved.at("resumable") == false);
        for (const auto& r : {saved.at("result"), submit(e, req)}) {
            CHECK(r.at("cancelled") == false);
            CHECK(r.at("resumable") == false);
            CHECK(r.at("etf").at("has_pending_resume") == false);
            CHECK(r.at("legs").back().at("status") == "cancelled");
            CHECK(r.at("unknown_count") == 1);
            CHECK(r.at("skipped_count") == 0);
        }
        CHECK(e.current(child).status == OrderStatus::Unknown);
        CHECK(e.mock->place_calls == 1);
    }
}

TEST_CASE("R24-P1-20 confirmed open orders reserve their own shares without blocking an emergency ETF exit") {
    for (bool retire_first : {false, true}) {
        Account e;
        e.basket(1);
        const auto req = trade(EtfTradeAction::Buy);
        const auto sale = trade(EtfTradeAction::Sell);
        const auto child = pause_unknown(e, req);
        CHECK_THROWS_AS(submit(e, sale), engine::ConflictError);
        e.sync(e.echo(child, TradeStatus::Submitted), false);
        REQUIRE(e.current(child).status == OrderStatus::Submitted);
        if (retire_first) (void)etf::cancel_custom_etf_compensations(*e.ctx, "fund");
        const auto preview = etf::preview_custom_etf_trade(*e.ctx, "fund", sale);
        CHECK(preview.at("has_unclear_orders") == false);
        CHECK(preview.at("has_pending_resume") == !retire_first);
        CHECK(preview.at("open_orders_count") == 1);
        for (const auto& warning : preview.at("warnings"))
            CHECK(warning.get<std::string>().find("在途") == std::string::npos);
        const auto exit = submit(e, sale);
        CHECK(exit.at("submitted_count") == 1);
        CHECK_FALSE(e.ledger->get_kv("etf_resume:fund"));
        REQUIRE(e.mock->placed.size() == 2);
        CHECK(e.mock->placed.back().action == Action::Sell);
        CHECK(e.mock->placed.back().quantity == Shares::of(100));
    }
}

TEST_CASE("R24-P1-20 queued purchases and unclear orders still block an exit without a resume plan") {
    Account e;
    e.basket(1);
    const auto sale = trade(EtfTradeAction::Sell);
    const auto queued = submit(e, trade(EtfTradeAction::Buy, true));
    CHECK_THROWS_AS(submit(e, sale), engine::EngineError);
    CHECK(etf::cancel_custom_etf_compensations(*e.ctx, "fund").at("cancelled_count") == queued.at("queued_count"));
    auto open = e.order("existing", 10, Action::Sell, "fund");
    for (auto st : {OrderStatus::PendingSubmit, OrderStatus::Unknown, OrderStatus::NeedsReview}) {
        open.status = st;
        e.ledger->save_order(open);
        CHECK(etf::preview_custom_etf_trade(*e.ctx, "fund", sale).at("has_unclear_orders") == true);
        CHECK_THROWS_AS(submit(e, sale), engine::EngineError);
    }
    open.status = OrderStatus::Submitted;
    e.ledger->save_order(open);
    CHECK(submit(e, sale).at("submitted_count") == 1);
    REQUIRE(e.mock->placed.size() == 1);
    CHECK(e.mock->placed.front().quantity == Shares::of(90));
}
TEST_CASE("R24-P1-10 a damaged historical rate rolls back the prefix, new slice and downstream fees together") {
    Account e;
    e.rates("100", "10");
    const auto now = e.clock.now_utc_ms();
    const auto a = e.order("a", 2);
    const auto b = e.order("b", 1, Action::Buy, {}, "AVGO");
    e.clock.advance_ms(2000);
    e.book(b, 1, "20");
    e.clock.advance_ms(1000);
    e.book(a, 1, "90", true);
    const auto cash = e.cash();
    const auto key = "fill_us_fee_settings:" + e.ledger->list_order_fills(b.id).front().id;
    const auto version = e.ledger->get_kv(key).value();
    e.ledger->delete_kv(key);
    const auto u = e.formal(a, {execution(1, "90", now + 1000, "A1"), execution(1, "110", now + 4000, "A2")});
    e.sync(u, true);
    REQUIRE(e.current(a).status == OrderStatus::NeedsReview);
    CHECK(e.current(a).tentative_fill_price);
    CHECK(e.current(a).filled_quantity == Shares::of(1));
    REQUIRE(e.ledger->list_order_fills(a.id).size() == 1);
    CHECK(e.ledger->list_order_fills(a.id).front().created_at == format_iso_utc(now + 3000));
    CHECK(e.current(b).booked_fee_usd == money("0.02"));
    CHECK(e.cash() == cash);
    e.ledger->set_kv(key, version, e.ctx->now_iso());
    e.sync(u, true);
    CHECK(e.current(a).status == OrderStatus::Filled);
    CHECK(e.current(b).booked_fee_usd == money("10"));
    CHECK(e.cash() == money("999760"));
}

TEST_CASE("R24-P1-15 flattening one constituent does not reset a basket that still holds another") {
    Account e;
    e.make_bot(true, true);
    e.book(e.order("other", 1, Action::Buy, "bot", "AVGO"), 1, "100", false, Money{});
    e.book(e.order("opening", 10, Action::Buy, "bot"), 10, "100", false, Money{});
    const auto start = e.clock.now_utc_ms();
    const auto sale = e.order("close", 10, Action::Sell, "bot");
    e.clock.advance_ms(2000);
    e.book(e.order("later", 10, Action::Buy, "bot"), 10, "101", false, Money{});
    const auto u = e.formal(sale, {execution(10, "105", start + 1000, "1")});
    (void)engine::process_single_order_update(*e.ctx, u, Money{});
    REQUIRE(e.current(sale).status == OrderStatus::Filled);
    const auto bot = e.ledger->get_bot("bot").value();
    CHECK(bot.total_shares == Shares::of(11));
    CHECK(bot.cycle_count == 1);
    CHECK(bot.total_cost_basis == money("1110"));
    CHECK(bot.realized_profit_usd == money("50"));
}

TEST_CASE("R24-P1-18 a cancelled queued purchase never hides its submitted Unknown sibling") {
    Account e;
    e.basket();
    const auto req = trade(EtfTradeAction::Buy, true);
    REQUIRE(submit(e, req).at("queued_count") == 2);
    e.mock->results.push_back(m4a::result(OrderOutcome::Unknown, "unknown-comp", "timeout", BrokerErrorCode::OutcomeUnknown));
    (void)etf::process_custom_etf_compensations(*e.ctx, *e.gw, true);
    REQUIRE(e.mock->place_calls == 1);
    const auto result = etf::cancel_custom_etf_compensations(*e.ctx, "fund");
    CHECK(result.at("resume_cancelled") == false);
    CHECK(result.at("cancelled_count") == 1);
    e.reopen();
    const auto replay = submit(e, req);
    CHECK(replay.at("unknown_count") == 1);
    CHECK(replay.at("unknown") == true);
    CHECK(replay.at("cancelled") == false);
    CHECK(replay.at("cancelled_count") == 1);
    CHECK(replay.at("event") == "custom_etf_traded");
    CHECK(e.ledger->get_order_by_broker_id("unknown-comp")->status == OrderStatus::Unknown);
    (void)etf::process_custom_etf_compensations(*e.ctx, *e.gw, true);
    CHECK(e.mock->place_calls == 1);
}
}  // namespace
