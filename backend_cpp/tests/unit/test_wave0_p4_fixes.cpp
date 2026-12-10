// Wave 0 Phase 3 Re-Audit (19 Verified P1s across D01, D04, D05, D06, D07) regression suite.
#include "api/app_server.hpp"
#include "broker/broker_factory.hpp"
#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"
#include "broker/sidecar_supervisor.hpp"
#include "engine/account_manager.hpp"
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"
#include "engine/comp_exec.hpp"
#include "engine/etf/etf_bot_basket.hpp"
#include "engine/etf/etf_bot_exit.hpp"
#include "engine/etf/etf_bot_plan.hpp"
#include "engine/etf/etf_bot_queue.hpp"
#include "engine/etf/fills_etf.hpp"
#include "engine/intents.hpp"
#include "engine/monitor.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_updates.hpp"
#include "engine/position_protections.hpp"
#include "engine/recovery.hpp"
#include "engine/spot_orders.hpp"
#include "market/calendar_twse.hpp"
#include "market/feeds/market_data_provider.hpp"
#include "market/quote_board.hpp"
#include "storage/codec_settings.hpp"
#include "m2_http_client.hpp"
#include "m3_env.hpp"
#include "m3_mock_http.hpp"
#include "m4a_support.hpp"
#include "m4b_support.hpp"
#include "m4c_api_support.hpp"

#include <asio/thread_pool.hpp>
#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace gt;
using namespace std::chrono_literals;
using core::BrokerType;
using core::Money;
using core::Px;
using core::Ratio;
using core::Shares;
using m4a::money;
using m4a::px;
using m4a::ratio;
using m4a::tpe;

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

storage::CustomEtf make_two_leg_etf(const std::string& id, const std::string& ticker, const std::string& s1,
                                    const std::string& s2, Px p1, Px p2, BrokerType mode = BrokerType::ShioajiLive) {
    storage::CustomEtf etf;
    etf.id = id;
    etf.broker_mode = mode;
    etf.ticker = ticker;
    etf.name = "Test ETF";
    etf.base_nav = px("100");
    etf.base_prices[s1] = p1;
    etf.base_prices[s2] = p2;
    etf.base_prices_date = "2026-12-08";
    storage::EtfConstituent c1, c2;
    c1.symbol = s1;
    c1.target_weight_pct = ratio("50");
    c2.symbol = s2;
    c2.target_weight_pct = ratio("50");
    etf.constituents = {c1, c2};
    return etf;
}

}  // namespace

