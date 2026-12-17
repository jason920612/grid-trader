// Targeted Bank-Grade Audit (2026-12-15) Regression Suite:
// Covers P1-01..P1-05, D01-P2-01/02, D02-P2-01/02, D02-P3-01, D11-P2-02/03, D11-P3-01, D12-P2-01.
#include "m4b_support.hpp"

#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"
#include "core/text.hpp"
#include "engine/bot_evaluate.hpp"
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"
#include "engine/classic_grid.hpp"
#include "engine/comp_exec.hpp"
#include "engine/etf/etf_bot_plan.hpp"
#include "engine/etf/etf_bot_triggers.hpp"
#include "engine/etf/etf_crud.hpp"
#include "engine/fills.hpp"
#include "engine/order_guards.hpp"
#include "engine/reconcile.hpp"
#include "engine/settlement_fallback.hpp"
#include "engine/spot_orders.hpp"
#include "engine/us_settlement.hpp"
#include "notify/format.hpp"

#include <doctest/doctest.h>

using namespace gt;
using core::Action;
using core::BrokerType;
using core::Money;
using core::OrderStatus;
using core::Px;
using core::Ratio;
using core::Shares;
using m4a::money;
using m4a::ny;
using m4a::px;
using m4a::ratio;
using m4a::tpe;
using m4b::live_quote;

namespace {

broker::FeedJson parse_j(const char* s) { return broker::FeedJson::parse(s); }

void put_quote(m4a::Env& e, const feeds::Quote& q) {
    const std::lock_guard<std::mutex> lock(e.mock->mu);
    e.mock->full_quotes[q.symbol] = q;
}

storage::OrderRecord make_fill_row(BrokerType bt, const std::string& id, Action act, const std::string& sym,
                                   std::int64_t qty, const char* price, const char* gross, const char* fee,
                                   const std::string& sess_date, const std::string& created_iso) {
    storage::OrderRecord o;
    o.id = id;
    o.broker_order_id = "BRK-" + id;
    o.broker_type = bt;
    o.symbol = sym;
    o.action = act;
    o.order_type = storage::OrderKind::Lmt;
    o.tif = core::market_of(bt) == core::Market::TW ? storage::TifType::Rod : storage::TifType::Day;
    o.quantity = Shares::of(qty);
    o.filled_quantity = Shares::of(qty);
    o.limit_price = px(price);
    o.fill_price = px(price);
    o.notional_usd = money(gross);
    o.fee_usd = money(fee);
    o.status = OrderStatus::Filled;
    o.submitted_et_date = sess_date;
    o.effective_et_date = sess_date;
    o.created_at = created_iso;
    o.updated_at = created_iso;
    return o;
}

feeds::Quote thin_us_quote(const std::string& sym, const char* price, std::int64_t ts_utc_ms) {
    feeds::Quote q = live_quote(sym, price, core::Market::US, true, ts_utc_ms);
    q.source = feeds::QuoteSource::ShioajiUs;
    q.is_stale = true;  // >60s since last print (thin ETF), but live stream channel is healthy
    q.origin = feeds::QuoteOrigin::StreamTick;
    return q;
}

}  // namespace

