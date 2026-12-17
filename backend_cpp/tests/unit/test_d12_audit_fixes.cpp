// D12 Dirty-API Distortion & Artificial-Constraint Audit Regression Suite (CRO-P1-01..05, CRO-P2-01..04).
#include "m4b_support.hpp"

#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"
#include "engine/bot_evaluate.hpp"
#include "engine/bot_lifecycle.hpp"
#include "engine/bot_rules.hpp"
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"
#include "engine/comp_exec.hpp"
#include "engine/etf/etf_bot_triggers.hpp"
#include "engine/etf/etf_plan.hpp"
#include "engine/etf/etf_trade.hpp"
#include "engine/order_guards.hpp"
#include "engine/position_protections.hpp"
#include "engine/previews.hpp"
#include "engine/reconcile.hpp"
#include "engine/settlement_fallback.hpp"
#include "engine/spot_orders.hpp"
#include "engine/t1_lock.hpp"
#include "engine/trailing_exit.hpp"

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
using m4b::set_quote;

namespace {

void add_fill(m4a::Env& e, const std::string& oid, Action act, const std::string& sym, std::int64_t qty,
              const char* fill_px, const char* gross, const char* fee, const std::string& sess_date,
              const std::string& created_iso) {
    storage::OrderRecord o;
    o.id = oid;
    o.broker_order_id = "b-" + oid;
    o.broker_type = e.settings.broker_type;
    o.symbol = sym;
    o.action = act;
    o.order_type = storage::OrderKind::Lmt;
    o.tif = core::market_of(e.settings.broker_type) == core::Market::TW ? storage::TifType::Rod : storage::TifType::Day;
    o.quantity = Shares::of(qty);
    o.filled_quantity = Shares::of(qty);
    o.limit_price = px(fill_px);
    o.fill_price = px(fill_px);
    o.notional_usd = money(gross);
    o.fee_usd = money(fee);
    o.status = OrderStatus::Filled;
    o.submitted_et_date = sess_date;
    o.effective_et_date = sess_date;
    o.created_at = created_iso;
    o.updated_at = created_iso;
    e.ctx->db().save_order(o);

    storage::OrderFill f;
    f.id = "fill-" + oid;
    f.order_id = oid;
    f.broker_order_id = o.broker_order_id;
    f.symbol = sym;
    f.action = act == Action::Buy ? "BUY" : "SELL";
    f.delta_qty = Shares::of(qty);
    f.cum_filled_qty = Shares::of(qty);
    f.fill_price = px(fill_px);
    f.notional_usd = money(gross);
    f.fee_usd = money(fee);
    f.created_at = created_iso;
    e.ctx->db().record_order_fill(f);
}

storage::EtfConstituent mk_leg(const std::string& sym, const std::string& zh, const char* w) {
    storage::EtfConstituent c;
    c.symbol = sym;
    c.name_zh = zh;
    c.role = "core";
    c.target_weight_pct = ratio(w);
    return c;
}

storage::CustomEtf make_tw_etf(m4a::Env& e) {
    storage::CustomEtf etf;
    etf.id = "etf-tw-1";
    etf.ticker = "TWAI";
    etf.name = "台股 AI 測試";
    etf.constituents = {mk_leg("2330", "台積電", "50"), mk_leg("0050", "台灣50", "50")};
    return e.ctx->db().save_custom_etf(etf, e.ctx->now_iso());
}

storage::CustomEtf make_us_etf(m4a::Env& e) {
    storage::CustomEtf etf;
    etf.id = "etf-us-1";
    etf.ticker = "USAI";
    etf.name = "美股測試";
    etf.constituents = {mk_leg("NVDA", "Nvidia", "95"), mk_leg("TINY", "ThinCo", "5")};
    return e.ctx->db().save_custom_etf(etf, e.ctx->now_iso());
}

TEST_CASE("CRO-P1-01: TW expired past row isolation, post-10:00 cold-start auto-confirm, manual confirm escape hatch, and T+1 watch persistence") {
    // 1) Post-10:00 cold start: bank already equals local_expected (already debited) while T=0 row lingers -> auto-confirms!
    {
        m4a::Env tw(BrokerType::ShioajiTwLive, tpe("2026-12-14", 10, 15), false);
        tw.settings.strict_live_balance_check = true;
        tw.settings.auto_sync_broker_cash = true;
        tw.mock->live_balance_check = true;
        tw.ctx->set_recovery_complete(true);
        // Thu Dec 10 BUY 25,964 -> settles Mon Dec 14; local already deducted -> 35,730. Bank ALREADY debited -> 45,730 - 10,000 = 35,730.
        add_fill(tw, "ord-dec10-buy", Action::Buy, "0050", 300, "86.50", "25950.00", "14.00", "2026-12-10",
                 "2026-12-10T01:30:00Z");
        tw.set_cash(money("35730.00"));
        const auto rows = broker::FeedJson::array({
            broker::FeedJson{{"date", "2026/12/14"}, {"amount", -25964}, {"T", 0}},
            broker::FeedJson{{"date", "2026/12/15"}, {"amount", -10000}, {"T", 1}},
        });
        auto bal = broker::parse_tw_balance(broker::FeedJson{{"acc_balance", 45730}}, rows, tw.ctx->now_ms());
        REQUIRE(bal.has_value());
        tw.mock->balance = *bal;
        const auto tw_p = engine::tw_combined_payable(*tw.ctx, *bal, bal->pending_payable);
        CHECK_FALSE(tw_p.t0_debit_unconfirmed);
        CHECK(tw_p.net_for_reconcile == money("-10000.00"));
        const auto next_w = tw.ctx->db().get_kv("tw_t1_next_settlement_watch");
        REQUIRE(next_w.has_value());
        CHECK(engine::Json::parse(*next_w)["date"] == "2026-12-15");
    }

    // 2) Ambiguous post-10:00 concurrent deposit + operator manual confirm escape hatch + T+1 watch still saved!
    {
        m4a::Env tw(BrokerType::ShioajiTwLive, tpe("2026-12-14", 11, 0), false);
        tw.settings.strict_live_balance_check = true;
        tw.mock->live_balance_check = true;
        tw.ctx->set_recovery_complete(true);
        add_fill(tw, "ord-dec10-ambig", Action::Buy, "0050", 300, "86.50", "25950.00", "14.00", "2026-12-10",
                 "2026-12-10T01:30:00Z");
        tw.set_cash(money("35730.00"));
        const auto rows = broker::FeedJson::array({
            broker::FeedJson{{"date", "2026/12/14"}, {"amount", -25964}, {"T", 0}},
            broker::FeedJson{{"date", "2026/12/15"}, {"amount", -5000}, {"T", 1}},
        });
        auto bal = broker::parse_tw_balance(broker::FeedJson{{"acc_balance", 90730}}, rows, tw.ctx->now_ms());
        REQUIRE(bal.has_value());
        tw.mock->balance = *bal;
        const auto rep = engine::build_cash_report(*tw.ctx, tw.settings, 0, 0);
        CHECK(rep.json.value("tw_t0_debit_unconfirmed", false));
        CHECK(rep.json.value("tw_t0_manual_confirm_recommended", false));
        CHECK(rep.json.value("tw_t0_pending_side", std::string()) == "pay");
        CHECK(rep.json.value("tw_t0_pending_amount_twd", 0.0) == doctest::Approx(25964.0));
        const auto next_w = tw.ctx->db().get_kv("tw_t1_next_settlement_watch");
        REQUIRE(next_w.has_value());
        CHECK(engine::Json::parse(*next_w)["date"] == "2026-12-15");
        try {
            (void)engine::sync_broker_balance_to_pools(*tw.ctx, false);
            FAIL("expected EngineError");
        } catch (const engine::EngineError& ex) {
            const std::string m = ex.what();
            CHECK(m.find("確認今日交割已完成並同步") != std::string::npos);
            CHECK(m.find("10:00") == std::string::npos);
        }
        const auto synced = engine::sync_broker_balance_to_pools(*tw.ctx, true);
        CHECK(synced["ok"].get<bool>());
        CHECK(tw.ctx->pools().broker_cash_usd == money("85730.00"));
        const auto rep2 = engine::build_cash_report(*tw.ctx, tw.settings, 0, 0);
        CHECK(rep2.status == "matched");
        CHECK_FALSE(rep2.json.value("tw_t0_debit_unconfirmed", false));
    }
}

TEST_CASE("CRO-P1-02: TW 08:30-09:00 pre-open allows LMT+ROD Spot & Custom ETF via contract reference even with stale Snapshot.ts") {
    m4a::Env tw(BrokerType::ShioajiTwLive, tpe("2026-12-14", 8, 40), false);
    tw.settings.strict_live_balance_check = false;
    tw.set_cash(money("500000.00"));
    tw.ctx->set_recovery_complete(true);

    auto q2330 = live_quote("2330", "1000", core::Market::TW, false, tpe("2026-12-11", 13, 30));
    q2330.is_stale = true;
    auto q0050 = live_quote("0050", "200", core::Market::TW, false, tpe("2026-12-11", 13, 30));
    q0050.is_stale = true;
    tw.mock->full_quotes["2330"] = q2330;
    tw.mock->full_quotes["0050"] = q0050;
    tw.mock->refs["2330"] = px("1000");
    tw.mock->refs["0050"] = px("200");
    tw.mock->limits = {px("900"), px("1100")};

    // 1) Manual Spot LMT + ROD BUY during 08:40 pre-open MUST submit live
    engine::ManualOrderRequest req;
    req.symbol = "2330";
    req.action = Action::Buy;
    req.order_type = storage::OrderKind::Lmt;
    req.tif = storage::TifType::Rod;
    req.quantity = Shares::of(100);
    req.limit_price = px("995");
    const auto res = engine::place_spot_order(*tw.ctx, *tw.gw, req);
    CHECK_FALSE(res.value("queued", false));
    CHECK(tw.mock->place_calls == 1);

    // 2) Manual Spot MKT during 08:40 pre-open MUST STILL queue for 09:00 open
    engine::ManualOrderRequest mkt_req = req;
    mkt_req.order_type = storage::OrderKind::Mkt;
    mkt_req.limit_price.reset();
    const auto mkt_res = engine::place_spot_order(*tw.ctx, *tw.gw, mkt_req);
    CHECK(mkt_res.value("queued", false));
    CHECK(tw.mock->place_calls == 1);

    // 3) Halted stock STILL fails closed!
    auto qhalt = q2330;
    qhalt.symbol = "2317";
    qhalt.is_halted = true;
    tw.mock->full_quotes["2317"] = qhalt;
    tw.mock->refs["2317"] = px("200");
    engine::ManualOrderRequest halt_req = req;
    halt_req.symbol = "2317";
    halt_req.limit_price = px("200");
    CHECK_THROWS_AS((void)engine::place_spot_order(*tw.ctx, *tw.gw, halt_req), engine::EngineError);

    // 4) Custom ETF basket preview & trade during 08:40 pre-open uses fresh contract reference!
    tw.mock->limits = {};
    const auto etf = make_tw_etf(tw);
    engine::etf::TradeRequest treq;
    treq.action = storage::EtfTradeAction::Buy;
    treq.budget = money("200000");
    treq.tif = storage::TifType::Rod;
    const auto prev = engine::etf::preview_custom_etf_trade(*tw.ctx, etf.id, treq);
    CHECK_FALSE(prev.value("has_untradable_quotes", true));
    const auto exec = engine::etf::trade_custom_etf(*tw.ctx, *tw.gw, etf.id, treq);
    CHECK(tw.mock->place_calls == 3);
}

TEST_CASE("CRO-P1-03: US thin-volume RTH quote (>60s, <=15m) with live broker liveness allows SL/exits/spot & unallocated ETF leg") {
    m4a::Env us(BrokerType::ShioajiLive, ny("2026-12-14", 11, 0), false);
    us.settings.strict_live_balance_check = false;
    us.set_cash(money("50000.00"));
    us.ctx->set_recovery_complete(true);

    auto q_thin = live_quote("SMH", "90.00", core::Market::US, true, ny("2026-12-14", 10, 57));
    q_thin.is_stale = true;
    us.mock->full_quotes["SMH"] = q_thin;
    us.mock->liveness_override = broker::QuoteLiveness{true, 1000, true, ""};
    const auto sess = us.ctx->session(&us.settings);

    // 1) us_exit_trigger_ok + us_thin_rth_tradable + check_order_guards accept <=15m thin RTH print with live broker liveness
    CHECK_FALSE(engine::us_rth_trigger_ok(*us.ctx, q_thin, sess));  // HWM / strict trigger stays strict
    CHECK(engine::us_exit_trigger_ok(*us.ctx, q_thin, sess));
    CHECK(engine::us_thin_rth_tradable(*us.ctx, q_thin, sess));
    engine::GuardRequest greq;
    greq.symbol = "SMH";
    greq.action = Action::Sell;
    greq.quantity = Shares::of(10);
    greq.order_type = storage::OrderKind::Mkt;
    greq.tif = storage::TifType::Day;
    CHECK_NOTHROW(engine::check_order_guards(*us.ctx, greq, us.settings, sess));

    // 2) Negative safety: dead liveness OR Yahoo fallback MUST STILL fail closed!
    us.mock->liveness_override = broker::QuoteLiveness{false, std::nullopt, false, ""};
    CHECK_FALSE(engine::us_exit_trigger_ok(*us.ctx, q_thin, sess));
    CHECK_FALSE(engine::us_thin_rth_tradable(*us.ctx, q_thin, sess));
    CHECK_THROWS_AS(engine::check_order_guards(*us.ctx, greq, us.settings, sess), engine::GateBlocked);

    us.mock->liveness_override = broker::QuoteLiveness{true, 1000, true, ""};
    auto q_yahoo = q_thin;
    q_yahoo.source = feeds::QuoteSource::Yahoo;
    CHECK_FALSE(engine::us_exit_trigger_ok(*us.ctx, q_yahoo, sess));

    // 3) Position protection SL fires cleanly on thin US RTH print!
    storage::ManualPosition mp;
    mp.symbol = "SMH";
    mp.shares = Shares::of(10);
    mp.avg_cost = px("100.00");
    mp.total_cost_basis = money("1000.00");
    us.ctx->db().save_manual_position(mp, us.ctx->now_iso());
    const engine::Json pbody = {
        {"allow_immediate_trigger", true},
        {"rules",
         engine::Json::array({engine::Json{{"kind", "stop_loss"},
                                           {"trigger_price", 92.0},
                                           {"qty_mode", "percent"},
                                           {"qty_pct", 100},
                                           {"exec_type", "protective_lmt"},
                                           {"slippage_pct", 0.5}}})},
    };
    (void)engine::save_position_protection_plan(*us.ctx, "SMH", pbody);
    (void)engine::evaluate_position_protections(*us.ctx, *us.gw);
    CHECK(us.mock->place_calls == 1);

    // 4) Custom ETF Buy succeeds when a 5% constituent has 0 planned shares & stale quote, while active leg is tradable!
    const auto etf = make_us_etf(us);
    set_quote(us, "NVDA", "100.00", true);
    auto q_tiny = live_quote("TINY", "500.00", core::Market::US, false, ny("2026-12-11", 16, 0));
    q_tiny.is_stale = true;
    us.mock->full_quotes["TINY"] = q_tiny;
    engine::etf::TradeRequest er;
    er.action = storage::EtfTradeAction::Buy;
    er.budget = money("500");
    er.tif = storage::TifType::Day;
    (void)engine::etf::trade_custom_etf(*us.ctx, *us.gw, etf.id, er);
    CHECK(us.mock->place_calls == 2);
}

TEST_CASE("CRO-P1-04: create_bot decouples DeepDip from 52W high and calls ensure_live_52w_reference for SwingHigh") {
    m4a::Env us(BrokerType::ShioajiLive, ny("2026-12-14", 11, 0), false);
    us.settings.strict_live_balance_check = false;
    us.set_cash(money("20000.00"));
    set_quote(us, "SMH", "100.00", true);
    us.mock->full_quotes["SMH"].high_52w = px("999.00");
    us.mock->full_quotes["SMH"].high_52w_is_live = false;

    engine::CreateBotRequest dd;
    dd.symbol = "SMH";
    dd.anchor_mode = storage::AnchorMode::DeepDip;
    dd.budget_usd = money("3000");
    dd.immediate_first_tranche = false;
    const auto dd_res = engine::create_bot(*us.ctx, *us.gw, dd);
    CHECK(dd_res.bot.reference_high == px("100.00"));
    CHECK(dd_res.bot.tranches[0].trigger_price == px("100.00"));

    engine::CreateBotRequest sw = dd;
    sw.anchor_mode = storage::AnchorMode::SwingHigh;
    try {
        (void)engine::create_bot(*us.ctx, *us.gw, sw);
        FAIL("expected EngineError");
    } catch (const engine::EngineError& ex) {
        const std::string m = ex.what();
        CHECK(m.find("52 週高點") != std::string::npos);
        CHECK(m.find("high_52w_is_live") == std::string::npos);
        CHECK(m.find("source=") == std::string::npos);
    }

    sw.reference_high = px("140.00");
    const auto sw_res = engine::create_bot(*us.ctx, *us.gw, sw);
    CHECK(sw_res.bot.reference_high == px("140.00"));
}

TEST_CASE("CRO-P1-05: US resting Submitted SELL always allows cash sync; mid-IPC fill aborts sync cleanly") {
    m4a::Env us(BrokerType::ShioajiLive, ny("2026-12-14", 11, 0), false);
    us.mock->live_balance_check = true;
    us.ctx->set_recovery_complete(true);
    us.set_cash(money("20000.00"));

    storage::OrderRecord sell;
    sell.id = "ord-us-tp1";
    sell.broker_order_id = "b-us-tp1";
    sell.broker_type = BrokerType::ShioajiLive;
    sell.symbol = "NVDA";
    sell.action = Action::Sell;
    sell.order_type = storage::OrderKind::Lmt;
    sell.tif = storage::TifType::Day;
    sell.quantity = Shares::of(10);
    sell.limit_price = px("150.00");
    sell.notional_usd = money("1500.00");
    sell.status = OrderStatus::Submitted;
    sell.created_at = us.ctx->now_iso();
    sell.updated_at = us.ctx->now_iso();
    us.ctx->db().save_order(sell);
    us.mock->set_status("b-us-tp1", broker::TradeStatus::Submitted, 10, 0, std::nullopt, "NVDA", Action::Sell);
    us.mock->all_trades = {us.mock->statuses["b-us-tp1"]};

    broker::BrokerAccountBalance bal;
    bal.currency = "USD";
    bal.settlement_verified = true;
    bal.buy_settlements_prefunded = true;
    bal.total_cash = money("25000.00");
    bal.available_cash = money("24000.00");
    bal.pending_payable = money("1000.00");
    us.mock->balance = bal;
    const auto res = engine::sync_broker_balance_to_pools(*us.ctx);
    CHECK(res["ok"].get<bool>());
    CHECK(us.ctx->pools().broker_cash_usd == money("24000.00"));

    storage::ManualPosition mp;
    mp.symbol = "NVDA";
    mp.shares = Shares::of(10);
    mp.avg_cost = px("120.00");
    mp.total_cost_basis = money("1200.00");
    us.ctx->db().save_manual_position(mp, us.ctx->now_iso());
    us.mock->on_balance_call = [&] {
        us.mock->set_status("b-us-tp1", broker::TradeStatus::Filled, 10, 10, px("150.00"), "NVDA", Action::Sell);
        us.mock->all_trades = {us.mock->statuses["b-us-tp1"]};
    };
    CHECK_THROWS_AS((void)engine::sync_broker_balance_to_pools(*us.ctx), engine::EngineError);
}

TEST_CASE("CRO-P2-01 & CRO-P2-03: TW clears synthetic post_snap immediately and scales hard_lock_tol with TW rebate headroom") {
    m4a::Env tw(BrokerType::ShioajiTwLive, tpe("2026-12-14", 10, 30), false);
    tw.settings.strict_live_balance_check = true;
    tw.settings.block_buy_on_cash_mismatch = true;
    tw.settings.cash_reconcile_tolerance_usd = money("1.00");
    tw.settings.tw_fee_discount = ratio("0.28");
    tw.mock->live_balance_check = true;
    tw.set_cash(money("50000.00"));

    tw.ctx->balance().post_snap.emplace_back(
        "fake-ord", engine::PostSnapBuy{money("5000"), money("5000"), Shares::of(50), tw.ctx->mono_ms(), money("50000"), false});
    auto bal = broker::parse_tw_balance(broker::FeedJson{{"acc_balance", 49700}}, broker::FeedJson::array(), tw.ctx->now_ms());
    REQUIRE(bal.has_value());
    engine::absorb_post_snap_from_balance(*tw.ctx, *bal);
    CHECK(tw.ctx->balance().post_snap.empty());

    tw.mock->balance = *bal;
    CHECK(engine::evaluate_buy_cash_gate(*tw.ctx, money("10000.00")).allowed);

    auto bal_def = broker::parse_tw_balance(broker::FeedJson{{"acc_balance", 45000}}, broker::FeedJson::array(), tw.ctx->now_ms());
    REQUIRE(bal_def.has_value());
    tw.mock->balance = *bal_def;
    engine::invalidate_live_balance_cache(*tw.ctx);
    const auto g_blk = engine::evaluate_buy_cash_gate(*tw.ctx, money("10000.00"));
    CHECK_FALSE(g_blk.allowed);
    CHECK(g_blk.block_code == engine::BlockCode::CashMismatch);
}

TEST_CASE("CRO-P2-02: TW odd-lot yd_quantity truncation recovers verified yesterday odd-lots without allowing external day-trade") {
    m4a::Env tw(BrokerType::ShioajiTwLive, tpe("2026-12-14", 10, 0), false);
    tw.ctx->set_recovery_complete(true);

    storage::ManualPosition mp;
    mp.symbol = "0050";
    mp.shares = Shares::of(400);
    mp.avg_cost = px("100.00");
    mp.total_cost_basis = money("40000.00");
    tw.ctx->db().save_manual_position(mp, tw.ctx->now_iso());
    add_fill(tw, "ord-today-100", Action::Buy, "0050", 100, "100.00", "10000.00", "14.00", "2026-12-14",
             "2026-12-14T01:10:00Z");
    broker::BrokerPosition bp;
    bp.symbol = "0050";
    bp.quantity = Shares::of(400);
    bp.yd_quantity = Shares::of(0);
    tw.mock->positions = std::vector<broker::BrokerPosition>{bp};
    CHECK(engine::manual_sell_lock(*tw.ctx, "0050").sellable == Shares::of(300));

    tw.ctx->db().delete_manual_position("0050");
    mp.symbol = "2330";
    mp.shares = Shares::of(1500);
    mp.avg_cost = px("1000.00");
    mp.total_cost_basis = money("1500000.00");
    tw.ctx->db().save_manual_position(mp, tw.ctx->now_iso());
    broker::BrokerPosition bp2;
    bp2.symbol = "2330";
    bp2.quantity = Shares::of(1500);
    bp2.yd_quantity = Shares::of(1000);
    tw.mock->positions = std::vector<broker::BrokerPosition>{bp, bp2};
    tw.ctx->yd().map.reset();
    CHECK(engine::manual_sell_lock(*tw.ctx, "2330").sellable == Shares::of(1500));

    mp.symbol = "2317";
    mp.shares = Shares::of(1000);
    mp.avg_cost = px("200.00");
    mp.total_cost_basis = money("200000.00");
    tw.ctx->db().save_manual_position(mp, tw.ctx->now_iso());
    broker::BrokerPosition bp3;
    bp3.symbol = "2317";
    bp3.quantity = Shares::of(1500);
    bp3.yd_quantity = Shares::of(1000);
    tw.mock->positions = std::vector<broker::BrokerPosition>{bp3};
    tw.ctx->yd().map.reset();
    CHECK(engine::manual_sell_lock(*tw.ctx, "2317").sellable == Shares::of(1000));
    CHECK_FALSE(engine::tw_verified_odd_lot_yd_override(*tw.ctx, "2317", Shares::of(1000)).has_value());
}

TEST_CASE("CRO-P2-04 / R20-13: TW odd and mixed lots use protective limits, closing auction blocks anchored MKT") {
    {
        m4a::Env tw(BrokerType::ShioajiTwLive, tpe("2026-12-14", 10, 0), false);
        tw.settings.strict_live_balance_check = false;
        tw.set_cash(money("2000000.00"));
        set_quote(tw, "0050", "100.00", true);
        tw.mock->limits = {px("90.00"), px("110.00")};

        engine::ManualOrderRequest odd;
        odd.symbol = "0050";
        odd.action = Action::Buy;
        odd.order_type = storage::OrderKind::Mkt;
        odd.tif = storage::TifType::Rod;
        odd.quantity = Shares::of(50);
        const auto r_odd = engine::place_spot_order(*tw.ctx, *tw.gw, odd);
        CHECK_FALSE(r_odd.value("queued", false));
        REQUIRE(tw.mock->placed.size() == 1);
        CHECK(tw.mock->placed[0].order_type == core::OrderType::Lmt);
        CHECK(tw.mock->placed[0].tif == broker::TifType::Rod);
        CHECK(tw.mock->placed[0].quantity == Shares::of(50));
        CHECK(tw.mock->placed[0].limit_or_zero() > px("100.00"));

        engine::ManualOrderRequest mixed = odd;
        mixed.quantity = Shares::of(1050);
        const auto r_mix = engine::place_spot_order(*tw.ctx, *tw.gw, mixed);
        CHECK_FALSE(r_mix.value("queued", false));
        REQUIRE(tw.mock->placed.size() == 3);
        CHECK(tw.mock->placed[1].order_type == core::OrderType::Lmt);
        CHECK(tw.mock->placed[2].order_type == core::OrderType::Lmt);
    }

    {
        m4a::Env tw(BrokerType::ShioajiTwLive, tpe("2026-12-14", 13, 26), false);
        tw.settings.strict_live_balance_check = false;
        set_quote(tw, "0050", "100.00", true);
        tw.mock->limits = {px("90.00"), px("110.00")};
        storage::ManualPosition mp;
        mp.symbol = "0050";
        mp.shares = Shares::of(1000);
        mp.avg_cost = px("95.00");
        mp.total_cost_basis = money("95000.00");
        tw.ctx->db().save_manual_position(mp, tw.ctx->now_iso());

        engine::ManualOrderRequest close_sell;
        close_sell.symbol = "0050";
        close_sell.action = Action::Sell;
        close_sell.order_type = storage::OrderKind::Mkt;
        close_sell.tif = storage::TifType::Rod;
        close_sell.quantity = Shares::of(1000);
        const auto r_cls = engine::place_spot_order(*tw.ctx, *tw.gw, close_sell);
        CHECK_FALSE(r_cls.value("queued", false));
        CHECK(r_cls.value("definitely_unsent", false));
        CHECK(tw.mock->placed.empty());
        CHECK(tw.ctx->db().list_orders(10).empty());
    }
}

TEST_CASE("CRO-V-P1-01/02 & CRO-V-P2-01..03: delayed US feed blocked, ETF exit_only no HWM ratchet, odd-lot cap=0 preserved") {
    // 1) CRO-V-P1-01: delayed/non-realtime US snapshot sets display_only/non_realtime and NEVER passes exit/order guards!
    {
        const std::int64_t now = ny("2026-12-14", 11, 0);
        const broker::FeedJson delayed_snap = {
            {"ts", now}, {"open", 100.0}, {"close", 85.0}, {"freshness", {{"is_realtime", false}, {"feed", "delayed"}}},
        };
        const auto fl = broker::us_snapshot_flags(delayed_snap, now);
        CHECK(fl.non_realtime);
        CHECK(fl.is_stale);
        CHECK_FALSE(fl.rth_session_ready);

        m4a::Env us(BrokerType::ShioajiLive, now, false);
        us.mock->liveness_override = broker::QuoteLiveness{true, 1000, true, ""};
        auto q_del = live_quote("SMH", "85.00", core::Market::US, false, now);
        q_del.is_stale = true;
        q_del.display_only = true;
        const auto sess = us.ctx->session(&us.settings);
        CHECK_FALSE(engine::quote_exit_tradable(*us.ctx, q_del, sess));
        CHECK_FALSE(engine::us_exit_trigger_ok(*us.ctx, q_del, sess));
        CHECK_FALSE(engine::us_thin_rth_tradable(*us.ctx, q_del, sess));
    }

    // 2) CRO-V-P1-02: Custom ETF bot in exit_only mode (thin US quote >60s, live liveness) MUST NOT ratchet HWM!
    {
        m4a::Env us(BrokerType::ShioajiLive, ny("2026-12-14", 11, 0), false);
        us.settings.strict_live_balance_check = false;
        us.ctx->set_recovery_complete(true);
        const auto etf = make_us_etf(us);
        storage::BotConfig b;
        b.id = "bot-etf-hwm";
        b.name = "USAI HWM";
        b.symbol = etf.ticker;
        b.custom_etf_id = etf.id;
        b.broker_mode = BrokerType::ShioajiLive;
        b.status = core::BotStatus::Holding;
        b.budget_usd = money("10000");
        b.total_shares = Shares::of(10);
        b.avg_cost = px("100");
        b.total_cost_basis = money("1000");
        b.trailing_high_price = px("100");
        b.trailing_armed = true;
        storage::EtfConstituent c1 = etf.constituents[0];
        c1.shares = Shares::of(9);
        c1.avg_cost = px("100");
        storage::EtfConstituent c2 = etf.constituents[1];
        c2.shares = Shares::of(1);
        c2.avg_cost = px("100");
        b.etf_constituents = {c1, c2};
        us.ctx->db().save_bot(b, us.ctx->now_iso());

        // Stale >60s spike-high prints (150) with live liveness -> exit_only=true -> HWM must stay 100 (NOT 150)!
        auto q1 = live_quote("NVDA", "150.00", core::Market::US, true, ny("2026-12-14", 10, 57));
        q1.is_stale = true;
        auto q2 = live_quote("TINY", "150.00", core::Market::US, true, ny("2026-12-14", 10, 57));
        q2.is_stale = true;
        us.mock->full_quotes["NVDA"] = q1;
        us.mock->full_quotes["TINY"] = q2;
        us.mock->liveness_override = broker::QuoteLiveness{true, 1000, true, ""};
        (void)engine::etf::evaluate_etf_bot(*us.ctx, *us.gw, b.id);
        const auto after = us.ctx->db().get_bot(b.id);
        REQUIRE(after.has_value());
        CHECK(after->trailing_high_price == px("100"));
    }

    // 3) CRO-V-P2-01: TW verified odd-lot override with all yesterday shares already committed today keeps t1_cap == 0!
    {
        m4a::Env tw(BrokerType::ShioajiTwLive, tpe("2026-12-14", 10, 0), false);
        tw.ctx->set_recovery_complete(true);
        storage::ManualPosition mp;
        mp.symbol = "2454";
        mp.shares = Shares::of(500);
        mp.avg_cost = px("1000.00");
        mp.total_cost_basis = money("500000.00");
        tw.ctx->db().save_manual_position(mp, tw.ctx->now_iso());
        // Working external/other-owner sell already committed all 500 yesterday shares today
        storage::OrderRecord so;
        so.id = "ord-committed-500";
        so.broker_order_id = "b-c500";
        so.broker_type = BrokerType::ShioajiTwLive;
        so.bot_id = std::string("bot-other");
        so.symbol = "2454";
        so.action = Action::Sell;
        so.order_type = storage::OrderKind::Lmt;
        so.tif = storage::TifType::Rod;
        so.quantity = Shares::of(500);
        so.limit_price = px("1000.00");
        so.status = OrderStatus::Submitted;
        so.created_at = tw.ctx->now_iso();
        so.updated_at = tw.ctx->now_iso();
        tw.ctx->db().save_order(so);
        broker::BrokerPosition bp;
        bp.symbol = "2454";
        bp.quantity = Shares::of(500);
        bp.yd_quantity = Shares::of(0);
        tw.mock->positions = std::vector<broker::BrokerPosition>{bp};
        CHECK(engine::t1_cap(*tw.ctx, Shares::of(500), "2454") == Shares{});
        CHECK(engine::manual_sell_lock(*tw.ctx, "2454").sellable == Shares{});
    }

    // 4) CRO-V-P2-02: pre-10:00 matched TW T=0 report sets tw_t0_manual_confirm_recommended=false (no morning footgun)!
    {
        m4a::Env tw(BrokerType::ShioajiTwLive, tpe("2026-12-14", 0, 15), false);
        tw.settings.strict_live_balance_check = true;
        tw.mock->live_balance_check = true;
        tw.ctx->set_recovery_complete(true);
        add_fill(tw, "ord-pre10-buy", Action::Buy, "0050", 300, "86.50", "25950.00", "14.00", "2026-12-10",
                 "2026-12-10T01:30:00Z");
        tw.set_cash(money("35730.00"));
        const auto rows = broker::FeedJson::array({broker::FeedJson{{"date", "2026/12/14"}, {"amount", -25964}, {"T", 0}}});
        auto bal = broker::parse_tw_balance(broker::FeedJson{{"acc_balance", 61694}}, rows, tw.ctx->now_ms());
        REQUIRE(bal.has_value());
        tw.mock->balance = *bal;
        const auto rep = engine::build_cash_report(*tw.ctx, tw.settings, 0, 0);
        CHECK(rep.status == "matched");
        CHECK(rep.json.value("tw_t0_debit_unconfirmed", false));
        CHECK_FALSE(rep.json.value("tw_t0_manual_confirm_recommended", true));
    }
}

TEST_CASE("D12-P1-06: Settlement fallback tolerates post-close Expired DAY Submitted/PartiallyFilled echo only when safe") {
    // Reproduces 2026-12-15 06:34 CST (2026-12-14 22:34 UTC): SinoPac US settlements() returns 502 GTRA while
    // list_all_trades() keeps Mon Dec 14 post-close Expired DAY orders in Submitted overnight.
    auto mk_exp = [](const std::string& id, const std::string& bid, OrderStatus st, storage::TifType tif,
                     int qty, int filled, const std::string& created, Action act = Action::Buy) {
        storage::OrderRecord o;
        o.id = id;
        o.broker_order_id = bid;
        o.broker_type = BrokerType::ShioajiLive;
        o.symbol = "SPCX";
        o.action = act;
        o.order_type = storage::OrderKind::Lmt;
        o.tif = tif;
        o.quantity = Shares::of(qty);
        o.filled_quantity = Shares::of(filled);
        o.limit_price = px("123.00");
        o.notional_usd = money("2952.00");
        o.fee_usd = money("2.36");
        o.status = st;
        o.submitted_et_date = "2026-12-14";
        o.created_at = created;
        o.updated_at = created;
        return o;
    };
    auto mk_tr = [](const std::string& bid, broker::TradeStatus st, int filled, int oq = 10) {
        broker::BrokerTradeStatus t;
        t.broker_order_id = bid;
        t.symbol = "SPCX";
        t.action = Action::Buy;
        t.has_action = true;
        t.status = st;
        t.order_qty = Shares::of(oq);
        t.filled_qty = Shares::of(filled);
        t.order_datetime_ms = ny("2026-12-14", 9, 32);
        return t;
    };
    auto mk_502 = [](const char* avail, const char* tot) {
        broker::BrokerAccountBalance b;
        b.currency = "USD";
        b.available_cash = money(avail);
        b.total_cash = money(tot);
        b.settlement_verified = false;
        b.settlement_error = "ServerError: settlements: code: 502, detail: GTRA";
        b.buy_settlements_prefunded = true;
        return b;
    };

    // 1) Post-close 22:34 UTC (17:34 ET): 0-fill Expired DAY BUY ($2,952) + Released earmark (22937.67 / 22937.67)
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-14", 17, 34), false);
    e.settings.strict_live_balance_check = true;
    e.settings.auto_sync_broker_cash = true;
    e.ctx->set_recovery_complete(true);
    e.set_cash(money("22937.67"));
    storage::ManualPosition mp;
    mp.symbol = "SPCX";
    mp.shares = Shares::of(74);
    mp.avg_cost = px("134.50");
    mp.total_cost_basis = money("9953.00");
    e.ctx->db().save_manual_position(mp, e.ctx->now_iso());
    e.mock->live_balance_check = true;
    broker::BrokerPosition bp;
    bp.symbol = "SPCX";
    bp.quantity = Shares::of(74);
    bp.avg_price = px("134.50");
    e.mock->positions = std::vector<broker::BrokerPosition>{bp};

    e.ledger->save_order(mk_exp("ord-exp-1", "33cf3352", OrderStatus::Expired, storage::TifType::Day, 24, 0,
                                "2026-12-14T14:32:01Z"));
    e.mock->all_trades = {mk_tr("33cf3352", broker::TradeStatus::Submitted, 0, 24)};
    e.mock->balance = mk_502("22937.67", "22937.67");
    CHECK(engine::evaluate_settlement_fallback(*e.ctx, *e.mock->balance, {true, true, std::nullopt, 0}).allowed);
    const auto r1 = engine::reconcile_positions(*e.ctx);
    CHECK(r1["cash"].value("status", "") == "matched");
    CHECK(r1["cash"].value("settlement_fallback", false));
    CHECK(engine::evaluate_buy_cash_gate(*e.ctx, money("100.00")).allowed);

    // 2) Overnight stale earmark STILL held in available_cash (19981.24 / 22937.67 -> -$2,956.43) passes within cap,
    //    while excessive unexplained hold (-$500 extra) fails closed, and real -500 withdrawal triggers CashMismatch!
    e.clock.advance_ms(65'000);
    e.mock->balance = mk_502("19981.24", "22937.67");
    CHECK(engine::build_cash_report(*e.ctx, e.settings, 0, 0).status == "matched");
    e.mock->balance = mk_502("19480.00", "22937.67");
    CHECK(engine::build_cash_report(*e.ctx, e.settings, 0, 0).status == "unverified");
    e.settings.auto_sync_broker_cash = false;
    e.mock->balance = mk_502("19481.24", "22437.67");
    const auto rep_wd = engine::build_cash_report(*e.ctx, e.settings, 0, 0);
    CHECK(rep_wd.status == "mismatch");
    CHECK(rep_wd.adjusted_diff.value_or(Money{}) == money("-500.00"));

    // 3) Matching PartiallyFilled post-close echo (filled 3 == 3) passes; mismatched qty / Unknown / Cancelled / pre-close fail!
    e.clock.advance_ms(65'000);
    e.ledger->save_order(mk_exp("ord-exp-pf", "brk-pf", OrderStatus::Expired, storage::TifType::Day, 10, 3,
                                "2026-12-14T14:32:01Z"));
    e.mock->balance = mk_502("22937.67", "22937.67");
    e.mock->all_trades = {mk_tr("brk-pf", broker::TradeStatus::PartiallyFilled, 3)};
    CHECK(engine::evaluate_settlement_fallback(*e.ctx, *e.mock->balance, {true, true, std::nullopt, 0}).allowed);

    auto must_block = [&](const std::string& oid, const std::string& bid, OrderStatus lst, storage::TifType tif,
                          const std::string& created, broker::TradeStatus tst, int tfill, int lfill = 0) {
        INFO("must_block oid=" << oid);
        e.clock.advance_ms(15'000);
        e.ledger->save_order(mk_exp(oid, bid, lst, tif, 10, lfill, created));
        e.mock->all_trades = {mk_tr(bid, tst, tfill)};
        const auto v = engine::evaluate_settlement_fallback(*e.ctx, *e.mock->balance, {true, true, std::nullopt, 0});
        CHECK_FALSE(v.allowed);
        CHECK_FALSE(v.reason.empty());
    };
    must_block("ord-blk-cxl", "brk-c1", OrderStatus::Cancelled, storage::TifType::Day, "2026-12-14T14:32:01Z",
               broker::TradeStatus::Submitted, 0);
    must_block("ord-blk-unk", "brk-u1", OrderStatus::Expired, storage::TifType::Day, "2026-12-14T14:32:01Z",
               broker::TradeStatus::Unknown, 0);
    must_block("ord-blk-atc", "brk-a1", OrderStatus::Expired, storage::TifType::Atc, "2026-12-14T14:32:01Z",
               broker::TradeStatus::Submitted, 0);
    must_block("ord-blk-qty", "brk-q1", OrderStatus::Expired, storage::TifType::Day, "2026-12-14T14:32:01Z",
               broker::TradeStatus::PartiallyFilled, 2, 3);
    // Pre-close session check (Dec 15 10:00 ET, before 16:00 close): Expired order STILL blocked!
    m4a::Env e_open(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
    e_open.ctx->set_recovery_complete(true);
    e_open.set_cash(money("22937.67"));
    e_open.mock->live_balance_check = true;
    e_open.mock->positions = std::vector<broker::BrokerPosition>{};
    e_open.mock->balance = mk_502("22937.67", "22937.67");
    auto o_today = mk_exp("ord-open-exp", "brk-open-exp", OrderStatus::Expired, storage::TifType::Day, 10, 0,
                          "2026-12-15T14:32:00Z");
    o_today.submitted_et_date = "2026-12-15";
    e_open.ledger->save_order(o_today);
    e_open.mock->all_trades = {mk_tr("brk-open-exp", broker::TradeStatus::Submitted, 0)};
    CHECK_FALSE(engine::evaluate_settlement_fallback(*e_open.ctx, *e_open.mock->balance, {true, true, std::nullopt, 0}).allowed);
}

}  // namespace
