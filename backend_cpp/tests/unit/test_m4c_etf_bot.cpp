// M4-C1 custom-ETF grid bots + pure basket math + synthetic K-bars: exact fixed-point basket sizing, rebalancing
// sells, integer-sqrt volatility, NAV-scale K-bars, the ETF bot lifecycle (create -> NAV trigger -> basket through
// OrderGateway -> atomic fill accounting -> take-profit basket -> realized PnL / skim) and the off-hours bot queue.
#include "m4b_support.hpp"

#include "engine/bot_evaluate.hpp"
#include "engine/bot_lifecycle.hpp"
#include "engine/comp_exec.hpp"
#include "engine/etf/etf_bot_math.hpp"
#include "engine/etf/etf_bot_triggers.hpp"
#include "engine/etf/etf_crud.hpp"
#include "engine/etf/etf_kbars.hpp"
#include "engine/etf/fills_etf.hpp"

using namespace m4b;
namespace etf = gt::engine::etf;

namespace {

etf::LegSpec spec(const char* sym, const char* w, const char* lim) {
    etf::LegSpec s;
    s.symbol = sym;
    s.w_num = ratio(w).raw();
    s.w_den = Ratio::from_units(100).raw();
    s.price = px(lim);
    s.limit_price = px(lim);
    return s;
}

storage::KBar bar(const char* d, const char* o, const char* h, const char* l, const char* c) {
    return storage::KBar{d, px(o), px(h), px(l), px(c), 1000};
}

std::string make_etf(Env& e) {
    e.md->set_override("NVDA", px("100"));
    e.md->set_override("AVGO", px("200"));
    e.set_cash(money("100000"));
    etf::CreateEtfRequest r;
    r.ticker = "AI-DUO";
    r.name = "AI 雙雄";
    r.constituents = {{"NVDA", ratio("50"), "", ""}, {"AVGO", ratio("50"), "", ""}};
    return etf::create_custom_etf(*e.ctx, r)["id"].get<std::string>();
}

}  // namespace

