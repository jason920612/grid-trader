// Wave 0 Phase 6 Bank-Grade Re-Audit (V-P0-01 + V-P1-01..V-P1-20) comprehensive regression suite.
#include "api/auth.hpp"
#include "broker/shioaji_tw.hpp"
#include "broker/sidecar_rpc.hpp"
#include "market/feeds/market_data_provider.hpp"
#include "market/quote_board.hpp"
#include "engine/account_manager.hpp"
#include "engine/bot_evaluate.hpp"
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"
#include "engine/comp_exec.hpp"
#include "engine/corp_action_check.hpp"
#include "engine/etf/etf_bot_triggers.hpp"
#include "engine/etf/etf_crud.hpp"
#include "engine/monitor.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_updates.hpp"
#include "engine/position_protections.hpp"
#include "engine/position_protections_internal.hpp"
#include "engine/reconcile.hpp"
#include "engine/recovery.hpp"
#include "engine/reservations.hpp"
#include "engine/reverse_fill.hpp"
#include "engine/review_resolution.hpp"
#include "engine/trailing_exit.hpp"
#include "engine/tw_resting.hpp"
#include "engine/unknown_orders.hpp"
#include "m2_http_client.hpp"
#include "m4a_support.hpp"
#include "m4c_api_support.hpp"

#include <doctest/doctest.h>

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

storage::OrderRecord make_tw_order(const std::string& id, const std::string& sym, core::Action act, std::int64_t qty,
                                   const char* price, const std::string& iso, core::OrderStatus st = core::OrderStatus::Submitted) {
    storage::OrderRecord o;
    o.id = id;
    o.broker_order_id = "BRK-" + id;
    o.symbol = sym;
    o.action = act;
    o.order_type = storage::OrderKind::Lmt;
    o.tif = storage::TifType::Rod;
    o.leg_type = storage::LegType::Spot;
    o.quantity = sh(qty);
    o.limit_price = px(price);
    o.status = st;
    o.created_at = iso;
    o.updated_at = iso;
    return o;
}

}  // namespace

