// Wave 0 Phase 7 Bank-Grade Re-Audit (V-P0-01 + V-P1-01..V-P1-22) comprehensive regression suite.
#include "broker/shioaji_tw.hpp"
#include "engine/bot_evaluate.hpp"
#include "engine/bot_rules.hpp"
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"
#include "engine/close_out.hpp"
#include "engine/comp_exec.hpp"
#include "engine/etf/etf_bot_exit.hpp"
#include "engine/etf/etf_bot_queue.hpp"
#include "engine/etf/etf_crud.hpp"
#include "engine/intents.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_sync.hpp"
#include "engine/order_updates.hpp"
#include "engine/position_protections.hpp"
#include "engine/position_protections_internal.hpp"
#include "engine/recovery.hpp"
#include "engine/unknown_orders.hpp"
#include "m2_http_client.hpp"
#include "m4a_support.hpp"
#include "m4c_api_support.hpp"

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
    const auto b = broker::parse_tw_balance(
        broker::FeedJson{{"acc_balance", bank}},
        broker::FeedJson::array({
            broker::FeedJson{{"date", d0}, {"amount", t0_amt}, {"T", 0}},
            broker::FeedJson{{"date", "2026-12-10"}, {"amount", 0}, {"T", 2}},
        }),
        ms);
    REQUIRE(b.has_value());
    return *b;
}

}  // namespace