TEST_SUITE("m4c.etf_bot") {
    TEST_CASE("basket math: buy cost ceil, affordable shares, keep-every-leg, rebalancing sell, budget rounding, isqrt") {
        const Ratio rate = ratio("0.0008");
        CHECK(etf::buy_cost(Shares::of(1), px("100"), rate, money("0.01")) == money("100.08"));
        CHECK(etf::buy_cost(Shares::of(3), px("33.33"), rate, money("1")) == money("100.99"));  // min fee wins, cents ceil
        CHECK(etf::buy_cost(Shares{}, px("100"), rate, money("1")) == Money{});
        CHECK(etf::affordable_shares(money("1000"), px("100"), rate, money("0.01")) == Shares::of(9));
        CHECK(etf::affordable_shares(money("1000.80"), px("100"), rate, money("0.01")) == Shares::of(10));
        // plan_basket_buy: the cheap leg slipped under one share -> keep_every_leg gives it 1 share, paid by the others
        const std::vector<etf::LegSpec> specs{spec("A", "90", "10"), spec("B", "10", "150")};
        auto legs = etf::plan_basket_buy(money("1000"), specs, rate, money("0.01"));
        CHECK(legs[0].planned_shares == Shares::of(89));
        CHECK(legs[1].planned_shares == Shares{});
        legs = etf::plan_basket_buy(money("1000"), specs, rate, money("0.01"), true);
        CHECK(legs[1].planned_shares == Shares::of(1));
        Money total;
        for (const auto& l : legs) total = total + l.est_cost_usd;
        CHECK(total <= money("1000"));  // never overspends the batch
        CHECK(legs[0].target_weight_pct == ratio("90"));
        // rebalancing sell: dropped constituent first, never the whole position on a partial take-profit
        const std::vector<etf::SellHolding> h{{"OLD", Shares::of(10), Shares::of(10), px("10"), Ratio{}},
                                              {"BIG", Shares::of(50), Shares::of(50), px("10"), ratio("50")},
                                              {"SMALL", Shares::of(40), Shares::of(40), px("10"), ratio("50")}};
        const auto s = etf::allocate_rebalancing_sell(h, ratio("20"));
        Shares sold;
        for (const auto& [sym, q] : s) sold = sold + q;
        CHECK(sold == Shares::of(20));
        CHECK(s.front().first == "OLD");
        CHECK(s.front().second == Shares::of(10));
        const auto all = etf::allocate_rebalancing_sell(h, ratio("100"));
        CHECK(all.size() == 3);
        const std::vector<etf::SellHolding> two{{"A", Shares::of(1), Shares::of(1), px("10"), ratio("50")},
                                                {"B", Shares::of(1), Shares::of(1), px("10"), ratio("50")}};
        Shares part;
        for (const auto& [sym, q] : etf::allocate_rebalancing_sell(two, ratio("99"))) part = part + q;
        CHECK(part == Shares::of(1));  // a partial take-profit never closes the whole position
        CHECK(etf::round_up_budget(money("1000"), false) == money("1020"));
        CHECK(etf::round_up_budget(money("1000"), true) == money("1100"));
        CHECK(etf::isqrt64(0) == 0);
        CHECK(etf::isqrt64(99) == 9);
        CHECK(etf::isqrt64(100) == 10);
        CHECK(etf::isqrt64(1'000'000'000'000'000'000) == 1'000'000'000);
    }

    TEST_CASE("synthetic K-bars: NAV-scale fixed shares, forward fill, coverage, MAs, 52W, period stats") {
        Env e(core::BrokerType::Paper, ny("2026-12-07", 20), true);  // after hours: no live bar stitched
        etf::SyntheticInput in;
        in.specs = {{"AAA", ratio("50")}, {"BBB", ratio("50")}};
        in.bars["AAA"] = {bar("2026-11-30", "100", "102", "99", "100"), bar("2026-12-01", "100", "112", "100", "110"),
                          bar("2026-12-02", "110", "111", "104", "105"), bar("2026-12-03", "105", "106", "100", "102"),
                          bar("2026-12-04", "102", "121", "101", "120"), bar("2026-12-07", "120", "121", "117", "118")};
        in.bars["BBB"] = {bar("2026-11-30", "50", "51", "49", "50"), bar("2026-12-01", "50", "51", "49", "50"),
                          bar("2026-12-03", "50", "56", "50", "55"), bar("2026-12-04", "55", "56", "54", "55"),
                          bar("2026-12-07", "55", "56", "54", "55")};
        in.days = 30;
        in.base_prices = std::map<std::string, Px>{{"AAA", px("100")}, {"BBB", px("50")}};
        in.data_source = "yahoo";
        const auto r = etf::build_synthetic_kbars(*e.ctx, in);
        REQUIRE(r.bars.size() == 6);
        CHECK(r.uses_base_prices);
        CHECK(r.nav_anchored);
        CHECK(r.bars[0].close == px("100"));
        CHECK(r.bars[1].close == px("105"));  // 0.5 x 110 + 1 x 50
        CHECK(r.bars[2].close == px("102.5"));  // BBB forward-filled at 50
        CHECK(r.bars[2].volume >= 0);
        CHECK(r.bars[4].close == px("115"));
        CHECK(r.high_52w == px("116.5"));  // 0.5 x 121 + 1 x 56
        CHECK(r.period_return_pct == ratio("14"));  // 100 -> 114
        CHECK(r.max_drawdown_pct < Ratio{});
        REQUIRE(r.annualized_volatility_pct.has_value());
        CHECK(r.annualized_volatility_pct->is_positive());
        CHECK(r.ma5.size() == 2);
        CHECK(r.coverage_pct == ratio("100"));
        const auto j = r.to_json();
        CHECK(j["stats"]["bar_count"] == 6);
        // a missing constituent: normalized over the rest with a warning, never on the NAV scale
        in.bars.erase("BBB");
        const auto r2 = etf::build_synthetic_kbars(*e.ctx, in);
        CHECK(r2.missing == std::vector<std::string>{"BBB"});
        CHECK(r2.coverage_pct == ratio("50"));
        CHECK(r2.high_52w == Px{});
        CHECK_FALSE(r2.warnings.empty());
        in.bars.clear();
        CHECK(etf::build_synthetic_kbars(*e.ctx, in).data_source == "unavailable");
    }

    TEST_CASE("ETF grid bot: NAV trigger fires a basket through the gateway, atomic fill accounting, take-profit basket") {
        Env e(core::BrokerType::Paper, ny("2026-12-07", 11), true);
        const std::string id = make_etf(e);
        engine::CreateBotRequest req;
        req.custom_etf_id = id;
        req.budget_usd = money("20000");
        req.reference_high = px("100");
        const auto created = engine::create_bot(*e.ctx, *e.gw, req);
        const auto& bot0 = created.bot;
        CHECK(bot0.symbol == "AI-DUO");
        CHECK(bot0.custom_etf_id == std::optional<std::string>(id));
        REQUIRE(bot0.tranches.size() == 3);
        CHECK(bot0.tranches[0].etf_legs.size() == 2);
        for (const auto& t : bot0.tranches) {
            for (const auto& l : t.etf_legs) CHECK(l.planned_shares.is_positive());  // every batch buys >= 1 share of each
        }
        CHECK(bot0.tp_tiers.size() == 3);
        CHECK(bot0.tp_tiers[0].label.find("停利再平衡") != std::string::npos);
        // a budget too small for one share of each constituent per batch is refused with the minimum budget
        engine::CreateBotRequest tiny = req;
        tiny.budget_usd = money("300");
        CHECK_THROWS_AS(engine::create_bot(*e.ctx, *e.gw, tiny), engine::EngineError);

        const Money cash0 = e.ctx->pools().broker_cash_usd;
        auto evs = engine::evaluate_bot(*e.ctx, *e.gw, bot0.id);  // NAV 100 <= T1 line 100 -> basket
        CHECK(has_event(evs, "etf_bot_basket_sent"));
        auto bot = *e.ledger->get_bot(bot0.id);
        CHECK(bot.total_shares.is_positive());
        CHECK(bot.tranches[0].etf_basket_id.has_value());
        CHECK(bot.tranches[0].status == core::TrancheStatus::Filled);
        Money spent;
        for (const auto& o : e.ledger->list_orders(20)) {
            CHECK(o.etf_basket_id == bot.tranches[0].etf_basket_id);
            CHECK(o.status == core::OrderStatus::Filled);
            spent = spent + o.notional_usd + o.fee_usd;
        }
        CHECK(cash0 - e.ctx->pools().broker_cash_usd == spent);
        CHECK(bot.total_cost_basis == spent);
        CHECK(bot.avg_cost.is_positive());
        CHECK(e.ledger->get_custom_etf(id)->constituents[0].shares == Shares{});  // bot shares never mix with the ETF's own
        // fills must run inside a transaction
        storage::OrderRecord o = e.ledger->list_orders(1).front();
        CHECK_THROWS_AS(etf::apply_custom_etf_fill(*e.ctx, o, engine::FillDelta{Shares::of(1), px("1"), std::nullopt, std::nullopt, true}, e.settings), std::logic_error);
        // +20 % on the whole basket: TP1 (18 %) sells the over-weight constituents first
        e.md->set_override("NVDA", px("120"));
        e.md->set_override("AVGO", px("240"));
        evs = engine::evaluate_bot(*e.ctx, *e.gw, bot0.id);
        CHECK(has_event(evs, "etf_bot_basket_sent"));
        bot = *e.ledger->get_bot(bot0.id);
        CHECK(bot.tp_tiers[0].etf_basket_id.has_value());
        CHECK(bot.realized_profit_usd.is_positive());
        CHECK(bot.skimmed_profit_usd.is_positive());
        CHECK(bot.total_shares.is_positive());
        CHECK(e.ctx->pools().skimmed_cash_pool_usd == bot.skimmed_profit_usd);
        CHECK(e.ledger->list_ledger(10).size() >= 1);
        // the ETF itself cannot be deleted while a running bot uses it
        CHECK_THROWS_AS(etf::delete_custom_etf(*e.ctx, id, true), engine::EngineError);
        CHECK(wording_violations(event_texts(e.events), core::Market::US).empty());
    }

    TEST_CASE("ETF bot off-hours: the basket is queued (one row per constituent) and sent at the open") {
        Env e(core::BrokerType::Paper, ny("2026-12-07", 20), true);
        e.settings.enforce_rth_in_paper = true;
        const std::string id = make_etf(e);
        engine::CreateBotRequest req;
        req.custom_etf_id = id;
        req.budget_usd = money("20000");
        req.reference_high = px("100");
        const auto bot0 = engine::create_bot(*e.ctx, *e.gw, req).bot;
        const auto evs = engine::evaluate_bot(*e.ctx, *e.gw, bot0.id);
        CHECK(has_event(evs, "etf_bot_basket_queued"));
        CHECK(e.ledger->list_orders(10).empty());
        std::int64_t queued = 0;
        for (const auto& c : e.ledger->list_compensation_orders(std::string("queued"))) {
            CHECK(c.custom_etf_id == std::optional<std::string>(id));
            CHECK(c.source == storage::CompSource::Bot);
            ++queued;
        }
        CHECK(queued == 2);
        e.clock.set_utc_ms(ny("2026-12-08", 10, 30));
        engine::process_compensation_queue(*e.ctx, *e.gw);
        CHECK(e.ledger->list_orders(10).size() == 2);
        const auto bot = *e.ledger->get_bot(bot0.id);
        CHECK(bot.total_shares.is_positive());
        CHECK(bot.tranches[0].status == core::TrancheStatus::Filled);
    }
}
