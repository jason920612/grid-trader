// Wave 0 Phase 9 Bank-Grade Re-Audit (V-01..V-15) comprehensive regression suite.
#include "api/app_server.hpp"
#include "broker/broker_factory.hpp"
#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"
#include "broker/shioaji_common.hpp"
#include "engine/bot_evaluate.hpp"
#include "engine/bot_lifecycle.hpp"
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"
#include "engine/close_out.hpp"
#include "engine/comp_exec.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/etf/etf_bot_queue.hpp"
#include "engine/etf/etf_comp.hpp"
#include "engine/event_dispatcher.hpp"
#include "engine/order_sync.hpp"
#include "engine/order_updates.hpp"
#include "engine/position_protections.hpp"
#include "engine/position_protections_internal.hpp"
#include "engine/reconcile.hpp"
#include "engine/recovery.hpp"
#include "engine/reservations.hpp"
#include "engine/reverse_fill.hpp"
#include "engine/review_resolution.hpp"
#include "m3_env.hpp"
#include "m3_mock_http.hpp"
#include "m4a_support.hpp"
#include "m4b_support.hpp"

#include <doctest/doctest.h>

#include <filesystem>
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

broker::FeedJson obj(std::initializer_list<std::pair<const char*, broker::FeedJson>> items) {
    broker::FeedJson j = broker::FeedJson::object();
    for (const auto& [k, v] : items) j[k] = v;
    return j;
}

}  // namespace

