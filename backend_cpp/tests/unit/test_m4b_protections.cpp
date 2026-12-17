// M4-B Taiwan first-principles protections: same-day sell lock (T+0) + broker yd cross-check + pure odd-lot truncation
// guard, disposition stocks (exit-only, reserve_stock before a sell, auto-resume), the typhoon / unexpected closure
// guard (healthy broker + explicit "no trade" probe, reservations rolled, reversible undo) and the corporate-action
// guard (13:35 close capture, TWSE TWT48U + TPEx schedules: cash-dividend scale / unknown buy-only / rights pause).
#include "m4b_support.hpp"

#include "engine/bot_eval_sell.hpp"
#include "engine/bot_evaluate.hpp"
#include "engine/bot_lifecycle.hpp"
#include "engine/corp_action_check.hpp"
#include "engine/disposition.hpp"
#include "engine/t1_lock.hpp"
#include "engine/typhoon.hpp"
#include "market/feeds/tpex_openapi.hpp"

using namespace m4b;
using core::Action;
using core::OrderStatus;

namespace {

void manual(Env& e, const char* sym, std::int64_t shares, const char* avg) {
    storage::ManualPosition p;
    p.symbol = sym;
    p.shares = Shares::of(shares);
    p.avg_cost = px(avg);
    p.total_cost_basis = core::notional(px(avg), Shares::of(shares));
    e.ledger->save_manual_position(p, e.ctx->now_iso());
}

broker::BrokerPosition pos(const char* sym, std::int64_t qty, std::optional<std::int64_t> yd) {
    broker::BrokerPosition p;
    p.symbol = sym;
    p.quantity = Shares::of(qty);
    if (yd) p.yd_quantity = Shares::of(*yd);
    return p;
}

engine::CreateBotRequest tw_req(const std::string& sym, const char* budget, const char* ref_high) {
    engine::CreateBotRequest r;
    r.symbol = sym;
    r.budget_usd = money(budget);
    r.reference_high = px(ref_high);
    r.buy_drops_pct = {Ratio::from_units(5), Ratio::from_units(10), Ratio::from_units(20)};
    return r;
}

}  // namespace