TEST_SUITE("wave0.p7.fixes") {
    TEST_CASE("V-P0-01 & V-P1-01: TW persisted 10:00 T=0 watch blocks bounced debit, cold start, and unconfirmed deficit-ack") {
        // 1) Pre-10:00 deficit (bank 400k < T=0 500k) stays Fail-Closed after 10:00 and blocks acknowledge_cash_deficit!
        {
            m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 9, 50), false);
            e.mock->live_balance_check = true;
            auto pools = e.ctx->pools();
            pools.broker_cash_usd = money("400000");  // even if local matched 400k!
            e.ctx->save_pools(pools, true);

            e.mock->balance = tw_bal(400000, -500000, "2026-12-08", e.ctx->now_ms());
            (void)engine::compute_safe_withdrawable(*e.ctx, true);  // records pre_10_had_deficit=true

            e.clock.advance_ms(15 * 60'000);  // 10:05: debit bounced, bank still 400k!
            e.mock->balance = tw_bal(400000, -500000, "2026-12-08", e.ctx->now_ms());
            const auto safe = engine::compute_safe_withdrawable(*e.ctx, true);
            CHECK(safe.value("safe_withdrawable_usd", -1.0) == doctest::Approx(0.0));
            const auto gate = engine::evaluate_buy_cash_gate(*e.ctx, money("10000"));
            CHECK_FALSE(gate.allowed);
            CHECK(gate.block_code == engine::BlockCode::CashMismatch);
            // V-P1-01: cannot acknowledge cash deficit while T=0 debit is unconfirmed!
            CHECK_THROWS_AS((void)engine::acknowledge_cash_deficit(*e.ctx, "轉出資金", false, "k-p101-1"), engine::EngineError);
        }

        // 2) Cold start at 10:05 (no pre-10:00 baseline) stays Fail-Closed & refuses deficit ack
        {
            m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 10, 5), false);
            e.mock->live_balance_check = true;
            auto pools = e.ctx->pools();
            pools.broker_cash_usd = money("400000");
            e.ctx->save_pools(pools, true);
            e.mock->balance = tw_bal(400000, -500000, "2026-12-08", e.ctx->now_ms());
            CHECK_FALSE(engine::evaluate_buy_cash_gate(*e.ctx, money("10000")).allowed);
            CHECK_THROWS_AS((void)engine::acknowledge_cash_deficit(*e.ctx, "轉出資金", false, "k-p101-2"), engine::EngineError);
        }

        // 3) Healthy 09:50 (1.5M) -> 10:05 observed drop (1.0M -> debit_confirmed=true) -> 10:30 user withdraws 200k (800k):
        //    NEVER double-deducts T=0 (cash_diff = -200k, not -700k) and allows acknowledge_cash_deficit!
        {
            m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 9, 50), false);
            e.mock->live_balance_check = true;
            auto pools = e.ctx->pools();
            pools.broker_cash_usd = money("1000000");
            e.ctx->save_pools(pools, true);
            e.mock->balance = tw_bal(1500000, -500000, "2026-12-08", e.ctx->now_ms());
            (void)engine::compute_safe_withdrawable(*e.ctx, true);

            e.clock.advance_ms(15 * 60'000);  // 10:05
            e.mock->balance = tw_bal(1000000, -500000, "2026-12-08", e.ctx->now_ms());
            CHECK(engine::compute_safe_withdrawable(*e.ctx, true).value("cash_diff_usd", -999.0) == doctest::Approx(0.0));

            e.clock.advance_ms(25 * 60'000);  // 10:30: external withdrawal of 200k -> bank = 800k
            e.mock->balance = tw_bal(800000, -500000, "2026-12-08", e.ctx->now_ms());
            const auto safe = engine::compute_safe_withdrawable(*e.ctx, true);
            CHECK(safe.value("cash_diff_usd", 0.0) == doctest::Approx(-200000.0));
            const auto ack = engine::acknowledge_cash_deficit(*e.ctx, "轉出生活費", false, "k-p101-3");
            CHECK(ack.value("ok", false));
        }
    }

    TEST_CASE("V-P1-02 & V-P1-03: US consecutive-day unsettled sells & prefunded no-total_cash avoid double-count") {
        // V-P1-02: US T-1 sell ($1000, settles today 12/08) + T+0 sell ($1000, settles tomorrow 12/09), unkeyed recv = $1000
        {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 11, 0), false);
            e.mock->live_balance_check = true;
            auto pools = e.ctx->pools();
            pools.broker_cash_usd = money("3000");  // $1000 settled + $1000 T-1 sell + $1000 T+0 sell
            e.ctx->save_pools(pools, true);

            auto s1 = make_ord("ord-us-s1", "NVDA", Action::Sell, 10, "100",
                               core::format_iso_utc(ny("2026-12-07", 11, 0)), OrderStatus::Filled, storage::TifType::Day);
            s1.filled_quantity = sh(10);
            s1.fill_price = px("100");
            e.ctx->db().save_order(s1);
            storage::OrderFill f1;
            f1.id = "f-us-s1";
            f1.order_id = s1.id;
            f1.broker_order_id = s1.broker_order_id;
            f1.symbol = "NVDA";
            f1.action = "SELL";
            f1.cum_filled_qty = sh(10);
            f1.delta_qty = sh(10);
            f1.fill_price = px("100");
            f1.notional_usd = money("1000");
            f1.created_at = s1.created_at;
            CHECK(e.ctx->db().record_order_fill(f1));

            auto s2 = make_ord("ord-us-s2", "NVDA", Action::Sell, 10, "100",
                               core::format_iso_utc(ny("2026-12-08", 10, 30)), OrderStatus::Filled, storage::TifType::Day);
            s2.filled_quantity = sh(10);
            s2.fill_price = px("100");
            e.ctx->db().save_order(s2);
            storage::OrderFill f2 = f1;
            f2.id = "f-us-s2";
            f2.order_id = s2.id;
            f2.broker_order_id = s2.broker_order_id;
            f2.created_at = s2.created_at;
            CHECK(e.ctx->db().record_order_fill(f2));

            broker::BrokerAccountBalance b;
            b.currency = "USD";
            b.total_cash = money("1000");
            b.available_cash = money("1000");
            b.pending_receivable = money("1000");  // broker only posted T-1 sell; T+0 sell ($1000) not posted yet!
            b.settlement_verified = true;
            e.mock->balance = b;

            const auto safe = engine::compute_safe_withdrawable(*e.ctx, true);
            CHECK(safe.value("cash_diff_usd", -999.0) == doctest::Approx(0.0));
            CHECK(safe.value("safe_withdrawable_usd", -1.0) == doctest::Approx(1000.0));  // locks BOTH $2000 unsettled sells
            CHECK(engine::evaluate_buy_cash_gate(*e.ctx, money("500")).allowed);
        }

        // V-P1-03: prefunded broker with total_cash = nullopt must NOT double-count receivable into effective_broker_total
        {
            broker::BrokerAccountBalance b;
            b.currency = "USD";
            b.available_cash = money("1000");
            b.pending_receivable = money("500");
            b.buy_settlements_prefunded = true;
            b.settlement_verified = true;
            const auto bounds = engine::compute_live_balance_bounds(b, money("1000"), money("1000"), Money{}, Money{}, Money{}, Money{}, Money{});
            CHECK(bounds.effective_broker_total == money("1000"));
        }
    }

    TEST_CASE("V-P1-04, V-P1-08, V-P1-10: kill-switch marks user_cancel_requested; paper cancel skips closeout; Unknown closeout -> NeedsReview") {
        // V-P1-04: emergency_cancel_all_open_orders stamps user_cancel_requested on Submitted orders -> closeout never rolls
        {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 15, 50), false);
            auto o = make_ord("ord-p104-emg", "NVDA", Action::Buy, 10, "100", e.ctx->now_iso(), OrderStatus::Submitted, storage::TifType::Day);
            o.submitted_et_date = "2026-12-08";
            e.ctx->db().save_order(o);
            e.mock->set_status(o.broker_order_id, broker::TradeStatus::Submitted, 10, 0, std::nullopt, "NVDA");
            (void)engine::emergency_cancel_all_open_orders(*e.ctx, "急停");
            auto after = e.ctx->db().get_order_by_id(o.id);
            REQUIRE(after.has_value());
            CHECK(after->user_cancel_requested);

            // Even if broker stayed working past close, expire_order_after_close must NOT roll the cancelled intent!
            e.clock.advance_ms(30 * 60'000);
            (void)engine::expire_order_after_close(*e.ctx, *after, "EOD");
            CHECK(e.ctx->db().list_compensation_orders().empty());
        }

        // V-P1-08: paper account cancel after close cancels directly (Cancelled, never Expired)
        {
            m4a::Env e(BrokerType::Paper, ny("2026-12-08", 11, 0), true);
            e.set_cash(money("50000"));
            (void)e.md->set_override("NVDA", px("100"));
            auto sub = m4a::submit(e, m4a::draft("NVDA", Action::Buy, 5, "90"));
            REQUIRE(sub.kind == engine::SubmitKind::Submitted);
            e.clock.advance_ms(6 * 3600'000);  // 17:00 ET (after close)
            const auto cres = engine::request_cancel_order(*e.ctx, sub.order.id, "user cancel");
            CHECK(cres.confirmed);
            CHECK(e.ctx->db().get_order_by_id(sub.order.id)->status == OrderStatus::Cancelled);
        }

        // V-P1-10: run_session_closeout moves persistent TradeStatus::Unknown (kInactivePending) -> NeedsReview (never Expired!)
        {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 11, 0), false);
            auto o = make_ord("ord-p110-unk", "NVDA", Action::Buy, 5, "100", e.ctx->now_iso(), OrderStatus::Submitted, storage::TifType::Day);
            o.submitted_et_date = "2026-12-08";
            e.ctx->db().save_order(o);
            broker::BrokerTradeStatus tr;
            tr.broker_order_id = o.broker_order_id;
            tr.symbol = "NVDA";
            tr.action = Action::Buy;
            tr.has_action = true;
            tr.order_datetime_ms = ny("2026-12-08", 11, 0);
            tr.status = broker::TradeStatus::Unknown;
            tr.status_detail = broker::kInactivePending;
            tr.order_qty = sh(5);
            e.mock->statuses[o.broker_order_id] = tr;
            e.clock.advance_ms(6 * 3600'000);  // 17:00 ET
            (void)engine::run_session_closeout(*e.ctx);
            const auto after = e.ctx->db().get_order_by_id(o.id);
            REQUIRE(after.has_value());
            CHECK(after->status == OrderStatus::NeedsReview);
        }
    }

    TEST_CASE("V-P1-05 & V-P1-06: Synthetic quotes blocked in order_guards and ignored in bot sell fill cycle reset") {
        // V-P1-05: Synthetic quote rejected for both LMT and MKT on live account
        {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 10, 30), false);
            e.set_cash(money("50000"));
            feeds::Quote syn;
            syn.symbol = "NVDA";
            syn.price = px("100");
            syn.prev_close = px("100");
            syn.source = feeds::QuoteSource::ShioajiUs;
            syn.origin = feeds::QuoteOrigin::Synthetic;
            e.mock->full_quotes["NVDA"] = syn;

            const auto res_lmt = m4a::submit(e, m4a::draft("NVDA", Action::Buy, 5, "100"));
            CHECK(res_lmt.kind == engine::SubmitKind::Blocked);
            CHECK(res_lmt.block_code == engine::BlockCode::BrokerUnhealthy);

            auto mkt_d = m4a::draft("NVDA", Action::Sell, 5, "100");
            mkt_d.order_type = storage::OrderKind::Mkt;
            storage::ManualPosition mp;
            mp.symbol = "NVDA";
            mp.shares = sh(10);
            mp.avg_cost = px("90");
            e.ctx->db().save_manual_position(mp, e.ctx->now_iso());
            const auto res_mkt = m4a::submit(e, mkt_d);
            CHECK(res_mkt.kind == engine::SubmitKind::Blocked);
            CHECK(res_mkt.block_code == engine::BlockCode::BrokerUnhealthy);
        }

        // V-P1-06: Sell fill during Synthetic quote (9999) ignores bogus quote_price and resets reference_high to fill_price (100)
        {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 10, 30), false);
            e.set_cash(money("50000"));
            feeds::Quote syn;
            syn.symbol = "NVDA";
            syn.price = px("9999");
            syn.source = feeds::QuoteSource::ShioajiUs;
            syn.origin = feeds::QuoteOrigin::Synthetic;
            e.mock->full_quotes["NVDA"] = syn;

            storage::BotConfig bot;
            bot.id = "bot-p106";
            bot.name = "NVDA Grid";
            bot.symbol = "NVDA";
            bot.strategy_type = storage::StrategyType::WideGrid;
            bot.budget_usd = money("10000");
            bot.total_shares = sh(10);
            bot.avg_cost = px("90");
            bot.total_cost_basis = money("900");
            bot.reference_high = px("100");
            bot.auto_reset_cycle = true;
            bot.cycle_count = 1;
            bot.tranche_weights = {ratio("100")};
            bot.buy_drops_pct = {ratio("5")};
            e.ctx->db().save_bot(bot, e.ctx->now_iso());

            auto o = make_ord("ord-p106-sell", "NVDA", Action::Sell, 10, "100", e.ctx->now_iso(), OrderStatus::Submitted, storage::TifType::Day);
            o.bot_id = bot.id;
            o.leg_type = storage::LegType::TpTier;
            o.leg_index = 1;
            e.ctx->db().save_order(o);

            broker::BrokerTradeStatus upd;
            upd.broker_order_id = o.broker_order_id;
            upd.symbol = "NVDA";
            upd.action = Action::Sell;
            upd.has_action = true;
            upd.order_datetime_ms = e.clock.now_utc_ms();
            upd.status = broker::TradeStatus::Filled;
            upd.order_qty = sh(10);
            upd.filled_qty = sh(10);
            upd.avg_fill_price = px("100");
            (void)engine::process_single_order_update(*e.ctx, upd);

            const auto post = e.ctx->db().get_bot(bot.id);
            REQUIRE(post.has_value());
            CHECK(post->cycle_count == 2);
            CHECK(post->reference_high == px("100"));  // NOT 9999!
        }
    }

    TEST_CASE("V-P1-07 & V-P1-21: Strict unknown-order binding & strict startup recovery broker health gate") {
        // V-P1-07: cross-day NeedsReview, untagged TW, missing timestamp, >1-tick price diff, non-MKT on MKT all rejected
        {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 11, 0), false);
            // Stale yesterday ETF NeedsReview
            auto stale = make_ord("ord-stale-etf", "NVDA", Action::Buy, 10, "100",
                                  core::format_iso_utc(ny("2026-12-07", 11, 0)), OrderStatus::NeedsReview, storage::TifType::Day);
            stale.broker_order_id.clear();
            stale.submitted_et_date = "2026-12-07";
            stale.etf_basket_id = "eb-old";
            e.ctx->db().save_order(stale);

            // Today US LMT Unknown
            auto us_lmt = make_ord("ord-today-lmt", "AAPL", Action::Buy, 5, "200", e.ctx->now_iso(), OrderStatus::Unknown, storage::TifType::Day);
            us_lmt.broker_order_id.clear();
            us_lmt.submitted_et_date = "2026-12-08";
            e.ctx->db().save_order(us_lmt);

            // Today US MKT Unknown
            auto us_mkt = make_ord("ord-today-mkt", "MSFT", Action::Sell, 5, "400", e.ctx->now_iso(), OrderStatus::Unknown, storage::TifType::Day);
            us_mkt.broker_order_id.clear();
            us_mkt.order_type = storage::OrderKind::Mkt;
            us_mkt.submitted_et_date = "2026-12-08";
            e.ctx->db().save_order(us_mkt);

            broker::BrokerTradeStatus t_stale;
            t_stale.broker_order_id = "BRK-STALE";
            t_stale.symbol = "NVDA";
            t_stale.action = Action::Buy;
            t_stale.has_action = true;
            t_stale.order_qty = sh(10);
            t_stale.limit_price = px("100");
            t_stale.order_datetime_ms = e.ctx->now_ms();
            t_stale.status = broker::TradeStatus::Submitted;

            broker::BrokerTradeStatus t_nots;
            t_nots.broker_order_id = "BRK-NOTS";
            t_nots.symbol = "AAPL";
            t_nots.action = Action::Buy;
            t_nots.has_action = true;
            t_nots.order_qty = sh(5);
            t_nots.limit_price = px("200");
            t_nots.status = broker::TradeStatus::Submitted;  // missing order_datetime_ms!

            broker::BrokerTradeStatus t_wide = t_nots;
            t_wide.broker_order_id = "BRK-WIDE";
            t_wide.limit_price = px("200.05");  // > 1 tick ($0.01)!
            t_wide.order_datetime_ms = e.ctx->now_ms();

            broker::BrokerTradeStatus t_mkt_missing_kind;
            t_mkt_missing_kind.broker_order_id = "BRK-MKT-NO-TYPE";
            t_mkt_missing_kind.symbol = "MSFT";
            t_mkt_missing_kind.action = Action::Sell;
            t_mkt_missing_kind.has_action = true;
            t_mkt_missing_kind.order_qty = sh(5);
            t_mkt_missing_kind.order_datetime_ms = e.ctx->now_ms();
            t_mkt_missing_kind.status = broker::TradeStatus::Submitted;  // missing order_type!

            e.mock->all_trades = {t_stale, t_nots, t_wide, t_mkt_missing_kind};
            CHECK(engine::reconcile_unknown_orders(*e.ctx).empty());
        }

        // TW untagged broker-app order must NOT fuzzy-match TW Unknown order
        {
            m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 10, 0), false);
            auto tw_unk = make_ord("ord-tw-unk", "2330", Action::Buy, 100, "1000", e.ctx->now_iso(), OrderStatus::Unknown);
            tw_unk.broker_order_id.clear();
            tw_unk.submitted_et_date = "2026-12-08";
            e.ctx->db().save_order(tw_unk);

            broker::BrokerTradeStatus manual_app;
            manual_app.broker_order_id = "BRK-APP-1";
            manual_app.symbol = "2330";
            manual_app.action = Action::Buy;
            manual_app.has_action = true;
            manual_app.order_qty = sh(100);
            manual_app.limit_price = px("1000");
            manual_app.order_datetime_ms = e.ctx->now_ms();
            manual_app.status = broker::TradeStatus::Submitted;  // empty custom_field!
            e.mock->all_trades = {manual_app};
            CHECK(engine::reconcile_unknown_orders(*e.ctx).empty());
        }

        // V-P1-21: configured live broker unhealthy (or degrading mid-recovery) keeps recovery_complete = false
        {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 11, 0), false);
            e.settings.shioaji_api_key = "test-api-key";
            e.settings.shioaji_secret_key = "test-secret-key";
            e.ctx->set_recovery_complete(false);
            e.mock->healthy = false;
            (void)engine::run_startup_recovery(*e.ctx);
            CHECK_FALSE(e.ctx->recovery_complete());
        }
    }

    TEST_CASE("V-P1-09, V-P1-11, V-P1-12, V-P1-13, V-P1-19, V-P1-20: Position protections, quote_exit_tradable, pre-open SL, codec, EOD sweep") {
        // V-P1-09: TW mixed yesterday+today holdings: today's leg fills while tomorrow's T+0 comp is Queued -> stays Triggered!
        {
            m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 10, 0), false);
            storage::ManualPosition mp;
            mp.symbol = "2330";
            mp.shares = sh(500);  // 500 already sold today, 500 T+0 remaining
            mp.avg_cost = px("1000");
            e.ctx->db().save_manual_position(mp, e.ctx->now_iso());

            auto ord = make_ord("ord-pprot-today", "2330", Action::Sell, 500, "950", e.ctx->now_iso(), OrderStatus::Filled);
            ord.filled_quantity = sh(500);
            ord.fill_price = px("950");
            ord.cum_filled_value_usd = money("475000");
            e.ctx->db().save_order(ord);

            storage::QueuedCompensationOrder c;
            c.id = "comp-pprot-r1-0";
            c.symbol = "2330";
            c.action = Action::Sell;
            c.quantity = sh(500);
            c.status = core::CompStatus::Queued;
            c.target_et_date = "2026-12-09";
            c.created_at = e.ctx->now_iso();
            e.ctx->db().save_compensation_order(c, e.ctx->now_iso());

            engine::PositionProtectionPlan plan;
            plan.symbol = "2330";
            plan.base_shares = sh(1000);
            engine::PositionProtectionRule r;
            r.id = "r1";
            r.kind = engine::ProtectionKind::StopLoss;
            r.qty_mode = engine::ProtectionQtyMode::Shares;
            r.qty_shares = sh(1000);
            r.target_shares = sh(1000);
            r.trigger_price = px("960");
            r.status = engine::ProtectionStatus::Triggered;
            r.linked_order_ids = {ord.id};
            r.linked_comp_id = c.id;
            plan.rules.push_back(r);
            engine::pprot_detail::save_plan_now(*e.ctx, plan);

            (void)engine::reconcile_position_protections(*e.ctx, "2330");
            const auto after = engine::get_position_protection(*e.ctx, "2330");
            REQUIRE(after.has_value());
            REQUIRE(after->rules.size() == 1U);
            CHECK(after->rules[0].status == engine::ProtectionStatus::Triggered);  // NOT Active, NOT Filled!
            CHECK(after->rules[0].prior_filled_shares == sh(500));
            CHECK(after->rules[0].linked_comp_id == std::optional<std::string>(c.id));
        }

        // V-P1-11: quote_exit_tradable rejects display_only & US !rth_session_ready; allows TW locked limit-down only
        {
            m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 10, 0), false);
            e.mock->limits = {px("900"), px("1100")};
            e.mock->liveness_override = broker::QuoteLiveness{true, std::nullopt, true, ""};
            const auto sess = e.ctx->session();

            feeds::Quote disp;
            disp.symbol = "2330";
            disp.price = px("900");
            disp.source = feeds::QuoteSource::ShioajiTw;
            disp.origin = feeds::QuoteOrigin::StreamTick;
            disp.display_only = true;
            disp.rth_session_ready = false;
            CHECK_FALSE(engine::quote_exit_tradable(*e.ctx, disp, sess));

            feeds::Quote mid = disp;
            mid.display_only = false;
            mid.price = px("950");  // NOT at limit-down!
            CHECK_FALSE(engine::quote_exit_tradable(*e.ctx, mid, sess));

            feeds::Quote locked_dn = mid;
            locked_dn.price = px("900");  // locked at limit-down!
            locked_dn.tw_limit_down_locked = true;
            CHECK_FALSE(engine::quote_exit_tradable(*e.ctx, locked_dn, sess));  // H10: ts_utc_ms == 0 rejected!
            locked_dn.ts_utc_ms = e.ctx->now_ms();
            CHECK(engine::quote_exit_tradable(*e.ctx, locked_dn, sess));
        }

        // V-P1-12: relink_active_rule_orphans preserves full desired target_shares instead of truncating to partial split
        {
            m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 10, 0), false);
            storage::ManualPosition mp;
            mp.symbol = "2330";
            mp.shares = sh(1500);
            mp.avg_cost = px("1000");
            e.ctx->db().save_manual_position(mp, e.ctx->now_iso());

            auto leg1 = make_ord("ord-p112-leg1", "2330", Action::Sell, 1000, "950", e.ctx->now_iso(), OrderStatus::Submitted);
            leg1.idempotency_key = "pprot:r-split:0:whole";
            e.ctx->db().save_order(leg1);

            engine::PositionProtectionPlan plan;
            plan.symbol = "2330";
            plan.base_shares = sh(1500);
            engine::PositionProtectionRule r;
            r.id = "r-split";
            r.kind = engine::ProtectionKind::StopLoss;
            r.qty_mode = engine::ProtectionQtyMode::Shares;
            r.qty_shares = sh(1500);
            r.trigger_price = px("960");
            r.status = engine::ProtectionStatus::Active;
            plan.rules.push_back(r);
            engine::pprot_detail::save_plan_now(*e.ctx, plan);

            (void)engine::reconcile_position_protections(*e.ctx, "2330");
            const auto after = engine::get_position_protection(*e.ctx, "2330");
            REQUIRE(after.has_value());
            CHECK(after->rules[0].status == engine::ProtectionStatus::Triggered);
            CHECK(after->rules[0].target_shares == sh(1500));  // full 1500, NOT truncated to 1000!
        }

        // V-P1-13: TW 08:30 pre-open executes protective stop-loss comp-pprot-* ROD at limit_down (no preopen_wait!)
        {
            m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 8, 40), false);
            e.mock->refs["2330"] = px("1000");
            e.mock->limits = {px("900"), px("1100")};
            e.mock->quotes["2330"] = px("1000");
            storage::ManualPosition mp;
            mp.symbol = "2330";
            mp.shares = sh(100);
            mp.avg_cost = px("1000");
            e.ctx->db().save_manual_position(mp, core::format_iso_utc(tpe("2026-12-07", 10, 0)));

            storage::QueuedCompensationOrder c;
            c.id = "comp-pprot-slpre-0";
            c.source = storage::CompSource::Spot;
            c.leg_type = storage::LegType::Spot;
            c.symbol = "2330";
            c.action = Action::Sell;
            c.order_type = storage::OrderKind::Mkt;
            c.cap_mode = storage::CapMode::BestOpen;
            c.is_trailing_stop = true;
            c.tif = storage::TifType::Rod;
            c.quantity = sh(100);
            c.status = core::CompStatus::Queued;
            c.target_et_date = "2026-12-08";
            c.created_at = core::format_iso_utc(tpe("2026-12-07", 11, 0));
            e.ctx->db().save_compensation_order(c, c.created_at);

            (void)engine::process_compensation_queue(*e.ctx, *e.gw, false);
            CHECK(e.mock->place_calls == 1);
            const auto orders = e.ctx->db().find_orders_by_comp_id(c.id);
            REQUIRE(orders.size() == 1U);
            CHECK(orders[0].limit_price == px("900"));  // submitted ROD at today's limit_down!
        }

        // V-P1-19: strict decode_protection_plan rejects bad field types without throwing & isolates corrupt rows
        {
            m4a::Env e(BrokerType::Paper, ny("2026-12-08", 11, 0), false);
            const Json bad_type = Json{{"symbol", "NVDA"}, {"base_shares", "corrupt_str"}, {"rules", Json::array()}};
            CHECK_FALSE(engine::decode_protection_plan(bad_type).has_value());

            const Json bad_shares = Json{
                {"symbol", "NVDA"},
                {"base_shares", 10},
                {"rules", Json::array({Json{{"id", "r1"}, {"kind", "stop_loss"}, {"qty_mode", "shares"},
                                            {"qty_shares", "not_int"}, {"trigger_price", 90}}})},
            };
            CHECK_FALSE(engine::decode_protection_plan(bad_shares).has_value());
            e.ctx->db().set_kv("pos_prot:NVDA", bad_shares.dump(), e.ctx->now_iso());
            CHECK(engine::list_corrupt_position_protections(*e.ctx).size() == 1U);
            CHECK(engine::list_position_protections(*e.ctx).empty());
        }

        // V-P1-20: EOD cancel + premature sweep_intent_seen_working still preserves natural-close proof and re-arms SL
        {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 15, 59), false);
            storage::ManualPosition mp;
            mp.symbol = "NVDA";
            mp.shares = sh(10);
            mp.avg_cost = px("100");
            e.ctx->db().save_manual_position(mp, e.ctx->now_iso());

            auto ord = make_ord("ord-p120-eod", "NVDA", Action::Sell, 10, "95", e.ctx->now_iso(), OrderStatus::Submitted, storage::TifType::Day);
            ord.bot_name = "持倉止盈止損";
            ord.idempotency_key = "pprot:r-eod:0";
            ord.submitted_et_date = "2026-12-08";
            e.ctx->db().save_order(ord);
            engine::stamp_intent_seen_working(*e.ctx, ord);

            engine::PositionProtectionPlan plan;
            plan.symbol = "NVDA";
            plan.base_shares = sh(10);
            engine::PositionProtectionRule r;
            r.id = "r-eod";
            r.kind = engine::ProtectionKind::StopLoss;
            r.qty_mode = engine::ProtectionQtyMode::Shares;
            r.qty_shares = sh(10);
            r.target_shares = sh(10);
            r.trigger_price = px("95");
            r.status = engine::ProtectionStatus::Triggered;
            r.linked_order_ids = {ord.id};
            plan.rules.push_back(r);
            engine::pprot_detail::save_plan_now(*e.ctx, plan);

            e.clock.advance_ms(10 * 60'000);  // 16:09 ET (after close)
            broker::BrokerTradeStatus cxl;
            cxl.broker_order_id = ord.broker_order_id;
            cxl.symbol = "NVDA";
            cxl.action = Action::Sell;
            cxl.has_action = true;
            cxl.order_datetime_ms = e.clock.now_utc_ms();
            cxl.status = broker::TradeStatus::Cancelled;
            cxl.order_qty = sh(10);
            (void)engine::process_single_order_update(*e.ctx, cxl);
            engine::sweep_intent_seen_working(*e.ctx);  // must NOT destroy EOD proof!
            (void)engine::reconcile_position_protections(*e.ctx, "NVDA");

            const auto after = engine::get_position_protection(*e.ctx, "NVDA");
            REQUIRE(after.has_value());
            CHECK(after->rules[0].status == engine::ProtectionStatus::Active);  // re-armed, NOT Cancelled!
        }
    }

    TEST_CASE("V-P1-14, V-P1-15, V-P1-22: TW ETF pre-open buy skipped; manual ETF replay isolated/reject-checked; kill-unlock via WriteGuard") {
        // V-P1-14: TW 08:40 pre-open skips queued ETF BUY basket
        {
            m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 8, 40), false);
            e.set_cash(money("500000"));
            e.mock->quotes["2330"] = px("1000");
            e.mock->quotes["2317"] = px("200");
            e.mock->refs["2330"] = px("1000");
            e.mock->refs["2317"] = px("200");
            e.mock->limits = {px("900"), px("1100")};

            engine::etf::CreateEtfRequest ci;
            ci.name = "TW AI";
            ci.ticker = "TWAI";
            ci.constituents = {{"2330", ratio("50"), "台積電", "核心"}, {"2317", ratio("50"), "鴻海", "核心"}};
            const Json ce = engine::etf::create_custom_etf(*e.ctx, ci);
            const std::string ce_id = ce.at("id").get<std::string>();

            storage::BotConfig bot;
            bot.id = "ebot-p114";
            bot.name = "TWAI Bot";
            bot.symbol = "TWAI";
            bot.custom_etf_id = ce_id;
            bot.strategy_type = storage::StrategyType::WideGrid;
            bot.budget_usd = money("200000");
            storage::TrancheState tr;
            tr.index = 1;
            tr.weight_pct = ratio("100");
            tr.allocated_usd = money("200000");
            tr.etf_basket_id = "eb-preopen";
            tr.etf_fired_date = "2026-12-08";
            storage::EtfBasketLeg leg;
            leg.symbol = "2330";
            leg.planned_shares = sh(100);
            tr.etf_legs = {leg};
            bot.tranches = {tr};
            e.ctx->db().save_bot(bot, e.ctx->now_iso());

            storage::QueuedCompensationOrder c;
            c.id = "comp-eb-preopen";
            c.source = storage::CompSource::Bot;
            c.bot_id = bot.id;
            c.custom_etf_id = ce_id;
            c.etf_basket_id = "eb-preopen";
            c.leg_type = storage::LegType::Tranche;
            c.leg_index = 1;
            c.symbol = "2330";
            c.action = Action::Buy;
            c.quantity = sh(100);
            c.status = core::CompStatus::Queued;
            c.target_et_date = "2026-12-08";
            c.created_at = e.ctx->now_iso();
            e.ctx->db().save_compensation_order(c, e.ctx->now_iso());

            (void)engine::etf::process_etf_bot_compensations(*e.ctx, *e.gw, false);
            CHECK(e.mock->place_calls == 0);  // held until 09:00 RTH!
        }

        // V-P1-15: manual ETF replay filters by bot.id, throws on all-rejected, maps Unknown->needs_review, no duplicate emit
        {
            m4a::Env e(BrokerType::Paper, ny("2026-12-08", 11, 0), false);
            storage::BotConfig bot;
            bot.id = "ebot-A";
            bot.name = "Bot A";
            bot.symbol = "AIETF";
            bot.custom_etf_id = "etf-1";
            bot.budget_usd = money("10000");
            e.ctx->db().save_bot(bot, e.ctx->now_iso());

            // All-rejected prior legs for bot A -> must throw EngineError on replay!
            auto rej = make_ord("ord-eb-rej", "NVDA", Action::Buy, 2, "100", e.ctx->now_iso(), OrderStatus::Rejected, storage::TifType::Day);
            rej.bot_id = bot.id;
            rej.idempotency_key = "idem-rej|NVDA";
            e.ctx->db().save_order(rej);
            CHECK_THROWS_AS(
                (void)engine::etf::place_manual_etf_bot_order(*e.ctx, *e.gw, bot, Action::Buy, 1, std::nullopt, std::nullopt, "idem-rej"),
                engine::EngineError);

            // Unknown leg for bot A + Submitted leg for OTHER bot B sharing key -> replay includes ONLY bot A, maps to needs_review, 0 emits!
            auto unkA = make_ord("ord-eb-unkA", "NVDA", Action::Buy, 2, "100", e.ctx->now_iso(), OrderStatus::Unknown, storage::TifType::Day);
            unkA.bot_id = bot.id;
            unkA.idempotency_key = "idem-mix|NVDA";
            e.ctx->db().save_order(unkA);

            auto subB = make_ord("ord-eb-subB", "AMD", Action::Buy, 3, "100", e.ctx->now_iso(), OrderStatus::Submitted, storage::TifType::Day);
            subB.bot_id = "ebot-B";
            subB.idempotency_key = "idem-mix|AMD";
            e.ctx->db().save_order(subB);

            const std::size_t before_ev = e.events.size();
            const Json rep = engine::etf::place_manual_etf_bot_order(*e.ctx, *e.gw, bot, Action::Buy, 1, std::nullopt, std::nullopt, "idem-mix");
            CHECK(rep.value("idempotent_replay", false));
            CHECK(rep.value("unknown", false));
            CHECK(rep.value("unknown_count", 0) == 1);
            CHECK(rep["legs"].size() == 1U);
            CHECK(e.events.size() == before_ev);  // zero duplicate etf_bot_basket_sent emitted!
        }

        // V-P1-22: POST /api/kill-switch (enabled=false) routes through WriteGuard cleanly
        {
            m4capi::Rig rig;
            const auto r1 = rig.post("/api/kill-switch", {{"enabled", true}, {"reason", "test"}}, "paper");
            CHECK(r1.status == 200);
            CHECK(r1.json.value("kill_switch", false) == true);
            const auto r2 = rig.post("/api/kill-switch", {{"enabled", false}, {"reason", "resume"}}, "paper");
            CHECK(r2.status == 200);
            CHECK(r2.json.value("kill_switch", true) == false);
        }
    }
}
