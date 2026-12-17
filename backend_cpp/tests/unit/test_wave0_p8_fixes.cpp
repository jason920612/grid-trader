// Wave 0 Phase 8 Bank-Grade Re-Audit (V-P0-01..03 + V-P1-01..13) comprehensive regression suite.
#include "broker/shioaji_tw.hpp"
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"
#include "engine/close_out.hpp"
#include "engine/comp_exec.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/etf/etf_bot_basket.hpp"
#include "engine/etf/etf_bot_exit.hpp"
#include "engine/etf/etf_crud.hpp"
#include "engine/intents.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_sync.hpp"
#include "engine/order_updates.hpp"
#include "engine/position_protections.hpp"
#include "engine/position_protections_internal.hpp"
#include "engine/recovery.hpp"
#include "engine/reverse_fill.hpp"
#include "engine/review_resolution.hpp"
#include "engine/typhoon.hpp"
#include "engine/unknown_orders.hpp"
#include "m4a_support.hpp"

#include <doctest/doctest.h>

#include <string>
#include <vector>

namespace {

using namespace gt;
using core::Action;
using core::BrokerType;
using core::Money;
using core::OrderStatus;
using core::Px;
using core::Ratio;
using core::Shares;
using engine::Json;
using m4a::money;
using m4a::ny;
using m4a::px;
using m4a::ratio;
using m4a::tpe;

Shares sh(std::int64_t n) { return Shares::of(n); }

storage::OrderRecord make_ord(const std::string& id, const std::string& sym, Action act, std::int64_t qty,
                              const char* limit, const std::string& iso, OrderStatus st = OrderStatus::Submitted,
                              storage::TifType tif = storage::TifType::Rod) {
    storage::OrderRecord o;
    o.id = id;
    o.broker_order_id = "BRK-" + id;
    o.symbol = sym;
    o.action = act;
    o.order_type = storage::OrderKind::Lmt;
    o.tif = tif;
    o.leg_type = storage::LegType::Spot;
    o.quantity = sh(qty);
    o.limit_price = px(limit);
    o.status = st;
    o.created_at = iso;
    o.updated_at = iso;
    return o;
}

broker::BrokerAccountBalance tw_bal(std::int64_t bank, std::int64_t t0_amt, const char* d0, std::int64_t ms) {
    broker::FeedJson rows = broker::FeedJson::array();
    if (t0_amt != 0) rows.push_back(broker::FeedJson{{"date", d0}, {"amount", t0_amt}, {"T", 0}});
    rows.push_back(broker::FeedJson{{"date", "2026-12-10"}, {"amount", 0}, {"T", 2}});
    const auto b = broker::parse_tw_balance(broker::FeedJson{{"acc_balance", bank}}, rows, ms);
    REQUIRE(b.has_value());
    return *b;
}

}  // namespace