TEST_SUITE("wave0.p6.fixes") {
    TEST_CASE("V-P0-01 & V-P1-01: TW post-10:00 failed T=0 debit with morning sell/buy & consecutive sell days") {
        // Scenario A (exact V-P0-01): yesterday user had 500k, bought 500k (T=0 -500k due today), withdrew 100k externally
        // (bank=400k, so 10:00 -500k debit BOUNCED!), sold +400k at 09:30 -> local_expected = 0 + 400k = 400k!
        // Old bug ignored morning sell (+400k) because {T:2, amount:0} was non-empty -> saw raw_bank(400k) == local(400k) ->
        // set include_t0=false -> allowed buying & showed safe_withdrawable=400k during a T+2 default!
        // Fixed code includes +400k morning sell -> post_non_t0=800k != 400k -> include_t0=true -> CashMismatch + safe=0!
        {
            m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 10, 5), false);
            e.mock->live_balance_check = true;
            auto pools = e.ctx->pools();
            pools.broker_cash_usd = money("400000");  // Local ledger: 0 after T-2 buy + 400k morning sell
            e.ctx->save_pools(pools, true);

            auto sell = make_tw_order("ord-p0-sell", "2330", core::Action::Sell, 400, "1000", e.ctx->now_iso(), core::OrderStatus::Filled);
            sell.filled_quantity = sh(400);
            sell.fill_price = px("1000");
            e.ctx->db().save_order(sell);
            storage::OrderFill f;
            f.id = "fill-p0-sell";
            f.order_id = sell.id;
            f.broker_order_id = sell.broker_order_id;
            f.symbol = "2330";
            f.action = "SELL";
            f.cum_filled_qty = sh(400);
            f.delta_qty = sh(400);
            f.fill_price = px("1000");
            f.notional_usd = money("400000");
            f.fee_usd = Money{};
            f.created_at = e.ctx->now_iso();
            CHECK(e.ctx->db().record_order_fill(f));

            const auto bal = broker::parse_tw_balance(
                broker::FeedJson{{"acc_balance", 400000}},  // bounced T=0 -500k debit! real cash after debit = -100k!
                broker::FeedJson::array({
                    broker::FeedJson{{"date", "2026-12-08"}, {"amount", -500000}, {"T", 0}},
                    broker::FeedJson{{"date", "2026-12-10"}, {"amount", 0}, {"T", 2}},
                }),
                e.ctx->now_ms());
            REQUIRE(bal.has_value());
            e.mock->balance = *bal;

            const auto safe = engine::compute_safe_withdrawable(*e.ctx, true);
            CHECK(safe.value("safe_withdrawable_usd", -1.0) == doctest::Approx(0.0));
            CHECK(safe.value("cash_diff_usd", 0.0) == doctest::Approx(-100000.0));

            const auto gate = engine::evaluate_buy_cash_gate(*e.ctx, money("100000"));
            CHECK_FALSE(gate.allowed);
            CHECK(gate.block_code == engine::BlockCode::CashMismatch);
        }

        // Scenario B: 09:50 healthy baseline (1,500k) -> 10:05 SUCCEEDED T=0 -500k debit (1,000k) + morning buy -300k -> matched!
        {
            m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 9, 50), false);
            e.mock->live_balance_check = true;
            auto pools = e.ctx->pools();
            pools.broker_cash_usd = money("700000");  // 1,500k - 500k T=0 - 300k morning buy
            e.ctx->save_pools(pools, true);

            auto buy = make_tw_order("ord-p0-buy", "2330", core::Action::Buy, 300, "1000", e.ctx->now_iso(), core::OrderStatus::Filled);
            buy.filled_quantity = sh(300);
            buy.fill_price = px("1000");
            e.ctx->db().save_order(buy);
            storage::OrderFill f;
            f.id = "fill-p0-buy";
            f.order_id = buy.id;
            f.broker_order_id = buy.broker_order_id;
            f.symbol = "2330";
            f.action = "BUY";
            f.cum_filled_qty = sh(300);
            f.delta_qty = sh(300);
            f.fill_price = px("1000");
            f.notional_usd = money("300000");
            f.fee_usd = Money{};
            f.created_at = e.ctx->now_iso();
            CHECK(e.ctx->db().record_order_fill(f));

            const auto pre_bal = broker::parse_tw_balance(
                broker::FeedJson{{"acc_balance", 1500000}},  // 09:50 pre-debit healthy bank balance
                broker::FeedJson::array({
                    broker::FeedJson{{"date", "2026-12-08"}, {"amount", -500000}, {"T", 0}},
                    broker::FeedJson{{"date", "2026-12-10"}, {"amount", 0}, {"T", 2}},
                }),
                e.ctx->now_ms());
            REQUIRE(pre_bal.has_value());
            e.mock->balance = *pre_bal;
            (void)engine::compute_safe_withdrawable(*e.ctx, true);  // captures healthy pre-10:00 watch baseline

            e.clock.advance_ms(15 * 60'000);  // 09:50 -> 10:05
            const auto bal = broker::parse_tw_balance(
                broker::FeedJson{{"acc_balance", 1000000}},  // T=0 -500k observed debited (-500k drop!)
                broker::FeedJson::array({
                    broker::FeedJson{{"date", "2026-12-08"}, {"amount", -500000}, {"T", 0}},
                    broker::FeedJson{{"date", "2026-12-10"}, {"amount", 0}, {"T", 2}},
                }),
                e.ctx->now_ms());
            REQUIRE(bal.has_value());
            e.mock->balance = *bal;

            const auto safe = engine::compute_safe_withdrawable(*e.ctx, true);
            CHECK(safe.value("safe_withdrawable_usd", 0.0) == doctest::Approx(699573.0));
            CHECK(safe.value("cash_diff_usd", -999.0) == doctest::Approx(0.0));
            const auto gate = engine::evaluate_buy_cash_gate(*e.ctx, money("100000"));
            CHECK(gate.allowed);
        }

        // Scenario C (V-P1-01): 10:05 SUCCEEDED T=0 +500k sell + T=1 +100k sell (no tautology double-count!)
        {
            m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 10, 5), false);
            e.mock->live_balance_check = true;
            auto pools = e.ctx->pools();
            pools.broker_cash_usd = money("1600000");  // 1,000k base + 500k T=0 (already credited) + 100k T=1 (pending)
            e.ctx->save_pools(pools, true);

            const auto bal = broker::parse_tw_balance(
                broker::FeedJson{{"acc_balance", 1500000}},  // already includes T=0 +500k!
                broker::FeedJson::array({
                    broker::FeedJson{{"date", "2026-12-08"}, {"amount", 500000}, {"T", 0}},
                    broker::FeedJson{{"date", "2026-12-09"}, {"amount", 100000}, {"T", 1}},
                }),
                e.ctx->now_ms());
            REQUIRE(bal.has_value());
            e.mock->balance = *bal;

            const auto safe = engine::compute_safe_withdrawable(*e.ctx, true);
            CHECK(safe.value("cash_diff_usd", -999.0) == doctest::Approx(0.0));
            const auto gate = engine::evaluate_buy_cash_gate(*e.ctx, money("100000"));
            CHECK(gate.allowed);
        }
    }

    TEST_CASE("V-P1-02: Processing buy comp reserves cash and blocks cash-deficit ack even if cash_deferred was true") {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 10, 30), false);
        auto pools = e.ctx->pools();
        pools.broker_cash_usd = money("5000");
        e.ctx->save_pools(pools, true);

        storage::QueuedCompensationOrder c;
        c.id = "comp-proc-p102";
        c.symbol = "NVDA";
        c.action = core::Action::Buy;
        c.order_type = storage::OrderKind::Lmt;
        c.tif = storage::TifType::Day;
        c.source = storage::CompSource::Spot;
        c.leg_type = storage::LegType::Spot;
        c.status = core::CompStatus::Processing;
        c.cash_deferred = true;  // stale flag carried from earlier InsufficientCash
        c.quantity = sh(10);
        c.original_trigger_price = px("100");
        c.budget_cap_usd = money("1050");
        c.created_at = e.ctx->now_iso();
        e.ctx->db().save_compensation_order(c, e.ctx->now_iso());

        const auto res = engine::buy_reservations(*e.ctx, e.ctx->settings());
        CHECK(res.all >= money("1050"));

        // Must block acknowledge_cash_deficit because a Processing buy comp is in-flight!
        e.mock->live_balance_check = true;
        broker::BrokerAccountBalance bal;
        bal.available_cash = money("3000");
        bal.total_cash = money("3000");
        e.mock->balance = bal;
        CHECK_THROWS_AS((void)engine::acknowledge_cash_deficit(*e.ctx, "轉出資金", false, "idk-p102"), engine::EngineError);
    }

    TEST_CASE("V-P1-03: emergency kill persists cancel intent on unlinked Unknown order and cancels immediately upon late binding") {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 10, 30), false);
        storage::OrderRecord unk;
        unk.id = "ord-unk-p103";
        unk.broker_order_id = "";  // unlinked at kill time!
        unk.idempotency_key = "idk-unk-p103";
        unk.symbol = "NVDA";
        unk.action = core::Action::Buy;
        unk.order_type = storage::OrderKind::Lmt;
        unk.tif = storage::TifType::Day;
        unk.leg_type = storage::LegType::Spot;
        unk.quantity = sh(5);
        unk.limit_price = px("100");
        unk.status = core::OrderStatus::Unknown;
        unk.created_at = e.ctx->now_iso();
        e.ctx->db().save_order(unk);

        (void)engine::engage_kill_switch(*e.ctx, "急停測試");
        const auto after_kill = e.ctx->db().get_order_by_id(unk.id);
        REQUIRE(after_kill.has_value());
        CHECK(after_kill->user_cancel_requested);

        // Broker later reports the order actually reached the exchange!
        broker::BrokerTradeStatus tr;
        tr.broker_order_id = "BRK-LATE-P103";
        tr.symbol = "NVDA";
        tr.action = core::Action::Buy; tr.has_action = true;
        tr.status = broker::TradeStatus::Submitted;
        tr.order_qty = sh(5);
        tr.filled_qty = Shares{};
        tr.limit_price = px("100");
        tr.order_type = storage::OrderKind::Lmt;
        tr.tif = storage::TifType::Day;
        tr.order_datetime_ms = e.ctx->now_ms();
        e.mock->all_trades = {tr};
        e.mock->statuses[tr.broker_order_id] = tr;

        (void)engine::reconcile_unknown_orders(*e.ctx, true);
        CHECK(e.mock->cancel_calls >= 1);
        CHECK(e.mock->last_cancel_id == "BRK-LATE-P103");
    }

    TEST_CASE("V-P1-04 & V-P1-06: atomic tentative correction + reversal restores pools/fills; TW partial-fill+cancel sets hold and blocks unproven roll") {
        // V-P1-04: tentative fill (5 sh @ 100) -> MarkFilled (10 sh @ 110) -> reverse_manual_fill restores exact pools & fills
        {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 10, 30), false);
            auto pools = e.ctx->pools();
            pools.broker_cash_usd = money("10000");
            e.ctx->save_pools(pools, true);

            storage::OrderRecord ord;
            ord.id = "ord-p104";
            ord.broker_order_id = "BRK-P104";
            ord.symbol = "NVDA";
            ord.action = core::Action::Buy;
            ord.order_type = storage::OrderKind::Lmt;
            ord.tif = storage::TifType::Day;
            ord.leg_type = storage::LegType::Spot;
            ord.quantity = sh(10);
            ord.limit_price = px("110");
            ord.status = core::OrderStatus::Submitted;
            ord.created_at = e.ctx->now_iso();
            e.ctx->db().save_order(ord);

            // Step 1: initial tentative partial fill (5 sh @ 100)
            broker::BrokerTradeStatus t1;
            t1.broker_order_id = ord.broker_order_id;
            t1.symbol = "NVDA";
            t1.action = core::Action::Buy; t1.has_action = true; t1.order_datetime_ms = e.clock.now_utc_ms();
            t1.status = broker::TradeStatus::PartiallyFilled;
            t1.order_qty = sh(10);
            t1.filled_qty = sh(5);
            t1.avg_fill_price = px("100");
            t1.price_is_tentative = true;
            (void)engine::process_single_order_update(*e.ctx, t1);

            auto mid = *e.ctx->db().get_order_by_id(ord.id);
            REQUIRE(mid.tentative_fill_price);
            const Money cash_before_mark = e.ctx->pools().broker_cash_usd;
            mid.status = core::OrderStatus::NeedsReview;
            e.ctx->db().save_order(mid);

            // Step 2: operator resolves NeedsReview via MarkFilled with real avg price 110 for all 10 shares
            engine::ReviewRequest rreq;
            rreq.order_id = ord.id;
            rreq.action = engine::ReviewAction::MarkFilled;
            rreq.filled_quantity = sh(10);
            rreq.fill_price = px("110");
            rreq.note = "確認真實均價";
            (void)engine::resolve_review_order(*e.ctx, rreq);

            const Money cash_after_mark = e.ctx->pools().broker_cash_usd;
            CHECK(cash_after_mark < cash_before_mark);

            // Step 3: reverse_manual_fill MUST restore pre-correction cash AND tentative_fill_price AND prior order_fills!
            (void)engine::reverse_manual_fill(*e.ctx, ord.id, "沖銷校正測試", engine::review_revision(*e.ctx->db().get_order_by_id(ord.id)));
            CHECK(e.ctx->pools().broker_cash_usd == cash_before_mark);
            const auto restored = *e.ctx->db().get_order_by_id(ord.id);
            CHECK(restored.tentative_fill_price);
            CHECK(restored.filled_quantity == sh(5));
            const auto fills = e.ctx->db().list_order_fills(ord.id);
            REQUIRE(fills.size() == 1U);
            CHECK(fills.front().fill_price == px("100"));
        }

        // V-P1-06: TW intraday partial-fill + cancel sets bot tranche user_hold_date
        {
            m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 10, 30), false);
            auto pools = e.ctx->pools();
            pools.broker_cash_usd = money("5000000");
            e.ctx->save_pools(pools, true);

            storage::BotConfig bot;
            bot.id = "bot-p106";
            bot.name = "Bot-P106";
            bot.symbol = "2330";
            bot.budget_usd = money("2000000");
            bot.reference_high = px("1000");
            bot.status = core::BotStatus::Monitoring;
            storage::TrancheState tr;
            tr.index = 1;
            tr.trigger_price = px("950");
            tr.planned_shares = sh(1000);
            tr.status = core::TrancheStatus::Submitted;
            tr.staged_order_id = "ord-p106";
            bot.tranches = {tr};
            e.ctx->db().save_bot(bot, e.ctx->now_iso());

            auto ord = make_tw_order("ord-p106", "2330", core::Action::Buy, 1000, "950", e.ctx->now_iso());
            ord.bot_id = bot.id;
            ord.leg_type = storage::LegType::Tranche;
            ord.leg_index = 1;
            ord.cycle_count = bot.cycle_count;
            e.ctx->db().save_order(ord);

            // Intraday partial fill 200 + broker-app cancel remaining 800 in one update
            broker::BrokerTradeStatus upd;
            upd.broker_order_id = ord.broker_order_id;
            upd.symbol = "2330";
            upd.action = core::Action::Buy; upd.has_action = true; upd.order_datetime_ms = e.clock.now_utc_ms();
            upd.status = broker::TradeStatus::Cancelled;
            upd.order_qty = sh(1000);
            upd.filled_qty = sh(200);
            upd.avg_fill_price = px("950");
            (void)engine::process_single_order_update(*e.ctx, upd);

            const auto b_after = *e.ctx->db().get_bot(bot.id);
            CHECK(b_after.tranches[0].user_hold_date == std::optional<std::string>("2026-12-08"));
        }
    }

    TEST_CASE("V-P1-05: order_guards blocks halted quotes and fails closed on stale/untradable unbanded quotes") {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 10, 30), false);
        auto pools = e.ctx->pools();
        pools.broker_cash_usd = money("50000");
        e.ctx->save_pools(pools, true);

        // Halted quote -> blocked even if limit price looks normal
        feeds::Quote hq;
        hq.symbol = "NVDA";
        hq.price = px("100");
        hq.prev_close = px("100");
        hq.is_halted = true;
        hq.source = feeds::QuoteSource::ShioajiUs;
        hq.rth_session_ready = true;
        e.mock->full_quotes["NVDA"] = hq;

        engine::SubmitIntent intent;
        intent.draft.symbol = "NVDA";
        intent.draft.action = core::Action::Buy;
        intent.draft.quantity = sh(5);
        intent.draft.limit_price = px("100");
        intent.draft.order_type = storage::OrderKind::Lmt;
        intent.draft.tif = storage::TifType::Day;
        intent.draft.leg_type = storage::LegType::Spot;
        intent.draft.idempotency_key = "idk-p105-halt";
        const auto r1 = e.gw->submit(intent);
        CHECK(r1.kind == engine::SubmitKind::Blocked);
        CHECK(r1.block_code == engine::BlockCode::InvalidOrder);
        CHECK(e.mock->place_calls == 0);

        // Stale unbanded quote WITH prev_close still enforces ±25% fat-finger collar!
        feeds::Quote sq;
        sq.symbol = "NVDA";
        sq.price = px("100");
        sq.prev_close = px("100");
        sq.is_stale = true;
        sq.source = feeds::QuoteSource::ShioajiUs;
        e.mock->full_quotes["NVDA"] = sq;

        intent.draft.limit_price = px("130");
        intent.draft.idempotency_key = "idk-p105-stale-ff";
        const auto r2 = e.gw->submit(intent);
        CHECK(r2.kind == engine::SubmitKind::Blocked);
        CHECK(r2.block_code == engine::BlockCode::PriceBand);
        CHECK(e.mock->place_calls == 0);

        // Stale unbanded quote WITHOUT prev_close -> Fail-Closed (BrokerUnhealthy)!
        sq.prev_close = Px{};
        e.mock->full_quotes["NVDA"] = sq;
        intent.draft.limit_price = px("100");
        intent.draft.idempotency_key = "idk-p105-stale-noref";
        const auto r3 = e.gw->submit(intent);
        CHECK(r3.kind == engine::SubmitKind::Blocked);
        CHECK(r3.block_code == engine::BlockCode::BrokerUnhealthy);
        CHECK(e.mock->place_calls == 0);
    }

    TEST_CASE("V-P1-07: TW 08:45 pre-open blocks HWM mutation, trailing exit flip/revert, and ETF bot live evaluation") {
        m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 8, 45), false);
        e.mock->quotes["2330"] = px("1080");  // 8% higher pre-open trial print
        e.mock->limits = {px("900"), px("1100")};

        storage::BotConfig bot;
        bot.id = "bot-p107";
        bot.name = "Bot-P107";
        bot.symbol = "2330";
        bot.budget_usd = money("1000000");
        bot.reference_high = px("1000");
        bot.total_shares = sh(1000);
        bot.avg_cost = px("900");
        bot.total_cost_basis = money("900000");
        bot.trailing_armed = true;
        bot.trailing_high_price = px("1000");
        bot.trailing_stop_pct = ratio("5");
        bot.status = core::BotStatus::Monitoring;
        storage::TakeProfitTierState t1;
        t1.tier = 1;
        t1.status = core::TierStatus::Filled;
        storage::TakeProfitTierState t2;
        t2.tier = 2;
        t2.status = core::TierStatus::Filled;
        storage::TakeProfitTierState t3;
        t3.tier = 3;
        t3.status = core::TierStatus::Armed;
        t3.planned_shares = sh(1000);
        t3.target_price = px("950");
        bot.tp_tiers = {t1, t2, t3};
        e.ctx->db().save_bot(bot, e.ctx->now_iso());

        // Pre-open 08:45 high print MUST NOT raise trailing_high_price
        (void)engine::evaluate_bot(*e.ctx, *e.gw, bot.id);
        CHECK(e.ctx->db().get_bot(bot.id)->trailing_high_price == px("1000"));

        // Pre-open 08:45 low print MUST NOT flip Armed -> Exiting or submit sell order
        e.mock->quotes["2330"] = px("910");
        (void)engine::evaluate_bot(*e.ctx, *e.gw, bot.id);
        const auto b_low = *e.ctx->db().get_bot(bot.id);
        CHECK_FALSE(b_low.tp_tiers[2].exit_active);
        CHECK(b_low.tp_tiers[2].status == core::TierStatus::Armed);
        CHECK(e.mock->place_calls == 0);

        // Direct drive_trailing_exit with rth_ready=false MUST NOT flip Armed -> Exiting
        const auto q = e.mock->get_quote("2330");
        CHECK(engine::drive_trailing_exit(*e.ctx, *e.gw, bot.id, q, e.ctx->session(), px("910"), false).empty());
        CHECK_FALSE(e.ctx->db().get_bot(bot.id)->tp_tiers[2].exit_active);

        // TW ETF bot at 08:45 pre-open MUST NOT mutate reference_high or fire orders
        e.mock->quotes["2317"] = px("200");
        engine::etf::CreateEtfRequest creq;
        creq.ticker = "TWAI";
        creq.name = "TW AI";
        creq.constituents = {{"2330", ratio("50"), "", ""}, {"2317", ratio("50"), "", ""}};
        const auto etf = engine::etf::create_custom_etf(*e.ctx, creq);

        storage::BotConfig ebot;
        ebot.id = "ebot-p107";
        ebot.name = "ETF-P107";
        ebot.symbol = etf.at("ticker").get<std::string>();
        ebot.custom_etf_id = etf.at("id").get<std::string>();
        ebot.budget_usd = money("1000000");
        ebot.reference_high = px("100");
        ebot.anchor_mode = storage::AnchorMode::SwingHigh;
        ebot.status = core::BotStatus::Monitoring;
        storage::TrancheState etr;
        etr.index = 1;
        etr.trigger_price = px("99");
        etr.planned_shares = sh(10);
        ebot.tranches = {etr};
        e.ctx->db().save_bot(ebot, e.ctx->now_iso());

        e.mock->quotes["2330"] = px("1090");  // pushes NAV well above 100
        CHECK(engine::etf::evaluate_etf_bot(*e.ctx, *e.gw, ebot.id).empty());
        CHECK(e.ctx->db().get_bot(ebot.id)->reference_high == px("100"));
        CHECK(e.mock->place_calls == 0);
    }

    TEST_CASE("V-P1-08: owner-scoped corp_action_exit_freeze is lifted on save_position_protection_plan without unfreezing plain bot") {
        m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 9, 15), false);
        e.mock->quotes["2330"] = px("950");

        storage::ManualPosition mp;
        mp.symbol = "2330";
        mp.shares = sh(1000);
        mp.avg_cost = px("1000");
        mp.total_cost_basis = money("1000000");
        e.ctx->db().save_manual_position(mp, e.ctx->now_iso());

        engine::set_corp_action_exit_freeze(*e.ctx, "2330");
        engine::set_corp_action_exit_freeze(*e.ctx, engine::prot_exit_freeze_key("2330"));
        CHECK(engine::corp_action_exit_frozen(*e.ctx, "2330"));
        CHECK(engine::corp_action_exit_frozen(*e.ctx, engine::prot_exit_freeze_key("2330")));

        engine::Json body = engine::Json::object();
        body["rules"] = engine::Json::array({engine::Json{
            {"kind", "stop_loss"}, {"trigger_price", 900.0}, {"qty_pct", 100.0}, {"status", "active"},
        }});
        (void)engine::save_position_protection_plan(*e.ctx, "2330", body);

        // Manual protection freeze lifted, plain bot freeze untouched!
        CHECK_FALSE(engine::corp_action_exit_frozen(*e.ctx, engine::prot_exit_freeze_key("2330")));
        CHECK(engine::corp_action_exit_frozen(*e.ctx, "2330"));
    }

    TEST_CASE("V-P1-09, V-P1-10, V-P1-11: TW T+0 SL uses BestOpen, non-chase reject re-arms preserving comp, edit/delete preserves/cancels comp") {
        m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 10, 0), false);
        e.mock->quotes["2330"] = px("900");

        storage::ManualPosition mp;
        mp.symbol = "2330";
        mp.shares = sh(2000);
        mp.avg_cost = px("1000");
        mp.total_cost_basis = money("2000000");
        e.ctx->db().save_manual_position(mp, e.ctx->now_iso());

        // V-P1-10: StopLoss ProtectiveLmt -> BestOpen + Mkt + no prior-day min_sell_floor_price; TakeProfit -> Fixed + floor
        engine::PositionProtectionRule sl;
        sl.id = "ppr-sl1";
        sl.kind = engine::ProtectionKind::StopLoss;
        sl.exec_type = engine::ProtectionExecType::ProtectiveLmt;
        sl.slippage_pct = ratio("2");
        const auto sl_comp = engine::pprot_detail::build_tw_t1_comp(*e.ctx, sl, "2330", sh(1000), px("900"), e.ctx->session(), e.ctx->now_iso());
        CHECK(sl_comp.cap_mode == storage::CapMode::BestOpen);
        CHECK(sl_comp.order_type == storage::OrderKind::Mkt);
        CHECK(sl_comp.is_trailing_stop);
        CHECK_FALSE(sl_comp.min_sell_floor_price.has_value());

        engine::PositionProtectionRule tp;
        tp.id = "ppr-tp1";
        tp.kind = engine::ProtectionKind::TakeProfit;
        tp.exec_type = engine::ProtectionExecType::ProtectiveLmt;
        tp.slippage_pct = ratio("1");
        const auto tp_comp = engine::pprot_detail::build_tw_t1_comp(*e.ctx, tp, "2330", sh(1000), px("1100"), e.ctx->session(), e.ctx->now_iso());
        CHECK(tp_comp.cap_mode == storage::CapMode::Fixed);
        CHECK(tp_comp.order_type == storage::OrderKind::Lmt);
        CHECK(tp_comp.min_sell_floor_price.has_value());

        // V-P1-09: Mixed yesterday+today SL rule where today's order is rejected (non-chase) while next-day comp is Queued
        e.ctx->db().save_compensation_order(sl_comp, e.ctx->now_iso());
        auto rej_ord = make_tw_order("ord-p109-rej", "2330", core::Action::Sell, 1000, "882", e.ctx->now_iso(), core::OrderStatus::Rejected);
        rej_ord.note = "圈券競態拒單";
        e.ctx->db().save_order(rej_ord);

        engine::PositionProtectionPlan plan;
        plan.symbol = "2330";
        plan.base_shares = sh(2000);
        sl.status = engine::ProtectionStatus::Triggered;
        sl.trigger_price = px("900");
        sl.qty_mode = engine::ProtectionQtyMode::Percent;
        sl.qty_pct = ratio("100");
        sl.target_shares = sh(2000);
        sl.linked_order_ids = {rej_ord.id};
        sl.linked_comp_id = sl_comp.id;
        sl.chase_reprice_pending = false;
        plan.rules = {sl};
        engine::pprot_detail::save_plan_now(*e.ctx, plan);

        (void)engine::reconcile_position_protections(*e.ctx, "2330");
        const auto after_rec = *engine::get_position_protection(*e.ctx, "2330");
        REQUIRE(after_rec.rules.size() == 1U);
        CHECK(after_rec.rules[0].status == engine::ProtectionStatus::Active);
        CHECK(after_rec.rules[0].linked_comp_id == std::optional<std::string>(sl_comp.id));
        CHECK(after_rec.rules[0].consecutive_rejects == 1);

        // V-P1-11 (edit): editing trigger_price on Active rule MUST preserve linked_comp_id & target_shares
        engine::Json edit_body = engine::Json::object();
        edit_body["rules"] = engine::Json::array({engine::Json{
            {"id", sl.id}, {"kind", "stop_loss"}, {"trigger_price", 895.0}, {"qty_mode", "percent"}, {"qty_pct", 100.0}, {"status", "active"},
        }});
        const auto edited = engine::save_position_protection_plan(*e.ctx, "2330", edit_body);
        REQUIRE(edited.rules.size() == 1U);
        CHECK(edited.rules[0].linked_comp_id == std::optional<std::string>(sl_comp.id));
        CHECK(edited.rules[0].target_shares == sh(2000));

        // V-P1-11 (remove): removing Active rule via save MUST cancel orphaned comp-pprot-*!
        engine::Json empty_body = engine::Json::object();
        empty_body["rules"] = engine::Json::array();
        (void)engine::save_position_protection_plan(*e.ctx, "2330", empty_body);
        const auto comp_after = *e.ctx->db().get_compensation_order(sl_comp.id);
        CHECK(comp_after.status == core::CompStatus::CancelledUser);
    }

    TEST_CASE("V-P1-12: ETF bot open basket cash block sets next_retry_at and cash_wait in one atomic pass") {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 10, 30), false);
        auto pools = e.ctx->pools();
        pools.broker_cash_usd = money("100");  // far below basket cost
        e.ctx->save_pools(pools, true);
        e.mock->quotes["NVDA"] = px("100");
        e.mock->quotes["AVGO"] = px("200");

        engine::etf::CreateEtfRequest creq;
        creq.ticker = "AI-P112";
        creq.name = "AI P112";
        creq.constituents = {{"NVDA", ratio("50"), "", ""}, {"AVGO", ratio("50"), "", ""}};
        const auto etf = engine::etf::create_custom_etf(*e.ctx, creq);

        storage::BotConfig ebot;
        ebot.id = "ebot-112";
        ebot.name = "ETF-112";
        ebot.symbol = etf.at("ticker").get<std::string>();
        ebot.custom_etf_id = etf.at("id").get<std::string>();
        ebot.budget_usd = money("10000");
        ebot.reference_high = px("100");
        ebot.status = core::BotStatus::Monitoring;
        storage::TrancheState etr;
        etr.index = 1;
        etr.trigger_price = px("99");
        etr.allocated_usd = money("2000");
        etr.planned_shares = sh(10);
        etr.etf_fired_date = "2026-12-08";
        etr.etf_basket_id = "bsk-112";
        storage::EtfBasketLeg leg1;
        leg1.symbol = "NVDA";
        leg1.planned_shares = sh(5);
        leg1.est_price = px("100");
        etr.etf_legs = {leg1};
        ebot.tranches = {etr};
        e.ctx->db().save_bot(ebot, e.ctx->now_iso());

        storage::QueuedCompensationOrder c1;
        c1.id = "comp-etfbot-1";
        c1.bot_id = ebot.id;
        c1.cycle_count = ebot.cycle_count;
        c1.custom_etf_id = etf.at("id").get<std::string>();
        c1.etf_basket_id = "bsk-112";
        c1.source = storage::CompSource::Bot;
        c1.leg_type = storage::LegType::Tranche;
        c1.leg_index = 1;
        c1.symbol = "NVDA";
        c1.action = core::Action::Buy;
        c1.order_type = storage::OrderKind::Lmt;
        c1.tif = storage::TifType::Day;
        c1.quantity = sh(5);
        c1.original_trigger_price = px("100");
        c1.budget_cap_usd = money("510");
        c1.created_at = e.ctx->now_iso();
        e.ctx->db().save_compensation_order(c1, e.ctx->now_iso());

        (void)engine::process_compensation_queue(*e.ctx, *e.gw);
        const auto after = *e.ctx->db().get_compensation_order(c1.id);
        CHECK(after.wait_code == std::optional<std::string>("cash_wait"));
        CHECK(after.next_retry_at.has_value());
        CHECK(after.cash_deferred);
    }

    TEST_CASE("V-P1-14 & V-P1-15: cancel RPC timeout exceeds sidecar budget; disconnected Shioaji sync_open_orders throws") {
        CHECK(broker::kRpcCancelTimeoutMs == 25'000);
        CHECK(broker::rpc_timeout_ms("order.cancel") == broker::kRpcCancelTimeoutMs);

        core::SystemClock clk;
        market::TwseCalendarRegistry cal;
        market::QuoteBoard board;
        m3test::MockHttp http;
        feeds::MdpOptions mopt;
        mopt.market = core::Market::TW;
        feeds::MarketDataProvider md(mopt, http, clk, cal, nullptr, &board);
        broker::SessionPool pool;
        auto sup = std::make_shared<broker::SidecarSupervisor>(broker::SupervisorOptions{}, clk);
        broker::ShioajiDeps deps{sup, md, board, clk, cal, pool};
        broker::ShioajiCredentials creds;
        broker::ShioajiTWBroker tw_brk(deps, creds);
        // V-P1-15: disconnected sync_open_orders MUST throw instead of returning {} silently!
        CHECK_THROWS_AS((void)tw_brk.sync_open_orders({"BRK-1"}, false), std::runtime_error);
        CHECK_THROWS_AS((void)tw_brk.list_all_trades(), std::runtime_error);
    }

    TEST_CASE("V-P1-16..V-P1-19: recovery gate in Monitor/engines, Fail-Closed recovery, unhealthy reconcile, and account_monitored") {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 10, 30), false);
        e.mock->quotes["NVDA"] = px("100");

        // Insert a stuck processing comp
        storage::QueuedCompensationOrder proc;
        proc.id = "comp-proc-p117";
        proc.symbol = "NVDA";
        proc.action = core::Action::Buy;
        proc.order_type = storage::OrderKind::Lmt;
        proc.tif = storage::TifType::Day;
        proc.source = storage::CompSource::Spot;
        proc.leg_type = storage::LegType::Spot;
        proc.status = core::CompStatus::Processing;
        proc.quantity = sh(2);
        proc.original_trigger_price = px("100");
        proc.created_at = e.ctx->now_iso();
        e.ctx->db().save_compensation_order(proc, e.ctx->now_iso());

        // V-P1-19: Processing comp keeps background live account monitored even when broker disconnected!
        e.mock->healthy = false;
        CHECK(engine::account_monitored_on_strand(*e.ctx, false));

        // V-P1-18: unhealthy live broker -> reconcile_positions returns unavailable!
        const auto rec_u = engine::reconcile_positions(*e.ctx);
        CHECK(rec_u.value("status", "") == "unavailable");

        // V-P1-16: !recovery_complete() blocks Monitor strategy stages & engine entry points!
        e.ctx->set_recovery_complete(false);
        CHECK(engine::process_compensation_queue(*e.ctx, *e.gw).empty());
        CHECK(e.ctx->db().get_compensation_order(proc.id)->status == core::CompStatus::Processing);

        // V-P1-17: run_startup_recovery keeps recovery_complete=false when sync throws!
        e.mock->healthy = true;
        e.mock->sync_throws = true;
        storage::OrderRecord open_ord = make_tw_order("ord-p117", "NVDA", core::Action::Buy, 1, "100", e.ctx->now_iso());
        e.ctx->db().save_order(open_ord);
        (void)engine::run_startup_recovery(*e.ctx);
        CHECK_FALSE(e.ctx->recovery_complete());

        // When broker sync succeeds, run_startup_recovery recovers stuck processing comp AND sets recovery_complete=true!
        e.mock->sync_throws = false;
        (void)engine::run_startup_recovery(*e.ctx);
        CHECK(e.ctx->recovery_complete());
        CHECK(e.ctx->db().get_compensation_order(proc.id)->status == core::CompStatus::Queued);
    }

    TEST_CASE("V-P1-20 & bonus: bounded kill global bucket, no 428 Oracle without X-Account-Id, duplicate Sec-Fetch-Site 400") {
        m4capi::Rig rig(false, /*trust_reverse_proxy=*/true);
        const auto set_pin = rig.call("PUT", "/api/settings", R"({"access_pin":"SuperSafe1234"})", "paper");
        REQUIRE(set_pin.status == 200);

        // Bonus: duplicate Sec-Fetch-Site header -> 400 Bad Request
        const auto dup_sfs = m2test::request(rig.port, "GET", "/api/health",
                                             {{"Host", "127.0.0.1"}, {"Sec-Fetch-Site", "same-origin"}, {"Sec-Fetch-Site", "cross-site"}});
        CHECK(dup_sfs.status == 400);

        // Exhaust normal global PIN bucket (30 failures)
        for (int ip_i = 1; ip_i <= 6; ++ip_i) {
            const std::string atk = "198.51.100." + std::to_string(ip_i);
            for (int k = 0; k < 5; ++k) {
                (void)rig.call("POST", "/api/auth/verify", R"({"pin":"wrongpin99"})", "paper", {{"X-Real-IP", atk}});
            }
        }

        // V-P1-20 (no 428 Oracle): POST /api/kill-switch WITHOUT X-Account-Id does NOT get kill bucket -> hits normal 429!
        const auto no_acct = rig.call("POST", "/api/kill-switch", R"({"enabled":true})", "",
                                      {{"X-Real-IP", "203.0.113.50"}, {"X-Access-Pin", "SuperSafe1234"}});
        CHECK(no_acct.status == 429);

        // V-P1-20 (kill-off not privileged): POST /api/kill-switch {"enabled":false} also hits normal 429!
        const auto kill_off = rig.post("/api/kill-switch", {{"enabled", false}}, "paper",
                                       {{"X-Real-IP", "203.0.113.51"}, {"X-Access-Pin", "SuperSafe1234"}});
        CHECK(kill_off.status == 429);

        // V-P1-20 (bounded kill global bucket <= 16/5m): distributed wrong PINs on kill-all hit 429 on 17th attempt!
        for (int i = 0; i < 16; ++i) {
            const std::string atk = "203.0.113." + std::to_string(100 + i);
            const auto r = rig.call("POST", "/api/accounts/kill-all", R"({"include_paper":false})", "",
                                    {{"X-Real-IP", atk}, {"X-Access-Pin", "badpin9999"}});
            CHECK(r.status == 401);
        }
        const auto bounded = rig.call("POST", "/api/accounts/kill-all", R"({"include_paper":false})", "",
                                      {{"X-Real-IP", "203.0.113.200"}, {"X-Access-Pin", "SuperSafe1234"}});
        CHECK(bounded.status == 429);
    }
}
