// Wave 0 Phase 5 Bank-Grade Re-Audit (P0-1, P0-2, P1-01..P1-16) trading/financial regression suite.
#include "broker/broker_types.hpp"
#include "engine/bot_evaluate.hpp"
#include "engine/bot_lifecycle.hpp"
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"
#include "engine/comp_exec.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/corp_action_check.hpp"
#include "engine/disposition.hpp"
#include "engine/etf/etf_bot_exit.hpp"
#include "engine/etf/etf_bot_queue.hpp"
#include "engine/etf/etf_crud.hpp"
#include "engine/intents.hpp"
#include "engine/kill_switch.hpp"
#include "engine/order_updates.hpp"
#include "engine/position_protections.hpp"
#include "engine/reconcile.hpp"
#include "engine/recovery.hpp"
#include "engine/reject_backoff.hpp"
#include "engine/spot_orders.hpp"
#include "engine/trailing_exit.hpp"
#include "engine/unknown_orders.hpp"
#include "storage/codec_settings.hpp"
#include "m4a_support.hpp"
#include "m4b_support.hpp"

#include <doctest/doctest.h>

#include <memory>
#include <string>
#include <vector>

namespace {

using namespace gt;
using core::BrokerType;
using core::Money;
using core::Px;
using core::Ratio;
using core::Shares;
using m4a::money;
using m4a::ny;
using m4a::px;
using m4a::ratio;
using m4a::tpe;

Shares sh(std::int64_t n) { return Shares::of(n); }

broker::BrokerAccountBalance tw_bal(Money bank, std::vector<broker::BrokerSettlement> rows) {
    broker::BrokerAccountBalance b;
    b.currency = "TWD";
    b.available_cash = bank;
    b.total_cash = bank;
    b.buy_settlements_prefunded = false;
    b.settlement_verified = true;
    b.settlement_rows = std::move(rows);
    for (const auto& r : b.settlement_rows) {
        b.pending_settlement = b.pending_settlement + r.amount;
        if (r.amount.is_negative()) b.pending_payable = b.pending_payable - r.amount;
        if (r.amount.is_positive()) b.pending_receivable = b.pending_receivable + r.amount;
    }
    return b;
}

storage::BotConfig make_basic_bot(const std::string& id, const std::string& sym, Px high = px("100"),
                                  Shares shares = Shares{}, Px avg = Px{}) {
    storage::BotConfig b;
    b.id = id;
    b.name = "Bot-" + sym;
    b.symbol = sym;
    b.reference_high = high;
    b.budget_usd = money("10000");
    b.total_shares = shares;
    b.avg_cost = avg;
    b.total_cost_basis = core::notional(avg, shares);
    b.status = shares.is_positive() ? core::BotStatus::Holding : core::BotStatus::Monitoring;
    storage::TrancheState tr;
    tr.index = 1;
    tr.drop_pct = ratio("5");
    tr.trigger_price = px("95");
    tr.allocated_usd = money("2000");
    tr.planned_shares = sh(10);
    tr.status = core::TrancheStatus::Waiting;
    b.tranches.push_back(tr);
    return b;
}

}  // namespace