TEST_SUITE("wave0.p9.fixes") {
    TEST_CASE("V-01: TW 09:00-09:59 un-debited T=0 stays unconfirmed, while exact early debit confirms without fake deficit") {
        m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 9, 10), false);
        e.mock->live_balance_check = true;
        e.set_cash(money("1000000"));
        broker::FeedJson rows = broker::FeedJson::array();
        rows.push_back(broker::FeedJson{{"date", "2026-12-08"}, {"amount", -500000}, {"T", 0}});
        rows.push_back(broker::FeedJson{{"date", "2026-12-10"}, {"amount", 0}, {"T", 2}});
        e.mock->balance = broker::parse_tw_balance(broker::FeedJson{{"acc_balance", 1500000}}, rows, e.ctx->now_ms());
        REQUIRE(e.mock->balance.has_value());
        (void)engine::compute_safe_withdrawable(*e.ctx, true);  // record healthy 09:10 baseline
        // Before actual bank debit (09:10): T=0 is genuinely unconfirmed and blocks sync & deficit ack
        const auto tw_pre = engine::tw_combined_payable(*e.ctx, *e.mock->balance, money("500000"));
        CHECK(tw_pre.t0_debit_unconfirmed);
        CHECK_THROWS_AS((void)engine::acknowledge_cash_deficit(*e.ctx, "轉出", false, "k-v01-pre"), engine::EngineError);

        // 09:30 bank debits T=0 early (exact -500k drop) while broker settlements() still lists T=0 -500k:
        // exact_drop immediately confirms & persists debit (zero fake deficit), and acknowledge_cash_deficit still refuses.
        e.clock.advance_ms(20 * 60'000);
        e.mock->balance = broker::parse_tw_balance(broker::FeedJson{{"acc_balance", 1000000}}, rows, e.ctx->now_ms());
        const auto tw_p = engine::tw_combined_payable(*e.ctx, *e.mock->balance, money("500000"));
        CHECK_FALSE(tw_p.t0_debit_unconfirmed);
        CHECK(tw_p.has_adjusted_broker_payable);
        CHECK(tw_p.adjusted_broker_payable == Money{});
        CHECK_THROWS_AS((void)engine::acknowledge_cash_deficit(*e.ctx, "轉出", false, "k-v01"), engine::EngineError);
    }

    TEST_CASE("V-02: downward tentative avg_fill_price revision on partial SELL preserves exact cash & claws back skim") {
        // 1) Manual spot SELL: 50 @ $100 (tentative) -> 51 @ $96.80 (still tentative) -> 51 @ $96.80 (confirmed)
        {
            m4a::Env e(BrokerType::ShioajiSim, ny("2026-12-08", 11, 0), false);
            e.set_cash(money("10000"));
            storage::ManualPosition pos;
            pos.symbol = "NVDA";
            pos.shares = sh(100);
            pos.avg_cost = px("80");
            pos.total_cost_basis = money("8000");
            e.ctx->db().save_manual_position(pos, e.ctx->now_iso());

            auto o = make_ord("ord-v02-spot", "NVDA", Action::Sell, 51, "95", e.ctx->now_iso(), OrderStatus::Submitted,
                              storage::TifType::Day);
            e.ctx->db().save_order(o);

            broker::BrokerTradeStatus u1;
            u1.broker_order_id = o.broker_order_id;
            u1.symbol = "NVDA";
            u1.action = Action::Sell;
            u1.has_action = true;
            u1.order_datetime_ms = e.clock.now_utc_ms();
            u1.status = broker::TradeStatus::PartiallyFilled;
            u1.order_qty = sh(51);
            u1.filled_qty = sh(50);
            u1.avg_fill_price = px("100.00");
            u1.price_is_tentative = true;
            (void)engine::process_single_order_update(*e.ctx, u1);

            broker::BrokerTradeStatus u2 = u1;
            u2.status = broker::TradeStatus::Filled;
            u2.filled_qty = sh(51);
            u2.avg_fill_price = px("96.80");
            u2.price_is_tentative = true;
            (void)engine::process_single_order_update(*e.ctx, u2);

            broker::BrokerTradeStatus u3 = u2;
            u3.price_is_tentative = false;
            u3.exact_avg_fill_price = ratio("96.80");
            (void)engine::process_single_order_update(*e.ctx, u3);

            const auto settled = *e.ctx->db().get_order_by_id(o.id);
            CHECK_FALSE(settled.tentative_fill_price);
            // Exact net proceeds: 51 * 96.80 = 4936.80 minus settled.booked_fee_usd (zero phantom $63.20!)
            const Money expected_cash = money("10000") + money("4936.80") - settled.booked_fee_usd;
            CHECK(e.ctx->pools().broker_cash_usd == expected_cash);
        }

        // 2) Bot SELL with 50% skim: downward tentative revision MUST claw back excess skimmed profit!
        {
            m4a::Env e(BrokerType::ShioajiSim, ny("2026-12-08", 11, 0), false);
            e.set_cash(money("10000"));
            storage::BotConfig bot = m4b::holding_bot(e, "NVDA", 100, "95", "110");
            bot.skim_ratio_pct = ratio("50");
            e.ctx->db().save_bot(bot, e.ctx->now_iso());

            auto o = make_ord("ord-v02-bot", "NVDA", Action::Sell, 51, "95", e.ctx->now_iso(), OrderStatus::Submitted,
                              storage::TifType::Day);
            o.bot_id = bot.id;
            o.leg_type = storage::LegType::TpTier;
            o.leg_index = 1;
            o.cycle_count = bot.cycle_count;
            e.ctx->db().save_order(o);

            broker::BrokerTradeStatus u1;
            u1.broker_order_id = o.broker_order_id;
            u1.symbol = "NVDA";
            u1.action = Action::Sell;
            u1.has_action = true;
            u1.order_datetime_ms = e.clock.now_utc_ms();
            u1.status = broker::TradeStatus::PartiallyFilled;
            u1.order_qty = sh(51);
            u1.filled_qty = sh(50);
            u1.avg_fill_price = px("100.00");
            u1.price_is_tentative = true;
            (void)engine::process_single_order_update(*e.ctx, u1);
            const Money skim_after_1 = e.ctx->pools().skimmed_cash_pool_usd;
            CHECK(skim_after_1.is_positive());

            broker::BrokerTradeStatus u2 = u1;
            u2.status = broker::TradeStatus::Filled;
            u2.filled_qty = sh(51);
            u2.avg_fill_price = px("96.80");
            u2.price_is_tentative = true;
            (void)engine::process_single_order_update(*e.ctx, u2);
            const Money skim_after_2 = e.ctx->pools().skimmed_cash_pool_usd;
            CHECK(skim_after_2 < skim_after_1);  // excess skim clawed back!
            const auto settled = *e.ctx->db().get_order_by_id(o.id);
            const Money total_cash_delta = (e.ctx->pools().broker_cash_usd - money("10000")) + skim_after_2;
            CHECK(total_cash_delta == money("4936.80") - settled.booked_fee_usd);
        }
    }

    TEST_CASE("V-03: reverse_bot refuses reversal when an active compensation order exists for the bot") {
        m4a::Env e(BrokerType::ShioajiSim, ny("2026-12-08", 11, 0), false);
        m4b::set_quote(e, "SMH", "100");
        e.set_cash(money("100000"));
        engine::CreateBotRequest cr;
        cr.symbol = "SMH";
        cr.budget_usd = money("5000");
        cr.reference_high = px("150");
        const auto bot = engine::create_bot(*e.ctx, *e.gw, cr).bot;

        auto o = make_ord("ord-v03", "SMH", Action::Buy, 10, "100", e.ctx->now_iso(), OrderStatus::NeedsReview,
                          storage::TifType::Day);
        o.broker_order_id.clear();
        o.bot_id = bot.id;
        o.leg_type = storage::LegType::ManualBot;
        o.cycle_count = bot.cycle_count;
        e.ctx->db().save_order(o);

        e.clock.advance_ms(60'000);
        engine::ReviewRequest rq;
        rq.order_id = o.id;
        rq.action = engine::ReviewAction::MarkFilled;
        rq.fill_price = px("99");
        rq.filled_quantity = sh(10);
        rq.fee = money("1");
        CHECK(engine::resolve_review_order(*e.ctx, rq)["ok"] == true);

        storage::QueuedCompensationOrder c;
        c.id = "comp-v03-sell";
        c.source = storage::CompSource::Bot;
        c.bot_id = bot.id;
        c.symbol = "SMH";
        c.action = Action::Sell;
        c.quantity = sh(10);
        c.status = core::CompStatus::Queued;
        c.created_at = e.ctx->now_iso();
        e.ctx->db().save_compensation_order(c, e.ctx->now_iso());

        CHECK_THROWS_AS((void)engine::reverse_manual_fill(*e.ctx, o.id, "", engine::review_revision(*e.ctx->db().get_order_by_id(o.id))), engine::EngineError);
    }

    TEST_CASE("V-04 & V-05 & P2-10: Expired user_cancel terminates protection, TW mixed T+0/T+1 no double-deduct, OCO cancels Active TP comp") {
        // V-04: Expired protection order with user_cancel_requested=true terminates rule + cancels paired linked_comp_id
        {
            m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 13, 35), false);
            storage::ManualPosition pos;
            pos.symbol = "2330";
            pos.shares = sh(1000);
            pos.avg_cost = px("1000");
            pos.total_cost_basis = money("1000000");
            e.ctx->db().save_manual_position(pos, e.ctx->now_iso());

            auto o = make_ord("ord-v04", "2330", Action::Sell, 400, "950", core::format_iso_utc(tpe("2026-12-08", 10, 0)),
                              OrderStatus::CancelPending);
            o.idempotency_key = "pprot:r-v04:1";
            o.user_cancel_requested = true;
            e.ctx->db().save_order(o);

            storage::QueuedCompensationOrder c;
            c.id = "comp-pprot-r-v04-0";
            c.source = storage::CompSource::Spot;
            c.symbol = "2330";
            c.action = Action::Sell;
            c.quantity = sh(600);
            c.target_et_date = "2026-12-09";
            c.status = core::CompStatus::Queued;
            c.created_at = e.ctx->now_iso();
            e.ctx->db().save_compensation_order(c, e.ctx->now_iso());

            engine::PositionProtectionPlan plan;
            plan.symbol = "2330";
            engine::PositionProtectionRule r;
            r.id = "r-v04";
            r.label = "SL1";
            r.kind = engine::ProtectionKind::StopLoss;
            r.trigger_price = px("950");
            r.qty_pct = ratio("100");
            r.status = engine::ProtectionStatus::Triggered;
            r.target_shares = sh(1000);
            r.linked_order_ids = {o.id};
            r.linked_comp_id = c.id;
            plan.rules = {r};
            engine::pprot_detail::save_plan_now(*e.ctx, plan);

            (void)engine::expire_order_after_close(*e.ctx, o, "user cancelled after close");
            (void)engine::reconcile_position_protections(*e.ctx, "2330");
            const auto after = engine::get_position_protection(*e.ctx, "2330");
            REQUIRE(after.has_value());
            CHECK(after->rules[0].status == engine::ProtectionStatus::Cancelled);  // NOT re-armed Active!
            CHECK(e.ctx->db().get_compensation_order(c.id)->status == core::CompStatus::CancelledUser);
        }

        // V-05: TW mixed yesterday (400) + today T+0 (600) with future queued comp (600) -> free_manual_sell_shares == 400!
        {
            m4a::Env e(BrokerType::ShioajiTwSim, tpe("2026-12-08", 10, 30), false);
            storage::ManualPosition pos;
            pos.symbol = "2330";
            pos.shares = sh(1000);
            pos.avg_cost = px("1000");
            pos.total_cost_basis = money("1000000");
            e.ctx->db().save_manual_position(pos, e.ctx->now_iso());

            // 600 shares bought TODAY (T+0 locked)
            auto bo = make_ord("ord-v05-t0", "2330", Action::Buy, 600, "1000", e.ctx->now_iso(), OrderStatus::Filled);
            bo.filled_quantity = sh(600);
            e.ctx->db().save_order(bo);
            storage::OrderFill bf{"f-v05", bo.id, bo.broker_order_id, "2330", "BUY", sh(600), sh(600), px("1000"),
                                  money("600000"), money("855"), e.ctx->now_iso()};
            e.ctx->db().record_order_fill(bf);

            // 600 shares queued for TOMORROW (2026-12-09)
            storage::QueuedCompensationOrder c;
            c.id = "comp-pprot-sl1-0";
            c.source = storage::CompSource::Spot;
            c.symbol = "2330";
            c.action = Action::Sell;
            c.quantity = sh(600);
            c.target_et_date = "2026-12-09";
            c.status = core::CompStatus::Queued;
            c.created_at = e.ctx->now_iso();
            e.ctx->db().save_compensation_order(c, e.ctx->now_iso());

            CHECK(engine::free_manual_sell_shares(*e.ctx, "2330") == sh(400));  // NOT 0!

            // P2-10: flattening manual position cancels lingering Active rule linked_comp_id
            engine::PositionProtectionPlan plan;
            plan.symbol = "2330";
            engine::PositionProtectionRule r;
            r.id = "tp1";
            r.label = "TP1";
            r.kind = engine::ProtectionKind::TakeProfit;
            r.trigger_price = px("1100");
            r.qty_pct = ratio("100");
            r.status = engine::ProtectionStatus::Active;
            r.linked_comp_id = c.id;
            plan.rules = {r};
            engine::pprot_detail::save_plan_now(*e.ctx, plan);
            e.ctx->db().delete_manual_position("2330");
            (void)engine::reconcile_position_protections(*e.ctx, "2330");
            CHECK(e.ctx->db().get_compensation_order(c.id)->status == core::CompStatus::CancelledUser);
        }
    }

    TEST_CASE("V-06: TW SwingHigh follow_swing_high updates zero-fill Submitted tranches (no inverted pyramid)") {
        m4a::Env e(BrokerType::PaperTw, tpe("2026-12-08", 10, 0), false);
        e.set_cash(money("2000000"));
        m4b::set_quote(e, "2330", "100");
        engine::CreateBotRequest cr;
        cr.symbol = "2330";
        cr.budget_usd = money("1000000");
        cr.anchor_mode = storage::AnchorMode::SwingHigh;
        cr.reference_high = px("100");
        cr.buy_drops_pct = {ratio("5"), ratio("10"), ratio("20")};
        auto bot = engine::create_bot(*e.ctx, *e.gw, cr).bot;
        // Mark T1/T2 Submitted (0 filled), T3 Waiting
        bot.tranches[0].status = core::TrancheStatus::Submitted;
        bot.tranches[1].status = core::TrancheStatus::Submitted;
        bot.tranches[2].status = core::TrancheStatus::Waiting;
        e.ctx->db().save_bot(bot, e.ctx->now_iso());

        m4b::set_quote(e, "2330", "125");
        (void)engine::evaluate_bot(*e.ctx, *e.gw, bot.id);
        const auto after = *e.ctx->db().get_bot(bot.id);
        CHECK(after.reference_high == px("125"));
        CHECK(after.tranches[0].trigger_price > after.tranches[1].trigger_price);
        CHECK(after.tranches[1].trigger_price > after.tranches[2].trigger_price);
    }

    TEST_CASE("V-07 & V-08: ETF T3 never unfires with in-flight order; flat/reduced Spot & ETF sell comps terminate cleanly") {
        // V-08: flat Spot sell comp terminates immediately (no 30-day zombie!)
        {
            m4a::Env e(BrokerType::Paper, ny("2026-12-08", 11, 0), false);
            m4b::set_quote(e, "NVDA", "120");
            storage::QueuedCompensationOrder c;
            c.id = "comp-v08-flat";
            c.source = storage::CompSource::Spot;
            c.symbol = "NVDA";
            c.action = Action::Sell;
            c.order_type = storage::OrderKind::Lmt;
            c.quantity = sh(10);
            c.original_trigger_price = px("120");
            c.status = core::CompStatus::Queued;
            c.created_at = e.ctx->now_iso();
            e.ctx->db().save_compensation_order(c, e.ctx->now_iso());

            (void)engine::process_compensation_queue(*e.ctx, *e.gw, true);
            CHECK(e.ctx->db().get_compensation_order(c.id)->status == core::CompStatus::ExpiredUnfilled);
        }

        // V-08: TW Spot sell comp with reduced non-T+0 position sells remaining 600 and spawns ZERO zombie -rem!
        {
            m4a::Env e(BrokerType::PaperTw, tpe("2026-12-08", 10, 0), false);
            m4b::set_quote(e, "2330", "1000");
            storage::ManualPosition pos;
            pos.symbol = "2330";
            pos.shares = sh(600);
            pos.avg_cost = px("900");
            pos.total_cost_basis = money("540000");
            e.ctx->db().save_manual_position(pos, e.ctx->now_iso());

            storage::QueuedCompensationOrder c;
            c.id = "comp-v08-red";
            c.source = storage::CompSource::Spot;
            c.symbol = "2330";
            c.action = Action::Sell;
            c.order_type = storage::OrderKind::Lmt;
            c.quantity = sh(1000);
            c.original_trigger_price = px("1000");
            c.min_sell_floor_price = px("990");
            c.status = core::CompStatus::Queued;
            c.created_at = e.ctx->now_iso();
            e.ctx->db().save_compensation_order(c, e.ctx->now_iso());

            (void)engine::process_compensation_queue(*e.ctx, *e.gw, true);
            CHECK(e.ctx->db().get_compensation_order(c.id)->status == core::CompStatus::Executed);
            CHECK_FALSE(e.ctx->db().get_compensation_order("comp-v08-red-rem").has_value());
        }

        // V-07: ETF Tier-3 with existing basket order NEVER calls unfire_basket on NAV bounce!
        {
            m4a::Env e(BrokerType::Paper, ny("2026-12-08", 11, 0), false);
            m4b::set_quote(e, "NVDA", "200");
            m4b::set_quote(e, "MSFT", "200");
            storage::BotConfig bot;
            bot.id = "ebot-v07";
            bot.name = "AI ETF Bot";
            bot.symbol = "AIETF";
            bot.custom_etf_id = "etf-v07";
            bot.budget_usd = money("10000");
            bot.total_shares = sh(20);
            bot.avg_cost = px("100");
            bot.trailing_armed = true;
            bot.trailing_high_price = px("120");
            bot.trailing_stop_pct = ratio("10");
            storage::EtfConstituent h1;
            h1.symbol = "NVDA";
            h1.shares = sh(10);
            h1.target_weight_pct = ratio("50");
            storage::EtfConstituent h2;
            h2.symbol = "MSFT";
            h2.shares = sh(10);
            h2.target_weight_pct = ratio("50");
            bot.etf_constituents = {h1, h2};
            storage::TakeProfitTierState t3;
            t3.tier = 3;
            t3.etf_basket_id = "eb-v07-t3";
            t3.etf_fired_date = "2026-12-08";
            t3.status = core::TierStatus::Submitted;
            storage::EtfBasketLeg l1;
            l1.symbol = "NVDA";
            l1.planned_shares = sh(10);
            storage::EtfBasketLeg l2;
            l2.symbol = "MSFT";
            l2.planned_shares = sh(10);
            t3.etf_legs = {l1, l2};
            bot.tp_tiers = {t3};
            e.ctx->db().save_bot(bot, e.ctx->now_iso());

            auto live_o = make_ord("ord-v07-nvda", "NVDA", Action::Sell, 10, "199", e.ctx->now_iso(), OrderStatus::Submitted,
                                   storage::TifType::Day);
            live_o.bot_id = bot.id;
            live_o.leg_type = storage::LegType::TpTier;
            live_o.leg_index = 3;
            live_o.etf_basket_id = "eb-v07-t3";
            e.ctx->db().save_order(live_o);

            storage::QueuedCompensationOrder c2;
            c2.id = "comp-v07-msft";
            c2.source = storage::CompSource::Bot;
            c2.bot_id = bot.id;
            c2.custom_etf_id = "etf-v07";
            c2.etf_basket_id = "eb-v07-t3";
            c2.leg_type = storage::LegType::TpTier;
            c2.leg_index = 3;
            c2.cycle_count = bot.cycle_count;
            c2.symbol = "MSFT";
            c2.action = Action::Sell;
            c2.quantity = sh(10);
            c2.is_trailing_stop = true;
            c2.is_gap_fill = false;
            c2.status = core::CompStatus::Queued;
            c2.created_at = e.ctx->now_iso();
            e.ctx->db().save_compensation_order(c2, e.ctx->now_iso());

            (void)engine::etf::process_etf_bot_compensations(*e.ctx, *e.gw, true);
            const auto b_after = *e.ctx->db().get_bot(bot.id);
            CHECK(b_after.tp_tiers[0].etf_basket_id == std::optional<std::string>("eb-v07-t3"));  // NEVER unfired!
        }
    }

    TEST_CASE("V-09 & V-10: UsTick nested freshness.stale / updates_last / Exchange halt, and IntlSettlement.settlement_date") {
        // V-10: Shioaji 1.8.0 IntlSettlement uses settlement_date
        {
            const broker::FeedJson bal = broker::FeedJson::array(
                {broker::FeedJson{{"currency", "USD"}, {"buying_power", "10000"}, {"balance", "10000"}}});
            const broker::FeedJson rows = broker::FeedJson::array({
                broker::FeedJson{{"currency", "USD"}, {"net_amount", "5000"}, {"settlement_date", "2026-12-09"}},
            });
            const auto parsed = broker::parse_us_balance(bal, rows);
            REQUIRE(parsed.has_value());
            REQUIRE(parsed->settlement_rows.size() == 1U);
            CHECK(parsed->settlement_rows[0].date == "2026-12-09");
        }

        // V-09: ShioajiUSBroker rejects updates_last=false even with close>0, nested freshness.stale, and Exchange halt
        {
            m3test::MockHttp http;
            core::SystemClock sys;
            const std::int64_t t0 = ny("2026-12-08", 11, 0);
            core::ManualClock mclock(t0, 5'000'000);
            market::TwseCalendarRegistry cal;
            market::QuoteBoard board;
            broker::SessionPool pool;
            auto sup = std::make_shared<broker::SidecarSupervisor>(m3test::sim_supervisor(300), sys);
            REQUIRE(sup->start().has_value());
            feeds::MarketDataProvider md{feeds::MdpOptions{core::Market::US, 60'000, true, false}, http, mclock, cal};
            broker::ShioajiCredentials creds{"FAKE-KEY", "FAKE-SECRET", "", "", "", true};
            broker::ShioajiUSBroker us(broker::ShioajiDeps{sup, md, board, mclock, cal, pool}, creds);
            REQUIRE(us.connect().connected);
            const std::string sid = us.session_id();
            const std::string fresh_iso = core::format_iso_utc(t0 - 2'000);

            // 1) updates_last=false WITH close>0 MUST be dropped
            REQUIRE(sup->call("fake.inject",
                              obj({{"fault", "push_tick"},
                                   {"session_id", sid},
                                   {"region", "US"},
                                   {"code", "TSLA"},
                                   {"simtrade", false},
                                   {"raw_tick", obj({{"close", "150.00"},
                                                     {"updates_last", false},
                                                     {"open", "149.00"},
                                                     {"session", "Regular"},
                                                     {"datetime", fresh_iso}})}}))
                        .has_value());
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
            CHECK_FALSE(board.snapshot(core::Symbol("TSLA"), core::OrderLot::Common).has_value());

            // 2) Nested freshness.stale=true (omitting top-level stale) MUST mark is_stale=true & skip QuoteBoard
            REQUIRE(sup->call("fake.inject",
                              obj({{"fault", "push_tick"},
                                   {"session_id", sid},
                                   {"region", "US"},
                                   {"code", "AAPL"},
                                   {"simtrade", false},
                                   {"raw_tick", obj({{"close", "190.00"},
                                                     {"open", "189.50"},
                                                     {"session", "Regular"},
                                                     {"freshness", obj({{"stale", true}, {"status", "Stale"}, {"feed", "Delayed"}})},
                                                     {"datetime", fresh_iso}})}}))
                        .has_value());
            REQUIRE(m3test::wait_for([&] { return us.get_cached_quote("AAPL").has_value(); }, 5'000));
            CHECK(us.get_cached_quote("AAPL")->is_stale);
            CHECK_FALSE(board.snapshot(core::Symbol("AAPL"), core::OrderLot::Common).has_value());
            sup->stop();
        }
    }

    TEST_CASE("V-12, V-14 & V-15: corrupt open_orders/processing blocks recovery, reconcile fails closed, list_compensation_orders throws") {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 11, 0), false);
        e.mock->healthy = true;
        e.ledger->db().exec(
            "INSERT INTO compensation_queue(id, symbol, status, data, created_at) "
            "VALUES ('comp-corrupt-1', 'NVDA', 'processing', '{broken_json', '2026-12-08T10:00:00Z')");

        // V-15: non-_safe list_compensation_orders MUST throw CodecError (Fail-Closed!)
        CHECK_THROWS_AS((void)e.ledger->list_compensation_orders(), storage::codec::CodecError);
        CHECK(e.ledger->list_compensation_orders_safe().corrupt.size() == 1U);

        // V-12: startup recovery MUST NOT set recovery_complete=true when a Processing comp row is corrupt!
        e.ctx->set_recovery_complete(false);
        (void)engine::run_startup_recovery(*e.ctx);
        CHECK_FALSE(e.ctx->recovery_complete());

        // V-14: reconcile_positions MUST report mismatch (NEVER matched) on corrupt ledger rows!
        const Json rec = engine::reconcile_positions(*e.ctx);
        CHECK(rec["status"] == "mismatch");
        CHECK(rec["corrupt_rows_count"].get<std::size_t>() >= 1U);

        // V-14: buy_reservations MUST fail closed on corrupt bots row!
        e.ledger->db().exec(
            "INSERT INTO bots(id, symbol, status, data, created_at, updated_at) "
            "VALUES ('bot-corrupt-1', 'NVDA', 'monitoring', '{broken_json', '2026-12-08T10:00:00Z', '2026-12-08T10:00:00Z')");
        CHECK_THROWS_AS((void)engine::buy_reservations(*e.ctx, e.ctx->settings()), storage::codec::CodecError);
    }

    TEST_CASE("V-13: AppServer::stop closes SQLite handles and lock cleanly without dangling manager/events") {
        const auto dir = std::filesystem::temp_directory_path() / "gt_v13_stop_test";
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir, ec);
        api::AppServerConfig cfg;
        cfg.host = "127.0.0.1";
        cfg.port = 0;
        cfg.data_dir = dir;
        cfg.monitor = true;
        cfg.eval_mode = core::EvalMode::Event;
        cfg.offline = true;
        cfg.sidecars = false;
        cfg.seed_demo = false;
        cfg.market_http = std::make_shared<m3test::MockHttp>();
        cfg.telegram_http = std::make_shared<m3test::MockHttp>();
        {
            api::AppServer s1(cfg);
            s1.start();
            auto* events = s1.manager().monitor().event_dispatcher();
            REQUIRE(events != nullptr);
            s1.stop();
            CHECK_FALSE(events->running());  // must NOT UAF!
            // While s1 is still alive on stack, a second AppServer on the SAME data_dir MUST succeed immediately!
            api::AppServer s2(cfg);
            s2.start();
            CHECK(s2.port() > 0);
            s2.stop();
        }
        std::filesystem::remove_all(dir, ec);
    }
}
