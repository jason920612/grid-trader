// M4-C1 custom-ETF engine scenarios: theme catalogs + theme K-bars, CRUD with market isolation, NAV / rebase / drift,
// basket planning, basket trades through the REAL OrderGateway (kill switch, anti-default cash gate, paper fills,
// idempotent replay), off-hours queue + cancel + open execution, partial fills settled atomically, unknown-outcome
// basket abort, TW whole / odd-lot splitting and Phase 20 wording.
#include "m4b_support.hpp"

#include "engine/comp_exec.hpp"
#include "engine/etf/etf_comp.hpp"
#include "engine/etf/etf_crud.hpp"
#include "engine/etf/etf_kbars.hpp"
#include "engine/etf/etf_nav.hpp"
#include "engine/etf/etf_plan.hpp"
#include "engine/etf/etf_themes.hpp"
#include "engine/etf/etf_trade.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_updates.hpp"
#include "core/text.hpp"
#include "market/lot.hpp"

using namespace m4b;
namespace etf = gt::engine::etf;
using core::Action;
using engine::BlockCode;

namespace {

etf::ConstituentInput ci(const char* s, const char* w) { return {s, ratio(w), "", ""}; }

etf::CreateEtfRequest req(const char* ticker, std::vector<etf::ConstituentInput> cs, const char* key = "") {
    etf::CreateEtfRequest r;
    r.ticker = ticker;
    r.name = std::string(ticker) + " 測試籃子";
    r.constituents = std::move(cs);
    r.idempotency_key = key;
    return r;
}

template <class F>
std::string error_of(F&& f) {
    try {
        f();
    } catch (const std::exception& e) {
        return e.what();
    }
    return "<no error>";
}

bool has(const std::string& s, const char* needle) { return s.find(needle) != std::string::npos; }

std::string paper_etf(Env& e) {
    e.md->set_override("NVDA", px("100"));
    e.md->set_override("AVGO", px("200"));
    e.set_cash(money("100000"));
    return etf::create_custom_etf(*e.ctx, req("AI-DUO", {ci("NVDA", "50"), ci("AVGO", "50")}, "etf-create-0001"))["id"].get<std::string>();
}

etf::TradeRequest buy(const char* budget, const char* key = "") {
    etf::TradeRequest r;
    r.action = storage::EtfTradeAction::Buy;
    r.budget = money(budget);
    r.idempotency_key = key;
    return r;
}

etf::TradeRequest sell(const char* ratio_pct) {
    etf::TradeRequest r;
    r.action = storage::EtfTradeAction::Sell;
    r.sell_ratio_pct = ratio(ratio_pct);
    return r;
}

std::vector<std::string> texts(const Env& e) { return event_texts(e.events); }

}  // namespace