TEST_SUITE("wave0.p5.trading") {
    TEST_CASE("P0-1: late fill atomically cancels or shrinks already-rolled next-day Queued comp") {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 16, 5), false);
        auto p = e.ctx->pools();
        p.broker_cash_usd = money("20000");
        p.balance_confirmed = true;
        e.ctx->save_pools(p, true);

        storage::OrderRecord o;
        o.id = "ord-p01-1";
        o.broker_order_id = "BRK-P01-1";
        o.symbol = "NVDA";
        o.action = core::Action::Buy;
        o.order_type = storage::OrderKind::Lmt;
        o.tif = storage::TifType::Day;
        o.leg_type = storage::LegType::Spot;
        o.quantity = sh(10);
        o.limit_price = px("100");
        o.status = core::OrderStatus::Cancelled;
        o.created_at = e.ctx->now_iso();
        e.ctx->db().save_order(o);

        storage::QueuedCompensationOrder c;
        c.id = "comp-p01-roll";
        c.source = storage::CompSource::Spot;
        c.symbol = "NVDA";
        c.action = core::Action::Buy;
        c.leg_type = storage::LegType::Spot;
        c.quantity = sh(10);
        c.budget_cap_usd = money("1005");
        c.original_trigger_price = px("100");
        c.max_buy_limit_price = px("100");
        c.status = core::CompStatus::Queued;
        c.rolled_order_ids = {"ord-p01-1"};
        c.target_et_date = "2026-12-09";
        c.created_at = e.ctx->now_iso();
        e.ctx->db().save_compensation_order(c, e.ctx->now_iso());

        // Partial late fill of 4 shares shrinks rolled comp to 6 shares
        broker::BrokerTradeStatus upd1;
        upd1.broker_order_id = "BRK-P01-1";
        upd1.symbol = "NVDA";
        upd1.action = core::Action::Buy;
        upd1.has_action = true;
        upd1.order_datetime_ms = e.clock.now_utc_ms();
        upd1.status = broker::TradeStatus::PartiallyFilled;
        upd1.order_qty = sh(10);
        upd1.filled_qty = sh(4);
        upd1.avg_fill_price = px("100");
        (void)engine::process_single_order_update(*e.ctx, upd1);
        auto after1 = e.ctx->db().get_compensation_order("comp-p01-roll");
        REQUIRE(after1.has_value());
        CHECK(after1->status == core::CompStatus::Queued);
        CHECK(after1->quantity == sh(6));

        // Final late fill of remaining 6 shares cancels rolled comp atomically
        broker::BrokerTradeStatus upd2 = upd1;
        upd2.status = broker::TradeStatus::Filled;
        upd2.filled_qty = sh(10);
        (void)engine::process_single_order_update(*e.ctx, upd2);
        auto after2 = e.ctx->db().get_compensation_order("comp-p01-roll");
        REQUIRE(after2.has_value());
        CHECK(after2->status == core::CompStatus::CancelledUser);
    }

    TEST_CASE("P0-2: custom-ETF bot orders never roll into single-stock comps and comp_exec/bot_eval fail closed") {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 10, 0), false);
        e.mock->quotes["AIETF"] = px("100");
        auto bot = make_basic_bot("bot-etf-p02", "AIETF", px("100"));
        bot.custom_etf_id = "etf-ai-1";
        e.ctx->db().save_bot(bot, e.ctx->now_iso());

        // on_order_session_expired must reject custom_etf_id / etf_basket_id orders (never roll into single-stock comp)
        storage::OrderRecord o;
        o.id = "ord-etf-p02";
        o.bot_id = bot.id;
        o.custom_etf_id = "etf-ai-1";
        o.symbol = "NVDA";
        o.action = core::Action::Buy;
        o.order_type = storage::OrderKind::Lmt;
        o.tif = storage::TifType::Day;
        o.leg_type = storage::LegType::ManualBot;
        o.quantity = sh(5);
        o.limit_price = px("100");
        o.status = core::OrderStatus::Expired;
        o.created_at = e.ctx->now_iso();
        CHECK_FALSE(engine::on_order_session_expired(*e.ctx, o).has_value());

        // bot_evaluate must refuse single-stock evaluation on custom_etf_id bot
        CHECK(engine::evaluate_bot(*e.ctx, *e.gw, bot.id).empty());

        // Rogue Queued Bot comp pointing at custom_etf_id bot must fail closed in process_compensation_queue
        storage::QueuedCompensationOrder rogue;
        rogue.id = "comp-rogue-p02";
        rogue.source = storage::CompSource::Bot;
        rogue.bot_id = bot.id;
        rogue.symbol = "AIETF";
        rogue.action = core::Action::Buy;
        rogue.leg_type = storage::LegType::Tranche;
        rogue.leg_index = 1;
        rogue.quantity = sh(10);
        rogue.original_trigger_price = px("95");
        rogue.status = core::CompStatus::Queued;
        rogue.created_at = e.ctx->now_iso();
        e.ctx->db().save_compensation_order(rogue, e.ctx->now_iso());

        (void)engine::process_compensation_queue(*e.ctx, *e.gw);
        auto after = e.ctx->db().get_compensation_order("comp-rogue-p02");
        REQUIRE(after.has_value());
        CHECK(after->status == core::CompStatus::Failed);
        CHECK(e.mock->place_calls == 0);
    }

    TEST_CASE("P1-01: TW post-10:00 failed T=0 debit retains payable & compute_safe_withdrawable fails closed on overdraft") {
        // 10:30 Taipei (after 10:00 T=0 cutoff): bank STILL has 100,000 while local_expected is 50,000 and T=0 is -50,000!
        m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 10, 30), false);
        auto p = e.ctx->pools();
        p.broker_cash_usd = money("50000");
        p.total_capital_usd = money("100000");
        p.balance_confirmed = true;
        e.ctx->save_pools(p, true);

        // Bank balance did NOT drop after 10:00 (still 100,000) -> T=0 debit of -50,000 has NOT executed yet!
        e.mock->balance = tw_bal(money("100000"), {{"2026-12-08", money("-50000"), 0, "TWD"}});
        e.mock->positions = std::vector<broker::BrokerPosition>{};
        const auto rec = engine::reconcile_positions(*e.ctx);
        CHECK(rec.at("positions_verified") == true);
        // Combined payable retains the -50,000 T=0 debit, so net broker cash = 50,000 matching local_expected 50,000!
        CHECK(rec.value("status", "") == "matched");

        // Now simulate local overdraft (local_broker = -10,000): compute_safe_withdrawable MUST fail closed to 0!
        p.broker_cash_usd = money("-10000");
        p.skimmed_cash_pool_usd = money("5000");
        e.ctx->save_pools(p, true);
        e.mock->balance = tw_bal(money("40000"), {{"2026-12-08", money("-50000"), 0, "TWD"}});
        const auto w = engine::compute_safe_withdrawable(*e.ctx, true);
        CHECK(w["safe_withdrawable_usd"].get<double>() == doctest::Approx(0.0));
        CHECK(w["safe_after_bots_usd"].get<double>() == doctest::Approx(0.0));
    }

    TEST_CASE("P1-02: tentative partial fill followed by real deal fill with lower avg corrects prev_filled without negative delta_gross") {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 10, 0), false);
        auto p = e.ctx->pools();
        p.broker_cash_usd = money("10000");
        p.balance_confirmed = true;
        e.ctx->save_pools(p, true);

        storage::OrderRecord o;
        o.id = "ord-p102";
        o.broker_order_id = "BRK-P102";
        o.symbol = "AAPL";
        o.action = core::Action::Buy;
        o.order_type = storage::OrderKind::Lmt;
        o.tif = storage::TifType::Day;
        o.leg_type = storage::LegType::Spot;
        o.quantity = sh(10);
        o.limit_price = px("100");
        o.status = core::OrderStatus::Submitted;
        o.created_at = e.ctx->now_iso();
        e.ctx->db().save_order(o);

        // Update 1: 5 shares filled without avg_fill_price -> tentative at limit 100
        broker::BrokerTradeStatus u1;
        u1.broker_order_id = "BRK-P102";
        u1.symbol = "AAPL";
        u1.action = core::Action::Buy;
        u1.has_action = true;
        u1.order_datetime_ms = e.clock.now_utc_ms();
        u1.status = broker::TradeStatus::PartiallyFilled;
        u1.order_qty = sh(10);
        u1.filled_qty = sh(5);
        (void)engine::process_single_order_update(*e.ctx, u1);
        auto mid = e.ctx->db().get_order_by_id("ord-p102");
        REQUIRE(mid.has_value());
        CHECK(mid->tentative_fill_price);

        // Update 2: 6 shares filled with real avg_fill_price = 80 (6*80=480 < 5*100=500 -> naive delta_gross would be -20!)
        broker::BrokerTradeStatus u2 = u1;
        u2.filled_qty = sh(6);
        u2.avg_fill_price = px("80");
        u2.exact_avg_fill_price = ratio("80");
        (void)engine::process_single_order_update(*e.ctx, u2);
        auto done = e.ctx->db().get_order_by_id("ord-p102");
        REQUIRE(done.has_value());
        CHECK_FALSE(done->tentative_fill_price);
        CHECK(done->filled_quantity == sh(6));
        CHECK(done->notional_usd == money("480"));
        auto pos = e.ctx->db().get_manual_position("AAPL");
        REQUIRE(pos.has_value());
        CHECK(pos->shares == sh(6));
        CHECK(pos->avg_cost == px("80"));
    }

    TEST_CASE("P1-03: unknown_orders rejects market wildcard against LMT, rejects out-of-window ts, matches TW custom_field") {
        m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 10, 0), false);
        storage::OrderRecord o;
        o.id = "ord-p103-tw";
        o.symbol = "2330";
        o.action = core::Action::Buy;
        o.order_type = storage::OrderKind::Lmt;
        o.tif = storage::TifType::Rod;
        o.leg_type = storage::LegType::Spot;
        o.quantity = sh(100);
        o.limit_price = px("1000");
        o.status = core::OrderStatus::Unknown;
        o.created_at = e.ctx->now_iso();
        e.ctx->db().save_order(o);

        // 1) Missing limit_price (market trade) must NOT wildcard-match onto LMT order
        broker::BrokerTradeStatus bad_mkt;
        bad_mkt.broker_order_id = "BRK-BAD-MKT";
        bad_mkt.symbol = "2330";
        bad_mkt.action = core::Action::Buy;
        bad_mkt.has_action = true;
        bad_mkt.order_qty = sh(100);
        bad_mkt.status = broker::TradeStatus::Submitted;
        e.mock->all_trades = {bad_mkt};
        CHECK(engine::reconcile_unknown_orders(*e.ctx).empty());

        // 2) Out-of-window timestamp (+300s) without custom_field must NOT match
        broker::BrokerTradeStatus bad_ts = bad_mkt;
        bad_ts.broker_order_id = "BRK-BAD-TS";
        bad_ts.limit_price = px("1000");
        bad_ts.order_datetime_ms = e.ctx->now_ms() + 300'000;
        e.mock->all_trades = {bad_ts};
        CHECK(engine::reconcile_unknown_orders(*e.ctx).empty());

        // 3) Exact TW custom_field tag matches unambiguously
        broker::BrokerTradeStatus good = bad_mkt;
        good.broker_order_id = "BRK-GOOD-TAG";
        good.limit_price = px("1000");
        good.custom_field = broker::tw_order_custom_field(o.id);
        good.order_datetime_ms = e.ctx->now_ms() + 5'000;
        e.mock->all_trades = {good};
        const auto matched = engine::reconcile_unknown_orders(*e.ctx);
        CHECK(matched.size() == 1U);
        auto linked = e.ctx->db().get_order_by_id("ord-p103-tw");
        REQUIRE(linked.has_value());
        CHECK(linked->broker_order_id == "BRK-GOOD-TAG");
    }

    TEST_CASE("P1-04: intraday live stale quote rejected in spot_orders & gateway fat-finger collar blocks extreme prices") {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 10, 30), false);
        auto p = e.ctx->pools();
        p.broker_cash_usd = money("50000");
        p.balance_confirmed = true;
        e.ctx->save_pools(p, true);

        feeds::Quote stale;
        stale.symbol = "NVDA";
        stale.price = px("100");
        stale.prev_close = px("100");
        stale.source = feeds::QuoteSource::ShioajiUs;
        stale.is_stale = true;
        e.mock->full_quotes["NVDA"] = stale;

        engine::ManualOrderRequest req;
        req.symbol = "NVDA";
        req.action = core::Action::Buy;
        req.order_type = storage::OrderKind::Lmt;
        req.quantity = sh(5);
        req.limit_price = px("100");
        CHECK_THROWS_AS((void)engine::place_spot_order(*e.ctx, *e.gw, req), engine::EngineError);

        // Fresh quote at $100, gateway submits LMT buy at $140 (> 1.25x) -> blocked by global gateway fat-finger guard
        feeds::Quote fresh = stale;
        fresh.is_stale = false;
        fresh.rth_session_ready = true;
        e.mock->full_quotes["NVDA"] = fresh;

        engine::SubmitIntent in;
        in.draft.symbol = "NVDA";
        in.draft.action = core::Action::Buy;
        in.draft.order_type = storage::OrderKind::Lmt;
        in.draft.tif = storage::TifType::Day;
        in.draft.leg_type = storage::LegType::Spot;
        in.draft.quantity = sh(5);
        in.draft.limit_price = px("140");
        const auto out = e.gw->submit(std::move(in));
        CHECK(out.kind == engine::SubmitKind::Blocked);
        CHECK(out.block_code == engine::BlockCode::PriceBand);
        CHECK(e.mock->place_calls == 0);
    }

    TEST_CASE("P1-05: RejectBackoff account-wide categories block across symbols and sides and survive per-symbol clear") {
        const auto prof = engine::make_profile(BrokerType::ShioajiLive, BrokerType::ShioajiLive);
        engine::RejectBackoff rb;
        (void)rb.record("AAPL", core::Action::Buy, core::RejectCategory::RateLimited, "429", 1'000'000);
        CHECK(rb.blocked("NVDA", core::Action::Sell, engine::OrderOrigin::Spot, 1'001'000, prof).has_value());
        rb.clear("AAPL", core::Action::Buy);
        CHECK(rb.blocked("MSFT", core::Action::Buy, engine::OrderOrigin::BotTranche, 1'002'000, prof).has_value());
    }

    TEST_CASE("P1-06/P1-07/P1-08: Kill Switch blocks strategy evaluation, recovery restores latch from DB, and marker epoch race is safe") {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 10, 30), false);
        e.mock->quotes["NVDA"] = px("90");
        auto bot = make_basic_bot("bot-ks", "NVDA", px("100"), sh(10), px("95"));
        e.ctx->db().save_bot(bot, e.ctx->now_iso());

        // P1-08: engage_and_mark + release synchronization
        CHECK(e.ctx->kill().engage_and_mark());
        CHECK(e.ctx->kill().marker_present());

        // P1-06: latched Kill Switch blocks evaluate_bot, drive_trailing_exit, evaluate_position_protections
        const auto q = e.mock->get_quote("NVDA");
        const auto sess = e.ctx->session();
        CHECK(engine::evaluate_bot(*e.ctx, *e.gw, bot.id).empty());
        CHECK(engine::drive_trailing_exit(*e.ctx, *e.gw, bot.id, q, sess, px("90"), true).empty());
        CHECK(engine::evaluate_position_protections(*e.ctx, *e.gw).empty());

        // P1-07: simulate process restart where memory latch is cold (false) while DB kill_switch=true -> recovery restores latch!
        e.ctx->kill().release();
        (void)e.ctx->db().set_kill_switch_only(true, e.ctx->now_iso());
        CHECK_FALSE(e.ctx->kill().latched());
        (void)engine::run_startup_recovery(*e.ctx);
        CHECK(e.ctx->kill().latched());
    }

    TEST_CASE("P1-09/P1-11/P1-12: protection relink |twleg|, mkt_open_reprice exclusion, and TW ex-div freeze") {
        m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 9, 10), false);
        e.mock->quotes["2330"] = px("1000");

        storage::ManualPosition mp;
        mp.symbol = "2330";
        mp.shares = sh(1000);
        mp.avg_cost = px("950");
        mp.total_cost_basis = money("950000");
        e.ctx->db().save_manual_position(mp, e.ctx->now_iso());

        engine::Json body = engine::Json::object();
        body["rules"] = engine::Json::array({engine::Json{
            {"id", "r1"},
            {"kind", "stop_loss"},
            {"trigger_price", 900.0},
            {"qty_pct", 100.0},
            {"status", "active"},
        }});
        const auto saved_plan = engine::save_position_protection_plan(*e.ctx, "2330", body);
        REQUIRE(!saved_plan.rules.empty());

        // P1-09: orphaned |twleg| order gets relinked on reconcile
        storage::OrderRecord orphan;
        orphan.id = "ord-pprot-orphan";
        orphan.broker_order_id = "BRK-PPROT-1";
        orphan.idempotency_key =
            "pprot:" + saved_plan.rules.front().id + ":" + std::to_string(saved_plan.rules.front().trigger_attempt) + "|twleg|0";
        orphan.symbol = "2330";
        orphan.action = core::Action::Sell;
        orphan.order_type = storage::OrderKind::Lmt;
        orphan.tif = storage::TifType::Rod;
        orphan.leg_type = storage::LegType::Spot;
        orphan.quantity = sh(1000);
        orphan.limit_price = px("895");
        orphan.status = core::OrderStatus::Submitted;
        orphan.created_at = e.ctx->now_iso();
        e.ctx->db().save_order(orphan);

        (void)engine::reconcile_position_protections(*e.ctx);
        auto after_relink = engine::get_position_protection(*e.ctx, "2330");
        REQUIRE(after_relink.has_value());
        CHECK(after_relink->rules.front().status == engine::ProtectionStatus::Triggered);
        CHECK(after_relink->rules.front().linked_order_ids.size() == 1U);

        // P1-11: drive_open_mkt_reprices must NOT hijack pprot:* orders
        orphan.mkt_reprice_anchor_price = px("900");
        e.ctx->db().save_order(orphan);
        CHECK(engine::drive_open_mkt_reprices(*e.ctx, *e.gw).empty());
        CHECK(e.mock->cancel_calls == 0);

        // P1-12: corp_action_exit_freeze blocks evaluate_position_protections
        orphan.status = core::OrderStatus::Cancelled;
        orphan.user_cancel_requested = false;
        orphan.closure_cancel_date = "2026-12-08";
        e.ctx->db().save_order(orphan);
        (void)engine::reconcile_position_protections(*e.ctx);
        auto rearmed = engine::get_position_protection(*e.ctx, "2330");
        REQUIRE(rearmed.has_value());
        CHECK(rearmed->rules.front().status == engine::ProtectionStatus::Active);

        e.mock->quotes["2330"] = px("850");  // below SL 900
        engine::set_corp_action_exit_freeze(*e.ctx, engine::prot_exit_freeze_key("2330"));
        CHECK(engine::evaluate_position_protections(*e.ctx, *e.gw).empty());
        CHECK(e.mock->place_calls == 0);
    }

    TEST_CASE("P1-13/P1-15/P1-16: update_bot preserves ETF tier fields, T3 reject requeues same comp, ETF exit allows unheld unquoted constituent") {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 10, 30), false);
        e.mock->quotes["NVDA"] = px("100");
        e.mock->quotes["AVGO"] = px("200");

        // Create custom ETF and verify P1-16: manual exit works even if unheld constituent AVGO has halted/missing quote
        engine::etf::CreateEtfRequest creq;
        creq.ticker = "AI-P5";
        creq.name = "AI P5";
        creq.constituents = {{"NVDA", ratio("50"), "輝達", "核心"}, {"AVGO", ratio("50"), "博通", "網通"}};
        const auto created = engine::etf::create_custom_etf(*e.ctx, creq);
        const std::string etf_id = created["id"].get<std::string>();

        feeds::Quote halted;
        halted.symbol = "AVGO";
        halted.price = Px{};
        halted.is_halted = true;
        e.mock->full_quotes["AVGO"] = halted;

        // P1-13 & P1-16: update_bot preserves etf_fired_date & etf_basket_id, and selling held NVDA is NOT blocked by unheld halted AVGO!
        auto bot = make_basic_bot("bot-etf-p13", "AI-P5", px("100"), sh(5), px("100"));
        bot.custom_etf_id = etf_id;
        storage::EtfConstituent ec1, ec2;
        ec1.symbol = "NVDA"; ec1.target_weight_pct = ratio("50"); ec1.shares = sh(5); ec1.avg_cost = px("100"); ec1.total_cost_basis = money("500");
        ec2.symbol = "AVGO"; ec2.target_weight_pct = ratio("50"); ec2.shares = sh(0);
        bot.etf_constituents = {ec1, ec2};
        storage::TakeProfitTierState t1;
        t1.tier = 1;
        t1.target_profit_pct = ratio("20");
        t1.sell_ratio_pct = ratio("30");
        t1.status = core::TierStatus::Waiting;
        t1.etf_fired_date = "2026-12-08";
        t1.etf_basket_id = "etfbask-keep";
        bot.tp_tiers.push_back(t1);
        e.ctx->db().save_bot(bot, e.ctx->now_iso());

        CHECK_NOTHROW(engine::etf::assert_etf_exit_sendable(*e.ctx, bot));

        engine::UpdateBotRequest ureq;
        ureq.name = "Renamed ETF Bot";
        const auto updated = engine::update_bot(*e.ctx, bot.id, ureq);
        REQUIRE(updated.has_value());
        auto reloaded = e.ctx->db().get_bot(bot.id);
        REQUIRE(reloaded.has_value());
        REQUIRE(!reloaded->tp_tiers.empty());
        CHECK(reloaded->tp_tiers.front().etf_fired_date == std::optional<std::string>("2026-12-08"));
        CHECK(reloaded->tp_tiers.front().etf_basket_id == std::optional<std::string>("etfbask-keep"));

        // P1-15: Tier 3 protective_exit counting rejection (RejectCategory::Other) re-queues on the SAME comp row!
        storage::QueuedCompensationOrder t3;
        t3.id = "comp-t3-p15";
        t3.source = storage::CompSource::Bot;
        t3.bot_id = bot.id;
        t3.symbol = "NVDA";
        t3.action = core::Action::Sell;
        t3.leg_type = storage::LegType::TpTier;
        t3.leg_index = 3;
        t3.quantity = sh(5);
        t3.original_trigger_price = px("95");
        t3.status = core::CompStatus::Processing;
        t3.created_at = e.ctx->now_iso();
        e.ctx->db().save_compensation_order(t3, e.ctx->now_iso());

        storage::OrderRecord rej_child;
        rej_child.id = "ord-t3-rej";
        rej_child.comp_id = t3.id;
        rej_child.idempotency_key = "comp:comp-t3-p15";
        rej_child.symbol = "NVDA";
        rej_child.action = core::Action::Sell;
        rej_child.order_type = storage::OrderKind::Lmt;
        rej_child.tif = storage::TifType::Day;
        rej_child.leg_type = storage::LegType::TpTier;
        rej_child.leg_index = 3;
        rej_child.quantity = sh(5);
        rej_child.limit_price = px("95");
        rej_child.status = core::OrderStatus::Rejected;
        rej_child.created_at = e.ctx->now_iso();
        e.ctx->db().save_order(rej_child);

        // Normal counting rejection is NOT requeued when allow_counting_retry=false
        CHECK_FALSE(engine::requeue_after_broker_reject(*e.ctx, t3, "broker rejected", core::Action::Sell,
                                                        core::RejectCategory::Other, false));
        // Protective Tier-3 exit counting rejection IS requeued on the SAME comp row when allow_counting_retry=true
        CHECK(engine::requeue_after_broker_reject(*e.ctx, t3, "broker rejected", core::Action::Sell,
                                                  core::RejectCategory::Other, true));
        auto t3_after = e.ctx->db().get_compensation_order("comp-t3-p15");
        REQUIRE(t3_after.has_value());
        CHECK(t3_after->status == core::CompStatus::Queued);
        CHECK(t3_after->retry_count == 1);
        auto child_after = e.ctx->db().get_order_by_id("ord-t3-rej");
        REQUIRE(child_after.has_value());
        CHECK_FALSE(child_after->comp_id.has_value());
    }
}