TEST_CASE("P1-01 & D01-P2-01/02: US IntlSettlement excludes expired/posted T=0 receivables, keeps unkeyed rows, refuses raw balance fallback") {
    // D01-P2-02: parse_us_balance without buying_power/available_balance MUST fail closed (never fall back to "balance").
    {
        const auto no_bp = parse_j(R"({"balance":"15000.00"})");
        CHECK_FALSE(broker::parse_us_balance(no_bp, parse_j("[]"), "", ny("2026-12-15", 10, 0)).has_value());
    }

    // P1-01 wire filter: parse_us_balance drops < today_ny expired settlement rows when now_utc_ms is passed.
    {
        const auto bal_j = parse_j(R"({"currency":"USD","buying_power":"15000.00","balance":"15000.00"})");
        const auto rows_j = parse_j(R"([
            {"settlement_date":"2026-12-14","net_amount":"5000.00","currency":"USD"},
            {"settlement_date":"2026-12-16","net_amount":"1200.00","currency":"USD"}
        ])");
        const auto parsed = broker::parse_us_balance(bal_j, rows_j, "", ny("2026-12-15", 10, 0));
        REQUIRE(parsed.has_value());
        CHECK(parsed->settlement_verified);
        CHECK(parsed->pending_receivable == money("1200.00"));
        CHECK(parsed->settlement_rows.size() == 1);
        CHECK(parsed->settlement_rows.front().date == "2026-12-16");
    }

    // P1-01 post-RTH open (10:00 NY): today_ny +$5,000 sell row already posted in raw_tot=$15,000 -> NEVER double-counted!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        e.settings.strict_live_balance_check = true;
        e.settings.auto_sync_broker_cash = true;
        e.set_cash(money("15000.00"));
        e.mock->live_balance_check = true;

        broker::BrokerAccountBalance bal;
        bal.currency = "USD";
        bal.total_cash = money("15000.00");
        bal.available_cash = money("15000.00");
        bal.pending_receivable = money("5000.00");
        bal.pending_settlement = money("5000.00");
        bal.settlement_verified = true;
        bal.buy_settlements_prefunded = true;
        bal.settlement_rows = {broker::BrokerSettlement{"2026-12-15", money("5000.00"), std::nullopt, "USD"}};
        e.mock->balance = bal;

        const auto rep = engine::build_cash_report(*e.ctx, e.settings, 0, 0);
        CHECK(rep.status == "matched");
        CHECK(e.ctx->pools().broker_cash_usd == money("15000.00"));  // NEVER minted to $20,000!

        // Real -$5,000 external withdrawal on the same day MUST be detected (NEVER masked by stale today_ny receivable!)
        bal.total_cash = money("10000.00");
        bal.available_cash = money("10000.00");
        e.mock->balance = bal;
        engine::invalidate_live_balance_cache(*e.ctx);
        const auto gate = engine::evaluate_buy_cash_gate(*e.ctx, money("100.00"));
        CHECK_FALSE(gate.allowed);
        CHECK(gate.block_code == engine::BlockCode::CashMismatch);
    }

    // P1-01 pre-open (08:30 NY): today_ny +$5,000 sell credited ONLY when BP headroom proves unposted, zeroed when posted!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 8, 30), false);
        e.set_cash(money("15000.00"));
        e.mock->live_balance_check = true;

        // Case A: bank raw_tot still $10,000 (not yet credited), buying_power already $15,000 -> unposted_t0_recv = $5,000
        broker::BrokerAccountBalance bal_unposted;
        bal_unposted.currency = "USD";
        bal_unposted.total_cash = money("10000.00");
        bal_unposted.available_cash = money("15000.00");
        bal_unposted.pending_receivable = money("5000.00");
        bal_unposted.settlement_verified = true;
        bal_unposted.buy_settlements_prefunded = true;
        bal_unposted.settlement_rows = {broker::BrokerSettlement{"2026-12-15", money("5000.00"), std::nullopt, "USD"}};
        const auto pf_u = engine::prefunded_settlement_inputs(*e.ctx, bal_unposted);
        const auto pn_u = engine::compute_prefunded_balance_net(
            money("10000.00"), money("15000.00"), Money{}, pf_u.payable, pf_u.receivable, Money{},
            pf_u.recent_buy_fills, Money{}, Money{}, pf_u.t0_receivable);
        CHECK(pn_u.settled_total == money("15000.00"));
        CHECK(pn_u.effective_receivable == money("5000.00"));

        // Case B: bank raw_tot already credited ($15,000), buying_power $15,000 -> unposted_t0_recv = $0 (no double-count!)
        const auto pn_p = engine::compute_prefunded_balance_net(
            money("15000.00"), money("15000.00"), Money{}, pf_u.payable, pf_u.receivable, Money{},
            pf_u.recent_buy_fills, Money{}, Money{}, pf_u.t0_receivable);
        CHECK(pn_p.settled_total == money("15000.00"));
        CHECK(pn_p.effective_receivable == Money{});
    }

    // D01-P2-01: mixed keyed + unkeyed settlement rows MUST preserve unkeyed payables and receivables.
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 8, 30), false);
        broker::BrokerAccountBalance bal;
        bal.currency = "USD";
        bal.total_cash = money("20000.00");
        bal.available_cash = money("18000.00");
        bal.settlement_verified = true;
        bal.buy_settlements_prefunded = true;
        bal.settlement_rows = {
            broker::BrokerSettlement{"2026-12-16", money("-1500.00"), std::nullopt, "USD"},
            broker::BrokerSettlement{"", money("-500.00"), std::nullopt, "USD"},
            broker::BrokerSettlement{"2026-12-16", money("1000.00"), std::nullopt, "USD"},
            broker::BrokerSettlement{"", money("300.00"), std::nullopt, "USD"},
        };
        const auto buy_s = engine::us_buy_settlement(*e.ctx, bal);
        CHECK(buy_s.effective_payable == money("2000.00"));
        const auto sell_s = engine::us_sell_settlement(*e.ctx, bal);
        CHECK(sell_s.effective_receivable == money("1000.00"));
        CHECK(sell_s.t0_broker_receivable == money("300.00"));
    }
}