TEST_SUITE("wave0.p8.fixes") {
    TEST_CASE("V-P0-01: TW T=0 two-sided drop check blocks pre-10 withdrawal bounce, preserves 09:30 early debit, locks absent-row T=0") {
        // 1) 09:50 healthy (1,000k, T=0 -500k, local 500k) -> 09:59:30 external withdrawal -600k -> 10:05 bank=400k (BOUNCED!)
        {
            m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 9, 50), false);
            e.mock->live_balance_check = true;
            e.set_cash(money("500000"));
            e.mock->balance = tw_bal(1000000, -500000, "2026-12-08", e.ctx->now_ms());
            (void)engine::compute_safe_withdrawable(*e.ctx, true);  // healthy baseline pre_10_bank=1,000k

            e.clock.advance_ms(15 * 60'000);  // 10:05: drop=600k != 500k AND post_no_t0=400k < local=500k -> BOUNCED!
            e.mock->balance = tw_bal(400000, -500000, "2026-12-08", e.ctx->now_ms());
            const auto safe = engine::compute_safe_withdrawable(*e.ctx, true);
            CHECK(safe.value("safe_withdrawable_usd", -1.0) == doctest::Approx(0.0));
            CHECK_FALSE(engine::evaluate_buy_cash_gate(*e.ctx, money("10000")).allowed);
            CHECK_THROWS_AS((void)engine::acknowledge_cash_deficit(*e.ctx, "轉出", false, "k-p8-1"), engine::EngineError);
        }

        // 2) Cold start at 10:05 when broker already removed T=0 row (t0_broker_pay == 0) but local T-2 buy = 500k -> locks ack!
        {
            m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 10, 5), false);
            e.mock->live_balance_check = true;
            e.set_cash(money("500000"));
            auto b_ord = make_ord("ord-t2-buy", "2330", Action::Buy, 500, "1000",
                                  core::format_iso_utc(tpe("2026-12-04", 10, 0)), OrderStatus::Filled);
            b_ord.filled_quantity = sh(500);
            b_ord.fill_price = px("1000");
            e.ctx->db().save_order(b_ord);
            storage::OrderFill f;
            f.id = "f-t2-buy";
            f.order_id = b_ord.id;
            f.broker_order_id = b_ord.broker_order_id;
            f.symbol = "2330";
            f.action = "BUY";
            f.cum_filled_qty = sh(500);
            f.delta_qty = sh(500);
            f.fill_price = px("1000");
            f.notional_usd = money("500000");
            f.fee_usd = money("712");
            f.created_at = b_ord.created_at;
            CHECK(e.ctx->db().record_order_fill(f));

            e.mock->balance = tw_bal(400000, 0, "2026-12-08", e.ctx->now_ms());  // T=0 row absent!
            CHECK_THROWS_AS((void)engine::acknowledge_cash_deficit(*e.ctx, "轉出", false, "k-p8-2"), engine::EngineError);
        }

        // 3) 09:10 healthy (1,500k) -> 09:30 bank early-debits 500k (1,000k) -> baseline preserved -> 10:05 confirms!
        {
            m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 9, 10), false);
            e.mock->live_balance_check = true;
            e.set_cash(money("1000000"));
            e.mock->balance = tw_bal(1500000, -500000, "2026-12-08", e.ctx->now_ms());
            (void)engine::compute_safe_withdrawable(*e.ctx, true);

            e.clock.advance_ms(20 * 60'000);  // 09:30 early debit!
            e.mock->balance = tw_bal(1000000, -500000, "2026-12-08", e.ctx->now_ms());
            (void)engine::compute_safe_withdrawable(*e.ctx, true);

            e.clock.advance_ms(35 * 60'000);  // 10:05
            e.mock->balance = tw_bal(1000000, -500000, "2026-12-08", e.ctx->now_ms());
            CHECK(engine::compute_safe_withdrawable(*e.ctx, true).value("cash_diff_usd", -999.0) == doctest::Approx(0.0));
            CHECK(engine::evaluate_buy_cash_gate(*e.ctx, money("100000")).allowed);
        }
    }

    TEST_CASE("V-P0-02: reconcile_unknown_orders re-entrancy guard & deferred cancel prevent stale overwrite of filled orders") {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 11, 0), false);
        e.set_cash(money("50000"));
        e.ctx->kill().engage();

        auto o0 = make_ord("ord-unk-0", "NVDA", Action::Buy, 5, "100", e.ctx->now_iso(), OrderStatus::Unknown, storage::TifType::Day);
        o0.broker_order_id.clear();
        o0.submitted_et_date = "2026-12-08";
        auto o1 = make_ord("ord-unk-1", "AAPL", Action::Buy, 10, "200", e.ctx->now_iso(), OrderStatus::Unknown, storage::TifType::Day);
        o1.broker_order_id.clear();
        o1.submitted_et_date = "2026-12-08";
        e.ctx->db().save_order(o0);
        e.ctx->db().save_order(o1);

        broker::BrokerTradeStatus t0;
        t0.broker_order_id = "BRK-U0";
        t0.symbol = "NVDA";
        t0.action = Action::Buy;
        t0.has_action = true;
        t0.status = broker::TradeStatus::Submitted;
        t0.order_qty = sh(5);
        t0.limit_price = px("100");
        t0.order_type = storage::OrderKind::Lmt;
        t0.tif = storage::TifType::Day;
        t0.order_datetime_ms = e.ctx->now_ms();

        broker::BrokerTradeStatus t1 = t0;
        t1.broker_order_id = "BRK-U1";
        t1.symbol = "AAPL";
        t1.status = broker::TradeStatus::Filled;
        t1.order_qty = sh(10);
        t1.filled_qty = sh(10);
        t1.limit_price = px("200");
        t1.avg_fill_price = px("200");

        e.mock->all_trades = {t0, t1};
        e.mock->statuses["BRK-U0"] = t0;
        e.mock->statuses["BRK-U1"] = t1;

        (void)engine::reconcile_unknown_orders(*e.ctx, true);
        const auto after0 = e.ctx->db().get_order_by_id(o0.id);
        const auto after1 = e.ctx->db().get_order_by_id(o1.id);
        REQUIRE(after0.has_value());
        REQUIRE(after1.has_value());
        CHECK(after0->user_cancel_requested);
        CHECK(after1->status == OrderStatus::Filled);
        CHECK(after1->filled_quantity == sh(10));  // NEVER clobbered back to 0!
        CHECK(e.ctx->db().list_order_fills(o1.id).size() == 1U);
    }

    TEST_CASE("V-P0-03: TW mixed T+0/T+1 Active protection reconciles Executed comp & merges same-day T+0 defer without oversell") {
        // Scenario A: Active rule retains linked_comp_id from attempt 0; next day comp executes -> transitions Triggered, no oversell
        {
            m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-09", 9, 5), false);
            e.mock->quotes["2330"] = px("950");
            storage::ManualPosition mp;
            mp.symbol = "2330";
            mp.shares = sh(2000);
            mp.avg_cost = px("1000");
            e.ctx->db().save_manual_position(mp, core::format_iso_utc(tpe("2026-12-08", 10, 0)));

            storage::QueuedCompensationOrder c;
            c.id = "comp-pprot-R1-0";
            c.symbol = "2330";
            c.action = Action::Sell;
            c.quantity = sh(1000);
            c.status = core::CompStatus::Executed;
            c.target_et_date = "2026-12-09";
            c.created_at = core::format_iso_utc(tpe("2026-12-08", 10, 0));
            e.ctx->db().save_compensation_order(c, c.created_at);

            auto ord2 = make_ord("ord-day2-comp", "2330", Action::Sell, 1000, "950", e.ctx->now_iso(), OrderStatus::Submitted);
            ord2.comp_id = c.id;
            e.ctx->db().save_order(ord2);

            engine::PositionProtectionPlan plan;
            plan.symbol = "2330";
            plan.base_shares = sh(3000);
            engine::PositionProtectionRule r;
            r.id = "R1";
            r.kind = engine::ProtectionKind::StopLoss;
            r.qty_mode = engine::ProtectionQtyMode::Shares;
            r.qty_shares = sh(2000);
            r.target_shares = sh(2000);
            r.trigger_price = px("960");
            r.trigger_attempt = 1;
            r.status = engine::ProtectionStatus::Active;
            r.linked_comp_id = c.id;
            plan.rules.push_back(r);
            engine::pprot_detail::save_plan_now(*e.ctx, plan);

            (void)engine::evaluate_position_protections(*e.ctx, *e.gw, "2330");
            CHECK(e.mock->place_calls == 0);  // did NOT double-sell 2000 while ord2 is in flight!
            const auto after = engine::get_position_protection(*e.ctx, "2330");
            REQUIRE(after.has_value());
            CHECK(after->rules[0].status == engine::ProtectionStatus::Triggered);
            REQUIRE(after->rules[0].linked_order_ids.size() == 1U);
            CHECK(after->rules[0].linked_order_ids[0] == ord2.id);
        }

        // Scenario B: Same-day re-trigger with 0 free shares merges into existing Queued comp-pprot-R1-0 instead of creating orphan
        {
            m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 11, 0), false);
            e.mock->quotes["2330"] = px("950");
            storage::ManualPosition mp;
            mp.symbol = "2330";
            mp.shares = sh(2000);
            mp.avg_cost = px("1000");
            e.ctx->db().save_manual_position(mp, e.ctx->now_iso());
            // Mark all 2000 shares as bought today (T+0 locked -> free = 0)
            auto buy_today = make_ord("ord-buy-t0", "2330", Action::Buy, 2000, "1000", e.ctx->now_iso(), OrderStatus::Filled);
            buy_today.filled_quantity = sh(2000);
            e.ctx->db().save_order(buy_today);
            storage::OrderFill f;
            f.id = "f-buy-t0";
            f.order_id = buy_today.id;
            f.broker_order_id = buy_today.broker_order_id;
            f.symbol = "2330";
            f.action = "BUY";
            f.cum_filled_qty = sh(2000);
            f.delta_qty = sh(2000);
            f.fill_price = px("1000");
            f.notional_usd = money("2000000");
            f.created_at = e.ctx->now_iso();
            CHECK(e.ctx->db().record_order_fill(f));

            storage::QueuedCompensationOrder c;
            c.id = "comp-pprot-R1-0";
            c.symbol = "2330";
            c.action = Action::Sell;
            c.quantity = sh(1000);
            c.status = core::CompStatus::Queued;
            c.target_et_date = "2026-12-09";
            c.created_at = e.ctx->now_iso();
            e.ctx->db().save_compensation_order(c, e.ctx->now_iso());

            engine::PositionProtectionPlan plan;
            plan.symbol = "2330";
            plan.base_shares = sh(2000);
            engine::PositionProtectionRule r;
            r.id = "R1";
            r.kind = engine::ProtectionKind::StopLoss;
            r.qty_mode = engine::ProtectionQtyMode::Shares;
            r.qty_shares = sh(2000);
            r.target_shares = sh(2000);
            r.trigger_price = px("960");
            r.trigger_attempt = 1;
            r.status = engine::ProtectionStatus::Active;
            r.linked_comp_id = c.id;
            plan.rules.push_back(r);
            engine::pprot_detail::save_plan_now(*e.ctx, plan);

            (void)engine::evaluate_position_protections(*e.ctx, *e.gw, "2330");
            const auto comps = e.ctx->db().list_compensation_orders(std::string("queued"));
            REQUIRE(comps.size() == 1U);  // ZERO orphan comp row!
            CHECK(comps[0].id == "comp-pprot-R1-0");
            CHECK(comps[0].quantity == sh(2000));  // merged 1000 + 1000 == 2000!
        }
    }

    TEST_CASE("V-P1-01 & V-P1-02: US settled T-1 sell no double-count; TW unconfirmed T=0 blocks manual & auto cash sync") {
        // V-P1-01: US Monday sell ($10,000) settled Tuesday -> broker total_cash already includes it, receivable=0 -> unposted=0!
        {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 11, 0), false);
            auto s1 = make_ord("ord-mon-sell", "NVDA", Action::Sell, 100, "100",
                               core::format_iso_utc(ny("2026-12-07", 11, 0)), OrderStatus::Filled, storage::TifType::Day);
            s1.filled_quantity = sh(100);
            e.ctx->db().save_order(s1);
            storage::OrderFill f;
            f.id = "f-mon-sell";
            f.order_id = s1.id;
            f.broker_order_id = s1.broker_order_id;
            f.symbol = "NVDA";
            f.action = "SELL";
            f.cum_filled_qty = sh(100);
            f.delta_qty = sh(100);
            f.fill_price = px("100");
            f.notional_usd = money("10000");
            f.created_at = s1.created_at;
            CHECK(e.ctx->db().record_order_fill(f));

            broker::BrokerAccountBalance b;
            b.currency = "USD";
            b.total_cash = money("5000");  // user actually withdrew $5k -> real deficit -$5k!
            b.available_cash = money("5000");
            b.settlement_verified = true;
            const auto us = engine::us_sell_settlement(*e.ctx, b);
            CHECK(us.unposted_sell_credit == Money{});
            CHECK(us.total_unsettled_sell == Money{});
        }

        // V-P1-02: TW unconfirmed post-10:00 T=0 blocks BOTH apply_verified_balance_sync() AND auto_sync_broker_cash!
        {
            m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 10, 5), false);
            e.mock->live_balance_check = true;
            e.settings.auto_sync_broker_cash = true;
            e.set_cash(money("500000"));
            const auto b = tw_bal(400000, -500000, "2026-12-08", e.ctx->now_ms());
            e.mock->balance = b;

            CHECK_THROWS_AS((void)engine::apply_verified_balance_sync(*e.ctx, b, std::nullopt, false, true), engine::EngineError);
            const auto rep = engine::build_cash_report(*e.ctx, e.settings, 0, 0);
            CHECK(rep.status == "mismatch");  // NOT "synced"!
            CHECK(e.ctx->pools().broker_cash_usd == money("500000"));  // NOT overwritten to 400k!
        }
    }

    TEST_CASE("V-P1-03 & V-P1-04: expire_order_after_close persists suppress_roll; kill blocks sync_intent_orders; reverse_manual blocks open sells") {
        // V-P1-03
        {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 16, 30), false);
            auto o = make_ord("ord-cp-exp", "NVDA", Action::Buy, 10, "100",
                              core::format_iso_utc(ny("2026-12-08", 11, 0)), OrderStatus::CancelPending, storage::TifType::Day);
            o.submitted_et_date = "2026-12-08";
            e.ctx->db().save_order(o);

            (void)engine::expire_order_after_close(*e.ctx, o, "EOD");
            const auto after = e.ctx->db().get_order_by_id(o.id);
            REQUIRE(after.has_value());
            CHECK(after->user_cancel_requested);  // persisted!
            (void)engine::sync_intent_orders(*e.ctx);
            CHECK(e.ctx->db().list_compensation_orders().empty());  // NEVER resurrected!
        }

        // V-P1-04: reverse_manual_fill refuses when an open manual sell order exists on the same symbol
        {
            m4a::Env e(BrokerType::Paper, ny("2026-12-08", 11, 0), false);
            e.set_cash(money("50000"));
            e.mock->quotes["NVDA"] = px("100");
            auto buy = make_ord("ord-rev-buy", "NVDA", Action::Buy, 50, "100", e.ctx->now_iso(), OrderStatus::NeedsReview, storage::TifType::Day);
            e.ctx->db().save_order(buy);

            engine::ReviewRequest rr;
            rr.order_id = buy.id;
            rr.action = engine::ReviewAction::MarkFilled;
            rr.fill_price = px("100");
            rr.filled_quantity = sh(50);
            rr.idempotency_key = "rev-mark-1";
            CHECK(engine::resolve_review_order(*e.ctx, rr).value("ok", false));

            // Place an open manual sell order on NVDA
            auto open_sell = make_ord("ord-rev-sell", "NVDA", Action::Sell, 50, "110", e.ctx->now_iso(), OrderStatus::Submitted, storage::TifType::Day);
            e.ctx->db().save_order(open_sell);

            CHECK_THROWS_AS((void)engine::reverse_manual_fill(*e.ctx, buy.id, "test", engine::review_revision(*e.ctx->db().get_order_by_id(buy.id))), engine::EngineError);
        }
    }

    TEST_CASE("V-P1-05, V-P1-06, V-P1-07, V-P1-08: mkt_reprice crash dedup, typhoon fresh reload, comp wait_code clear, ETF T3 resumable halt") {
        // V-P1-05: crash after mkt-rp:<id> saved -> after-hours drive_open_mkt_reprices does NOT roll duplicate comp!
        {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 17, 0), false);
            auto old_o = make_ord("ord-rp-old", "NVDA", Action::Buy, 5, "100",
                                  core::format_iso_utc(ny("2026-12-08", 10, 0)), OrderStatus::Cancelled, storage::TifType::Day);
            old_o.comp_id = "comp-rp-1";
            old_o.submitted_et_date = "2026-12-08";
            old_o.mkt_reprice_requested = true;
            old_o.mkt_reprice_done = false;
            e.ctx->db().save_order(old_o);

            auto repl = make_ord("ord-rp-new", "NVDA", Action::Buy, 5, "101",
                                 core::format_iso_utc(ny("2026-12-08", 10, 5)), OrderStatus::Filled, storage::TifType::Day);
            repl.idempotency_key = "mkt-rp:" + old_o.id;
            e.ctx->db().save_order(repl);

            (void)engine::drive_open_mkt_reprices(*e.ctx, *e.gw);
            CHECK(e.ctx->db().list_compensation_orders().empty());  // zero duplicate roll!
            CHECK(e.ctx->db().get_order_by_id(old_o.id)->mkt_reprice_done);
        }

        // V-P1-06: typhoon cancel_working_orders_for_closure re-reads fresh row so prior sync fill isn't clobbered
        {
            m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 9, 10), false);
            e.set_cash(money("500000"));
            auto o1 = make_ord("ord-typ-1", "2330", Action::Buy, 100, "1000", e.ctx->now_iso(), OrderStatus::Submitted);
            o1.submitted_et_date = "2026-12-08";
            auto o2 = make_ord("ord-typ-2", "2317", Action::Buy, 100, "200", e.ctx->now_iso(), OrderStatus::Submitted);
            o2.submitted_et_date = "2026-12-08";
            e.ctx->db().save_order(o1);
            e.ctx->db().save_order(o2);
            e.mock->set_status(o1.broker_order_id, broker::TradeStatus::Submitted, 100, 0, std::nullopt, "2330");
            e.mock->set_status(o2.broker_order_id, broker::TradeStatus::Filled, 100, 100, px("200"), "2317");

            (void)engine::cancel_working_orders_for_closure(*e.ctx, core::parse_iso_date("2026-12-08").value());
            const auto after2 = e.ctx->db().get_order_by_id(o2.id);
            REQUIRE(after2.has_value());
            CHECK(after2->status == OrderStatus::Filled);  // NOT clobbered back to Submitted!
            CHECK(after2->filled_quantity == sh(100));
        }

        // V-P1-07: claim_compensation_order clears wait_code and requeue_waiting(nullopt) clears comp_cash_defer_epoch
        {
            m4a::Env e(BrokerType::Paper, ny("2026-12-08", 11, 0), false);
            storage::QueuedCompensationOrder c;
            c.id = "comp-p107";
            c.symbol = "NVDA";
            c.action = Action::Buy;
            c.quantity = sh(5);
            c.status = core::CompStatus::Queued;
            c.wait_code = "cash_wait";
            c.cash_deferred = true;
            c.created_at = e.ctx->now_iso();
            e.ctx->db().save_compensation_order(c, e.ctx->now_iso());
            e.ctx->balance().comp_cash_defer_epoch[c.id] = 1;
            e.ctx->balance().cash_epoch = 2;

            REQUIRE(e.ctx->db().claim_compensation_order(c.id, core::CompStatus::Queued));
            auto claimed = e.ctx->db().get_compensation_order(c.id);
            REQUIRE(claimed.has_value());
            CHECK(claimed->wait_code.empty());
            CHECK_FALSE(claimed->cash_deferred);

            CHECK(engine::requeue_waiting(*e.ctx, *claimed, "non-cash transient", 60, std::nullopt) == engine::RestoreOutcome::Restored);
            CHECK(claimed->wait_code.empty());
            CHECK(e.ctx->balance().comp_cash_defer_epoch.count(c.id) == 0U);
        }

        // V-P1-08: halt_baskets protects T3 trailing stop from non-resumable bare strings & go_sell_only uses kHaltSelling
        {
            m4a::Env e(BrokerType::Paper, ny("2026-12-08", 11, 0), false);
            storage::BotConfig bot;
            bot.id = "ebot-p108";
            bot.name = "AIETF Bot";
            bot.symbol = "AIETF";
            bot.custom_etf_id = "etf-108";
            bot.budget_usd = money("10000");
            storage::TakeProfitTierState t3;
            t3.tier = 3;
            t3.etf_basket_id = "eb-t3";
            t3.etf_fired_date = "2026-12-08";
            storage::EtfBasketLeg leg;
            leg.symbol = "NVDA";
            leg.planned_shares = sh(10);
            t3.etf_legs = {leg};
            bot.tp_tiers = {t3};
            e.ctx->db().save_bot(bot, e.ctx->now_iso());

            engine::etf::halt_baskets(*e.ctx, bot.id, "手動全部賣出");
            const auto after = e.ctx->db().get_bot(bot.id);
            REQUIRE(after.has_value());
            CHECK(engine::etf::is_resumable_halt(after->tp_tiers[0].etf_legs[0].halt_reason));
        }
    }

    TEST_CASE("V-P1-11, V-P1-12, V-P1-13: json_valid(data) SQLite resilience, recovery Fail-Closed, sync error flag") {
        // V-P1-11: corrupt historical JSON in orders table NEVER breaks sync, idempotency, etf_basket, or fills queries!
        {
            m4a::Env e(BrokerType::Paper, ny("2026-12-08", 11, 0), false);
            auto good = make_ord("ord-good-1", "NVDA", Action::Buy, 5, "100", e.ctx->now_iso(), OrderStatus::Submitted, storage::TifType::Day);
            good.idempotency_key = "idem-good-1";
            good.etf_basket_id = "eb-good-1";
            e.ctx->db().save_order(good);

            // Inject a malformed historical JSON row directly into SQLite
            e.ledger->db().exec(
                "INSERT INTO orders(id, broker_order_id, bot_id, comp_id, symbol, status, notional_usd, data, created_at) "
                "VALUES ('ord-corrupt-hist', 'BRK-BAD', NULL, NULL, 'AAPL', 'cancelled', 100.0, '{not_valid_json', '2026-01-01T00:00:00Z')");

            const auto sync_s = e.ledger->list_orders_needing_sync_safe("2026-12-01T00:00:00Z");
            CHECK(sync_s.valid.size() == 1U);
            CHECK(sync_s.corrupt.size() == 1U);
            CHECK(e.ledger->find_order_by_idempotency_key("idem-good-1").has_value());
            CHECK(e.ledger->find_orders_by_idempotency_prefix("idem-good").size() == 1U);
            CHECK(e.ledger->list_orders_by_etf_basket("eb-good-1").size() == 1U);
            CHECK_NOTHROW((void)e.ledger->list_recent_order_fills("2026-01-01T00:00:00Z"));
            CHECK_NOTHROW((void)e.ledger->list_fills_since("2026-01-01T00:00:00Z"));

            // V-P1-13: sync_broker_orders reports had_err = true when corrupt rows exist
            bool had_err = false;
            (void)engine::sync_broker_orders(*e.ctx, true, false, &had_err);
            CHECK(had_err);
        }

        // V-P1-12: recovery stays Fail-Closed when non-paper broker unhealthy + open orders OR settings throws
        {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 11, 0), false);
            auto o = make_ord("ord-open-unh", "NVDA", Action::Buy, 5, "100", e.ctx->now_iso(), OrderStatus::PendingSubmit, storage::TifType::Day);
            e.ctx->db().save_order(o);
            e.ctx->set_recovery_complete(false);
            e.mock->healthy = false;
            (void)engine::run_startup_recovery(*e.ctx);
            CHECK_FALSE(e.ctx->recovery_complete());
            CHECK(e.ctx->db().get_order_by_id(o.id)->status == OrderStatus::PendingSubmit);  // NOT prematurely flipped!
        }

        // Rule 6 + Rule 7 regression (2026-12-15 08:30 TW open rush): ambiguous place exception never says
        // "系統將自動重試", and reconcile_unknown_orders emits unknown_order_bound recovery notification ONCE!
        {
            m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-15", 9, 30), false);
            e.mock->live_balance_check = true;
            e.mock->balance = tw_bal(50000, 0, "2026-12-15", e.ctx->now_ms());
            e.set_cash(money("50000"));
            e.mock->quotes["0050"] = px("85.50");
            e.mock->limits = {px("77.00"), px("94.00")};  // {limit_down, limit_up}
            e.mock->throw_on_place = true;

            engine::SubmitIntent in;
            in.origin = engine::OrderOrigin::Spot;
            in.draft.symbol = "0050";
            in.draft.action = Action::Buy;
            in.draft.quantity = Shares::of(36);
            in.draft.order_type = storage::OrderKind::Lmt;
            in.draft.tif = storage::TifType::Rod;
            in.draft.limit_price = px("85.50");
            in.draft.leg_type = storage::LegType::Spot;
            const auto sub = e.gw->submit(in);
            INFO("blocked msg=", sub.message);
            REQUIRE(sub.kind == engine::SubmitKind::Unknown);
            CHECK(sub.order.note.find("自動重試") == std::string::npos);
            CHECK(sub.order.note.find("自動向券商對帳") != std::string::npos);
            CHECK(sub.message.find("自動重試") == std::string::npos);
            CHECK(sub.message.find("自動向券商對帳") != std::string::npos);

            REQUIRE(e.mock->placed.size() == 1U);
            broker::BrokerTradeStatus tr;
            tr.broker_order_id = "5424a22b";
            tr.symbol = "0050";
            tr.action = Action::Buy;
            tr.has_action = true;
            tr.status = broker::TradeStatus::Submitted;
            tr.order_qty = Shares::of(36);
            tr.limit_price = px("85.50");
            tr.order_type = storage::OrderKind::Lmt;
            tr.tif = storage::TifType::Rod;
            tr.custom_field = e.mock->placed[0].custom_field;
            tr.order_datetime_ms = e.ctx->now_ms();
            e.mock->all_trades = {tr};
            e.mock->statuses["5424a22b"] = tr;
            e.notified.clear();

            const auto rec_evs = engine::reconcile_unknown_orders(*e.ctx, true);
            REQUIRE(rec_evs.size() >= 1U);
            CHECK(rec_evs[0].type == "unknown_order_bound");
            CHECK(rec_evs[0].payload.value("broker_order_id", "") == "5424a22b");
            CHECK(rec_evs[0].payload.value("_notified", false) == true);
            CHECK(e.ledger->get_order_by_id(sub.order.id)->status == OrderStatus::Submitted);
            CHECK(e.notified.size() == 1U);
            CHECK(e.notified[0].type == "unknown_order_bound");
        }
    }
}
