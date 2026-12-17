// Regression & invariant tests for protecting active grid bots' waiting reserve against manual Spot / Custom ETF BUY orders.
#include "engine/account_ops.hpp"
#include "engine/bot_legs.hpp"
#include "engine/bot_lifecycle.hpp"
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"
#include "engine/classic_grid.hpp"
#include "engine/classic_grid_edit.hpp"
#include "engine/comp_exec.hpp"
#include "engine/etf/etf_bot_basket.hpp"
#include "engine/etf/etf_bot_plan.hpp"
#include "engine/etf/etf_common.hpp"
#include "engine/etf/etf_crud.hpp"
#include "engine/etf/etf_plan.hpp"
#include "engine/etf/etf_trade.hpp"
#include "engine/order_gateway.hpp"
#include "engine/previews.hpp"
#include "engine/reservations.hpp"
#include "engine/spot_orders.hpp"
#include "engine/t1_lock.hpp"
#include "storage/data_store.hpp"
#include "m4b_support.hpp"
#include "m4c_api_support.hpp"

#include <doctest/doctest.h>

#include <string>
#include <vector>

namespace {

using namespace m4b;
namespace etf = gt::engine::etf;
using core::Action;
using core::BrokerType;
using core::Money;
using core::Px;
using core::Ratio;
using core::Shares;
using engine::BlockCode;

storage::BotConfig make_wide_grid_bot(Env& e, const std::string& sym, const char* budget, bool immediate_t1 = false) {
    engine::CreateBotRequest r;
    r.symbol = sym;
    r.strategy_type = storage::StrategyType::WideGrid;
    r.anchor_mode = storage::AnchorMode::DeepDip;
    r.budget_usd = money(budget);
    r.tranche_weights = {ratio("25"), ratio("31"), ratio("44")};
    r.buy_drops_pct = {ratio("5"), ratio("10"), ratio("20")};
    r.tp1_pct = ratio("18");
    r.tp2_pct = ratio("30");
    r.trailing_stop_pct = ratio("9");
    r.immediate_first_tranche = immediate_t1;
    return engine::create_bot(*e.ctx, *e.gw, r).bot;
}

engine::ManualOrderRequest spot_buy(const std::string& sym, std::int64_t qty, const char* limit_px, bool queue = false,
                                    const char* key = "") {
    engine::ManualOrderRequest r;
    r.symbol = sym;
    r.action = Action::Buy;
    r.order_type = storage::OrderKind::Lmt;
    r.tif = storage::TifType::Day;
    r.quantity = Shares::of(qty);
    r.limit_price = px(limit_px);
    r.queue_for_open = queue;
    r.idempotency_key = key;
    return r;
}

TEST_CASE("Active WideGrid waiting reserve hard-blocks manual Spot BUY without blocking bot legs or SELL, and releases on pause / toggle") {
    Env e(BrokerType::Paper, ny("2026-12-10", 11), true);
    e.md->set_override("SMH", px("200"));
    e.md->set_override("NVDA", px("100"));
    e.set_cash(money("20000"));
    e.settings.protect_active_bot_reserve = true;

    const auto bot = make_wide_grid_bot(e, "SMH", "15000", false);
    const Money bot_wait = engine::active_bots_waiting_reserve(*e.ctx, e.settings);
    REQUIRE(bot_wait >= money("14900"));
    REQUIRE(bot_wait <= money("15200"));

    // 1) Spot BUY preview exposes active_bots_reserve_usd and deducts it from effective_free_cash_usd.
    const auto prev_over = engine::preview_spot_order(*e.ctx, spot_buy("NVDA", 60, "100"));
    CHECK(prev_over["protect_active_bot_reserve"].get<bool>());
    CHECK(prev_over["active_bots_reserve_usd"].get<std::int64_t>() >= 14900);
    CHECK_FALSE(prev_over["sufficient_funds"].get<bool>());
    CHECK(prev_over["anti_default_block_code"].get<std::string>() == "insufficient_cash");
    const std::string over_reason = prev_over["anti_default_block_reason"].get<std::string>();
    CHECK(over_reason.find("運行中機器人預留") != std::string::npos);
    CHECK(wording_violations({over_reason}, core::Market::US).empty());

    // 2) Manual Spot BUY over protected cash ($6,000 > ~$5,000 remaining) is hard-blocked by OrderGateway.
    const auto blocked_res = engine::place_spot_order(*e.ctx, *e.gw, spot_buy("NVDA", 60, "100", false, "spot-over-1"));
    CHECK(blocked_res["sent_quantity"].get<std::int64_t>() == 0);
    REQUIRE(blocked_res["blocked"].is_array());
    REQUIRE_FALSE(blocked_res["blocked"].empty());
    CHECK(blocked_res["blocked"][0]["block_code"].get<std::string>() == "insufficient_cash");

    // 3) Manual Spot BUY within protected cash ($3,000 <= ~$5,000 remaining) succeeds!
    const auto ok_res = engine::place_spot_order(*e.ctx, *e.gw, spot_buy("NVDA", 30, "100", false, "spot-ok-1"));
    CHECK(ok_res["filled"].get<bool>());
    CHECK(ok_res["filled_quantity"].get<std::int64_t>() == 30);

    // 4) Automated bot tranche BUY (LegType::Tranche) is NOT blocked by its own waiting reserve!
    engine::SubmitIntent bot_in;
    bot_in.origin = engine::OrderOrigin::BotTranche;
    bot_in.lock_leg = true;
    bot_in.draft.bot_id = bot.id;
    bot_in.draft.bot_name = bot.name;
    bot_in.draft.leg_type = storage::LegType::Tranche;
    bot_in.draft.leg_index = 1;
    bot_in.draft.cycle_count = bot.cycle_count;
    bot_in.draft.symbol = "SMH";
    bot_in.draft.action = Action::Buy;
    bot_in.draft.order_type = storage::OrderKind::Lmt;
    bot_in.draft.tif = storage::TifType::Day;
    bot_in.draft.quantity = Shares::of(10);
    bot_in.draft.limit_price = px("200");
    const auto bot_out = e.gw->submit(std::move(bot_in));
    CHECK(bot_out.kind == engine::SubmitKind::Filled);

    // 5) Manual Spot SELL is never blocked by active bot reserve.
    engine::ManualOrderRequest sell_req;
    sell_req.symbol = "NVDA";
    sell_req.action = Action::Sell;
    sell_req.order_type = storage::OrderKind::Lmt;
    sell_req.tif = storage::TifType::Day;
    sell_req.quantity = Shares::of(10);
    sell_req.limit_price = px("100");
    sell_req.idempotency_key = "spot-sell-1";
    const auto sell_res = engine::place_spot_order(*e.ctx, *e.gw, sell_req);
    CHECK(sell_res["filled"].get<bool>());

    // 6) Rule 6: Pausing the bot immediately releases waiting reserve and bumps cash_epoch!
    const std::uint64_t epoch_before_pause = e.ctx->balance().cash_epoch;
    REQUIRE(engine::set_bot_paused(*e.ctx, bot.id, true).has_value());
    CHECK(e.ctx->balance().cash_epoch > epoch_before_pause);
    CHECK(engine::active_bots_waiting_reserve(*e.ctx, e.settings).is_zero());
    const auto prev_after_pause = engine::preview_spot_order(*e.ctx, spot_buy("NVDA", 100, "100"));
    CHECK(prev_after_pause["sufficient_funds"].get<bool>());

    // 7) Resume bot -> reserve returns; turning OFF protect_active_bot_reserve unlocks manual Spot BUY while still reporting waiting reserve!
    REQUIRE(engine::set_bot_paused(*e.ctx, bot.id, false).has_value());
    CHECK(engine::active_bots_waiting_reserve(*e.ctx, e.settings).is_positive());
    e.settings.protect_active_bot_reserve = false;
    const auto prev_toggle_off = engine::preview_spot_order(*e.ctx, spot_buy("NVDA", 100, "100"));
    CHECK_FALSE(prev_toggle_off["protect_active_bot_reserve"].get<bool>());
    CHECK(prev_toggle_off["active_bots_reserve_usd"].get<std::int64_t>() > 0);
    CHECK(prev_toggle_off["sufficient_funds"].get<bool>());
}

TEST_CASE("ClassicGrid unplaced levels reserve protects off-hours & deep levels with zero double-counting for resting/initial buys") {
    Env e(BrokerType::Paper, ny("2026-12-10", 20), true);  // off-hours (20:00 ET)
    e.settings.enforce_rth_in_paper = true;
    e.settings.protect_active_bot_reserve = true;
    e.md->set_override("NVDA", px("120"));
    e.md->set_override("AAPL", px("100"));
    e.set_cash(money("12000"));

    engine::ClassicGridParams cg_req;
    cg_req.symbol = "NVDA";
    cg_req.lower_price = px("100");
    cg_req.upper_price = px("140");
    cg_req.grid_count = 4;
    cg_req.budget_usd = money("10000");
    cg_req.initial_buy_enabled = true;
    const auto cg_j = engine::create_classic_grid_bot(*e.ctx, *e.gw, cg_req);
    const auto bot_opt = e.ledger->get_bot(cg_j["bot"]["id"].get<std::string>());
    REQUIRE(bot_opt.has_value());
    const auto bot = *bot_opt;
    REQUIRE(bot.classic_grid.has_value());

    // Off-hours: 0 open orders, but ClassicGrid unplaced levels reserve <= $10,000 (protects grid budget!).
    const Money off_hours_wait = engine::active_bots_waiting_reserve(*e.ctx, e.settings);
    CHECK(off_hours_wait.is_positive());
    CHECK(off_hours_wait <= money("10000"));

    // Off-hours queued manual Spot BUY of $5,000 ($12,000 - ~$9,500 < $5,000) MUST be blocked!
    CHECK_THROWS_AS(engine::place_spot_order(*e.ctx, *e.gw, spot_buy("AAPL", 50, "100", true, "spot-q-over")),
                    engine::GateBlocked);

    // Simulate an in-flight initial buy order (leg_type=ManualBot, leg_index=-1) for $4,000 -> total (buy_res + waiting) <= $10,000!
    storage::OrderRecord init_ord;
    init_ord.id = "ord-cg-init-1";
    init_ord.broker_order_id = "BRK-CG-INIT-1";
    init_ord.bot_id = bot.id;
    init_ord.bot_name = bot.name;
    init_ord.leg_type = storage::LegType::ManualBot;
    init_ord.leg_index = -1;
    init_ord.symbol = "NVDA";
    init_ord.action = Action::Buy;
    init_ord.order_type = storage::OrderKind::Lmt;
    init_ord.tif = storage::TifType::Day;
    init_ord.quantity = Shares::of(33);
    init_ord.limit_price = px("120");
    init_ord.status = core::OrderStatus::Submitted;
    init_ord.created_at = e.ctx->now_iso();
    init_ord.updated_at = e.ctx->now_iso();
    e.ledger->save_order(init_ord);

    const Money open_res = engine::buy_reservations(*e.ctx, e.settings, {}, true).all;
    const Money wait_with_init = engine::active_bots_waiting_reserve(*e.ctx, e.settings);
    CHECK(open_res >= money("3960"));
    CHECK(open_res + wait_with_init <= money("10000.01"));

    // Arming ClassicGrid manual exit (exit_active = true) immediately drops waiting reserve to 0.
    auto b_exit = *e.ledger->get_bot(bot.id);
    b_exit.classic_grid->exit_active = true;
    e.ledger->save_bot(b_exit, e.ctx->now_iso());
    CHECK(engine::active_bots_waiting_reserve(*e.ctx, e.settings).is_zero());
}

TEST_CASE("Custom ETF manual BUY & REBALANCE protect active bot waiting reserve") {
    Env e(BrokerType::Paper, ny("2026-12-10", 11), true);
    e.md->set_override("SMH", px("200"));
    e.md->set_override("NVDA", px("100"));
    e.md->set_override("AVGO", px("200"));
    e.set_cash(money("20000"));
    e.settings.protect_active_bot_reserve = true;

    (void)make_wide_grid_bot(e, "SMH", "15000", false);
    etf::CreateEtfRequest cr;
    cr.ticker = "AI-GUARD";
    cr.name = "AI 測試 ETF";
    cr.constituents = {{"NVDA", ratio("50"), "", ""}, {"AVGO", ratio("50"), "", ""}};
    cr.idempotency_key = "etf-guard-create";
    const std::string etf_id = etf::create_custom_etf(*e.ctx, cr)["id"].get<std::string>();

    // Buying $8,000 ETF exceeds ~$5,000 remaining free cash -> preview flags insufficient_funds and trade throws!
    etf::TradeRequest buy_over;
    buy_over.action = storage::EtfTradeAction::Buy;
    buy_over.budget = money("8000");
    buy_over.tif = storage::TifType::Day;
    buy_over.slippage_limit_pct = ratio("0.3");
    buy_over.idempotency_key = "etf-buy-over";
    const auto prev = etf::preview_custom_etf_trade(*e.ctx, etf_id, buy_over);
    CHECK(prev["protect_active_bot_reserve"].get<bool>());
    CHECK(prev["active_bots_reserve_usd"].get<std::int64_t>() >= 14900);
    CHECK_FALSE(prev["sufficient_funds"].get<bool>());
    CHECK_THROWS_AS(etf::trade_custom_etf(*e.ctx, *e.gw, etf_id, buy_over), engine::EngineError);

    // Buying $3,000 ETF fits within ~$5,000 protected cash -> succeeds!
    etf::TradeRequest buy_ok = buy_over;
    buy_ok.budget = money("3000");
    buy_ok.idempotency_key = "etf-buy-ok";
    const auto ok_prev = etf::preview_custom_etf_trade(*e.ctx, etf_id, buy_ok);
    CHECK(ok_prev["sufficient_funds"].get<bool>());
    const auto traded = etf::trade_custom_etf(*e.ctx, *e.gw, etf_id, buy_ok);
    CHECK(traded["filled_count"].get<std::int64_t>() == 2);
}

TEST_CASE("Live ShioajiLive cash gate protects active bot reserve without triggering false cash_mismatch and TW wording is clean") {
    Env e(BrokerType::ShioajiLive, ny("2026-12-10", 11), false);
    e.settings.strict_live_balance_check = true;
    e.settings.block_buy_on_cash_mismatch = true;
    e.settings.protect_active_bot_reserve = true;
    e.mock->live_balance_check = true;
    e.set_cash(money("20000"));
    set_quote(e, "SMH", "200");
    set_quote(e, "NVDA", "100");

    broker::BrokerAccountBalance bal;
    bal.currency = "USD";
    bal.total_cash = money("20000");
    bal.available_cash = money("20000");
    bal.settlement_verified = true;
    bal.buy_settlements_prefunded = true;
    e.mock->balance = bal;

    (void)make_wide_grid_bot(e, "SMH", "15000", false);

    // Manual Spot gate (reserve_active_bots=true): $6,000 blocked with InsufficientCash (NOT CashMismatch!), $4,000 allowed!
    engine::CashGateOptions go_man;
    go_man.symbol = "NVDA";
    go_man.read_only = true;
    go_man.reserve_active_bots = true;
    const auto g_block = engine::evaluate_buy_cash_gate(*e.ctx, money("6000"), go_man);
    CHECK_FALSE(g_block.allowed);
    CHECK(g_block.block_code == BlockCode::InsufficientCash);
    CHECK(g_block.active_bots_reserve >= money("14900"));
    CHECK(g_block.reason.find("運行中機器人預留") != std::string::npos);
    CHECK(wording_violations({g_block.reason}, core::Market::US).empty());

    const auto g_allow = engine::evaluate_buy_cash_gate(*e.ctx, money("4000"), go_man);
    CHECK(g_allow.allowed);
    CHECK(g_allow.effective_free <= money("5100"));

    // Automated bot gate (reserve_active_bots=false): sees full $20,000!
    engine::CashGateOptions go_bot;
    go_bot.symbol = "SMH";
    go_bot.read_only = true;
    go_bot.reserve_active_bots = false;
    const auto g_bot = engine::evaluate_buy_cash_gate(*e.ctx, money("18000"), go_bot);
    CHECK(g_bot.allowed);
    CHECK(g_bot.effective_free == money("20000"));

    // TW market wording check: zero US_ONLY tokens in TW block reason!
    Env tw(BrokerType::PaperTw, tpe("2026-12-10", 10), true);
    tw.md->set_override("0050", px("180"));
    tw.md->set_override("2330", px("1000"));
    tw.set_cash(money("200000"));
    tw.settings.protect_active_bot_reserve = true;
    (void)make_wide_grid_bot(tw, "0050", "150000", false);
    engine::CashGateOptions go_tw;
    go_tw.symbol = "2330";
    go_tw.read_only = true;
    go_tw.reserve_active_bots = true;
    const auto g_tw = engine::evaluate_buy_cash_gate(*tw.ctx, money("100000"), go_tw);
    CHECK_FALSE(g_tw.allowed);
    CHECK(g_tw.block_code == BlockCode::InsufficientCash);
    CHECK(wording_violations({g_tw.reason}, core::Market::TW).empty());
}

TEST_CASE("Rule 6: halt_bot_buys, delete_bot, and apply_settings(protect_active_bot_reserve=false) immediately release reserve & bump cash_epoch") {
    Env e(BrokerType::Paper, ny("2026-12-10", 11), true);
    e.md->set_override("SMH", px("200"));
    e.md->set_override("NVDA", px("100"));
    e.set_cash(money("20000"));
    e.settings.protect_active_bot_reserve = true;

    const auto bot = make_wide_grid_bot(e, "SMH", "15000", false);
    REQUIRE(engine::active_bots_waiting_reserve(*e.ctx, e.settings) >= money("14900"));

    // 1) halt_bot_buys releases reserve & bumps cash_epoch.
    const std::uint64_t ep0 = e.ctx->balance().cash_epoch;
    const auto halted = engine::halt_bot_buys(*e.ctx, bot.id, "停止加碼測試");
    CHECK(halted.buy_paused);
    CHECK(e.ctx->balance().cash_epoch > ep0);
    CHECK(engine::active_bots_waiting_reserve(*e.ctx, e.settings).is_zero());

    // Re-enable buy_paused=false -> reserve returns; delete_bot releases reserve & bumps cash_epoch.
    engine::UpdateBotRequest upd;
    upd.buy_paused = false;
    REQUIRE(engine::update_bot(*e.ctx, bot.id, upd).has_value());
    REQUIRE(engine::active_bots_waiting_reserve(*e.ctx, e.settings) >= money("14900"));
    const std::uint64_t ep1 = e.ctx->balance().cash_epoch;
    CHECK(engine::delete_bot(*e.ctx, bot.id, false));
    CHECK(e.ctx->balance().cash_epoch > ep1);
    CHECK(engine::active_bots_waiting_reserve(*e.ctx, e.settings).is_zero());

    // 2) apply_settings toggling protect_active_bot_reserve true -> false bumps cash_epoch!
    storage::DataStoreOptions ds_opts;
    ds_opts.data_dir = e.dir.path() / "ds_settings_test";
    ds_opts.mode = storage::OpenMode::ReadWrite;
    storage::DataStore store(std::move(ds_opts));
    const std::uint64_t ep2 = e.ctx->balance().cash_epoch;
    engine::Json patch = {{"protect_active_bot_reserve", false}};
    const auto applied = engine::apply_settings(*e.ctx, store, patch, false, std::nullopt, false);
    CHECK_FALSE(applied.settings.protect_active_bot_reserve);
    CHECK(e.ctx->balance().cash_epoch > ep2);
}

TEST_CASE("CRO-P1-04 & CRO-P2-02: BestOpen reprice trims against bot reserve instead of abandoning, and bot-reserve-only block never pollutes cash_block") {
    Env e(BrokerType::Paper, ny("2026-12-10", 10, 0), true);
    e.md->set_override("SMH", px("200"));
    e.md->set_override("NVDA", px("101"));
    e.set_cash(money("100000"));
    e.settings.protect_active_bot_reserve = true;

    (void)make_wide_grid_bot(e, "SMH", "80000", false);
    REQUIRE(engine::active_bots_waiting_reserve(*e.ctx, e.settings) >= money("79900"));

    // CRO-P2-02: Manual buy blocked SOLELY by active bot reserve ($25k > ~$20k protected, <= $100k raw)
    // MUST NOT set global ctx.cash_block().active (otherwise next bot check emits false buy_cash_recovered).
    engine::CashGateOptions go;
    go.symbol = "NVDA";
    go.notify_on_block = true;
    go.reserve_active_bots = true;
    const auto g_bot_only = engine::evaluate_buy_cash_gate(*e.ctx, money("25000"), go);
    CHECK_FALSE(g_bot_only.allowed);
    CHECK(g_bot_only.block_code == BlockCode::InsufficientCash);
    CHECK(g_bot_only.blocked_only_by_bot_reserve);
    CHECK_FALSE(e.ctx->cash_block().active);

    // D11-P1-1: Single-order InsufficientCash ($120k > $100k raw) notifies per-order shortage cleanly WITHOUT
    // poisoning global cash_block_active (the account still has healthy $100k verified free cash).
    const auto g_real = engine::evaluate_buy_cash_gate(*e.ctx, money("120000"), go);
    CHECK_FALSE(g_real.allowed);
    CHECK_FALSE(g_real.blocked_only_by_bot_reserve);
    CHECK_FALSE(e.ctx->cash_block().active);
    CHECK(e.ctx->cash_block().insufficient.count("NVDA") == 1);
    e.ctx->cash_block() = engine::CashBlockState{};

    // CRO-P1-04: BestOpen cancelled Spot BUY (200 sh @ $99.50) reprices after gap up to $101 ($20.3k > ~$20k protected):
    // must automatically trim qty against bot reserve and submit/fill instead of abandoning with open_mkt_reprice_failed!
    storage::QueuedCompensationOrder comp;
    comp.id = "comp-bo-p104";
    comp.source = storage::CompSource::Spot;
    comp.symbol = "NVDA";
    comp.action = Action::Buy;
    comp.order_type = storage::OrderKind::Mkt;
    comp.quantity = Shares::of(200);
    comp.original_trigger_price = px("99.50");
    comp.cap_mode = storage::CapMode::BestOpen;
    comp.status = core::CompStatus::Executed;
    comp.created_at = e.ctx->now_iso();
    e.ledger->save_compensation_order(comp, e.ctx->now_iso());

    storage::OrderRecord cancelled;
    cancelled.id = "ord-bo-p104";
    cancelled.broker_order_id = "BRK-BO-P104";
    cancelled.leg_type = storage::LegType::Spot;
    cancelled.comp_id = comp.id;
    cancelled.symbol = "NVDA";
    cancelled.action = Action::Buy;
    cancelled.order_type = storage::OrderKind::Lmt;
    cancelled.tif = storage::TifType::Day;
    cancelled.quantity = Shares::of(200);
    cancelled.limit_price = px("99.50");
    cancelled.mkt_reprice_anchor_price = px("99.50");
    cancelled.status = core::OrderStatus::Cancelled;
    cancelled.mkt_reprice_requested = true;
    cancelled.mkt_reprice_done = false;
    cancelled.effective_et_date = "2026-12-10";
    cancelled.created_at = e.ctx->now_iso();
    cancelled.updated_at = e.ctx->now_iso();
    e.ledger->save_order(cancelled);

    const auto evs = engine::drive_open_mkt_reprices(*e.ctx, *e.gw);
    bool saw_failed = false, saw_repriced = false;
    for (const auto& ev : evs) {
        if (ev.type == "open_mkt_reprice_failed") saw_failed = true;
        if (ev.type == "open_mkt_repriced") saw_repriced = true;
    }
    CHECK_FALSE(saw_failed);
    CHECK(saw_repriced);
    const auto rep = e.ledger->find_order_by_idempotency_key("mkt-rp:ord-bo-p104");
    REQUIRE(rep.has_value());
    CHECK(rep->quantity.count() > 0);
    CHECK(rep->quantity.count() < 200);
    CHECK(rep->status == core::OrderStatus::Filled);
    CHECK_FALSE(e.ctx->cash_block().active);
}

TEST_CASE("CRO-P1-05: active_bots_waiting_reserve covers Submitted+cash_deferred ETF & TW -rem tranches, partial comps, and excludes Tier-3 exiting ETF bots") {
    Env e(BrokerType::Paper, ny("2026-12-10", 11), true);
    e.md->set_override("NVDA", px("100"));
    e.md->set_override("AVGO", px("200"));
    e.set_cash(money("100000"));
    e.settings.protect_active_bot_reserve = true;

    storage::BotConfig etf_bot;
    etf_bot.id = "bot-etf-p105";
    etf_bot.name = "ETF Guard Bot";
    etf_bot.symbol = "AI-ETF";
    etf_bot.custom_etf_id = "etf-id-1";
    etf_bot.budget_usd = money("50000");
    etf_bot.status = core::BotStatus::Monitoring;
    storage::TrancheState tr;
    tr.index = 1;
    tr.allocated_usd = money("50000");
    tr.status = core::TrancheStatus::Submitted;
    storage::EtfBasketLeg l1;
    l1.symbol = "NVDA"; l1.planned_shares = Shares::of(100);
    storage::EtfBasketLeg l2;
    l2.symbol = "AVGO"; l2.planned_shares = Shares::of(200);
    tr.etf_legs = {l1, l2};
    etf_bot.tranches = {tr};
    for (int i = 1; i <= 3; ++i) {
        storage::TakeProfitTierState t; t.tier = i; t.status = core::TierStatus::Waiting;
        etf_bot.tp_tiers.push_back(t);
    }
    e.ledger->save_bot(etf_bot, e.ctx->now_iso());

    storage::QueuedCompensationOrder c1;
    c1.id = "comp-etf-1"; c1.source = storage::CompSource::CustomEtf; c1.bot_id = etf_bot.id;
    c1.leg_type = storage::LegType::Tranche; c1.leg_index = 1;
    c1.symbol = "NVDA"; c1.action = Action::Buy; c1.quantity = Shares::of(100);
    c1.budget_cap_usd = money("10000"); c1.original_trigger_price = px("100");
    c1.status = core::CompStatus::Queued; c1.cash_deferred = true; c1.created_at = e.ctx->now_iso();
    storage::QueuedCompensationOrder c2 = c1;
    c2.id = "comp-etf-2"; c2.symbol = "AVGO"; c2.quantity = Shares::of(200);
    c2.budget_cap_usd = money("40000"); c2.original_trigger_price = px("200");
    e.ledger->save_compensation_order(c1, e.ctx->now_iso());
    e.ledger->save_compensation_order(c2, e.ctx->now_iso());

    // A) Both comps cash_deferred -> buy_reservations=0, active_bots_waiting_reserve=$50,000!
    CHECK(engine::buy_reservations(*e.ctx, e.settings, {}, true).all.is_zero());
    CHECK(engine::active_bots_waiting_reserve(*e.ctx, e.settings) == money("50000"));

    // B) 1 comp active ($10k), 1 comp cash_deferred ($40k) -> exact split ($10k + $40k = $50k), NOT zeroed by boolean set!
    c1.cash_deferred = false;
    e.ledger->save_compensation_order(c1, e.ctx->now_iso());
    CHECK(engine::buy_reservations(*e.ctx, e.settings, {}, true).all == money("10000"));
    CHECK(engine::active_bots_waiting_reserve(*e.ctx, e.settings) == money("40000"));

    // C) Tier-3 ETF trailing exit fired (`etf_fired_date`) -> bot_exit_active=true & waiting reserve drops to 0!
    etf_bot.tp_tiers[2].etf_fired_date = "2026-12-10";
    etf_bot.tp_tiers[2].status = core::TierStatus::Submitted;
    e.ledger->save_bot(etf_bot, e.ctx->now_iso());
    CHECK(engine::bot_exit_active(etf_bot));
    CHECK(engine::active_bots_waiting_reserve(*e.ctx, e.settings).is_zero());

    // D) Permanently halted ETF legs with 0 deferred comps -> reserve = 0.
    etf_bot.tp_tiers[2].etf_fired_date.reset();
    etf_bot.tranches[0].etf_legs[0].halt_reason = etf::kHaltRejectPermanent;
    etf_bot.tranches[0].etf_legs[1].halt_reason = etf::kHaltRejectPermanent;
    e.ledger->save_bot(etf_bot, e.ctx->now_iso());
    c1.status = core::CompStatus::CancelledUser; c2.status = core::CompStatus::CancelledUser;
    e.ledger->save_compensation_order(c1, e.ctx->now_iso());
    e.ledger->save_compensation_order(c2, e.ctx->now_iso());
    CHECK(engine::active_bots_waiting_reserve(*e.ctx, e.settings).is_zero());

    // E) Single-stock Submitted tranche with open whole-lot order + cash_deferred odd-lot -rem comp!
    storage::BotConfig tw_bot;
    tw_bot.id = "bot-tw-rem"; tw_bot.name = "TW Rem"; tw_bot.symbol = "2330";
    tw_bot.budget_usd = money("1200000"); tw_bot.status = core::BotStatus::Monitoring;
    storage::TrancheState tr_tw;
    tr_tw.index = 1; tr_tw.planned_shares = Shares::of(1200); tr_tw.trigger_price = px("1000");
    tr_tw.status = core::TrancheStatus::Submitted; tr_tw.staged_order_id = "ord-tw-lot";
    tw_bot.tranches = {tr_tw};
    e.ledger->save_bot(tw_bot, e.ctx->now_iso());

    storage::OrderRecord lot_ord;
    lot_ord.id = "ord-tw-lot"; lot_ord.broker_order_id = "BRK-TW-LOT"; lot_ord.bot_id = tw_bot.id;
    lot_ord.leg_type = storage::LegType::Tranche; lot_ord.leg_index = 1;
    lot_ord.symbol = "2330"; lot_ord.action = Action::Buy; lot_ord.order_type = storage::OrderKind::Lmt;
    lot_ord.tif = storage::TifType::Rod; lot_ord.quantity = Shares::of(1000); lot_ord.limit_price = px("1000");
    lot_ord.status = core::OrderStatus::Submitted; lot_ord.created_at = e.ctx->now_iso(); lot_ord.updated_at = e.ctx->now_iso();
    e.ledger->save_order(lot_ord);

    storage::QueuedCompensationOrder rem_c;
    rem_c.id = "comp-tw-rem"; rem_c.source = storage::CompSource::Bot; rem_c.bot_id = tw_bot.id;
    rem_c.leg_type = storage::LegType::Tranche; rem_c.leg_index = 1;
    rem_c.symbol = "2330"; rem_c.action = Action::Buy; rem_c.quantity = Shares::of(200);
    rem_c.budget_cap_usd = money("200000"); rem_c.original_trigger_price = px("1000");
    rem_c.status = core::CompStatus::Queued; rem_c.cash_deferred = true; rem_c.created_at = e.ctx->now_iso();
    e.ledger->save_compensation_order(rem_c, e.ctx->now_iso());
    CHECK(engine::active_bots_waiting_reserve(*e.ctx, e.settings) == money("200000"));
}

TEST_CASE("CRO-P2-04: Paper Custom ETF Rebalance deducts active bot reserve after total_sell_net") {
    Env e(BrokerType::Paper, ny("2026-12-10", 11), true);
    e.md->set_override("SMH", px("20"));
    e.md->set_override("NVDA", px("100"));
    e.md->set_override("AVGO", px("100"));
    e.set_cash(money("200"));
    e.settings.protect_active_bot_reserve = true;
    (void)make_wide_grid_bot(e, "SMH", "500", false);

    etf::CreateEtfRequest cr;
    cr.ticker = "REB-TEST"; cr.name = "Reb Test";
    cr.constituents = {{"NVDA", ratio("20"), "", ""}, {"AVGO", ratio("80"), "", ""}};
    cr.idempotency_key = "etf-reb-p204";
    const std::string etf_id = etf::create_custom_etf(*e.ctx, cr)["id"].get<std::string>();
    auto etf_row = *e.ledger->get_custom_etf(etf_id);
    etf_row.constituents[0].shares = Shares::of(5);
    etf_row.constituents[0].avg_cost = px("100");
    e.ledger->save_custom_etf(etf_row, e.ctx->now_iso());

    etf::TradeRequest reb;
    reb.action = storage::EtfTradeAction::Rebalance;
    reb.tif = storage::TifType::Day;
    reb.slippage_limit_pct = ratio("0.3");
    const auto pv = etf::preview_custom_etf_trade(*e.ctx, etf_id, reb);
    // free_cash=$200 + sell_net~$400 - bot_res~$500 = ~$100 < buy_net~$400 -> MUST report insufficient_funds!
    CHECK_FALSE(pv["sufficient_funds"].get<bool>());
}

TEST_CASE("CRO-P1-01: US prefunded compute_safe_withdrawable never masks external hold when unsettled sell exists") {
    Env us(BrokerType::ShioajiLive, ny("2026-12-10", 11, 30), false);
    us.set_cash(money("15000"));
    storage::OrderFill sf;
    sf.id = "fill-us-sell-p101"; sf.order_id = "ord-us-sell-p101"; sf.broker_order_id = "BRK-US-S1";
    sf.symbol = "NVDA"; sf.action = "SELL"; sf.delta_qty = Shares::of(50); sf.cum_filled_qty = Shares::of(50);
    sf.fill_price = px("100"); sf.notional_usd = money("5000"); sf.fee_usd = money("0");
    sf.created_at = "2026-12-10T15:00:00Z";
    us.ledger->record_order_fill(sf);

    broker::BrokerAccountBalance bal;
    bal.currency = "USD";
    bal.total_cash = money("10000");
    bal.available_cash = money("15000");  // $10k bank + $5k unsettled sell, $0 external hold
    bal.settlement_verified = true;
    bal.buy_settlements_prefunded = true;
    us.mock->balance = bal;
    const auto w_clean = engine::compute_safe_withdrawable(*us.ctx, true);
    CHECK(w_clean["broker_verified"] == true);
    CHECK(w_clean["safe_withdrawable_usd"].get<double>() == doctest::Approx(10000.0).epsilon(0.01));

    // External $5,000 hold reduces available_cash to $10,000 -> true safe withdrawable is $5,000 (NOT $10,000!).
    bal.available_cash = money("10000");
    us.mock->balance = bal;
    engine::invalidate_live_balance_cache(*us.ctx);
    const auto w_hold = engine::compute_safe_withdrawable(*us.ctx, true);
    CHECK(w_hold["safe_withdrawable_usd"].get<double>() == doctest::Approx(5000.0).epsilon(0.01));

    // Boundary continuity: +1 cent hold ($5,000.01 -> raw_avail=$9,999.99) -> $4,999.99 (no discontinuity jump!).
    bal.available_cash = money("9999.99");
    us.mock->balance = bal;
    engine::invalidate_live_balance_cache(*us.ctx);
    const auto w_step = engine::compute_safe_withdrawable(*us.ctx, true);
    CHECK(w_step["safe_withdrawable_usd"].get<double>() == doctest::Approx(4999.99).epsilon(0.01));
}

TEST_CASE("CRO-P1-02: TW bot sell splits today vs future t1_locked comps and manual sell-all sends today before queueing tomorrow") {
    // 1) Engine reservation split: 1,000 yd + 1,000 today (and 1,000 yd + 200 today) with queued tomorrow sell comp
    Env tw(BrokerType::PaperTw, tpe("2026-12-10", 10, 0), true);
    tw.md->set_override("2330", px("1000"));
    storage::BotConfig bot;
    bot.id = "bot-tw-p102"; bot.name = "TW Split Sell"; bot.symbol = "2330";
    bot.budget_usd = money("2500000"); bot.status = core::BotStatus::Holding;
    bot.total_shares = Shares::of(2000); bot.total_cost_basis = money("2000000"); bot.avg_cost = px("1000");
    tw.ledger->save_bot(bot, tw.ctx->now_iso());

    storage::OrderRecord o_today;
    o_today.id = "ord-tw-t0"; o_today.broker_order_id = "BRK-T0"; o_today.bot_id = bot.id;
    o_today.leg_type = storage::LegType::Tranche; o_today.leg_index = 1;
    o_today.symbol = "2330"; o_today.action = Action::Buy; o_today.order_type = storage::OrderKind::Lmt;
    o_today.tif = storage::TifType::Rod; o_today.quantity = Shares::of(1000); o_today.filled_quantity = Shares::of(1000);
    o_today.limit_price = px("1000"); o_today.status = core::OrderStatus::Filled;
    o_today.created_at = "2026-12-10T01:30:00Z"; o_today.updated_at = o_today.created_at;
    tw.ledger->save_order(o_today);

    storage::OrderFill f_today;
    f_today.id = "fill-tw-t0-p102"; f_today.order_id = o_today.id; f_today.broker_order_id = "BRK-T0";
    f_today.symbol = "2330"; f_today.action = "BUY";
    f_today.delta_qty = Shares::of(1000); f_today.cum_filled_qty = Shares::of(1000);
    f_today.fill_price = px("1000"); f_today.notional_usd = money("1000000"); f_today.fee_usd = money("0");
    f_today.created_at = "2026-12-10T01:30:00Z";  // 09:30 Taipei today
    tw.ledger->record_order_fill(f_today);

    storage::QueuedCompensationOrder t1c;
    t1c.id = "comp-tw-t1"; t1c.source = storage::CompSource::Bot; t1c.bot_id = bot.id;
    t1c.symbol = "2330"; t1c.action = Action::Sell; t1c.quantity = Shares::of(1000);
    t1c.original_trigger_price = px("1000"); t1c.status = core::CompStatus::Queued;
    t1c.target_et_date = "2026-12-11"; t1c.wait_code = "t1_locked"; t1c.created_at = tw.ctx->now_iso();
    tw.ledger->save_compensation_order(t1c, tw.ctx->now_iso());

    CHECK(engine::free_bot_sell_shares(*tw.ctx, bot) == Shares::of(1000));
    CHECK(engine::bot_sell_lock(*tw.ctx, bot).local_free == Shares::of(1000));
    CHECK(engine::free_bot_sell_shares(*tw.ctx, bot, {}, {}, false) == Shares::of(1000));

    // Also verify ETF bot & manual Custom ETF future TW sell comps do not double-deduct against t0_locked.
    storage::BotConfig etf_b;
    etf_b.id = "etf-bot-tw-p102"; etf_b.name = "TW ETF Split"; etf_b.symbol = "TW-ETF"; etf_b.custom_etf_id = "ce-tw-1";
    etf_b.budget_usd = money("1500000");
    storage::EtfConstituent ec;
    ec.symbol = "2330"; ec.target_weight_pct = ratio("100"); ec.shares = Shares::of(1200); ec.avg_cost = px("1000");
    etf_b.etf_constituents = {ec};
    tw.ledger->save_bot(etf_b, tw.ctx->now_iso());
    storage::OrderRecord o_eb = o_today;
    o_eb.id = "ord-eb-t0"; o_eb.bot_id = etf_b.id; o_eb.quantity = Shares::of(200); o_eb.filled_quantity = Shares::of(200);
    tw.ledger->save_order(o_eb);
    storage::OrderFill f_eb = f_today;
    f_eb.id = "fill-eb-t0"; f_eb.order_id = o_eb.id;
    f_eb.delta_qty = Shares::of(200); f_eb.cum_filled_qty = Shares::of(200);
    tw.ledger->record_order_fill(f_eb);
    storage::QueuedCompensationOrder c_eb = t1c;
    c_eb.id = "comp-eb-t1"; c_eb.source = storage::CompSource::CustomEtf; c_eb.bot_id = etf_b.id; c_eb.quantity = Shares::of(200);
    tw.ledger->save_compensation_order(c_eb, tw.ctx->now_iso());
    CHECK(etf::free_etf_bot_shares(*tw.ctx, etf_b, "2330") == Shares::of(1000));

    // 2) Full HTTP API test: POST /api/bots/{id}/manual-order (sell-all) sells 1,000 today, queues 1,000 tomorrow,
    //    and idempotent replay returns consistent split result without double-selling or double-queueing!
    m4capi::Rig rig;
    std::string api_bot_id;
    rig.srv->manager().actor(BrokerType::PaperTw).post_sync([&](engine::EngineContext& ctx, engine::OrderGateway&) {
        storage::BotConfig b;
        b.id = "bot-api-tw-sell"; b.name = "API TW Split"; b.symbol = "2330";
        b.budget_usd = money("3000000"); b.status = core::BotStatus::Holding;
        b.total_shares = Shares::of(2000); b.total_cost_basis = money("2000000"); b.avg_cost = px("1000");
        b.slippage_limit_pct = ratio("0.5");
        ctx.db().save_bot(b, ctx.now_iso());
        storage::OrderRecord o;
        o.id = "ord-api-t0"; o.broker_order_id = "BRK-API-T0"; o.bot_id = b.id;
        o.leg_type = storage::LegType::Tranche; o.leg_index = 1;
        o.symbol = "2330"; o.action = Action::Buy; o.order_type = storage::OrderKind::Lmt;
        o.tif = storage::TifType::Rod; o.quantity = Shares::of(1000); o.filled_quantity = Shares::of(1000);
        o.limit_price = px("1000"); o.status = core::OrderStatus::Filled;
        o.created_at = ctx.now_iso(); o.updated_at = o.created_at;
        ctx.db().save_order(o);
        storage::OrderFill f;
        f.id = "fill-api-tw-t0"; f.order_id = o.id; f.broker_order_id = "BRK-API-T0";
        f.symbol = "2330"; f.action = "BUY";
        f.delta_qty = Shares::of(1000); f.cum_filled_qty = Shares::of(1000);
        f.fill_price = px("1000"); f.notional_usd = money("1000000"); f.fee_usd = money("0");
        f.created_at = ctx.now_iso();
        ctx.db().record_order_fill(f);
        api_bot_id = b.id;
    });
    const auto r1 = rig.call("POST", "/api/bots/" + api_bot_id + "/manual-order",
                             R"({"action":"SELL"})", "paper_tw", {{"X-Idempotency-Key", "idem-tw-split-1"}});
    REQUIRE(r1.status == 200);
    CHECK(r1.json.value("t1_queued_quantity", std::int64_t{0}) == 1000);
    REQUIRE(r1.json.contains("order"));
    CHECK(r1.json["order"]["quantity"].get<std::int64_t>() == 1000);

    // Same-key retry replays cleanly without queueing a second tomorrow comp!
    const auto r2 = rig.call("POST", "/api/bots/" + api_bot_id + "/manual-order",
                             R"({"action":"SELL"})", "paper_tw", {{"X-Idempotency-Key", "idem-tw-split-1"}});
    REQUIRE(r2.status == 200);
    CHECK(r2.json.value("idempotent_replay", false));
    CHECK(r2.json.value("t1_queued_quantity", std::int64_t{0}) == 1000);
    rig.srv->manager().actor(BrokerType::PaperTw).post_sync([&](engine::EngineContext& ctx, engine::OrderGateway&) {
        const auto comps = ctx.db().list_compensation_orders(std::string("queued"));
        CHECK(comps.size() == 1);
        CHECK(comps[0].quantity == Shares::of(1000));
        CHECK(comps[0].wait_code == "t1_locked");
    });
}

TEST_CASE("CRO-P1-03: ClassicGrid edit refuses upper_price <= ref_px while holding shares to prevent market liquidation") {
    Env e(BrokerType::Paper, ny("2026-12-10", 11), true);
    e.md->set_override("NVDA", px("120"));
    e.set_cash(money("20000"));

    engine::ClassicGridParams cr;
    cr.symbol = "NVDA"; cr.lower_price = px("100"); cr.upper_price = px("140");
    cr.grid_count = 4; cr.budget_usd = money("10000"); cr.initial_buy_enabled = true;
    const auto created = engine::create_classic_grid_bot(*e.ctx, *e.gw, cr);
    const std::string bid = created["bot"]["id"].get<std::string>();
    const auto b0 = e.ledger->get_bot(bid);
    REQUIRE(b0.has_value());
    REQUIRE(b0->total_shares.is_positive());
    const Shares orig_shares = b0->total_shares;

    engine::ClassicGridEditParams bad_hi;
    bad_hi.lower_price = px("90");
    bad_hi.upper_price = px("115");  // <= current ref_px ($120) while holding shares!
    bad_hi.grid_count = 4;
    bad_hi.idempotency_key = "cg-edit-bad-hi";
    const auto pv = engine::preview_edit_classic_grid_bot(*e.ctx, bid, bad_hi);
    CHECK_FALSE(pv["can_apply"].get<bool>());
    REQUIRE(pv["warnings"].is_array());
    REQUIRE_FALSE(pv["warnings"].empty());
    bool saw_block_msg = false, saw_old_misleading = false;
    for (const auto& w : pv["warnings"]) {
        const std::string s = w.get<std::string>();
        if (s.find("禁止將新網格上限") != std::string::npos) saw_block_msg = true;
        if (s.find("暫時待機不會掛賣") != std::string::npos) saw_old_misleading = true;
    }
    CHECK(saw_block_msg);
    CHECK_FALSE(saw_old_misleading);
    CHECK_THROWS_AS((void)engine::edit_classic_grid_bot(*e.ctx, *e.gw, bid, bad_hi), engine::EngineError);
    CHECK(e.ledger->get_bot(bid)->total_shares == orig_shares);
}

}  // namespace