TEST_CASE("P1-02: overnight Expired DAY BUY earmark isolated in BOTH verified & 502 fallback modes without double-deduction or masked hold") {
    // Monday Dec 14 expired DAY BUY ($2,952.00 + 0.15% max fee = $2,956.43) still echoed Submitted by SinoPac
    // at Tuesday Dec 15 08:30 NY (pre-open), while Monday's filled BUY ($4,838.77) was ALREADY debited from raw_tot!
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 8, 30), false);
    e.settings.strict_live_balance_check = true;
    e.settings.auto_sync_broker_cash = false;
    e.set_cash(money("22937.67"));
    e.mock->live_balance_check = true;

    e.ledger->save_order(make_fill_row(BrokerType::ShioajiLive, "ord-mon-fill", Action::Buy, "SPCX", 100,
                                       "48.35", "4835.00", "3.77", "2026-12-14", "2026-12-14T15:00:00Z"));
    broker::BrokerPosition bp;
    bp.symbol = "SPCX";
    bp.quantity = Shares::of(100);
    bp.avg_price = px("48.35");
    bp.last_price = px("48.35");
    e.mock->positions = {bp};
    storage::ManualPosition mp;
    mp.symbol = "SPCX";
    mp.shares = Shares::of(100);
    mp.avg_cost = px("48.35");
    mp.total_cost_basis = money("4838.77");
    e.ledger->save_manual_position(mp, e.ctx->now_iso());

    // Local Expired DAY BUY from Monday Dec 14
    storage::OrderRecord exp_ord;
    exp_ord.id = "ord-mon-exp";
    exp_ord.broker_order_id = "BRK-EXP-1";
    exp_ord.broker_type = BrokerType::ShioajiLive;
    exp_ord.symbol = "SPCX";
    exp_ord.action = Action::Buy;
    exp_ord.order_type = storage::OrderKind::Lmt;
    exp_ord.tif = storage::TifType::Day;
    exp_ord.quantity = Shares::of(60);
    exp_ord.filled_quantity = Shares::of(0);
    exp_ord.limit_price = px("49.20");  // 60 * 49.20 = $2,952.00; * 1.0015 = $2,956.43
    exp_ord.status = OrderStatus::Expired;
    exp_ord.submitted_et_date = "2026-12-14";
    exp_ord.effective_et_date = "2026-12-14";
    exp_ord.created_at = "2026-12-14T16:00:00Z";
    exp_ord.updated_at = "2026-12-14T21:10:00Z";
    e.ledger->save_order(exp_ord);

    broker::BrokerTradeStatus echo;
    echo.broker_order_id = "BRK-EXP-1";
    echo.symbol = "SPCX";
    echo.action = Action::Buy;
    echo.has_action = true;
    echo.status = broker::TradeStatus::Submitted;
    echo.order_qty = Shares::of(60);
    echo.filled_qty = Shares::of(0);
    echo.limit_price = px("49.20");
    echo.order_datetime_ms = ny("2026-12-14", 11, 0);
    e.mock->all_trades = {echo};

    // 1) Verified settlements mode: raw_tot already debited $4,838.77 (= $22,937.67), raw_avail earmarks $2,956.43 (= $19,981.24),
    //    and settlements() still lists today_ny -$4,838.77!
    broker::BrokerAccountBalance bal_v;
    bal_v.currency = "USD";
    bal_v.total_cash = money("22937.67");
    bal_v.available_cash = money("19981.24");
    bal_v.pending_payable = money("4838.77");
    bal_v.pending_settlement = money("-4838.77");
    bal_v.settlement_verified = true;
    bal_v.buy_settlements_prefunded = true;
    bal_v.settlement_rows = {broker::BrokerSettlement{"2026-12-15", money("-4838.77"), std::nullopt, "USD"}};
    e.mock->balance = bal_v;

    const auto rep_v = engine::build_cash_report(*e.ctx, e.settings, 0, 0);
    CHECK(rep_v.status == "matched");  // ZERO false -$2,956.43 CashMismatch or double-deduction!
    CHECK(rep_v.adjusted_diff == Money{});
    const auto g_v = engine::evaluate_buy_cash_gate(*e.ctx, money("100.00"));
    CHECK(g_v.allowed);

    // 2) 502 fallback mode: same balance with settlement_verified=false -> fallback allowed & exact matched!
    broker::BrokerAccountBalance bal_fb = bal_v;
    bal_fb.settlement_verified = false;
    bal_fb.settlement_rows.clear();
    bal_fb.pending_payable = Money{};
    bal_fb.pending_settlement = Money{};
    bal_fb.settlement_error = "ServerError: code: 502, detail: GTRA";
    e.mock->balance = bal_fb;
    engine::invalidate_live_balance_cache(*e.ctx);

    const auto rep_fb = engine::build_cash_report(*e.ctx, e.settings, 0, 0);
    CHECK(rep_fb.status == "matched");
    CHECK(rep_fb.json.value("settlement_fallback", false));

    // 3) Negative check: an EXTRA unexplained $3,000 buying_power hold on top of stale_bp MUST STILL be caught (no double-counting)!
    bal_fb.available_cash = money("16981.24");  // $2,956.43 stale + $3,000 unexplained hold
    e.mock->balance = bal_fb;
    engine::invalidate_live_balance_cache(*e.ctx);
    const auto rep_hold = engine::build_cash_report(*e.ctx, e.settings, 0, 0);
    CHECK(rep_hold.status == "unverified");  // unexplained $3,000 hold blocks fallback (fails closed!)
    CHECK(rep_hold.json["message"].get<std::string>().find("未明購買力圈存") != std::string::npos);
    CHECK_FALSE(engine::evaluate_buy_cash_gate(*e.ctx, money("100.00")).allowed);
}