TEST_SUITE("m4b.protections") {
    TEST_CASE("T+0 lock + yd_quantity cross-check + pure odd-lot truncation guard") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
        e.set_cash(money("10000000"));
        e.mock->limits = {px("900"), px("1100")};
        set_quote(e, "2330", "1000");
        manual(e, "2330", 2000, "900");
        e.mock->results.push_back(m4a::filled_result("TW-F1", "2330", core::Action::Buy, core::Shares::of(1000), px("1000"), e.clock.now_utc_ms()));
        REQUIRE(submit(e, draft("2330", Action::Buy, 1000, "1000", storage::OrderKind::Lmt, storage::TifType::Rod)).kind ==
                engine::SubmitKind::Filled);
        auto lock = engine::manual_sell_lock(*e.ctx, "2330");
        CHECK(lock.held == Shares::of(3000));
        CHECK(lock.t0_locked == Shares::of(1000));  // bought today: never sold today
        CHECK(lock.sellable == Shares::of(2000));
        const std::string why = engine::sell_lock_reason(e.ctx->profile(), lock, Shares::of(2500));
        CHECK(why.find("今日買進 1,000 股") != std::string::npos);
        CHECK(why.find("08:30") != std::string::npos);
        CHECK(why.find("T+1") == std::string::npos);  // Phase 20: no US settlement wording on a TW account
        CHECK(engine::sell_waits_for_next_session(e.ctx->profile(), lock, Shares::of(2500)));
        // the broker's yd_quantity caps it further (yesterday's 1,500 shares minus today's sells)
        e.mock->positions = std::vector<broker::BrokerPosition>{pos("2330", 3000, 1500), pos("2454", 500, 0), pos("1101", 2000, 0)};
        e.ctx->yd() = {};
        lock = engine::manual_sell_lock(*e.ctx, "2330");
        CHECK(lock.broker_yd == std::optional<Shares>(Shares::of(1500)));
        CHECK(lock.sellable == Shares::of(1500));
        const auto blocked = submit(e, draft("2330", Action::Sell, 2000, "1000", storage::OrderKind::Lmt, storage::TifType::Rod));
        CHECK(blocked.block_code == engine::BlockCode::InsufficientShares);
        // pure odd-lot holding reported with yd = 0 and nothing bought today: Unit.Share truncation, never a lock
        manual(e, "2454", 500, "1200");
        const auto odd = engine::manual_sell_lock(*e.ctx, "2454");
        CHECK(odd.odd_lot_truncation);
        CHECK(odd.sellable == Shares::of(500));
        // ... but yd = 0 on whole lots is a real lock
        manual(e, "1101", 2000, "30");
        CHECK(engine::manual_sell_lock(*e.ctx, "1101").sellable == Shares{});
    }

    TEST_CASE("disposition stock: exit-only switch (working buys pulled), reserve_stock before sells, auto-resume") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
        e.set_cash(money("10000000"));
        e.mock->limits = {px("900"), px("1100")};
        set_quote(e, "2330", "1000");
        const auto bot = engine::create_bot(*e.ctx, *e.gw, tw_req("2330", "3000000", "1100")).bot;
        engine::evaluate_bot(*e.ctx, *e.gw, bot.id);  // T1 rests at 950
        const auto placed = e.mock->placed.size();
        REQUIRE(placed >= 1);
        broker::DispositionInfo info;
        info.level = 1;
        info.match_interval_min = 5;
        info.prepay_ratio = Ratio::from_units(1);
        e.mock->dispositions["2330"] = info;
        auto evs = engine::sync_disposition_holds(*e.ctx);
        CHECK(has_event(evs, "disposition_buy_hold"));
        CHECK(e.ledger->get_bot(bot.id)->disposition_buy_hold);
        CHECK(e.mock->cancel_calls == static_cast<std::int64_t>(placed));  // every working bot BUY pulled
        engine::evaluate_bot(*e.ctx, *e.gw, bot.id);
        CHECK(e.mock->placed.size() == placed);  // no new buy while held
        CHECK(engine::exit_reprice_cooldown_ms(*e.ctx, "2330") == 300'000);  // the matching interval paces exit chases
        // sells reserve exactly the missing shares first
        CHECK(engine::ensure_disposition_sell_reserve(*e.ctx, "2330", Shares::of(500)).ok);
        CHECK(engine::ensure_disposition_sell_reserve(*e.ctx, "2330", Shares::of(300)).reserved_now == Shares{});
        CHECK(engine::ensure_disposition_sell_reserve(*e.ctx, "2330", Shares::of(800)).reserved_now == Shares::of(300));
        REQUIRE(e.mock->reserves.size() == 2);
        CHECK(e.mock->reserves[0] == std::make_pair(std::string("2330"), std::int64_t{500}));
        CHECK(engine::load_disp_reserved(*e.ctx)["2330"] == Shares::of(800));
        // a failed reservation never sends the sell (and backs the exit off as disposition_prepay_required)
        const auto holder = holding_bot(e, "2317", 1000, "100", "110");
        e.mock->dispositions["2317"] = info;
        e.mock->reserve_result = {false, "券商圈券額度不足"};
        engine::SellExec sx;
        sx.tier_index = 3;
        sx.quantity = Shares::of(1000);
        sx.limit = px("100");
        const auto before = e.mock->placed.size();
        const auto run = engine::execute_sell_all_legs(*e.ctx, *e.gw, holder.id, sx);
        CHECK(run.event == "disposition_reserve_failed");
        CHECK(e.mock->placed.size() == before);
        CHECK(e.ledger->get_bot(holder.id)->sell_reject_backoff_until.has_value());
        // disposition ended: the hold clears by itself
        e.mock->dispositions.erase("2330");
        evs = engine::sync_disposition_holds(*e.ctx);
        CHECK(has_event(evs, "disposition_buy_resumed"));
        CHECK_FALSE(e.ledger->get_bot(bot.id)->disposition_buy_hold);
        CHECK(wording_violations(event_texts(e.events), core::Market::TW).empty());
    }

    TEST_CASE("typhoon guard: healthy broker + explicit no-trade probe closes the day; reversible undo on real trading") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 9, 10), false);
        engine::install_typhoon_guard(*e.ctx);
        auto sess = e.ctx->session();
        CHECK_FALSE(sess.can_execute_rth_now);  // the open is not confirmed yet: nothing executes
        CHECK(sess.label_zh.find("颱風") != std::string::npos);
        storage::QueuedCompensationOrder c;
        c.id = "comp-typh";
        c.symbol = "2330";
        c.leg_type = storage::LegType::Spot;
        c.quantity = Shares::of(1000);
        c.original_trigger_price = px("950");
        c.target_et_date = std::string("2026-12-08");
        c.created_at = e.ctx->now_iso();
        e.ledger->save_compensation_order(c, e.ctx->now_iso());
        storage::OrderRecord o;
        o.id = "ord-0830";
        o.broker_order_id = "B-0830";
        o.leg_type = storage::LegType::Spot;
        o.symbol = "2330";
        o.order_type = storage::OrderKind::Lmt;
        o.tif = storage::TifType::Rod;
        o.quantity = Shares::of(1000);
        o.limit_price = px("950");
        o.status = OrderStatus::Submitted;
        o.submitted_et_date = "2026-12-08";
        o.created_at = core::format_iso_utc(tpe("2026-12-08", 8, 31));
        e.ledger->save_order(o);
        // 1) a disconnected broker never closes a real trading day
        e.mock->healthy = false;
        e.mock->probe = false;
        CHECK(engine::update_tw_market_open_facts(*e.ctx).empty());
        CHECK_FALSE(engine::is_observed_closure(*e.ctx, *core::parse_iso_date("2026-12-08")));
        // 2) healthy but the probe cannot tell (no snapshot): still pending
        e.mock->healthy = true;
        e.mock->evidence = broker::MarketOpenEvidence{"2026-12-08", false, false};
        e.mock->probe = std::nullopt;
        CHECK(engine::update_tw_market_open_facts(*e.ctx).empty());
        CHECK(engine::closeout_paused_for(*e.ctx, *core::parse_iso_date("2026-12-08")));  // pending: no day expiry
        // 3) healthy + an explicit "no trade today" probe after 09:05 -> observed closure
        e.clock.advance_ms(61'000);
        e.mock->probe = false;
        auto evs = engine::update_tw_market_open_facts(*e.ctx);
        REQUIRE(has_event(evs, "market_closure_observed"));
        CHECK(engine::is_observed_closure(*e.ctx, *core::parse_iso_date("2026-12-08")));
        CHECK(e.cal.snapshot()->is_observed_closure(*core::parse_iso_date("2026-12-08")));  // shared calendar
        auto rolled = *e.ledger->get_compensation_order("comp-typh");
        CHECK(rolled.target_et_date == std::optional<std::string>("2026-12-09"));
        CHECK(rolled.scheduled_open_tw.find("休市順延") != std::string::npos);
        CHECK(e.ledger->get_order_by_id("ord-0830")->closure_cancel_date == std::optional<std::string>("2026-12-08"));
        CHECK(e.mock->cancel_calls == 1);
        CHECK(e.ledger->get_kv(engine::kObservedClosuresKv).value_or("").find("2026-12-08") != std::string::npos);
        CHECK(e.notified_type("market_closure_observed"));
        // 4) a real tick proves trading: the closure is reverted completely
        e.clock.advance_ms(61'000);
        e.mock->evidence = broker::MarketOpenEvidence{"2026-12-08", true, true};
        evs = engine::update_tw_market_open_facts(*e.ctx);
        REQUIRE(has_event(evs, "market_closure_recovered"));
        CHECK_FALSE(engine::is_observed_closure(*e.ctx, *core::parse_iso_date("2026-12-08")));
        CHECK_FALSE(e.cal.snapshot()->is_observed_closure(*core::parse_iso_date("2026-12-08")));
        rolled = *e.ledger->get_compensation_order("comp-typh");
        CHECK(rolled.target_et_date == std::optional<std::string>("2026-12-08"));
        CHECK(e.ctx->session().can_execute_rth_now);  // today's open confirmed
        CHECK_FALSE(engine::closeout_paused_for(*e.ctx, *core::parse_iso_date("2026-12-08")));
        CHECK(wording_violations(event_texts(e.events), core::Market::TW).empty());
    }

    TEST_CASE("corporate actions: 13:35 close capture, TWSE + TPEx schedules -> cash-dividend scale / rights pause / unknown buy-only") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-07", 13, 40), false);
        e.set_cash(money("10000000"));
        set_quote(e, "2330", "1010");
        set_quote(e, "2317", "100");
        set_quote(e, "2454", "1250");
        const auto cash_bot = engine::create_bot(*e.ctx, *e.gw, tw_req("2330", "3000000", "1100")).bot;
        const auto rights_bot = engine::create_bot(*e.ctx, *e.gw, tw_req("2317", "300000", "120")).bot;
        const auto unknown_bot = engine::create_bot(*e.ctx, *e.gw, tw_req("2454", "3000000", "1400")).bot;
        CHECK(cash_bot.tranches[0].trigger_price == px("959"));  // 1010 x 0.95 = 959.5 snapped down
        engine::record_tw_closes(*e.ctx, e.ctx->session());
        CHECK(engine::recorded_tw_close(*e.ctx, "2330", "2026-12-07") == std::optional<Px>(px("1010")));
        e.http.on("TWT48U_ALL", 200, R"([{"Date":"1151208","Code":"2330","Exdividend":"息"}])");
        e.http.on("tpex_exright_prepost", 200, R"([{"ExRrightsExDividendDate":"1151208","SecuritiesCompanyCode":"2317","ExRrightsExDividend":"權"}])");
        e.ctx->runtime().ex_rights_fetcher = [&e] { return feeds::fetch_tw_ex_rights_schedule(e.http); };
        e.clock.set_utc_ms(tpe("2026-12-08", 8, 30));
        e.mock->refs["2330"] = px("1000");  // pure cash dividend 10
        e.mock->refs["2317"] = px("90");    // ex-rights
        e.mock->refs["2454"] = px("1200");  // not announced anywhere
        const auto evs = engine::check_tw_corporate_actions(*e.ctx);
        CHECK(evs.size() == 3);
        const auto cb = *e.ledger->get_bot(cash_bot.id);
        CHECK(cb.tranches[0].trigger_price == px("949"));  // 959 x 1000 / 1010 = 949.50 snapped down
        CHECK(cb.reference_high < cash_bot.reference_high);
        CHECK_FALSE(cb.is_paused);
        CHECK_FALSE(cb.buy_paused);
        const auto rb = *e.ledger->get_bot(rights_bot.id);
        CHECK(rb.is_paused);
        CHECK(rb.pause_reason == std::optional<std::string>("corporate_action"));
        const auto ub = *e.ledger->get_bot(unknown_bot.id);
        CHECK(ub.buy_paused);  // exits keep protecting the position
        CHECK_FALSE(ub.is_paused);
        CHECK(ub.buy_pause_reason == std::optional<std::string>("corporate_action"));
        CHECK(has_event(evs, "ex_dividend_adjusted"));
        CHECK(has_event(evs, "corporate_action_paused"));
        CHECK(has_event(evs, "corporate_action_buy_paused"));
        CHECK(e.http.count("TWT48U_ALL") == 1);
        CHECK(e.http.count("tpex_exright_prepost") == 1);
        CHECK(engine::check_tw_corporate_actions(*e.ctx).empty());  // once per symbol per day
        // first principles on top of the schedule
        CHECK(engine::effective_corporate_action_kind(core::CorpActionKind::CashDividend, px("101"), px("100")) == core::CorpActionKind::Rights);
        CHECK(engine::effective_corporate_action_kind(core::CorpActionKind::Unknown, px("79"), px("100")) == core::CorpActionKind::Rights);
        CHECK(engine::effective_corporate_action_kind(core::CorpActionKind::Unknown, px("95"), px("100")) == core::CorpActionKind::Unknown);
        CHECK(wording_violations(event_texts(e.events), core::Market::TW).empty());
    }
}