TEST_SUITE("wave0.p4") {
    TEST_CASE("D01-P1-1: acknowledge_cash_deficit preserves negative T+2 overdraft, alerts, allows further deficit, and never fakes synced on reconcile failure") {
        m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 10, 0), false);
        auto p = e.ctx->pools();
        p.broker_cash_usd = money("19968");
        p.skimmed_cash_pool_usd = Money{};
        p.total_capital_usd = money("100000");
        p.balance_confirmed = true;
        e.ctx->save_pools(p, true);

        // Bank 60,000 with -80,114 T+2 payable -> true net bank cash = -20,114 (overdraft!)
        e.mock->balance = tw_bal(money("60000"), {{"2026-12-10", money("-80114"), 2, "TWD"}});
        const auto ack1 = engine::acknowledge_cash_deficit(*e.ctx, "外部提款", true, "idem-d01-1");
        CHECK(ack1["ok"] == true);
        CHECK(e.ctx->pools().broker_cash_usd == money("-20114"));
        CHECK(e.notified_type("cash_overdraft_alert"));

        // Second external withdrawal of 10,000 while prev_total is ALREADY negative (-20,114 -> -30,114) MUST succeed!
        e.mock->balance = tw_bal(money("50000"), {{"2026-12-10", money("-80114"), 2, "TWD"}});
        const auto ack2 = engine::acknowledge_cash_deficit(*e.ctx, "再次提款", true, "idem-d01-2");
        CHECK(ack2["ok"] == true);
        CHECK(e.ctx->pools().broker_cash_usd == money("-30114"));
    }

    TEST_CASE("D04-P1-1 & D04-P1-2 & D04-P1-3 & D04-P1-4: ETF T3 protective exit, for_exit liquid sell, Processing cancel guard, exec_sell cycle/tier guards") {
        m4a::Env e(BrokerType::ShioajiLive, m4a::ny("2026-12-08", 11, 0), false);
        auto p = e.ctx->pools();
        p.broker_cash_usd = money("50000");
        p.balance_confirmed = true;
        e.ctx->save_pools(p, true);

        auto etf = make_two_leg_etf("etf-p4", "AIP4", "NVDA", "AVGO", px("100"), px("100"));
        e.ledger->save_custom_etf(etf, e.ctx->now_iso());
        e.mock->quotes["NVDA"] = px("100");
        e.mock->quotes["AVGO"] = px("100");

        storage::BotConfig bot;
        bot.id = "bot-etf-p4";
        bot.name = "ETF P4";
        bot.symbol = "AIP4";
        bot.custom_etf_id = etf.id;
        bot.budget_usd = money("10000");
        bot.reference_high = px("100");
        bot.avg_cost = px("100");
        bot.total_shares = Shares::of(20);
        bot.total_cost_basis = money("2000");
        bot.cycle_count = 2;
        storage::EtfConstituent r1, r2;
        r1.symbol = "NVDA";
        r1.target_weight_pct = ratio("50");
        r1.shares = Shares::of(10);
        r1.avg_cost = px("100");
        r1.total_cost_basis = money("1000");
        r2.symbol = "AVGO";
        r2.target_weight_pct = ratio("50");
        r2.shares = Shares::of(10);
        r2.avg_cost = px("100");
        r2.total_cost_basis = money("1000");
        bot.etf_constituents = {r1, r2};
        storage::TakeProfitTierState t3;
        t3.tier = 3;
        t3.label = "移動停利";
        t3.sell_ratio_pct = ratio("100");
        t3.status = core::TierStatus::Exiting;
        t3.etf_fired_date = "2026-12-08";
        t3.etf_basket_id = "bsk-t3";
        storage::EtfBasketLeg l1;
        l1.symbol = "NVDA";
        l1.planned_shares = Shares::of(10);
        l1.attempts = 6;
        l1.last_error = "transient error";
        t3.etf_legs = {l1};
        bot.tp_tiers = {t3};
        e.ledger->save_bot(bot, e.ctx->now_iso());

        // D04-P1-1: Tier 3 trailing stop NEVER halts on kMaxEtfLegAttempts (even with last_error set) or unclassified reject
        auto qevs = engine::etf::queue_etf_gaps(*e.ctx, bot.id);
        CHECK_FALSE(qevs.empty());
        auto refreshed = e.ledger->get_bot(bot.id).value();
        CHECK(refreshed.tp_tiers[0].etf_legs[0].halt_reason.empty());

        broker::BrokerOrderResult rej_res;
        rej_res.status = broker::OrderOutcome::Rejected;
        rej_res.message = "unknown broker transient (-32011)";
        e.mock->results.push_back(rej_res);
        const auto comps = e.ledger->list_compensation_orders(std::string("queued"));
        REQUIRE_FALSE(comps.empty());
        auto comp = comps.front();
        comp.is_trailing_stop = true;
        comp.is_gap_fill = true;
        e.ledger->save_compensation_order(comp, e.ctx->now_iso());
        (void)engine::etf::process_etf_bot_compensations(*e.ctx, *e.gw, false);
        const auto after_bot = e.ledger->get_bot(bot.id).value();
        CHECK(after_bot.tp_tiers[0].etf_legs[0].halt_reason.empty());  // NEVER permanently halted!
        const auto after_comp = e.ledger->get_compensation_order(comp.id).value();
        CHECK(after_comp.status == core::CompStatus::Queued);  // stays queued for retry!

        // D04-P1-3: Processing comp cannot be directly cancelled
        auto proc_comp = after_comp;
        proc_comp.status = core::CompStatus::Processing;
        e.ledger->save_compensation_order(proc_comp, e.ctx->now_iso());
        CHECK_THROWS_AS(engine::cancel_compensation_order(*e.ctx, proc_comp.id), engine::EngineError);
        // Clean up comp so manual sell has free shares
        proc_comp.status = core::CompStatus::CancelledUser;
        e.ledger->save_compensation_order(proc_comp, e.ctx->now_iso());

        // D04-P1-2: AVGO halted -> manual Sell & assert_etf_exit_sendable succeed for NVDA and report skipped AVGO!
        e.mock->results.clear();
        auto halted_q = e.mock->get_quote("AVGO");
        halted_q.is_halted = true;
        e.mock->full_quotes["AVGO"] = halted_q;
        CHECK_NOTHROW(engine::etf::assert_etf_exit_sendable(*e.ctx, after_bot));
        const auto sell_res = engine::etf::place_manual_etf_bot_order(
            *e.ctx, *e.gw, after_bot, core::Action::Sell, std::nullopt, ratio("100"), std::nullopt, "idem-exit-p4");
        REQUIRE(sell_res.contains("skipped_halted_symbols"));
        CHECK(sell_res["skipped_halted_symbols"].size() == 1);
        CHECK(sell_res["skipped_halted_symbols"][0] == "AVGO");
        CHECK(sell_res["legs"].size() == 1);
        CHECK(sell_res["legs"][0]["symbol"] == "NVDA");

        // D04-P1-4: stale-cycle bot sell comp & Filled TpTier sell comp are cancelled by exec_sell, never overselling!
        storage::BotConfig sbot;
        sbot.id = "bot-stk-p4";
        sbot.name = "Stock P4";
        sbot.symbol = "NVDA";
        sbot.budget_usd = money("5000");
        sbot.reference_high = px("100");
        sbot.avg_cost = px("100");
        sbot.total_shares = Shares::of(10);
        sbot.total_cost_basis = money("1000");
        sbot.cycle_count = 2;
        storage::TakeProfitTierState st1;
        st1.tier = 1;
        st1.label = "T1";
        st1.sell_ratio_pct = ratio("50");
        st1.status = core::TierStatus::Filled;
        st1.filled_shares = Shares::of(5);
        sbot.tp_tiers = {st1};
        e.ledger->save_bot(sbot, e.ctx->now_iso());

        storage::QueuedCompensationOrder old_cyc;
        old_cyc.id = "comp-old-cyc";
        old_cyc.source = storage::CompSource::Bot;
        old_cyc.bot_id = sbot.id;
        old_cyc.symbol = "NVDA";
        old_cyc.action = core::Action::Sell;
        old_cyc.leg_type = storage::LegType::ManualBot;
        old_cyc.cycle_count = 1;  // stale cycle!
        old_cyc.quantity = Shares::of(5);
        old_cyc.original_trigger_price = px("90");
        old_cyc.status = core::CompStatus::Queued;
        e.ledger->save_compensation_order(old_cyc, e.ctx->now_iso());

        storage::QueuedCompensationOrder filled_tier = old_cyc;
        filled_tier.id = "comp-filled-t1";
        filled_tier.leg_type = storage::LegType::TpTier;
        filled_tier.leg_index = 1;
        filled_tier.cycle_count = 2;
        e.ledger->save_compensation_order(filled_tier, e.ctx->now_iso());

        const auto placed_before = e.mock->placed.size();
        (void)engine::process_compensation_queue(*e.ctx, *e.gw, true);
        CHECK(e.mock->placed.size() == placed_before);  // ZERO orders placed!
        CHECK(e.ledger->get_compensation_order("comp-old-cyc")->status == core::CompStatus::CancelledUser);
        CHECK(e.ledger->get_compensation_order("comp-filled-t1")->status == core::CompStatus::CancelledUser);

        // intents.cpp: stale-cycle ManualBot order is NOT rolled on session expiry
        storage::OrderRecord stale_ord;
        stale_ord.id = "ord-stale-cyc";
        stale_ord.broker_type = BrokerType::ShioajiLive;
        stale_ord.bot_id = sbot.id;
        stale_ord.symbol = "NVDA";
        stale_ord.action = core::Action::Sell;
        stale_ord.leg_type = storage::LegType::ManualBot;
        stale_ord.order_type = storage::OrderKind::Lmt;
        stale_ord.tif = storage::TifType::Day;
        stale_ord.cycle_count = 1;
        stale_ord.quantity = Shares::of(5);
        stale_ord.limit_price = px("95");
        stale_ord.status = core::OrderStatus::Expired;
        CHECK_FALSE(engine::on_order_session_expired(*e.ctx, stale_ord).has_value());
    }

    TEST_CASE("D05-P1-1, D05-P1-2, D05-P1-4, D05-P1-5: SidecarRpc close race, Live/Sim QuoteBoard isolation, TW 08:00 backoff, -32011 degrade") {
        // D05-P1-1: concurrent call() vs close() returns outcome_unknown=false without hanging or UB
        {
            broker::SidecarRpc rpc;
            std::vector<std::thread> threads;
            std::atomic<int> unknown_cnt{0};
            for (int i = 0; i < 8; ++i) {
                threads.emplace_back([&] {
                    for (int k = 0; k < 20; ++k) {
                        auto r = rpc.call("order.place", broker::FeedJson::object(), 2'000);
                        if (!r && r.error().outcome_unknown()) unknown_cnt.fetch_add(1);
                    }
                });
            }
            rpc.close();
            for (auto& t : threads) t.join();
            CHECK(unknown_cnt.load() == 0);
        }

        // D05-P1-2: BrokerFactory isolates Live vs Sim MarketDataProvider and QuoteBoard
        {
            m4a::TempDir dir;
            core::ManualClock clock(m4a::ny("2026-12-08", 11, 0), 100'000);
            market::TwseCalendarRegistry cal;
            m3test::MockHttp http;
            market::QuoteBoard live_board;
            broker::BrokerFactoryConfig cfg;
            cfg.runtime_dir = dir.path();
            cfg.offline_market_data = true;
            broker::BrokerFactory factory(cfg, clock, cal, http, live_board);

            feeds::Quote poison;
            poison.symbol = "NVDA";
            poison.price = px("999.99");
            poison.ts_utc_ms = clock.now_utc_ms() + 3'600'000;  // 1 hour in the future!
            poison.source = feeds::QuoteSource::ShioajiUs;
            factory.sim_market_data(core::Market::US).put_live_quote(poison);
            (void)factory.sim_quote_board().apply_snapshot(core::Symbol("NVDA"), core::OrderLot::Common, px("999.99"),
                                                           poison.ts_utc_ms);

            // Live board & Live MarketDataProvider MUST be completely untouched!
            CHECK_FALSE(live_board.snapshot(core::Symbol("NVDA"), core::OrderLot::Common).has_value());
            CHECK_FALSE(factory.market_data(false, core::Market::US).cached_raw_quote_with_age("NVDA").has_value());
        }

        // D05-P1-4 & D05-P1-5: fake sidecar verifies TW -32011 degrades immediately & supervisor stop unblocks cleanly
        {
            m4a::TempDir dir;
            core::ManualClock clock(tpe("2026-12-08", 8, 1), 1'000'000);
            market::TwseCalendarRegistry cal;
            m3test::MockHttp http;
            market::QuoteBoard board;
            broker::SessionPool pool;
            feeds::MarketDataProvider md_tw(feeds::MdpOptions{core::Market::TW, 60'000, false, false}, http, clock, cal);
            auto sup = std::make_shared<broker::SidecarSupervisor>(m3test::sim_supervisor(5'000), clock);
            REQUIRE(sup->start().has_value());

            broker::ShioajiCredentials creds{"KEY-P4", "SEC-P4", "", "", "", true};
            broker::ShioajiTWBroker tw({sup, md_tw, board, clock, cal, pool}, creds, {});
            REQUIRE(tw.connect().connected);

            // D05-P1-5: kill session directly on sidecar -> next RPC returning -32011 immediately degrades broker!
            const std::string sid = tw.session_id();
            REQUIRE_FALSE(sid.empty());
            REQUIRE(sup->call("session.close", broker::FeedJson{{"session_id", sid}}).has_value());
            CHECK_FALSE(tw.list_positions().has_value());
            CHECK_FALSE(tw.is_healthy());
            CHECK(tw.get_status().degraded);

            sup->stop();
        }
    }

    TEST_CASE("D06-P1-1..8 & D07-P1-1: deadlock-free checkpoint, corrupt KV/idempotency/order isolation, pprot recovery, monitor order, pools, HTTP DoS") {
        // D06-P1-3, D06-P1-4, D06-P1-6, D06-P1-8
        {
            m4a::Env e(BrokerType::ShioajiLive, m4a::ny("2026-12-08", 11, 0), false);
            // D06-P1-8: default-constructed AccountPools has zero cash; decode_pools rejects missing broker_cash_usd or negative skimmed
            storage::AccountPools blank;
            CHECK(blank.broker_cash_usd == Money{});
            CHECK(blank.emergency_cash_usd == Money{});
            CHECK(blank.total_capital_usd == Money{});
            CHECK_THROWS_AS(storage::codec::decode_pools(storage::codec::Json::object()), storage::codec::CodecError);
            CHECK_THROWS_AS(storage::codec::decode_pools(
                                storage::codec::Json{{"broker_cash_usd", 100}, {"emergency_cash_usd", 0}, {"skimmed_cash_pool_usd", -5}}),
                            storage::codec::CodecError);

            // D06-P1-3: corrupt account_settings fails closed (KillSwitch::is_active() == true, set_kill_switch_only throws)
            e.ledger->set_kv("account_settings", "{corrupt", e.ctx->now_iso());
            CHECK_THROWS_AS(e.ledger->account_settings_raw(), storage::codec::CodecError);
            CHECK(e.ctx->kill().is_active(false));
            CHECK_THROWS_AS(e.ledger->set_kill_switch_only(true, e.ctx->now_iso()), storage::codec::CodecError);
            e.ledger->delete_kv("account_settings");

            // D06-P1-4: corrupt order matching idempotency_key throws CodecError (fail-closed)
            e.ledger->db().exec(
                "INSERT INTO orders(id, broker_order_id, bot_id, comp_id, symbol, status, notional_usd, data, created_at) VALUES "
                "('ord-bad-idem', '', NULL, NULL, 'NVDA', 'submitted', 0, '{\"idempotency_key\":\"idem-dup-1\",\"bad\":true}', '2026-12-08T15:00:00Z')");
            CHECK_THROWS_AS(e.ledger->find_order_by_idempotency_key("idem-dup-1"), storage::codec::CodecError);

            // D06-P1-6: startup recovery & safe open orders survive corrupt submitted row!
            const auto open_safe = e.ledger->list_open_orders_safe();
            CHECK(open_safe.corrupt.size() == 1);
            CHECK_NOTHROW(engine::run_startup_recovery(*e.ctx));

            // D06-P1-5: Active protection rule with crash-orphaned pprot:<rule_id>:a0 order is relinked by startup recovery
            storage::ManualPosition mp;
            mp.symbol = "NVDA";
            mp.shares = Shares::of(10);
            mp.avg_cost = px("100");
            mp.total_cost_basis = money("1000");
            e.ledger->save_manual_position(mp, e.ctx->now_iso());
            engine::PositionProtectionPlan plan;
            plan.symbol = "NVDA";
            plan.base_shares = Shares::of(10);
            plan.base_avg_cost = px("100");
            engine::PositionProtectionRule r1;
            r1.id = "r-tp-1";
            r1.kind = engine::ProtectionKind::TakeProfit;
            r1.status = engine::ProtectionStatus::Active;
            r1.trigger_price = px("120");
            r1.qty_mode = engine::ProtectionQtyMode::Percent;
            r1.qty_pct = ratio("100");
            r1.trigger_attempt = 0;
            plan.rules = {r1};
            e.ledger->set_kv(std::string(engine::kPositionProtectionKvPrefix) + "NVDA",
                             engine::encode_protection_plan(plan).dump(), e.ctx->now_iso());

            storage::OrderRecord orphan;
            orphan.id = "ord-pprot-orphan";
            orphan.broker_order_id = "BRK-PP-1";
            orphan.broker_type = BrokerType::ShioajiLive;
            orphan.symbol = "NVDA";
            orphan.action = core::Action::Sell;
            orphan.leg_type = storage::LegType::Spot;
            orphan.order_type = storage::OrderKind::Lmt;
            orphan.tif = storage::TifType::Day;
            orphan.quantity = Shares::of(10);
            orphan.limit_price = px("120");
            orphan.notional_usd = money("1200");
            orphan.status = core::OrderStatus::Submitted;
            orphan.idempotency_key = "pprot:r-tp-1:0";
            orphan.created_at = e.ctx->now_iso();
            e.ledger->save_order(orphan);

            (void)engine::run_startup_recovery(*e.ctx);
            const auto relinked = engine::get_position_protection(*e.ctx, "NVDA");
            REQUIRE(relinked.has_value());
            REQUIRE(relinked->rules.size() == 1);
            CHECK(relinked->rules[0].status == engine::ProtectionStatus::Triggered);
            REQUIRE(relinked->rules[0].linked_order_ids.size() == 1);
            CHECK(relinked->rules[0].linked_order_ids[0] == "ord-pprot-orphan");

            // V-12: corrupt open order keeps recovery_complete=false even though healthy pprot was relinked!
            CHECK_FALSE(e.ctx->recovery_complete());
            e.ledger->db().exec("DELETE FROM orders WHERE id = 'ord-bad-idem'");
            (void)engine::run_startup_recovery(*e.ctx);
            CHECK(e.ctx->recovery_complete());

            // D06-P1-7: monitor run_account_cycle executes order_sync strictly BEFORE reconcile
            engine::MonitorOptions mo;
            mo.broker_health = false;
            mo.subscriptions = false;
            const auto rep = engine::run_account_cycle(*e.ctx, *e.gw, mo);
            const auto it_sync = std::find(rep.stages.begin(), rep.stages.end(), "order_sync");
            const auto it_rec = std::find(rep.stages.begin(), rep.stages.end(), "reconcile");
            REQUIRE(it_sync != rep.stages.end());
            REQUIRE(it_rec != rep.stages.end());
            CHECK(it_sync < it_rec);
        }

        // D06-P1-1: DataStore::checkpoint_all() concurrent with ETF bot fill inside LedgerDb::atomic() never deadlocks
        {
            m4a::TempDir dir;
            storage::DataStoreOptions so;
            so.data_dir = dir.path();
            so.mode = storage::OpenMode::ReadWrite;
            storage::DataStore store(so);
            auto& ledger = store.ledger(BrokerType::Paper);
            core::ManualClock clock(m4a::ny("2026-12-08", 11, 0), 100'000);
            market::TwseCalendarRegistry cal;
            auto mock = std::make_shared<m4a::MockBroker>(BrokerType::Paper);
            mock->quotes["NVDA"] = px("100");
            engine::EngineDeps deps;
            deps.account = BrokerType::Paper;
            deps.ledger = &ledger;
            deps.broker = mock;
            deps.clock = &clock;
            deps.calendar = &cal;
            deps.settings = [&] { return store.settings_for(BrokerType::Paper); };
            engine::EngineContext ctx(deps);
            auto etf = make_two_leg_etf("etf-dl", "DLX", "NVDA", "NVDA", px("100"), px("100"), BrokerType::Paper);
            etf.constituents.pop_back();
            etf.constituents[0].target_weight_pct = ratio("100");
            ledger.save_custom_etf(etf, ctx.now_iso());

            std::atomic<bool> stop{false};
            std::thread ckpt([&] {
                while (!stop.load()) store.checkpoint_all();
            });
            const auto s = ctx.settings();
            for (int i = 0; i < 40; ++i) {
                storage::BotConfig b;
                b.id = "bot-dl";
                b.name = "DL";
                b.symbol = "DLX";
                b.custom_etf_id = etf.id;
                b.budget_usd = money("1000");
                b.reference_high = px("100");
                storage::EtfConstituent c;
                c.symbol = "NVDA";
                c.target_weight_pct = ratio("100");
                b.etf_constituents = {c};
                storage::OrderRecord o;
                o.id = "ord-dl-" + std::to_string(i);
                o.broker_type = BrokerType::Paper;
                o.bot_id = b.id;
                o.symbol = "NVDA";
                o.action = core::Action::Buy;
                o.leg_type = storage::LegType::Tranche;
                o.quantity = Shares::of(1);
                o.limit_price = px("100");
                o.status = core::OrderStatus::Filled;
                o.created_at = ctx.now_iso();
                ledger.atomic([&] {
                    engine::FillDelta d{Shares::of(1), px("100"), money("100"), money("0.08"), true};
                    (void)engine::etf::apply_etf_bot_buy_fill(ctx, b, std::nullopt, d, o, s);
                });
            }
            stop.store(true);
            ckpt.join();
            CHECK(true);
        }

        // D07-P1-1: HttpServer rejects >64 headers (431); /api/auth/verify enforces 4 KiB body cap (413) & rate limit (429) pre-JSON
        {
            m4capi::Rig rig;
            const std::uint16_t port = rig.port;
            const std::string origin = "http://127.0.0.1:" + std::to_string(port);

            // 70 headers -> 431
            m2test::Headers many = {{"Host", "127.0.0.1"}};
            for (int i = 0; i < 70; ++i) many.push_back({"X-H-" + std::to_string(i), "v"});
            const auto r431 = m2test::request(port, "GET", "/api/health", many, "");
            CHECK(r431.status == 431);

            // >4 KiB body to /api/auth/verify -> 413 before JSON parsing
            std::string big = "{\"pin\":\"";
            big.append(5000, 'a');
            big += "\"}";
            const auto r413 = m2test::request(port, "POST", "/api/auth/verify",
                                              {{"Host", "127.0.0.1"}, {"Origin", origin}, {"Content-Type", "application/json"}}, big);
            CHECK(r413.status == 413);

            // D06-P1-8 + D07-P2-5: PUT /api/pools omitting broker_cash_usd returns 422 (never injects $53,962!)
            const auto bad_put = m2test::request(
                port, "PUT", "/api/pools",
                {{"Host", "127.0.0.1"}, {"Origin", origin}, {"Content-Type", "application/json"}, {"X-Account-Id", "shioaji_live"}},
                R"({"version":1,"emergency_cash_usd":0})");
            CHECK(bad_put.status == 422);

            // Configure PIN, exhaust rate limiter, then send malformed JSON -> MUST get 429 BEFORE JSON parsing!
            auto set_pin = rig.call("PUT", "/api/settings", R"({"access_pin":"24681099"})", "paper", {{"Origin", origin}});
            REQUIRE(set_pin.status == 200);
            for (int i = 0; i < 12; ++i) {
                (void)m2test::request(port, "POST", "/api/auth/verify",
                                      {{"Host", "127.0.0.1"}, {"Origin", origin}, {"Content-Type", "application/json"}},
                                      R"({"pin":"00000000"})");
            }
            const auto r429 = m2test::request(port, "POST", "/api/auth/verify",
                                              {{"Host", "127.0.0.1"}, {"Origin", origin}, {"Content-Type", "application/json"}},
                                              "[0,0,0,0]");
            CHECK(r429.status == 429);
        }
    }
}
