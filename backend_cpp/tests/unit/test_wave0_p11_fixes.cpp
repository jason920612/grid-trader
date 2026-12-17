// Wave 0 Phase 11 Bank-Grade Re-Audit (P0-1, P1-1..P1-8 & coupled P2s) regression suite.
#include "engine/account_actor.hpp"
#include "engine/bot_evaluate.hpp"
#include "engine/cash_sync.hpp"
#include "engine/classic_grid.hpp"
#include "engine/classic_grid_exec.hpp"
#include "engine/comp_exec.hpp"
#include "engine/subscriptions.hpp"
#include "engine/watcher_index.hpp"
#include "engine/corp_action_check.hpp"
#include "engine/etf/etf_bot_basket.hpp"
#include "engine/etf/etf_bot_queue.hpp"
#include "engine/fills.hpp"
#include "engine/intents.hpp"
#include "engine/monitor.hpp"
#include "engine/order_sync.hpp"
#include "engine/order_updates.hpp"
#include "engine/position_protections.hpp"
#include "engine/position_protections_internal.hpp"
#include "engine/recovery.hpp"
#include "engine/reconcile.hpp"
#include "m4a_support.hpp"
#include "m4b_support.hpp"
#include "storage/data_store.hpp"

#include <asio/thread_pool.hpp>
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
    o.quantity = sh(qty);
    o.limit_price = px(limit);
    o.status = st;
    o.created_at = iso;
    o.updated_at = iso;
    return o;
}

}  // namespace