TEST_CASE("P1-03: US ClassicGrid does NOT cancel resting Submitted BUY orders on >60s no-trade (thin RTH ETF) while blocking trailing_up") {
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
    e.settings.strict_live_balance_check = false;
    e.set_cash(money("20000.00"));

    // Create ClassicGrid on healthy fresh quote first
    const std::int64_t t0 = e.clock.now_utc_ms();
    put_quote(e, live_quote("PAVE", "50.00", core::Market::US, true, t0));
    engine::ClassicGridParams gp;
    gp.symbol = "PAVE";
    gp.lower_price = px("40.00");
    gp.upper_price = px("60.00");
    gp.grid_count = 4;
    gp.budget_usd = money("5000.00");
    gp.initial_buy_enabled = true;
    gp.trailing_up_enabled = true;
    gp.idempotency_key = "cg-p103-1";
    const auto created = engine::create_classic_grid_bot(*e.ctx, *e.gw, gp);
    const std::string bot_id = created["bot"]["id"].get<std::string>();

    // Ensure bot holds shares and has at least one resting Submitted BUY order
    auto bot = e.ledger->get_bot(bot_id);
    REQUIRE(bot.has_value());
    bot->total_shares = Shares::of(20);
    bot->avg_cost = px("50.00");
    bot->total_cost_basis = money("1000.00");
    e.ledger->save_bot(*bot, e.ctx->now_iso());
    const auto open_before = e.ledger->list_open_orders();
    std::size_t resting_buys_before = 0;
    for (const auto& o : open_before) {
        if (o.action == Action::Buy && o.status == OrderStatus::Submitted) ++resting_buys_before;
    }
    REQUIRE(resting_buys_before > 0);

    // Advance 90s with NO new print (is_stale=true, live channel healthy, price jumps above upper to test trailing_up block)
    e.clock.advance_ms(90'000);
    put_quote(e, thin_us_quote("PAVE", "62.00", t0));
    e.mock->cancel_calls = 0;
    (void)engine::evaluate_bot(*e.ctx, *e.gw, bot_id);

    // Resting BUY orders MUST NOT be cancelled merely due to >60s no-trade, AND trailing_up MUST stay frozen!
    CHECK(e.mock->cancel_calls == 0);
    const auto bot_after = e.ledger->get_bot(bot_id);
    REQUIRE(bot_after.has_value());
    CHECK(bot_after->classic_grid->upper_price == px("60.00"));
}

TEST_CASE("P1-04 & D12-P2-01: BestOpen sell reprice, comp_exec buy, and ETF bot buy/queue honor us_thin_rth_tradable while HWM keeps 60s guard") {
    // 1) P1-04: mkt_open_reprice Phase A (re-submitting cancelled BestOpen SELL) MUST proceed on >60s no-trade live BBO!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 5), false);
        e.settings.strict_live_balance_check = false;
        e.set_cash(money("10000.00"));
        storage::ManualPosition mp;
        mp.symbol = "ITA";
        mp.shares = Shares::of(10);
        mp.avg_cost = px("150.00");
        mp.total_cost_basis = money("1500.00");
        e.ledger->save_manual_position(mp, e.ctx->now_iso());

        storage::QueuedCompensationOrder cmp_sell;
        cmp_sell.id = "cmp-bo-sell-1";
        cmp_sell.source = storage::CompSource::Spot;
        cmp_sell.symbol = "ITA";
        cmp_sell.action = Action::Sell;
        cmp_sell.quantity = Shares::of(10);
        cmp_sell.cap_mode = storage::CapMode::BestOpen;
        cmp_sell.status = core::CompStatus::Executed;
        cmp_sell.created_at = e.ctx->now_iso();
        e.ledger->save_compensation_order(cmp_sell, e.ctx->now_iso());

        storage::OrderRecord cancelled_sell;
        cancelled_sell.id = "ord-bo-sell-1";
        cancelled_sell.broker_order_id = "BRK-BO-1";
        cancelled_sell.broker_type = BrokerType::ShioajiLive;
        cancelled_sell.symbol = "ITA";
        cancelled_sell.action = Action::Sell;
        cancelled_sell.order_type = storage::OrderKind::Lmt;
        cancelled_sell.tif = storage::TifType::Day;
        cancelled_sell.quantity = Shares::of(10);
        cancelled_sell.limit_price = px("149.50");
        cancelled_sell.status = OrderStatus::Cancelled;
        cancelled_sell.leg_type = storage::LegType::Spot;
        cancelled_sell.comp_id = cmp_sell.id;
        cancelled_sell.submitted_et_date = "2026-12-15";
        cancelled_sell.effective_et_date = "2026-12-15";
        cancelled_sell.mkt_reprice_requested = true;
        cancelled_sell.mkt_reprice_done = false;
        cancelled_sell.reprice_attempts = 0;
        cancelled_sell.mkt_reprice_anchor_price = px("150.00");
        cancelled_sell.created_at = e.ctx->now_iso();
        cancelled_sell.updated_at = e.ctx->now_iso();
        e.ledger->save_order(cancelled_sell);

        const std::int64_t q_ts = e.clock.now_utc_ms() - 120'000;
        e.mock->liveness_override = broker::QuoteLiveness{true, 1'000, true, "ok"};
        put_quote(e, thin_us_quote("ITA", "149.00", q_ts));
        e.mock->placed.clear();
        (void)engine::drive_open_mkt_reprices(*e.ctx, *e.gw);
        CHECK(e.mock->placed.size() == 1);
        if (!e.mock->placed.empty()) CHECK(e.mock->placed.front().action == Action::Sell);
    }

    // 2) P1-04: comp_exec executes queued US Spot BestOpen BUY on thin RTH live quote (>60s no-trade, <=15m)
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 5), false);
        e.settings.strict_live_balance_check = false;
        e.set_cash(money("10000.00"));
        const std::int64_t q_ts = e.clock.now_utc_ms() - 120'000;
        e.mock->liveness_override = broker::QuoteLiveness{true, 1'000, true, "ok"};
        put_quote(e, thin_us_quote("GRID", "120.00", q_ts));

        storage::QueuedCompensationOrder cmp;
        cmp.id = "cmp-bo-buy-1";
        cmp.source = storage::CompSource::Spot;
        cmp.symbol = "GRID";
        cmp.action = Action::Buy;
        cmp.quantity = Shares::of(5);
        cmp.cap_mode = storage::CapMode::BestOpen;
        cmp.status = core::CompStatus::Queued;
        cmp.target_et_date = "2026-12-15";
        cmp.created_at = e.ctx->now_iso();
        e.ledger->save_compensation_order(cmp, e.ctx->now_iso());

        e.mock->placed.clear();
        (void)engine::process_compensation_queue(*e.ctx, *e.gw, false);
        CHECK(e.mock->placed.size() == 1);
        if (!e.mock->placed.empty()) CHECK(e.mock->placed.front().action == Action::Buy);
    }

    // 3) D12-P2-01: etf::market_blocker allows thin US RTH buy when allow_thin_buy=true, while default (HWM) keeps 60s guard!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 10), false);
        const std::int64_t q_ts = e.clock.now_utc_ms() - 120'000;
        e.mock->liveness_override = broker::QuoteLiveness{true, 1'000, true, "ok"};
        put_quote(e, live_quote("PAVE", "50.00", core::Market::US, true, e.clock.now_utc_ms()));
        put_quote(e, live_quote("GRID", "120.00", core::Market::US, true, e.clock.now_utc_ms()));
        engine::etf::CreateEtfRequest cr;
        cr.name = "InfraETF";
        cr.ticker = "INFRA";
        cr.constituents = {{"PAVE", ratio("50"), "", ""}, {"GRID", ratio("50"), "", ""}};
        const auto made = engine::etf::create_custom_etf(*e.ctx, cr);
        const auto etf = e.ledger->get_custom_etf(made["id"].get<std::string>());
        REQUIRE(etf.has_value());

        put_quote(e, thin_us_quote("PAVE", "50.00", q_ts));
        put_quote(e, thin_us_quote("GRID", "120.00", q_ts));
        const auto m = engine::etf::snapshot_market(*e.ctx, *etf);
        CHECK(engine::etf::market_blocker(*e.ctx, m, false, false, true).empty());    // active buy/queue allowed
        CHECK_FALSE(engine::etf::market_blocker(*e.ctx, m, false, false, false).empty());  // HWM 60s guard preserved!
    }
}