TEST_SUITE("m4c.etf") {
    TEST_CASE("theme catalogs: exact port, weights sum to 100, market-isolated listing, fallback quotes and theme K-bars") {
        REQUIRE(etf::us_themes().size() == 7);
        REQUIRE(etf::tw_themes().size() == 5);
        for (const auto* list : {&etf::us_themes(), &etf::tw_themes()}) {
            for (const auto& t : *list) {
                Ratio sum;
                for (const auto& c : t.constituents) sum = sum + c.target_weight_pct;
                CHECK(sum == Ratio::from_units(100));
            }
        }
        const auto* semi = etf::find_theme("tw_ai_semi");
        REQUIRE(semi != nullptr);
        CHECK(semi->market == core::Market::TW);
        CHECK(semi->suggested_ticker == "TWSEMI");
        CHECK(semi->constituents[3].target_weight_pct == ratio("12.5"));
        CHECK(semi->recommended_min_budget == money("50000"));
        CHECK(etf::find_theme("bipartisan_defense")->constituents[1].name_zh == "Lockheed Martin 洛克希德");
        CHECK(etf::find_theme("nope") == nullptr);
        CHECK(etf::fallback_quote(core::Market::TW, "2330")->price == px("1050"));
        CHECK(etf::fallback_quote(core::Market::US, "2330") == std::nullopt);
        CHECK(etf::us_fallback_quote("NVDA")->name_zh == "NVIDIA 輝達");
        CHECK(etf::us_fallback_quote("NEE")->high_52w == px("86.10"));
        const auto* us_ai = etf::find_theme("us_ai_infra_cashcow");
        REQUIRE(us_ai != nullptr);
        CHECK(us_ai->market == core::Market::US);
        CHECK(us_ai->suggested_ticker == "USAII");
        CHECK(us_ai->recommended_min_budget == money("2000"));
        CHECK(us_ai->constituents.size() == 7);
        CHECK(etf::us_fallback_quote("KLAC")->price == px("140.18"));
        const auto* tw_ai = etf::find_theme("tw_ai_infra_cashcow");
        REQUIRE(tw_ai != nullptr);
        CHECK(tw_ai->market == core::Market::TW);
        CHECK(tw_ai->suggested_ticker == "TWAII");
        CHECK(tw_ai->recommended_min_budget == money("55000"));
        CHECK(tw_ai->constituents.size() == 7);
        CHECK(etf::fallback_quote(core::Market::TW, "2059")->price == px("6455"));

        Env us(core::BrokerType::Paper, ny("2026-12-07", 11), true);
        const auto j = etf::themes_json(*us.ctx);
        REQUIRE(j.size() == 7);
        CHECK(j[0]["id"] == "bipartisan_chips");
        CHECK(j[0]["currency"] == "USD");
        CHECK(j[0]["constituents"].size() == 5);
        CHECK(j[6]["id"] == "us_ai_infra_cashcow");
        CHECK(j[6]["constituents"].size() == 7);
        Env tw(core::BrokerType::PaperTw, tpe("2026-12-07", 10), true);
        const auto t = etf::themes_json(*tw.ctx);
        REQUIRE(t.size() == 5);  // Phase 20: a TW account only lists TW baskets
        CHECK(t[4]["id"] == "tw_ai_infra_cashcow");
        CHECK(t[4]["constituents"].size() == 7);
        for (const auto& th : t) {
            CHECK(th["currency"] == "TWD");
            for (const auto& c : th["constituents"]) CHECK(core::text::all_ascii_digits(c["symbol"].get<std::string>()));
        }
        // synthetic theme K-bars (paper, zero network): deterministic bars, MAs and period stats
        const auto k = etf::get_theme_kbars(*us.ctx, "bipartisan_chips", 30);
        REQUIRE(k.has_value());
        CHECK((*k)["data_source"] == "simulated");
        CHECK((*k)["bars"].size() == 30);
        CHECK((*k)["stats"].is_object());
        CHECK((*k)["ma20"].size() == 30);
        CHECK((*k)["included_symbols"].size() == 5);
        CHECK_FALSE(etf::get_theme_kbars(*us.ctx, "nope", 30).has_value());
    }

    TEST_CASE("CRUD: validation, strict market isolation, ticker rules, idempotent create, list") {
        Env e(core::BrokerType::Paper, ny("2026-12-07", 11), true);
        const std::string id = paper_etf(e);
        CHECK(id.rfind("etf-ai-duo-", 0) == 0);
        const auto again = etf::create_custom_etf(*e.ctx, req("AI-DUO", {ci("NVDA", "50"), ci("AVGO", "50")}, "etf-create-0001"));
        CHECK(again["id"] == id);  // idempotent replay
        CHECK(e.ledger->list_custom_etfs().size() == 1);
        const auto created = e.ledger->get_custom_etf(id);
        REQUIRE(created.has_value());
        CHECK(created->base_prices.at("NVDA") == px("100"));
        CHECK(created->base_prices_sources.at("AVGO") == "override");
        CHECK(created->base_nav == px("100"));
        CHECK(created->constituents[0].name_zh == "NVIDIA 輝達");  // fallback name
        CHECK(created->broker_mode == core::BrokerType::Paper);

        CHECK_FALSE(has(error_of([&] { etf::create_custom_etf(*e.ctx, req("TW-MIX", {ci("NVDA", "50"), ci("2330", "50")})); }), "<no error>"));
        CHECK(has(error_of([&] { etf::create_custom_etf(*e.ctx, req("BAD", {ci("NVDA", "50"), ci("AVGO", "40")})); }), "權重總和必須為 100%（目前為 90.00%）"));
        CHECK(has(error_of([&] { etf::create_custom_etf(*e.ctx, req("BAD", {ci("NVDA", "50"), ci("NVDA", "50")})); }), "重複"));
        CHECK(has(error_of([&] { etf::create_custom_etf(*e.ctx, req("BAD", {ci("NVDA", "100")})); }), "2 至 12 檔"));
        CHECK(has(error_of([&] { etf::create_custom_etf(*e.ctx, req("NVDA", {ci("NVDA", "50"), ci("AVGO", "50")})); }), "不可與成分股代號相同"));
        CHECK(has(error_of([&] { etf::create_custom_etf(*e.ctx, req("SMH", {ci("NVDA", "50"), ci("AVGO", "50")})); }), "系統內建市場標的"));
        CHECK(has(error_of([&] { etf::create_custom_etf(*e.ctx, req("AI-DUO", {ci("NVDA", "50"), ci("AVGO", "50")})); }), "已存在代號"));
        CHECK(has(error_of([&] { etf::create_custom_etf(*e.ctx, req("X", {ci("NVDA", "50"), ci("AVGO", "50")}, "bad|key")); }), "X-Idempotency-Key"));
        CHECK(etf::list_custom_etfs(*e.ctx).size() == 1);

        // a TW account accepts only TW codes and refuses numeric listed-stock tickers
        Env tw(core::BrokerType::PaperTw, tpe("2026-12-07", 10), true);
        tw.md->set_override("2330", px("1000"));
        tw.md->set_override("2454", px("1300"));
        CHECK_FALSE(has(error_of([&] { etf::create_custom_etf(*tw.ctx, req("TW-US", {ci("2330", "50"), ci("AAPL", "50")})); }), "<no error>"));
        CHECK(has(error_of([&] { etf::create_custom_etf(*tw.ctx, req("1234", {ci("2330", "50"), ci("2454", "50")})); }), "純數字上市櫃個股代號"));
        const auto twj = etf::create_custom_etf(*tw.ctx, req("TW-AI", {ci("2330", "60"), ci("2454", "40")}));
        CHECK(twj["ticker"] == "TW-AI");
        CHECK(wording_violations(texts(tw), core::Market::TW).empty());
    }

    TEST_CASE("NAV: chain-linked fixed point, missing-quote hold, unanchored neutral weight, rebase keeps history, drift") {
        Env e(core::BrokerType::Paper, ny("2026-12-07", 11), true);
        const std::string id = paper_etf(e);
        e.md->set_override("NVDA", px("110"));
        auto etf_row = *e.ledger->get_custom_etf(id);
        auto quotes = etf::fetch_quotes(*e.ctx, {"NVDA", "AVGO"});
        auto nav = etf::evaluate_virtual_nav(*e.ctx, etf_row, quotes);
        CHECK_FALSE(nav.held);
        CHECK(nav.nav == px("105"));  // 100 x (0.5 x 1.10 + 0.5 x 1.00)
        CHECK(nav.return_pct == px("5"));
        // a missing quote holds the stored base NAV (never a guessed jump)
        etf::QuoteMap partial{{"NVDA", quotes.at("NVDA")}};
        nav = etf::evaluate_virtual_nav(*e.ctx, etf_row, partial);
        CHECK(nav.held);
        CHECK(nav.nav == px("100"));
        CHECK(nav.missing == std::vector<std::string>{"AVGO"});
        // an unanchored constituent counts as a neutral 1.0x at its full weight and keeps the NAV unverified
        auto unanchored = etf_row;
        unanchored.base_prices.erase("AVGO");
        nav = etf::evaluate_virtual_nav(*e.ctx, unanchored, quotes);
        CHECK(nav.held);
        CHECK(nav.nav == px("105"));
        // enriched view: NAV verified, no holdings -> zero drift
        auto j = etf::enrich_custom_etf(*e.ctx, etf_row, &quotes);
        CHECK(j["virtual_nav"] == engine::px_json(px("105")));
        CHECK(j["nav_verified"] == true);
        CHECK(j["constituents"][0]["drift_pct"] == engine::px_json(Px{}));
        // rebase on a weight change: base NAV carries the current NAV, new base prices = today's quotes
        etf::UpdateEtfRequest up;
        up.constituents = std::vector<etf::ConstituentInput>{ci("NVDA", "60"), ci("AVGO", "40")};
        const auto u = etf::update_custom_etf(*e.ctx, id, up);
        REQUIRE(u.has_value());
        etf_row = *e.ledger->get_custom_etf(id);
        CHECK(etf_row.base_nav == px("105"));
        CHECK(etf_row.base_prices.at("NVDA") == px("110"));
        CHECK(etf::evaluate_virtual_nav(*e.ctx, etf_row, etf::fetch_quotes(*e.ctx, {"NVDA", "AVGO"})).nav == px("105"));
        e.md->set_override("AVGO", px("220"));  // +10 % on a 40 % weight -> +4 %
        CHECK(etf::evaluate_virtual_nav(*e.ctx, etf_row, etf::fetch_quotes(*e.ctx, {"NVDA", "AVGO"})).nav == px("109.2"));
        CHECK_FALSE(etf::update_custom_etf(*e.ctx, "etf-missing", up).has_value());
    }

    TEST_CASE("plan + trade through OrderGateway: kill switch, anti-default cash gate, paper fills, sell, replay, delete guard") {
        Env e(core::BrokerType::Paper, ny("2026-12-07", 11), true);
        const std::string id = paper_etf(e);
        const auto pv = etf::preview_custom_etf_trade(*e.ctx, id, buy("10000"));
        CHECK(pv["executable_legs_count"] == 2);
        CHECK(pv["sufficient_funds"] == true);
        CHECK(pv["legs"][0]["planned_shares"].get<std::int64_t>() == 49);   // 5000 / (100.35 x 1.0008)
        CHECK(pv["legs"][1]["planned_shares"].get<std::int64_t>() == 24);   // 5000 / (200.70 x 1.0008)
        CHECK(e.ledger->list_orders(10).empty());                            // a preview never sends
        CHECK(has(error_of([&] { etf::preview_custom_etf_trade(*e.ctx, id, etf::TradeRequest{}); }), "投入金額"));

        engine::engage_kill_switch(*e.ctx, "測試急停");
        CHECK_THROWS_AS(etf::trade_custom_etf(*e.ctx, *e.gw, id, buy("10000")), engine::GateBlocked);
        CHECK(e.ledger->list_orders(10).empty());
        engine::unlock_kill_switch(*e.ctx);

        e.set_cash(money("500"));
        CHECK(has(error_of([&] { etf::trade_custom_etf(*e.ctx, *e.gw, id, buy("10000")); }), "不足"));
        CHECK(e.ledger->list_orders(10).empty());  // the cash gate refused before any pre-write

        e.set_cash(money("100000"));
        const Money cash0 = e.ctx->pools().broker_cash_usd;
        const auto t = etf::trade_custom_etf(*e.ctx, *e.gw, id, buy("10000", "etf-buy-0001"));
        CHECK(t["filled_count"] == 2);
        CHECK(t["unknown"] == false);
        CHECK(e.notified_type("custom_etf_traded"));
        auto row = *e.ledger->get_custom_etf(id);
        CHECK(row.constituents[0].shares == Shares::of(49));
        CHECK(row.constituents[1].shares == Shares::of(24));
        Money spent;
        for (const auto& o : e.ledger->list_orders(10)) {
            CHECK(o.leg_type == storage::LegType::CustomEtf);
            CHECK(o.bot_id == std::optional<std::string>(id));
            CHECK(o.status == core::OrderStatus::Filled);
            spent = spent + o.notional_usd + o.fee_usd;
        }
        CHECK(cash0 - e.ctx->pools().broker_cash_usd == spent);  // cash conservation
        CHECK(row.constituents[0].total_cost_basis + row.constituents[1].total_cost_basis == spent);
        // idempotent replay: rebuilt from the live orders, nothing re-sent
        const auto rep = etf::trade_custom_etf(*e.ctx, *e.gw, id, buy("10000", "etf-buy-0001"));
        CHECK(rep["idempotent_replay"] == true);
        CHECK(rep["filled_count"] == 2);
        CHECK(e.ledger->list_orders(10).size() == 2);
        CHECK(has(error_of([&] { etf::trade_custom_etf(*e.ctx, *e.gw, id, buy("10", "bad|key")); }), "'|'"));
        // drift appears once the basket is held
        const auto enr = etf::enrich_custom_etf(*e.ctx, row);
        CHECK(enr["total_shares"] == 73);
        CHECK(enr["max_abs_drift_pct"].is_number());
        // removing a held constituent is refused
        etf::UpdateEtfRequest up;
        up.constituents = std::vector<etf::ConstituentInput>{ci("NVDA", "50"), ci("AMD", "50")};
        CHECK(has(error_of([&] { etf::update_custom_etf(*e.ctx, id, up); }), "尚持有 24 股"));
        // SELL 50 %: realized PnL with the audit ledger
        e.md->set_override("NVDA", px("120"));
        const auto s = etf::trade_custom_etf(*e.ctx, *e.gw, id, sell("50"));
        CHECK(s["filled_count"] == 2);
        row = *e.ledger->get_custom_etf(id);
        CHECK(row.constituents[0].shares == Shares::of(25));  // 49 - round(24.5) = 49 - 24 (half-even)
        CHECK(row.realized_pnl_usd.is_positive());
        CHECK(e.ledger->list_ledger(10).size() == 2);
        // delete guard: held shares refuse, transfer moves them into manual positions with their cost basis
        CHECK(has(error_of([&] { etf::delete_custom_etf(*e.ctx, id, false); }), "尚持有成分股"));
        CHECK(etf::delete_custom_etf(*e.ctx, id, true));
        CHECK(e.ledger->get_manual_position("NVDA")->shares == Shares::of(25));
        CHECK(e.ledger->archived_custom_etf_realized_pnl() == row.realized_pnl_usd);
        CHECK(wording_violations(texts(e), core::Market::US).empty());
    }

    TEST_CASE("off-hours queue -> cancel -> open execution through the gateway -> partial fill settled atomically") {
        Env e(core::BrokerType::ShioajiSim, ny("2026-12-07", 20), false);  // after the US close
        set_quote(e, "NVDA", "100");
        set_quote(e, "AVGO", "200");
        e.set_cash(money("100000"));
        const std::string id = etf::create_custom_etf(*e.ctx, req("AI-DUO", {ci("NVDA", "50"), ci("AVGO", "50")}))["id"].get<std::string>();
        auto q = etf::trade_custom_etf(*e.ctx, *e.gw, id, buy("10000"));
        CHECK(q["queued"] == true);
        CHECK(q["queued_count"] == 2);
        CHECK(e.mock->place_calls == 0);
        CHECK(etf::active_comps(*e.ctx, id).size() == 2);
        const auto c = etf::cancel_custom_etf_compensations(*e.ctx, id);
        CHECK(c["cancelled"] == 2);
        CHECK(etf::active_comps(*e.ctx, id).empty());
        CHECK_THROWS_AS(etf::cancel_custom_etf_compensations(*e.ctx, "etf-none"), engine::EngineError);
        q = etf::trade_custom_etf(*e.ctx, *e.gw, id, buy("10000"));
        REQUIRE(q["queued_count"] == 2);
        // next regular session: the queue flush runs the custom-ETF rows through the ETF engine
        e.clock.set_utc_ms(ny("2026-12-08", 10, 30));
        engine::process_compensation_queue(*e.ctx, *e.gw);
        CHECK(e.mock->place_calls == 2);
        const auto comps = e.ledger->list_compensation_orders();
        std::int64_t executed = 0;
        for (const auto& row : comps) executed += row.status == core::CompStatus::Executed ? 1 : 0;
        CHECK(executed == 2);
        const auto orders = e.ledger->list_open_orders();
        REQUIRE(orders.size() == 2);
        const auto& nv = orders[0].symbol == "NVDA" ? orders[0] : orders[1];
        CHECK(nv.comp_id.has_value());
        // a partial fill report: shares + cash land together; a duplicate report is a no-op
        broker::BrokerTradeStatus upd;
        upd.broker_order_id = nv.broker_order_id;
        upd.symbol = "NVDA";
        upd.action = Action::Buy;
        upd.has_action = true;
        upd.order_datetime_ms = e.clock.now_utc_ms();
        upd.status = broker::TradeStatus::PartiallyFilled;
        upd.order_qty = nv.quantity;
        upd.filled_qty = Shares::of(10);
        upd.avg_fill_price = px("100");
        const Money cash0 = e.ctx->pools().broker_cash_usd;
        const auto ev = engine::process_single_order_update(*e.ctx, upd);
        REQUIRE(ev.has_value());
        CHECK(ev->type == "order_partial_filled");
        CHECK(e.ledger->get_custom_etf(id)->constituents[0].shares == Shares::of(10));
        CHECK(cash0 - e.ctx->pools().broker_cash_usd == money("1000.80"));  // 1,000 + 0.80 commission (a US BUY pays no TAF)
        CHECK_FALSE(engine::process_single_order_update(*e.ctx, upd).has_value());
        CHECK(e.ledger->get_custom_etf(id)->constituents[0].shares == Shares::of(10));
        // an open ETF order blocks a rebalance and the removal of its constituent
        etf::TradeRequest reb;
        reb.action = storage::EtfTradeAction::Rebalance;
        CHECK(has(error_of([&] { etf::trade_custom_etf(*e.ctx, *e.gw, id, reb); }), "在途委託"));
        CHECK(wording_violations(texts(e), core::Market::US).empty());
    }

    TEST_CASE("live basket: an unknown outcome aborts the rest (never re-sent); a rejection does not") {
        Env e(core::BrokerType::ShioajiSim, ny("2026-12-07", 11), false);
        set_quote(e, "NVDA", "100");
        set_quote(e, "AVGO", "200");
        set_quote(e, "AMD", "50");
        e.set_cash(money("100000"));
        const std::string id =
            etf::create_custom_etf(*e.ctx, req("AI-TRIO", {ci("NVDA", "40"), ci("AVGO", "30"), ci("AMD", "30")}))["id"].get<std::string>();
        e.mock->results.push_back(result(broker::OrderOutcome::Unknown, "", "sidecar timeout", broker::BrokerErrorCode::OutcomeUnknown));
        const auto t = etf::trade_custom_etf(*e.ctx, *e.gw, id, buy("10000"));
        CHECK(e.mock->place_calls == 1);  // the 2nd / 3rd legs were never sent
        CHECK(t["unknown_count"] == 1);
        CHECK(t["skipped_count"] == 2);
        CHECK(t["aborted_reason"] == "unknown_order");
        CHECK(t["legs"][1]["status"] == "skipped_unknown_order");
        CHECK(has(t["message"].get<std::string>(), "切勿重複送單"));
        CHECK(e.notified_type("order_unknown"));
        // a fresh basket: one rejected leg, the others still go out
        const std::string id2 = etf::create_custom_etf(*e.ctx, req("AI-PAIR", {ci("NVDA", "50"), ci("AMD", "50")}))["id"].get<std::string>();
        e.mock->results.push_back(result(broker::OrderOutcome::Rejected, "", "order price rejected by exchange"));
        const auto t2 = etf::trade_custom_etf(*e.ctx, *e.gw, id2, buy("5000"));
        CHECK(t2["rejected_count"] == 1);
        CHECK(t2["submitted_count"] == 1);
        CHECK(wording_violations(texts(e), core::Market::US).empty());
    }

    TEST_CASE("TW basket: whole + odd-lot legs, NT$ wording only, T+0 lock on today's buys") {
        Env e(core::BrokerType::PaperTw, tpe("2026-12-07", 10), true);
        e.md->set_override("2330", px("1000"));
        e.md->set_override("2454", px("500"));
        e.set_cash(money("5000000"));
        const std::string id = etf::create_custom_etf(*e.ctx, req("TW-AI", {ci("2330", "50"), ci("2454", "50")}))["id"].get<std::string>();
        const auto t = etf::trade_custom_etf(*e.ctx, *e.gw, id, buy("3000000"));
        CHECK(t["filled_count"].get<std::int64_t>() >= 2);
        bool whole = false, odd = false;
        for (const auto& o : e.ledger->list_orders(20)) {
            CHECK(market::is_valid_tw_order_qty(o.quantity));
            whole = whole || o.quantity.count() % 1000 == 0;
            odd = odd || o.quantity.count() < 1000;
        }
        CHECK(whole);
        CHECK(odd);
        const auto row = *e.ledger->get_custom_etf(id);
        CHECK(row.constituents[1].shares.count() > 1000);
        // shares bought today are T+0 locked: nothing is sellable before the next trading day
        CHECK(etf::free_sell_shares(*e.ctx, row, "2330") == Shares{});
        CHECK(has(error_of([&] { etf::trade_custom_etf(*e.ctx, *e.gw, id, sell("100")); }), "08:30"));
        const auto pv = etf::preview_custom_etf_trade(*e.ctx, id, buy("100000"));
        for (const auto& w : pv["warnings"]) CHECK(wording_violations({w.get<std::string>()}, core::Market::TW).empty());
        CHECK(wording_violations(texts(e), core::Market::TW).empty());
    }
}