TEST_SUITE("wave0_p11_fixes") {
    TEST_CASE("P0-1: TW T=0 watch never confirms on drop==0 (small t0_need or T-1 posted_fee_diff dilution) or external partial transfer") {
        // 1) Small odd-lot T=0 payable NT$90 (< NT$100) with zero bank debit MUST stay unconfirmed!
        {
            m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-09", 9, 0), false);
            e.mock->healthy = true;
            auto pools = e.ctx->pools();
            pools.broker_cash_usd = money("10000");
            (void)e.ctx->save_pools(pools, true);
            broker::BrokerAccountBalance bal;
            bal.currency = "TWD";
            bal.settlement_verified = true;
            bal.total_cash = money("10090");
            bal.available_cash = money("10090");
            bal.pending_payable = money("90");
            broker::BrokerSettlement s0;
            s0.date = "2026-12-09";
            s0.amount = money("-90");
            s0.t_day = 0;
            bal.settlement_rows.push_back(s0);
            (void)engine::tw_combined_payable(*e.ctx, bal, money("90"));

            // 10:05 bank did NOT debit anything (drop == 0)! Must remain unconfirmed!
            e.clock.set_utc_ms(tpe("2026-12-09", 10, 5));
            bal.pending_payable = Money{};
            bal.settlement_rows.clear();
            storage::OrderRecord buy = make_ord("ord-small-t0", "2330", Action::Buy, 1, "89",
                                                core::format_iso_utc(tpe("2026-12-07", 10, 0)), OrderStatus::Filled);
            buy.filled_quantity = sh(1);
            buy.fill_price = px("89");
            buy.fee_usd = money("1");
            e.ctx->db().save_order(buy);
            storage::OrderFill f{"f-s0", buy.id, buy.broker_order_id, "2330", "buy", sh(1), sh(1), px("89"), money("89"),
                                 money("1"), core::format_iso_utc(tpe("2026-12-07", 10, 0))};
            REQUIRE(e.ctx->db().record_order_fill(f));

            const auto p1005 = engine::tw_combined_payable(*e.ctx, bal, Money{});
            CHECK(p1005.t0_debit_unconfirmed);
            CHECK(p1005.statutory >= money("90"));

            // 10:10 bank actually debits NT$90 -> drop==90 -> confirmed!
            e.clock.set_utc_ms(tpe("2026-12-09", 10, 10));
            bal.total_cash = money("10000");
            bal.available_cash = money("10000");
            const auto p1010 = engine::tw_combined_payable(*e.ctx, bal, Money{});
            CHECK_FALSE(p1010.t0_debit_unconfirmed);
            CHECK(p1010.statutory == Money{});
        }

        // 2) T-1 huge trades (posted_fee_diff ~ NT$12k) MUST NOT dilute T=0 drop_tol!
        {
            m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-09", 9, 0), false);
            e.mock->healthy = true;
            auto pools = e.ctx->pools();
            pools.broker_cash_usd = money("100000");
            (void)e.ctx->save_pools(pools, true);
            // T-2 buy NT$20,000 + T-1 huge buy NT$5,000,000 (posted on T=1)
            auto b2 = make_ord("ord-t2-20k", "2330", Action::Buy, 200, "100", core::format_iso_utc(tpe("2026-12-07", 10, 0)), OrderStatus::Filled);
            b2.filled_quantity = sh(200);
            b2.fill_price = px("100");
            b2.fee_usd = money("10");
            e.ctx->db().save_order(b2);
            REQUIRE(e.ctx->db().record_order_fill({"f-t2", b2.id, b2.broker_order_id, "2330", "buy", sh(200), sh(200), px("100"),
                                                   money("20000"), money("10"), core::format_iso_utc(tpe("2026-12-07", 10, 0))}));
            auto b1 = make_ord("ord-t1-5m", "2330", Action::Buy, 50000, "100", core::format_iso_utc(tpe("2026-12-08", 10, 0)), OrderStatus::Filled);
            b1.filled_quantity = sh(50000);
            b1.fill_price = px("100");
            b1.fee_usd = money("2000");
            e.ctx->db().save_order(b1);
            REQUIRE(e.ctx->db().record_order_fill({"f-t1", b1.id, b1.broker_order_id, "2330", "buy", sh(50000), sh(50000), px("100"),
                                                   money("5000000"), money("2000"), core::format_iso_utc(tpe("2026-12-08", 10, 0))}));

            broker::BrokerAccountBalance bal;
            bal.currency = "TWD";
            bal.settlement_verified = true;
            bal.total_cash = money("5127153");
            bal.available_cash = money("5127153");
            bal.pending_payable = money("5027153");
            broker::BrokerSettlement r0;
            r0.date = "2026-12-09";
            r0.amount = money("-20028");
            r0.t_day = 0;
            broker::BrokerSettlement r1;
            r1.date = "2026-12-10";
            r1.amount = money("-5007125");
            r1.t_day = 1;
            bal.settlement_rows = {r0, r1};
            (void)engine::tw_combined_payable(*e.ctx, bal, money("5027153"));

            // 10:05 external NT$8,000 transfer (drop == 8,000 != 20,028) MUST NOT confirm T=0!
            e.clock.set_utc_ms(tpe("2026-12-09", 10, 5));
            bal.total_cash = money("5119153");
            bal.available_cash = money("5119153");
            bal.pending_payable = money("5007125");
            bal.settlement_rows = {r1};
            const auto p1005 = engine::tw_combined_payable(*e.ctx, bal, money("5007125"));
            CHECK(p1005.t0_debit_unconfirmed);
        }
    }

    TEST_CASE("P1-1: desired_sell_shares isolates new plan_generation from prior-round Filled history") {
        m4a::Env e(BrokerType::Paper, ny("2026-12-09", 11, 0), false);
        // Prior round: 100 shares, 100% TP Filled and left in history (plan_generation = 0)
        engine::PositionProtectionPlan old_plan;
        old_plan.symbol = "NVDA";
        old_plan.base_shares = sh(100);
        old_plan.base_avg_cost = px("100");
        old_plan.plan_generation = 0;
        old_plan.updated_at = e.ctx->now_iso();
        engine::PositionProtectionRule hist;
        hist.id = "r-old-filled";
        hist.kind = engine::ProtectionKind::TakeProfit;
        hist.label = "Old 100%";
        hist.trigger_price = px("120");
        hist.qty_mode = engine::ProtectionQtyMode::Percent;
        hist.qty_pct = ratio("100");
        hist.status = engine::ProtectionStatus::Filled;
        hist.filled_shares = sh(100);
        hist.plan_generation = 0;
        hist.created_at = e.ctx->now_iso();
        hist.updated_at = e.ctx->now_iso();
        old_plan.rules.push_back(hist);
        e.ctx->db().atomic([&] { engine::pprot_detail::save_plan_now(*e.ctx, old_plan); });

        // New round: buy 1,000 shares, save ONE 20% TP rule (keep_base==false -> plan_generation bumps to 1!)
        storage::ManualPosition pos;
        pos.symbol = "NVDA";
        pos.shares = sh(1000);
        pos.avg_cost = px("150");
        pos.total_cost_basis = money("150000");
        e.ctx->db().save_manual_position(pos, e.ctx->now_iso());

        Json body = {{"rules", Json::array({{{"kind", "take_profit"},
                                             {"label", "TP 20%"},
                                             {"trigger_price", 180},
                                             {"qty_mode", "percent"},
                                             {"qty_pct", 20},
                                             {"exec_type", "protective_lmt"},
                                             {"slippage_pct", 1}}})}};
        const auto saved = engine::save_position_protection_plan(*e.ctx, "NVDA", body);
        CHECK(saved.plan_generation == 1);
        const engine::PositionProtectionRule* active_tp = nullptr;
        for (const auto& r : saved.rules) {
            if (r.status == engine::ProtectionStatus::Active) active_tp = &r;
        }
        REQUIRE(active_tp != nullptr);
        CHECK(active_tp->plan_generation == 1);
        // MUST be exactly 200 shares (20% of 1000), NEVER 900 shares inflated by prior 100% Filled history!
        CHECK(engine::pprot_detail::desired_sell_shares(saved, *active_tp, sh(1000)) == sh(200));
    }

    TEST_CASE("P1-2: TW corp action missing prev close sets pending-verify Fail-Closed and defers comp-pprot-*") {
        m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-09", 8, 40), false);
        e.mock->healthy = true;
        storage::ManualPosition pos;
        pos.symbol = "2330";
        pos.shares = sh(1000);
        pos.avg_cost = px("1000");
        pos.total_cost_basis = money("1000000");
        e.ctx->db().save_manual_position(pos, e.ctx->now_iso());

        storage::QueuedCompensationOrder cp;
        cp.id = "comp-pprot-r9-0";
        cp.source = storage::CompSource::Spot;
        cp.symbol = "2330";
        cp.action = Action::Sell;
        cp.order_type = storage::OrderKind::Lmt;
        cp.quantity = sh(1000);
        cp.original_trigger_price = px("980");
        cp.is_trailing_stop = true;
        cp.status = core::CompStatus::Queued;
        cp.created_at = e.ctx->now_iso();
        e.ctx->db().save_compensation_order(cp, e.ctx->now_iso());

        engine::PositionProtectionPlan plan;
        plan.symbol = "2330";
        plan.updated_at = e.ctx->now_iso();
        engine::PositionProtectionRule r;
        r.id = "r9";
        r.kind = engine::ProtectionKind::StopLoss;
        r.trigger_price = px("980");
        r.qty_pct = ratio("100");
        r.status = engine::ProtectionStatus::Triggered;
        r.linked_comp_id = cp.id;
        plan.rules.push_back(r);
        e.ctx->db().atomic([&] { engine::pprot_detail::save_plan_now(*e.ctx, plan); });

        // Missing reference & missing previous close -> check_tw_corporate_actions returns empty events BUT sets pending_verify!
        CHECK(engine::check_tw_corporate_actions(*e.ctx).empty());
        CHECK(engine::corp_action_unverified_today(*e.ctx, "2330"));
        CHECK(engine::corp_action_exit_frozen(*e.ctx, engine::prot_exit_freeze_key("2330")));

        // comp-pprot-* MUST be deferred (wait_code == corp_action_frozen) and NOT blasted at limit-down!
        m4b::set_quote(e, "2330", "980");
        (void)engine::process_compensation_queue(*e.ctx, *e.gw, true);
        const auto after_cp = e.ctx->db().get_compensation_order(cp.id);
        REQUIRE(after_cp.has_value());
        CHECK(after_cp->status == core::CompStatus::Queued);
        CHECK(after_cp->wait_code == "corp_action_frozen");
        CHECK(e.mock->placed.empty());
    }

    TEST_CASE("P1-3 & P1-4: corrupt comp never blocks cycle-reset sell or etf_inflight; callbacks gate on recovery_complete") {
        // P1-3: corrupt queued comp row must NOT abort cancel_compensation_orders_for_bot or etf_inflight
        {
            m4a::Env e(BrokerType::Paper, ny("2026-12-09", 11, 0), false);
            e.ledger->db().exec(
                "INSERT INTO compensation_queue(id, symbol, status, data, created_at) "
                "VALUES ('comp-bad-p13', 'AAPL', 'queued', '{broken', '2026-12-09T10:00:00Z')");
            CHECK_NOTHROW((void)e.ctx->db().cancel_compensation_orders_for_bot("bot-healthy", "reset", e.ctx->now_iso()));
            CHECK_NOTHROW((void)engine::etf::etf_inflight(*e.ctx, "bot-healthy"));
        }

        // P1-4: broker order callback & sync_trigger MUST skip while !recovery_complete()
        {
            const auto dir = std::filesystem::temp_directory_path() / "gt_p1_4_gate";
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
            std::filesystem::create_directories(dir, ec);
            storage::DataStore store(storage::DataStoreOptions{dir, "grid_trader.db", storage::OpenMode::ReadWrite});
            core::ManualClock clk(ny("2026-12-09", 11, 0), 1000);
            market::TwseCalendarRegistry cal;
            asio::thread_pool pool(1);
            auto br = std::make_shared<m4a::MockBroker>(BrokerType::ShioajiLive);
            engine::EngineDeps d;
            d.account = BrokerType::ShioajiLive;
            d.ledger = &store.ledger(BrokerType::ShioajiLive);
            d.config_db = &store.config();
            d.broker = br;
            d.clock = &clk;
            d.calendar = &cal;
            d.calendar_rw = &cal;
            d.settings = [&] { return store.settings_for(BrokerType::ShioajiLive); };
            d.marker_dir = dir;
            engine::AccountActor actor(pool.get_executor(), std::move(d));
            // recovery_complete() is false before actor.start()!
            br->sync_calls = 0;
            if (br->callback) {
                broker::BrokerTradeStatus upd;
                upd.broker_order_id = "BRK-1";
                upd.status = broker::TradeStatus::Filled;
                br->callback(upd);
            }
            actor.post_sync([](engine::EngineContext& ctx, engine::OrderGateway&) {
                CHECK_FALSE(ctx.recovery_complete());
            });
            CHECK(br->sync_calls == 0);
            actor.quiesce();
            pool.join();
            store.close();
            std::filesystem::remove_all(dir, ec);
        }
    }

    TEST_CASE("P1-5, P1-6 & P1-7: durable dup_cancel on Unknown child, tentative price + Cancelled, and CancelledUser multi-leg") {
        // P1-5: Unknown child order (empty broker_order_id) gets user_cancel_requested=true + dup_cancel KV inside fill tx
        {
            m4a::Env e(BrokerType::Paper, ny("2026-12-09", 11, 0), false);
            auto pools = e.ctx->pools();
            pools.broker_cash_usd = money("50000");
            (void)e.ctx->save_pools(pools, true);
            auto d1 = make_ord("ord-p15-d1", "NVDA", Action::Buy, 5, "100", core::format_iso_utc(ny("2026-12-08", 11, 0)),
                               OrderStatus::Expired, storage::TifType::Day);
            d1.leg_type = storage::LegType::Spot;
            e.ctx->db().save_order(d1);

            storage::QueuedCompensationOrder c;
            c.id = "comp-p15-d1";
            c.source = storage::CompSource::Spot;
            c.symbol = "NVDA";
            c.action = Action::Buy;
            c.quantity = sh(5);
            c.status = core::CompStatus::Processing;
            c.rolled_order_ids = {"ord-p15-d1"};
            c.created_at = e.ctx->now_iso();
            e.ctx->db().save_compensation_order(c, e.ctx->now_iso());

            auto d2 = make_ord("ord-p15-d2", "NVDA", Action::Buy, 5, "100", e.ctx->now_iso(), OrderStatus::Unknown, storage::TifType::Day);
            d2.broker_order_id.clear();
            d2.leg_type = storage::LegType::Spot;
            d2.comp_id = c.id;
            e.ctx->db().save_order(d2);

            broker::BrokerTradeStatus upd;
            upd.broker_order_id = d1.broker_order_id;
            upd.status = broker::TradeStatus::Filled;
            upd.filled_qty = sh(5);
            upd.avg_fill_price = px("100");
            REQUIRE(engine::process_single_order_update(*e.ctx, upd).has_value());
            const auto d2_after = e.ctx->db().get_order_by_id("ord-p15-d2");
            REQUIRE(d2_after.has_value());
            CHECK(d2_after->user_cancel_requested);
            CHECK(e.ctx->db().get_kv("dup_cancel:ord-p15-d2").has_value());

            // Once d2 learns its broker_order_id, sync_broker_orders sweeps dup_cancel and cancels it!
            auto d2_bound = *d2_after;
            d2_bound.broker_order_id = "BRK-D2-BOUND";
            d2_bound.status = OrderStatus::Submitted;
            e.ctx->db().save_order(d2_bound);
            (void)engine::sync_broker_orders(*e.ctx, false);
            CHECK(e.mock->last_cancel_id == "BRK-D2-BOUND");
        }

        // P1-6: same-packet tentative price correction + Cancelled MUST transition order to Cancelled!
        {
            m4a::Env e(BrokerType::Paper, ny("2026-12-09", 11, 0), false);
            auto pools = e.ctx->pools();
            pools.broker_cash_usd = money("50000");
            (void)e.ctx->save_pools(pools, true);
            auto o = make_ord("ord-p16", "NVDA", Action::Buy, 10, "100", e.ctx->now_iso(), OrderStatus::Submitted, storage::TifType::Day);
            o.leg_type = storage::LegType::Spot;
            e.ctx->db().save_order(o);

            broker::BrokerTradeStatus pf;
            pf.broker_order_id = o.broker_order_id;
            pf.status = broker::TradeStatus::PartiallyFilled;
            pf.filled_qty = sh(5);
            pf.avg_fill_price = px("100");
            pf.price_is_tentative = true;
            REQUIRE(engine::process_single_order_update(*e.ctx, pf).has_value());
            CHECK(e.ctx->db().get_order_by_id(o.id)->tentative_fill_price);

            // Now broker sends Cancelled with delta=0 and confirmed avg_fill_price=99!
            broker::BrokerTradeStatus fin;
            fin.broker_order_id = o.broker_order_id;
            fin.status = broker::TradeStatus::Cancelled;
            fin.filled_qty = sh(5);
            fin.avg_fill_price = px("99");
            fin.exact_avg_fill_price = ratio("99");
            fin.price_is_tentative = false;
            REQUIRE(engine::process_single_order_update(*e.ctx, fin).has_value());
            const auto after = e.ctx->db().get_order_by_id(o.id);
            REQUIRE(after.has_value());
            CHECK(after->status == OrderStatus::Cancelled);  // NEVER swallowed by price_corr!
            CHECK_FALSE(after->tentative_fill_price);
        }

        // P1-7: user-cancelled rolled comp MUST NOT be resurrected by a second split leg!
        {
            m4a::Env e(BrokerType::PaperTw, tpe("2026-12-09", 14, 0), false);
            storage::QueuedCompensationOrder parent;
            parent.id = "comp-A";
            parent.source = storage::CompSource::Spot;
            parent.symbol = "2330";
            parent.action = Action::Buy;
            parent.quantity = sh(1500);
            parent.status = core::CompStatus::Executed;
            parent.created_at = core::format_iso_utc(tpe("2026-12-08", 20, 0));
            e.ctx->db().save_compensation_order(parent, e.ctx->now_iso());

            storage::QueuedCompensationOrder rolled;
            rolled.id = "comp-A-d1";
            rolled.source = storage::CompSource::Spot;
            rolled.symbol = "2330";
            rolled.action = Action::Buy;
            rolled.quantity = sh(1000);
            rolled.status = core::CompStatus::CancelledUser;
            rolled.rolled_order_ids = {"ord-leg-1"};
            rolled.created_at = e.ctx->now_iso();
            e.ctx->db().save_compensation_order(rolled, e.ctx->now_iso());

            auto leg2 = make_ord("ord-leg-2", "2330", Action::Buy, 500, "1000", core::format_iso_utc(tpe("2026-12-09", 9, 0)),
                                 OrderStatus::Expired);
            leg2.leg_type = storage::LegType::Spot;
            leg2.comp_id = "comp-A";
            e.ctx->db().save_order(leg2);

            CHECK_FALSE(engine::on_order_session_expired(*e.ctx, leg2).has_value());
            CHECK(e.ctx->db().list_compensation_orders_safe(std::string("queued")).valid.empty());
        }
    }

    TEST_CASE("P1-8: ETF bot opening basket aborts remaining legs on Unknown without flipping siblings to is_gap_fill") {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-09", 10, 0), false);
        e.mock->healthy = true;
        broker::BrokerAccountBalance bal;
        bal.currency = "USD";
        bal.settlement_verified = true;
        bal.total_cash = money("50000");
        bal.available_cash = money("50000");
        e.mock->balance = bal;
        auto pools = e.ctx->pools();
        pools.broker_cash_usd = money("50000");
        (void)e.ctx->save_pools(pools, true);
        e.mock->quote_hook = [&](const std::string& sym) -> std::optional<feeds::Quote> {
            feeds::Quote q;
            q.symbol = sym;
            q.price = px("100");
            q.source = feeds::QuoteSource::ShioajiUs;
            q.origin = feeds::QuoteOrigin::StreamTick;
            q.rth_session_ready = true;
            q.ts_utc_ms = e.ctx->now_ms();
            return q;
        };

        storage::CustomEtf def;
        def.id = "etf-p18";
        def.name = "AI ETF";
        def.ticker = "AIETF";
        def.broker_mode = BrokerType::ShioajiLive;
        storage::EtfConstituent ec1;
        ec1.symbol = "NVDA";
        ec1.target_weight_pct = ratio("50");
        storage::EtfConstituent ec2;
        ec2.symbol = "MSFT";
        ec2.target_weight_pct = ratio("50");
        def.constituents = {ec1, ec2};
        def.base_prices["NVDA"] = px("100");
        def.base_prices["MSFT"] = px("100");
        def.base_prices_date = "2026-12-09";
        e.ctx->db().save_custom_etf(def, e.ctx->now_iso());

        storage::BotConfig bot;
        bot.id = "ebot-p18";
        bot.name = "AI ETF";
        bot.symbol = "AIETF";
        bot.custom_etf_id = "etf-p18";
        bot.budget_usd = money("10000");
        storage::TrancheState tr;
        tr.index = 1;
        tr.allocated_usd = money("5000");
        tr.status = core::TrancheStatus::Submitted;
        tr.etf_basket_id = "eb-p18-1";
        tr.etf_fired_date = "2026-12-09";
        storage::EtfBasketLeg l1;
        l1.symbol = "NVDA";
        l1.planned_shares = sh(10);
        storage::EtfBasketLeg l2;
        l2.symbol = "MSFT";
        l2.planned_shares = sh(10);
        tr.etf_legs = {l1, l2};
        bot.tranches = {tr};
        e.ctx->db().save_bot(bot, e.ctx->now_iso());

        auto mk_comp = [&](const std::string& id, const std::string& sym, const std::string& ts) {
            storage::QueuedCompensationOrder c;
            c.id = id;
            c.source = storage::CompSource::Bot;
            c.bot_id = bot.id;
            c.custom_etf_id = "etf-p18";
            c.etf_basket_id = "eb-p18-1";
            c.leg_type = storage::LegType::Tranche;
            c.leg_index = 1;
            c.cycle_count = bot.cycle_count;
            c.symbol = sym;
            c.action = Action::Buy;
            c.quantity = sh(10);
            c.original_trigger_price = px("100");
            c.is_gap_fill = false;
            c.status = core::CompStatus::Queued;
            c.created_at = ts;
            e.ctx->db().save_compensation_order(c, e.ctx->now_iso());
        };
        mk_comp("comp-p18-1", "NVDA", "2026-12-09T14:00:01Z");
        mk_comp("comp-p18-2", "MSFT", "2026-12-09T14:00:02Z");

        // Leg 1 (NVDA) times out with OrderOutcome::Unknown; Leg 2 (MSFT) MUST NOT be placed or flipped to is_gap_fill!
        e.mock->results.push_back(m4a::result(broker::OrderOutcome::Unknown, "", "rpc timeout"));
        (void)engine::etf::process_etf_bot_compensations(*e.ctx, *e.gw, true);
        CHECK(e.mock->placed.size() == 1U);  // ONLY NVDA attempted; MSFT circuit-broken!
        const auto c2 = e.ctx->db().get_compensation_order("comp-p18-2");
        REQUIRE(c2.has_value());
        CHECK(c2->status == core::CompStatus::Queued);
        CHECK_FALSE(c2->is_gap_fill);
    }

    TEST_CASE("REG-P1-01: live startup recovery escapes resync_pending_ Catch-22 without unlocking on sync error or stale gen") {
        // 1) Fail-Closed when order_sync fails during resync_pending_, then clean unlock via Monitor deferred_recovery!
        {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-10", 10, 0), false);
            e.settings.shioaji_api_key = "k";
            e.settings.shioaji_secret_key = "s";
            e.ctx->set_recovery_complete(false);
            e.mock->healthy = true;
            e.mock->resync_pending = true;  // sidecar restart / disconnect during startup!
            CHECK_FALSE(e.mock->is_healthy());
            CHECK(e.mock->session_connected_for_recovery());

            // Seed an open submitted order so sync_open_orders actually executes
            e.ctx->db().save_order(make_ord("ord-reg-1", "NVDA", Action::Buy, 2, "100", e.ctx->now_iso()));
            e.mock->sync_throws = true;
            engine::MonitorOptions opts;
            opts.broker_health = false;
            opts.subscriptions = false;
            (void)engine::run_account_cycle(*e.ctx, *e.gw, opts);
            CHECK_FALSE(e.ctx->recovery_complete());
            CHECK(e.mock->resync_pending);
            CHECK_FALSE(e.mock->is_healthy());

            // Now broker order sync succeeds cleanly -> deferred_recovery runs, settles SQLite, unlocks resync_pending_ & opens recovery!
            e.mock->sync_throws = false;
            e.mock->set_status("BRK-ord-reg-1", broker::TradeStatus::Cancelled, 2, 0, std::nullopt, "NVDA", Action::Buy);
            (void)engine::run_account_cycle(*e.ctx, *e.gw, opts);
            CHECK(e.ctx->recovery_complete());
            CHECK_FALSE(e.mock->resync_pending);
            CHECK(e.mock->is_healthy());
            CHECK(e.mock->resync_completed_calls == 1);
            CHECK(e.ctx->db().get_order_by_id("ord-reg-1")->status == OrderStatus::Cancelled);
        }

        // 2) AccountActor sync_trigger_ while !recovery_complete() && resync_pending_ drives run_startup_recovery() directly!
        {
            asio::thread_pool pool(1);
            m4a::TempDir dir;
            storage::DataStore store(storage::DataStoreOptions{dir.path(), "grid_trader.db", storage::OpenMode::ReadWrite});
            storage::AppSettings s = store.settings_for(BrokerType::ShioajiTwLive);
            s.shioaji_api_key = "k";
            s.shioaji_secret_key = "s";
            auto mock = std::make_shared<m4a::MockBroker>(BrokerType::ShioajiTwLive);
            mock->healthy = true;
            mock->resync_pending = true;
            core::ManualClock clock(tpe("2026-12-10", 9, 5), 1'000);
            market::TwseCalendarRegistry cal;
            engine::EngineDeps deps;
            deps.account = BrokerType::ShioajiTwLive;
            deps.ledger = &store.ledger(BrokerType::ShioajiTwLive);
            deps.config_db = &store.config();
            deps.broker = mock;
            deps.clock = &clock;
            deps.calendar = &cal;
            deps.calendar_rw = &cal;
            deps.settings = [s] { return s; };
            deps.marker_dir = dir.path();
            engine::AccountActor actor(pool.get_executor(), std::move(deps));
            actor.post_sync([](engine::EngineContext& ctx, engine::OrderGateway&) {
                ctx.set_recovery_complete(false);
                CHECK_FALSE(ctx.broker().is_healthy());
                CHECK(ctx.broker().session_connected_for_recovery());
            });
            // Simulates finish_reconnect() firing sync_trigger_() before startup recovery finished
            mock->fire_sync_trigger();
            actor.post_sync([&mock](engine::EngineContext& ctx, engine::OrderGateway&) {
                CHECK(ctx.recovery_complete());
                CHECK_FALSE(mock->resync_pending);
                CHECK(ctx.broker().is_healthy());
            });
            actor.quiesce();
            pool.join();
            store.close();
        }
    }

    TEST_CASE("Stage 2.2: Live async cancel waits cleanly before Trailing Up shift, and budget exhaustion alerts once without cancelling") {
        // 1) Live async cancel -> wait_cancel=true keeps old grid intact until Cancelled ACK, then shifts & places new buy!
        {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-10", 10, 0), false);
            e.mock->healthy = true;
            e.set_cash(money("50000"));
            e.mock->quotes["NVDA"] = px("110");
            e.mock->results.push_back(m4a::result(broker::OrderOutcome::Submitted, "BRK-t1"));
            e.mock->results.push_back(m4a::result(broker::OrderOutcome::Submitted, "BRK-t2"));
            engine::ClassicGridParams cr;
            cr.symbol = "NVDA"; cr.lower_price = px("100"); cr.upper_price = px("120"); cr.grid_count = 4;
            cr.budget_usd = money("2000"); cr.initial_buy_enabled = false; cr.trailing_up_enabled = true;
            cr.idempotency_key = "s22-live-async";
            const std::string bid = engine::create_classic_grid_bot(*e.ctx, *e.gw, cr)["bot"]["id"].get<std::string>();
            REQUIRE(e.ctx->db().list_open_orders_safe().valid.size() == 2U);

            // Surge to 126 (>= 125): live cancel puts buys into CancelPending -> MUST NOT shift yet!
            e.mock->quotes["NVDA"] = px("126");
            (void)engine::evaluate_classic_grid_bot(*e.ctx, *e.gw, bid);
            CHECK(e.ctx->db().get_bot(bid)->classic_grid->upper_price == px("120"));
            CHECK(e.mock->cancel_calls == 2);

            // Broker confirms both cancels -> next tick shifts to [105..125] and places new buys (incl. 120)!
            for (const auto& o : e.ctx->db().list_open_orders_safe().valid) {
                e.mock->set_status(o.broker_order_id, broker::TradeStatus::Cancelled, o.quantity.count(), 0, std::nullopt, "NVDA", Action::Buy);
            }
            (void)engine::sync_broker_orders(*e.ctx, false);
            REQUIRE(e.ctx->db().list_open_orders_safe().valid.empty());
            e.mock->results.push_back(m4a::result(broker::OrderOutcome::Submitted, "BRK-t3"));
            e.mock->results.push_back(m4a::result(broker::OrderOutcome::Submitted, "BRK-t4"));
            e.mock->results.push_back(m4a::result(broker::OrderOutcome::Submitted, "BRK-t5"));
            e.mock->results.push_back(m4a::result(broker::OrderOutcome::Submitted, "BRK-t6"));
            (void)engine::evaluate_classic_grid_bot(*e.ctx, *e.gw, bid);
            CHECK(e.ctx->db().get_bot(bid)->classic_grid->upper_price == px("125"));
            CHECK(e.ctx->db().get_bot(bid)->classic_grid->trailing_up_count == 1);
            CHECK(e.saw("classic_grid_trailing_up"));
        }

        // 2) Budget exhaustion (< 1 share/grid on shifted range): emits budget-limit alert ONCE and NEVER cancels old buys!
        {
            m4a::Env e(BrokerType::Paper, ny("2026-12-10", 10, 0), true);
            e.set_cash(money("50000"));
            e.md->set_override("NVDA", px("110"));
            engine::ClassicGridParams cr;
            cr.symbol = "NVDA"; cr.lower_price = px("100"); cr.upper_price = px("120"); cr.grid_count = 4;
            cr.budget_usd = money("445");  // fits 1 sh/grid at [100..115] (~430), NOT at [105..120] (~450)!
            cr.initial_buy_enabled = false; cr.trailing_up_enabled = true; cr.idempotency_key = "s22-budget-exhaust";
            const std::string bid = engine::create_classic_grid_bot(*e.ctx, *e.gw, cr)["bot"]["id"].get<std::string>();
            const auto before_opens = e.ctx->db().list_open_orders_safe().valid.size();
            REQUIRE(before_opens > 0U);
            e.md->set_override("NVDA", px("126"));
            (void)engine::evaluate_classic_grid_bot(*e.ctx, *e.gw, bid);
            (void)engine::evaluate_classic_grid_bot(*e.ctx, *e.gw, bid);  // second tick MUST de-dupe!
            CHECK(e.ctx->db().get_bot(bid)->classic_grid->upper_price == px("120"));
            CHECK(e.ctx->db().list_open_orders_safe().valid.size() >= before_opens);  // 0 buys cancelled; upper empty buys added below 126
            for (const auto& o : e.ctx->db().list_orders()) CHECK(o.status != OrderStatus::Cancelled);
            std::size_t budget_alerts = 0;
            for (const auto& ev : e.events) {
                if (ev.type == "classic_grid_trailing_up_budget_limit") ++budget_alerts;
            }
            CHECK(budget_alerts == 1U);
        }
    }

    TEST_CASE("Stage 2.2 Audit P1-1 / P1-2 / P2-05 regression invariants") {
        // 1) P1-1: touched/ITM resting BUY & SELL limits are NEVER self-cancelled; gap-through held cell sells immediately!
        {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-10", 10, 0), false);
            e.mock->healthy = true;
            e.set_cash(money("50000"));
            e.mock->quotes["NVDA"] = px("110");
            e.mock->results.push_back(m4a::result(broker::OrderOutcome::Submitted, "BRK-p11-b1"));
            e.mock->results.push_back(m4a::result(broker::OrderOutcome::Submitted, "BRK-p11-b2"));
            engine::ClassicGridParams cr;
            cr.symbol = "NVDA"; cr.lower_price = px("100"); cr.upper_price = px("120"); cr.grid_count = 4;
            cr.budget_usd = money("5000"); cr.initial_buy_enabled = false; cr.idempotency_key = "p11-touch";
            const std::string bid = engine::create_classic_grid_bot(*e.ctx, *e.gw, cr)["bot"]["id"].get<std::string>();
            REQUIRE(e.ctx->db().list_open_orders_safe().valid.size() == 2U);

            // Exact touch at 105 (resting BUY limit = 105) -> MUST NOT self-cancel!
            e.mock->quotes["NVDA"] = px("105");
            (void)engine::evaluate_classic_grid_bot(*e.ctx, *e.gw, bid);
            CHECK(e.mock->cancel_calls == 0);

            // Seed a held level [110 -> 115] (no resting buy on idx 2) with price gapped UP to 118 (> 115 sell_price): MUST place sell >= 115!
            auto b = e.ctx->db().get_bot(bid);
            b->total_shares = sh(5); b->total_cost_basis = money("550"); b->avg_cost = px("110");
            b->classic_grid->levels[2].holding_shares = sh(5);
            b->classic_grid->levels[2].entry_price = px("110");
            e.ctx->db().save_bot(*b, e.ctx->now_iso());
            e.mock->quotes["NVDA"] = px("118");
            e.mock->results.push_back(m4a::result(broker::OrderOutcome::Submitted, "BRK-p11-s1"));
            (void)engine::evaluate_classic_grid_bot(*e.ctx, *e.gw, bid);
            bool saw_sell = false;
            for (const auto& p : e.mock->placed) {
                if (p.action == Action::Sell && p.quantity == sh(5) && p.limit_price && p.limit_price->px() >= px("115")) saw_sell = true;
            }
            CHECK(saw_sell);
        }

        // 2) P1-2: classic_grid_edit_wait_cancel stays in WatcherSet, plan_subscriptions, AND triggers SL via evaluate_bot!
        {
            m4a::Env e(BrokerType::Paper, ny("2026-12-10", 10, 0), true);
            e.set_cash(money("50000"));
            e.md->set_override("NVDA", px("110"));
            engine::ClassicGridParams cr;
            cr.symbol = "NVDA"; cr.lower_price = px("100"); cr.upper_price = px("120"); cr.grid_count = 4;
            cr.budget_usd = money("5000"); cr.initial_buy_enabled = true; cr.stop_loss_price = px("95");
            cr.idempotency_key = "p12-wait-sl";
            const std::string bid = engine::create_classic_grid_bot(*e.ctx, *e.gw, cr)["bot"]["id"].get<std::string>();
            auto b = e.ctx->db().get_bot(bid);
            REQUIRE(b->total_shares.is_positive());
            // Put into classic_grid_edit_wait_cancel (simulates Phase 1 live async cancel pause)
            b->is_paused = true; b->status = core::BotStatus::Paused;
            b->pause_reason = "classic_grid_edit_wait_cancel";
            e.ctx->db().save_bot(*b, e.ctx->now_iso());

            const auto ws = engine::build_watcher_set(*e.ctx);
            CHECK(ws->bots_of("NVDA") != nullptr);
            const auto sp = engine::plan_subscriptions(*e.ctx, {});
            CHECK(std::find(sp.priority.begin(), sp.priority.end(), "NVDA") != sp.priority.end());

            // Crash below SL (90 <= 95): evaluate_bot() MUST trigger SL exit & liquidate!
            e.md->set_override("NVDA", px("90"));
            (void)engine::evaluate_bot(*e.ctx, *e.gw, bid);
            auto after = e.ctx->db().get_bot(bid);
            CHECK_FALSE(after->total_shares.is_positive());
            CHECK(e.saw("classic_grid_stop_loss"));
        }

        // 3) P2-05: arm_classic_grid_manual_exit surfaces unknown=true on SubmitKind::Unknown!
        {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-10", 10, 0), false);
            e.mock->healthy = true; e.set_cash(money("50000")); e.mock->quotes["NVDA"] = px("98");  // below lower -> 0 resting buys
            engine::ClassicGridParams cr;
            cr.symbol = "NVDA"; cr.lower_price = px("100"); cr.upper_price = px("120"); cr.grid_count = 4;
            cr.budget_usd = money("5000"); cr.initial_buy_enabled = false; cr.idempotency_key = "p205-unk";
            const std::string bid = engine::create_classic_grid_bot(*e.ctx, *e.gw, cr)["bot"]["id"].get<std::string>();
            REQUIRE(e.ctx->db().list_open_orders_safe().valid.empty());
            e.mock->quotes["NVDA"] = px("110");
            auto b = e.ctx->db().get_bot(bid);
            b->total_shares = sh(5); b->total_cost_basis = money("500"); b->avg_cost = px("100");
            e.ctx->db().save_bot(*b, e.ctx->now_iso());
            e.mock->results.push_back(m4a::result(broker::OrderOutcome::Unknown, "", "rpc timeout"));
            const auto res = engine::arm_classic_grid_manual_exit(*e.ctx, *e.gw, bid, "man-p205-unk");
            CHECK(res["unknown"].get<bool>());
            CHECK(res["event"].get<std::string>() == "order_unknown");
        }
    }
}