TEST_CASE("D02-P2-01/02 & D02-P3-01: order_guards quote hygiene, spot oversell proportional split, and <$1 US 4dp tick rounding") {
    // D02-P3-01: <$1 US stock preserves $0.0001 tick precision in round_market_price (instead of rounding to 2dp!)
    {
        m4a::Env us(BrokerType::Paper, ny("2026-12-15", 10, 0), false);
        CHECK(engine::round_market_price(*us.ctx, px("0.4567"), "PENNY", core::Round::Floor, false, std::nullopt) == px("0.4567"));
        CHECK(engine::round_market_price(*us.ctx, px("0.4567"), "PENNY", core::Round::Ceil, false, std::nullopt) == px("0.4567"));
        CHECK(engine::round_market_price(*us.ctx, px("10.1234"), "AAPL", core::Round::Floor, false, std::nullopt) == px("10.12"));
        CHECK(engine::round_market_price(*us.ctx, px("10.1260"), "AAPL", core::Round::Ceil, false, std::nullopt) == px("10.13"));
    }

    // D02-P2-01: order_guards rejects ts_utc_ms <= 0, display_only, is_simtrade, and RTH Yahoo !rth_session_ready on MKT
    {
        m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-15", 10, 0), false);
        const auto s = e.settings;
        const auto sess = e.ctx->session(&s);
        engine::GuardRequest gr{"2330", Action::Buy, Shares::of(1000), storage::OrderKind::Mkt, storage::TifType::Ioc, Px{}, false};

        feeds::Quote bad_ts = live_quote("2330", "1000.00", core::Market::TW, true, -1);
        put_quote(e, bad_ts);
        CHECK_THROWS_AS(engine::check_order_guards(*e.ctx, gr, s, sess), engine::GateBlocked);

        feeds::Quote bad_sim = live_quote("2330", "1000.00", core::Market::TW, true, e.clock.now_utc_ms());
        bad_sim.is_simtrade = true;
        put_quote(e, bad_sim);
        CHECK_THROWS_AS(engine::check_order_guards(*e.ctx, gr, s, sess), engine::GateBlocked);

        feeds::Quote bad_disp = live_quote("2330", "1000.00", core::Market::TW, true, e.clock.now_utc_ms());
        bad_disp.display_only = true;
        put_quote(e, bad_disp);
        CHECK_THROWS_AS(engine::check_order_guards(*e.ctx, gr, s, sess), engine::GateBlocked);

        feeds::Quote bad_yahoo = live_quote("2330", "1000.00", core::Market::TW, false, e.clock.now_utc_ms());
        bad_yahoo.source = feeds::QuoteSource::Yahoo;
        bad_yahoo.rth_session_ready = false;
        put_quote(e, bad_yahoo);
        CHECK_THROWS_AS(engine::check_order_guards(*e.ctx, gr, s, sess), engine::GateBlocked);
    }

    // D02-P2-02: apply_spot_fill oversell splits proceeds proportionally, books CashflowEntry audit, emits sell_overfill_alert
    {
        m4a::Env e(BrokerType::Paper, ny("2026-12-15", 10, 0), false);
        e.set_cash(money("1000.00"));
        storage::ManualPosition mp;
        mp.symbol = "AAPL";
        mp.shares = Shares::of(5);
        mp.avg_cost = px("100.00");
        mp.total_cost_basis = money("500.00");
        e.ledger->save_manual_position(mp, e.ctx->now_iso());

        storage::OrderRecord ord;
        ord.id = "ord-spot-over";
        ord.broker_order_id = "BRK-OVER";
        ord.broker_type = BrokerType::Paper;
        ord.symbol = "AAPL";
        ord.action = Action::Sell;
        ord.order_type = storage::OrderKind::Lmt;
        ord.tif = storage::TifType::Day;
        ord.quantity = Shares::of(10);
        ord.limit_price = px("120.00");
        ord.status = OrderStatus::Submitted;
        ord.leg_type = storage::LegType::Spot;
        ord.created_at = e.ctx->now_iso();
        ord.updated_at = e.ctx->now_iso();
        e.ledger->save_order(ord);

        engine::FillResult fr;
        e.ledger->atomic([&] {
            fr = engine::apply_spot_fill(
                *e.ctx, ord, engine::FillDelta{Shares::of(10), px("120.00"), money("1200.00"), money("2.00"), true},
                e.settings);
        });
        CHECK_FALSE(e.ledger->get_manual_position("AAPL").has_value());
        bool has_overfill_alert = false;
        for (const auto& al : fr.alerts) {
            if (al.type == "sell_overfill_alert") has_overfill_alert = true;
        }
        CHECK(has_overfill_alert);
        // Only the 5 held shares realize PnL: (600 - 1) - 500 = $99.00, NEVER $698.00!
        CHECK(e.ledger->total_manual_realized_pnl() == money("99.00"));
        const auto cfs = e.ledger->list_ledger(50);
        bool has_audit_cf = false;
        for (const auto& cf : cfs) {
            if (cf.tier_label.find("超額賣出補帳") != std::string::npos) has_audit_cf = true;
        }
        CHECK(has_audit_cf);
    }
}

TEST_CASE("P1-05 & D11-P2-02/03 & D11-P3-01: atomic TW T=0 confirm in deficit ack/apply sync, 90s open post_snap auto-clear, and clean Chinese UX") {
    // 1) P1-05: acknowledge_cash_deficit with confirm_tw_t0_settled=true atomically confirms T=0 and aligns deficit!
    {
        m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-15", 9, 30), false);
        e.set_cash(money("50000.00"));
        e.mock->live_balance_check = true;
        e.ledger->save_order(make_fill_row(BrokerType::ShioajiTwLive, "ord-tw-t2", Action::Buy, "2330", 10,
                                           "1000.00", "10000.00", "20.00", "2026-12-11", "2026-12-11T02:00:00Z"));
        broker::BrokerAccountBalance bal;
        bal.currency = "TWD";
        bal.available_cash = money("40000.00");
        bal.total_cash = money("40000.00");
        bal.pending_payable = money("10020.00");
        bal.pending_settlement = money("-10020.00");
        bal.settlement_verified = true;
        bal.buy_settlements_prefunded = false;
        bal.settlement_rows = {broker::BrokerSettlement{"2026-12-15", money("-10020.00"), 0, "TWD"}};
        e.mock->balance = bal;

        // Without confirm_tw_t0_settled: blocked by T=0 unconfirmed guard
        CHECK_THROWS_AS(engine::acknowledge_cash_deficit(*e.ctx, "轉出資金", true, "idem-t0-1", false, nullptr, nullptr, false),
                        engine::EngineError);
        // With confirm_tw_t0_settled=true: atomically confirms T=0 and aligns down to NT$40,000!
        const auto res = engine::acknowledge_cash_deficit(*e.ctx, "轉出資金", true, "idem-t0-2", false, nullptr, nullptr, true);
        CHECK(res["ok"].get<bool>());
        CHECK(e.ctx->pools().broker_cash_usd == money("40000.00"));
    }

    // 2) D11-P2-02: open !closed_pending_drop post_snap stays <90s and auto-clears >=90s on healthy non-zero balance!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        storage::OrderRecord ord;
        ord.id = "ord-ps-90";
        ord.broker_order_id = "BRK-PS-90";
        ord.broker_type = BrokerType::ShioajiLive;
        ord.symbol = "SPCX";
        ord.action = Action::Buy;
        ord.order_type = storage::OrderKind::Lmt;
        ord.tif = storage::TifType::Day;
        ord.quantity = Shares::of(10);
        ord.limit_price = px("50.00");
        ord.status = OrderStatus::Submitted;
        ord.created_at = e.ctx->now_iso();
        ord.updated_at = e.ctx->now_iso();
        e.ledger->save_order(ord);

        e.ctx->balance().last_observed_avail = money("10000.00");
        e.ctx->balance().post_snap.emplace_back(
            ord.id, engine::PostSnapBuy{money("500.00"), money("501.00"), Shares::of(10), e.ctx->mono_ms(),
                                        money("10000.00"), false});
        broker::BrokerAccountBalance bal;
        bal.currency = "USD";
        bal.available_cash = money("12000.00");  // concurrent release raised avail so drop==0
        bal.total_cash = money("12000.00");
        bal.settlement_verified = true;
        bal.buy_settlements_prefunded = true;

        e.clock.advance_ms(40'000);
        engine::absorb_post_snap_from_balance(*e.ctx, bal);
        CHECK(e.ctx->balance().post_snap.size() == 1);  // still retained < 90s

        std::string ps_detail;
        CHECK(engine::has_blocking_post_snap(*e.ctx, false, {ord}, &ps_detail));
        CHECK(ps_detail.find("SPCX") != std::string::npos);
        CHECK(ps_detail.find("90") != std::string::npos);

        e.clock.advance_ms(55'000);  // total 95s >= 90s
        engine::absorb_post_snap_from_balance(*e.ctx, bal);
        CHECK(e.ctx->balance().post_snap.empty());  // safely auto-cleared!
    }

    // 3) D11-P2-03 & D11-P3-01: user_facing_broker_error, order_status_zh, and cash_mismatch Telegram alert guidance
    CHECK(core::text::order_status_zh("pending_submit") == "待確認送單");
    CHECK(core::text::order_status_zh("unknown") == "狀態不明");
    CHECK(core::text::order_status_zh("needs_review") == "待人工核對");
    const std::string friendly_502 = core::text::user_facing_broker_error(
        "ServerError: settlements: request #P2P/v:bcsolace01/PYAPI/1215 code: 502, detail: GTRA");
    CHECK(friendly_502.find("502") != std::string::npos);
    CHECK(friendly_502.find("P2P/v:") == std::string::npos);
    const std::string friendly_keys = core::text::user_facing_broker_error("第 1 筆交割列缺少有效金額欄位（keys=[trade_date]）");
    CHECK(friendly_keys.find("keys=[") == std::string::npos);

    const auto html = notify::format_event_telegram_html(engine::Json{
        {"event", "buy_blocked_insufficient_cash"},
        {"account_id", "shioaji_live"},
        {"symbol", "SPCX"},
        {"block_code", "cash_mismatch"},
        {"reason", "防違約安全閘門：短少 -$100.00"},
    });
    REQUIRE(html.has_value());
    CHECK(html->find("填寫原因並解除警示") != std::string::npos);
}

TEST_CASE("NEW-P1-01 & NEW-P1-02: trade-date future BUY + released expired echo never mints cash; pre-open T-1 sell + held expired BUY recovers exact total without minting when posted") {
    // 1) NEW-P1-01: Monday Dec 14 17:34 NY post-close — $4,003.20 BUY fill settling Tuesday Dec 15 (d > today_ny)
    //    coexists with released $2,956.43 expired DAY BUY echo in BOTH verified & 502-fallback modes.
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-14", 17, 34), false);
        e.settings.strict_live_balance_check = true;
        e.settings.auto_sync_broker_cash = true;
        e.set_cash(money("15996.80"));
        e.mock->live_balance_check = true;

        const auto fill_ord = make_fill_row(BrokerType::ShioajiLive, "ord-mon-t0-buy", Action::Buy, "SPCX", 80,
                                            "50.00", "4000.00", "3.20", "2026-12-14", "2026-12-14T15:00:00Z");
        e.ledger->save_order(fill_ord);
        storage::OrderFill of;
        of.id = "fill-mon-t0-buy";
        of.order_id = fill_ord.id;
        of.broker_order_id = fill_ord.broker_order_id;
        of.symbol = "SPCX";
        of.action = "BUY";
        of.delta_qty = Shares::of(80);
        of.cum_filled_qty = Shares::of(80);
        of.fill_price = px("50.00");
        of.notional_usd = money("4000.00");
        of.fee_usd = money("3.20");
        of.created_at = "2026-12-14T15:00:00Z";
        e.ledger->record_order_fill(of);
        broker::BrokerPosition bp;
        bp.symbol = "SPCX";
        bp.quantity = Shares::of(80);
        bp.avg_price = px("50.00");
        bp.last_price = px("50.00");
        e.mock->positions = {bp};
        storage::ManualPosition mp;
        mp.symbol = "SPCX";
        mp.shares = Shares::of(80);
        mp.avg_cost = px("50.00");
        mp.total_cost_basis = money("4003.20");
        e.ledger->save_manual_position(mp, e.ctx->now_iso());

        storage::OrderRecord exp_ord;
        exp_ord.id = "ord-mon-exp-rel";
        exp_ord.broker_order_id = "BRK-EXP-REL";
        exp_ord.broker_type = BrokerType::ShioajiLive;
        exp_ord.symbol = "SPCX";
        exp_ord.action = Action::Buy;
        exp_ord.order_type = storage::OrderKind::Lmt;
        exp_ord.tif = storage::TifType::Day;
        exp_ord.quantity = Shares::of(60);
        exp_ord.limit_price = px("49.20");
        exp_ord.status = OrderStatus::Expired;
        exp_ord.submitted_et_date = "2026-12-14";
        exp_ord.effective_et_date = "2026-12-14";
        exp_ord.created_at = "2026-12-14T16:00:00Z";
        exp_ord.updated_at = "2026-12-14T21:10:00Z";
        e.ledger->save_order(exp_ord);

        broker::BrokerTradeStatus echo;
        echo.broker_order_id = "BRK-EXP-REL";
        echo.symbol = "SPCX";
        echo.action = Action::Buy;
        echo.has_action = true;
        echo.status = broker::TradeStatus::Submitted;
        echo.order_qty = Shares::of(60);
        echo.limit_price = px("49.20");
        echo.order_datetime_ms = ny("2026-12-14", 11, 0);
        e.mock->all_trades = {echo};

        // Verified mode: raw_tot=$20,000, raw_avail=$15,994.00 ($4,000 * 1.0015 statutory BP earmark; expired echo
        // already released!) -> settled MUST be $15,996.80 (NEVER minted to $18,953.23)!
        broker::BrokerAccountBalance bal;
        bal.currency = "USD";
        bal.total_cash = money("20000.00");
        bal.available_cash = money("15994.00");
        bal.pending_payable = money("4003.20");
        bal.pending_settlement = money("-4003.20");
        bal.settlement_verified = true;
        bal.buy_settlements_prefunded = true;
        bal.settlement_rows = {broker::BrokerSettlement{"2026-12-15", money("-4003.20"), std::nullopt, "USD"}};
        e.mock->balance = bal;

        const auto rep_v = engine::build_cash_report(*e.ctx, e.settings, 0, 0);
        CHECK(rep_v.status == "matched");
        CHECK(e.ctx->pools().broker_cash_usd == money("15996.80"));  // NEVER minted to $18,953.23!

        // 502 fallback mode: same balance with settlement_verified=false -> settled MUST ALSO be $15,996.80!
        broker::BrokerAccountBalance bal_fb = bal;
        bal_fb.settlement_verified = false;
        bal_fb.settlement_rows.clear();
        bal_fb.pending_payable = Money{};
        bal_fb.pending_settlement = Money{};
        bal_fb.settlement_error = "ServerError: code: 502, detail: GTRA";
        e.mock->balance = bal_fb;
        engine::invalidate_live_balance_cache(*e.ctx);

        const auto rep_fb = engine::build_cash_report(*e.ctx, e.settings, 0, 0);
        CHECK(rep_fb.status == "matched");
        CHECK(e.ctx->pools().broker_cash_usd == money("15996.80"));
    }

    // 2) NEW-P1-02 + companion anti-minting guard: Tuesday Dec 15 00:05 NY pre-open — $5,000 today_ny SELL + $3,000 expired BUY
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 0, 5), false);
        e.settings.strict_live_balance_check = true;
        e.settings.auto_sync_broker_cash = true;
        e.set_cash(money("15000.00"));
        e.mock->live_balance_check = true;

        storage::OrderRecord exp_ord;
        exp_ord.id = "ord-mon-exp-3k";
        exp_ord.broker_order_id = "BRK-EXP-3K";
        exp_ord.broker_type = BrokerType::ShioajiLive;
        exp_ord.symbol = "SPCX";
        exp_ord.action = Action::Buy;
        exp_ord.order_type = storage::OrderKind::Lmt;
        exp_ord.tif = storage::TifType::Day;
        exp_ord.quantity = Shares::of(60);
        exp_ord.limit_price = px("50.00");  // $3,000 gross + 0.15% statutory fee = $3,004.50
        exp_ord.status = OrderStatus::Expired;
        exp_ord.submitted_et_date = "2026-12-14";
        exp_ord.effective_et_date = "2026-12-14";
        exp_ord.created_at = "2026-12-14T16:00:00Z";
        exp_ord.updated_at = "2026-12-14T21:10:00Z";
        e.ledger->save_order(exp_ord);

        broker::BrokerTradeStatus echo;
        echo.broker_order_id = "BRK-EXP-3K";
        echo.symbol = "SPCX";
        echo.action = Action::Buy;
        echo.has_action = true;
        echo.status = broker::TradeStatus::Submitted;
        echo.order_qty = Shares::of(60);
        echo.limit_price = px("50.00");
        echo.order_datetime_ms = ny("2026-12-14", 11, 0);
        e.mock->all_trades = {echo};

        // Case A (unposted T-1 sell + HELD expired BUY): raw_tot=$10,000, raw_avail=$11,995.50 -> settled=$15,000.00!
        broker::BrokerAccountBalance bal_unp;
        bal_unp.currency = "USD";
        bal_unp.total_cash = money("10000.00");
        bal_unp.available_cash = money("11995.50");
        bal_unp.pending_receivable = money("5000.00");
        bal_unp.pending_settlement = money("5000.00");
        bal_unp.settlement_verified = true;
        bal_unp.buy_settlements_prefunded = true;
        bal_unp.settlement_rows = {broker::BrokerSettlement{"2026-12-15", money("5000.00"), std::nullopt, "USD"}};
        e.mock->balance = bal_unp;

        const auto rep_unp = engine::build_cash_report(*e.ctx, e.settings, 0, 0);
        CHECK(rep_unp.status == "matched");
        CHECK(e.ctx->pools().broker_cash_usd == money("15000.00"));  // NEVER dropped to $11,995.50!

        // Case B (companion anti-minting: ALREADY-POSTED T-1 sell + RELEASED expired BUY): raw_tot=$15,000, raw_avail=$15,000 ->
        // base_bp_above_tot == $0 -> MUST NOT add +stale_bp -> settled=$15,000.00 (NEVER minted to $18,004.50)!
        broker::BrokerAccountBalance bal_posted = bal_unp;
        bal_posted.total_cash = money("15000.00");
        bal_posted.available_cash = money("15000.00");
        e.mock->balance = bal_posted;
        engine::invalidate_live_balance_cache(*e.ctx);

        const auto rep_post = engine::build_cash_report(*e.ctx, e.settings, 0, 0);
        CHECK(rep_post.status == "matched");
        CHECK(e.ctx->pools().broker_cash_usd == money("15000.00"));
    }
}
