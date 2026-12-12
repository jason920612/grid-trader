// Wave 0 Phase 10 Bank-Grade Re-Audit (V-P0-01, V-P1-01..V-P1-09 & coupled P2s) regression suite.
#include "engine/account_manager.hpp"
#include "engine/bot_lifecycle.hpp"
#include "engine/cash_sync.hpp"
#include "engine/close_out.hpp"
#include "engine/comp_exec.hpp"
#include "engine/comp_queue.hpp"
#include "engine/corp_action_check.hpp"
#include "engine/etf/etf_crud.hpp"
#include "engine/etf/etf_trade.hpp"
#include "engine/order_updates.hpp"
#include "engine/pools.hpp"
#include "engine/position_protections.hpp"
#include "engine/position_protections_internal.hpp"
#include "engine/recovery.hpp"
#include "engine/reject_backoff.hpp"
#include "engine/spot_orders.hpp"
#include "m4a_support.hpp"
#include "m4b_support.hpp"
#include "storage/idempotency.hpp"
#include "storage/schema.hpp"

#include <asio/thread_pool.hpp>
#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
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

TEST_SUITE("wave0_p10_fixes") {
    TEST_CASE("V-P0-01 + D06-P2-1 + D02-P2-3: Failed comp-pprot with Unknown child stays Triggered and never double-sells") {
        // D02-P2-3: external X-Idempotency-Key must reject reserved internal prefixes
        CHECK_FALSE(storage::is_valid_idempotency_key("pprot:rule1:0"));
        CHECK_FALSE(storage::is_valid_idempotency_key("comp:c1:0000"));
        CHECK_FALSE(storage::is_valid_idempotency_key("mkt-rp:ord1:1"));
        CHECK(storage::is_valid_idempotency_key("user-order-20261209-001"));

        m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-09", 9, 15), false);
        e.mock->healthy = true;
        m4b::set_quote(e, "2330", "1050");

        storage::ManualPosition pos;
        pos.symbol = "2330";
        pos.shares = sh(1000);
        pos.avg_cost = px("900");
        pos.total_cost_basis = money("900000");
        e.ctx->db().save_manual_position(pos, e.ctx->now_iso());

        // Rule TP1 triggered yesterday via T+0 comp-pprot-r1-0; crashed during Processing after writing PendingSubmit child
        storage::QueuedCompensationOrder comp;
        comp.id = "comp-pprot-r1-0";
        comp.source = storage::CompSource::Spot;
        comp.symbol = "2330";
        comp.action = Action::Sell;
        comp.order_type = storage::OrderKind::Lmt;
        comp.quantity = sh(500);
        comp.original_trigger_price = px("1000");
        comp.min_sell_floor_price = px("990");
        comp.status = core::CompStatus::Processing;
        comp.created_at = e.ctx->now_iso();
        e.ctx->db().save_compensation_order(comp, e.ctx->now_iso());

        auto child = make_ord("ord-pprot-u1", "2330", Action::Sell, 500, "1000", e.ctx->now_iso(), OrderStatus::PendingSubmit);
        child.leg_type = storage::LegType::Spot;
        child.bot_name = "手動現股交易";
        child.comp_id = comp.id;
        child.idempotency_key = "comp:" + comp.id;
        e.ctx->db().save_order(child);

        engine::PositionProtectionPlan plan;
        plan.symbol = "2330";
        plan.updated_at = e.ctx->now_iso();
        engine::PositionProtectionRule r;
        r.id = "r1";
        r.label = "TP1";
        r.kind = engine::ProtectionKind::TakeProfit;
        r.trigger_price = px("1000");
        r.qty_pct = ratio("50");
        r.status = engine::ProtectionStatus::Triggered;
        r.target_shares = sh(500);
        r.linked_comp_id = comp.id;
        r.trigger_attempt = 0;
        r.triggered_at = e.ctx->now_iso();
        r.updated_at = e.ctx->now_iso();
        plan.rules.push_back(r);
        e.ctx->db().atomic([&] { engine::pprot_detail::save_plan_now(*e.ctx, plan); });

        // D06-P2-1 + V-P0-01: startup recovery must recover Processing -> Failed FIRST, then attach Unknown child!
        e.ctx->set_recovery_complete(false);
        (void)engine::run_startup_recovery(*e.ctx);

        const auto after_comp = e.ctx->db().get_compensation_order(comp.id);
        REQUIRE(after_comp.has_value());
        CHECK(after_comp->status == core::CompStatus::Failed);
        const auto after_plan = engine::get_position_protection(*e.ctx, "2330");
        REQUIRE(after_plan.has_value());
        REQUIRE(after_plan->rules.size() == 1U);
        const auto& r_after = after_plan->rules[0];
        CHECK(r_after.status == engine::ProtectionStatus::Triggered);
        CHECK(r_after.trigger_attempt == 0);
        CHECK_FALSE(r_after.linked_comp_id.has_value());
        REQUIRE(r_after.linked_order_ids.size() == 1U);
        CHECK(r_after.linked_order_ids[0] == "ord-pprot-u1");

        // Evaluating protections again MUST NOT place a duplicate second sell order!
        e.ctx->set_recovery_complete(true);
        const std::size_t placed_before = e.mock->placed.size();
        (void)engine::evaluate_position_protections(*e.ctx, *e.gw, "2330");
        CHECK(e.mock->placed.size() == placed_before);
    }

    TEST_CASE("V-P1-01: TW pre-10 skimmed withdrawal never fakes observed T=0 bank debit") {
        // 2026-12-09 (Wed) T=0 settles buy from 2026-12-07 (Mon)
        m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-09", 9, 0), false);
        e.mock->healthy = true;
        auto pools = e.ctx->pools();
        pools.broker_cash_usd = money("50000");
        pools.skimmed_cash_pool_usd = money("100142");
        (void)e.ctx->save_pools(pools, true);

        storage::OrderRecord buy = make_ord("ord-t0-b1", "2330", Action::Buy, 1000, "100",
                                            core::format_iso_utc(tpe("2026-12-07", 10, 0)), OrderStatus::Filled);
        buy.filled_quantity = sh(1000);
        buy.fill_price = px("100");
        buy.fee_usd = money("142");
        e.ctx->db().save_order(buy);
        storage::OrderFill f;
        f.order_id = buy.id;
        f.broker_order_id = buy.broker_order_id;
        f.symbol = "2330";
        f.action = "buy";
        f.delta_qty = sh(1000);
        f.cum_filled_qty = sh(1000);
        f.fill_price = px("100");
        f.notional_usd = money("100000");
        f.fee_usd = money("142");
        f.created_at = core::format_iso_utc(tpe("2026-12-07", 10, 0));
        REQUIRE(e.ctx->db().record_order_fill(f));

        broker::BrokerAccountBalance bal;
        bal.currency = "TWD";
        bal.settlement_verified = true;
        bal.total_cash = money("250284");
        bal.available_cash = money("250284");
        bal.pending_payable = money("100142");
        broker::BrokerSettlement sr;
        sr.date = "2026-12-09";
        sr.amount = money("-100142");
        sr.t_day = 0;
        bal.settlement_rows.push_back(std::move(sr));

        // 09:00 baseline recorded: raw_bank=250,284, local_expected=150,142, pre_10_surplus=0
        const auto p0900 = engine::tw_combined_payable(*e.ctx, bal, money("100142"));
        CHECK(p0900.t0_debit_unconfirmed);

        // 09:30 user withdraws skimmed 100,142 -> bank drops to 150,142 (T=0 NOT debited yet!)
        e.clock.set_utc_ms(tpe("2026-12-09", 9, 30));
        (void)engine::withdraw_skimmed_cash(*e.ctx, money("100142"), "bank", "wd-v-p1-01-test");
        bal.total_cash = money("150142");
        bal.available_cash = money("150142");
        const auto p0930 = engine::tw_combined_payable(*e.ctx, bal, money("100142"));
        CHECK(p0930.t0_debit_unconfirmed);

        // 10:05 broker stops returning T=0 row, bank STILL 150,142 (un-debited!) -> MUST stay unconfirmed & include T=0!
        e.clock.set_utc_ms(tpe("2026-12-09", 10, 5));
        bal.pending_payable = Money{};
        bal.settlement_rows.clear();
        const auto p1005 = engine::tw_combined_payable(*e.ctx, bal, Money{});
        CHECK(p1005.t0_debit_unconfirmed);
        CHECK(p1005.statutory >= money("100142"));

        // 10:10 bank actually debits 100,142 -> raw_bank=50,000, drop=100,142, cur_surplus=0 == pre_10_surplus(0) -> confirmed!
        e.clock.set_utc_ms(tpe("2026-12-09", 10, 10));
        bal.total_cash = money("50000");
        bal.available_cash = money("50000");
        const auto p1010 = engine::tw_combined_payable(*e.ctx, bal, Money{});
        CHECK_FALSE(p1010.t0_debit_unconfirmed);
        CHECK(p1010.statutory == Money{});
    }

    TEST_CASE("V-P1-02: apply_broker_cash_sync & apply_verified_balance_sync enforce is_healthy, recovery_complete & processing guard") {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-09", 11, 0), false);
        broker::BrokerAccountBalance bal;
        bal.currency = "USD";
        bal.settlement_verified = true;
        bal.total_cash = money("5000");
        bal.available_cash = money("5000");
        e.mock->balance = bal;

        // 1) Unhealthy/degraded broker -> MUST refuse apply_broker_cash_sync
        e.mock->healthy = false;
        CHECK_THROWS_AS((void)engine::apply_broker_cash_sync(*e.ctx), engine::EngineError);

        // 2) Incomplete recovery -> MUST refuse apply_verified_balance_sync
        e.mock->healthy = true;
        e.ctx->set_recovery_complete(false);
        CHECK_THROWS_AS((void)engine::apply_verified_balance_sync(*e.ctx, bal, std::nullopt, false, false), engine::EngineError);

        // 3) Processing comp in flight -> MUST refuse apply_verified_balance_sync
        e.ctx->set_recovery_complete(true);
        storage::QueuedCompensationOrder pc;
        pc.id = "comp-proc-p102";
        pc.source = storage::CompSource::Spot;
        pc.symbol = "NVDA";
        pc.action = Action::Buy;
        pc.quantity = sh(1);
        pc.status = core::CompStatus::Processing;
        pc.created_at = e.ctx->now_iso();
        e.ctx->db().save_compensation_order(pc, e.ctx->now_iso());
        CHECK_THROWS_AS((void)engine::apply_verified_balance_sync(*e.ctx, bal, std::nullopt, false, false), engine::EngineError);
    }

    TEST_CASE("V-P1-03 & V-P1-04: late fill cancels active rolled child order; corrupt rows never roll back unrelated fills") {
        m4a::Env e(BrokerType::Paper, ny("2026-12-09", 11, 0), false);
        auto pools = e.ctx->pools();
        pools.broker_cash_usd = money("50000");
        (void)e.ctx->save_pools(pools, true);

        // V-P1-04: plant a corrupt queued comp AND a corrupt submitted order row!
        e.ledger->db().exec(
            "INSERT INTO compensation_queue(id, symbol, status, data, created_at) "
            "VALUES ('comp-corrupt-p10', 'AAPL', 'queued', '{broken_json', '2026-12-09T10:00:00Z')");
        e.ledger->db().exec(
            "INSERT INTO orders(id, broker_order_id, bot_id, comp_id, symbol, status, notional_usd, data, created_at) "
            "VALUES ('ord-corrupt-p10', 'BRK-BAD', NULL, NULL, 'AAPL', 'submitted', 100.0, '{broken_json', '2026-12-09T10:00:00Z')");

        // V-P1-03: Day-1 order ord-d1 expired & rolled into comp-d1 (Executed) which spawned working child ord-d2!
        auto d1 = make_ord("ord-d1", "NVDA", Action::Buy, 10, "100", core::format_iso_utc(ny("2026-12-08", 11, 0)),
                           OrderStatus::Expired, storage::TifType::Day);
        d1.leg_type = storage::LegType::Spot;
        e.ctx->db().save_order(d1);

        storage::QueuedCompensationOrder c;
        c.id = "comp-d1";
        c.source = storage::CompSource::Spot;
        c.symbol = "NVDA";
        c.action = Action::Buy;
        c.quantity = sh(10);
        c.status = core::CompStatus::Executed;
        c.rolled_order_ids = {"ord-d1"};
        c.created_at = e.ctx->now_iso();
        e.ctx->db().save_compensation_order(c, e.ctx->now_iso());

        auto d2 = make_ord("ord-d2", "NVDA", Action::Buy, 10, "100", e.ctx->now_iso(), OrderStatus::Submitted, storage::TifType::Day);
        d2.leg_type = storage::LegType::Spot;
        d2.comp_id = c.id;
        e.ctx->db().save_order(d2);

        // Late fill arrives for ord-d1! Must commit (V-P1-04) AND cancel ord-d2 + emit duplicate alert (V-P1-03)!
        broker::BrokerTradeStatus upd;
        upd.broker_order_id = d1.broker_order_id;
        upd.status = broker::TradeStatus::Filled;
        upd.filled_qty = sh(10);
        upd.avg_fill_price = px("100");
        const auto ev = engine::process_single_order_update(*e.ctx, upd);
        REQUIRE(ev.has_value());
        CHECK(e.ctx->db().get_order_by_id("ord-d1")->status == OrderStatus::Filled);
        CHECK(e.mock->last_cancel_id == "BRK-ord-d2");
        bool saw_dup_alert = false;
        for (const auto& em : e.events) {
            if (em.type == "rolled_comp_duplicate_order_alert") saw_dup_alert = true;
        }
        CHECK(saw_dup_alert);
    }

    TEST_CASE("V-P1-05, V-P1-06 & V-P1-07: comp-pprot close-out, mkt_open_reprice failure handling, and per-bot corp freeze") {
        // V-P1-05: CancelPending comp-pprot-* order expiring after close keeps user_cancel_requested=false
        {
            m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-09", 14, 0), false);
            auto o = make_ord("ord-pprot-cp", "2330", Action::Sell, 500, "990",
                              core::format_iso_utc(tpe("2026-12-09", 13, 20)), OrderStatus::CancelPending);
            o.leg_type = storage::LegType::Spot;
            o.bot_name = "手動現股交易";
            o.comp_id = "comp-pprot-r1-0";
            o.idempotency_key = "comp:comp-pprot-r1-0";
            o.user_cancel_requested = false;
            e.ctx->db().save_order(o);
            (void)engine::expire_order_after_close(*e.ctx, o, "EOD");
            const auto saved = e.ctx->db().get_order_by_id(o.id);
            REQUIRE(saved.has_value());
            CHECK(saved->status == OrderStatus::Expired);
            CHECK_FALSE(saved->user_cancel_requested);
        }

        // V-P1-06: reject_backoff keeps mkt_reprice_requested=true; broker Reject emits open_mkt_reprice_failed (not repriced)
        {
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
                q.price = px("120");
                q.source = feeds::QuoteSource::ShioajiUs;
                q.origin = feeds::QuoteOrigin::StreamTick;
                q.rth_session_ready = true;
                q.ts_utc_ms = e.ctx->now_ms();
                return q;
            };

            storage::QueuedCompensationOrder rcomp;
            rcomp.id = "comp-rp-1";
            rcomp.source = storage::CompSource::Spot;
            rcomp.symbol = "NVDA";
            rcomp.action = Action::Buy;
            rcomp.order_type = storage::OrderKind::Mkt;
            rcomp.cap_mode = storage::CapMode::BestOpen;
            rcomp.quantity = sh(5);
            rcomp.budget_cap_usd = money("1000");
            rcomp.status = core::CompStatus::Executed;
            rcomp.created_at = e.ctx->now_iso();
            e.ctx->db().save_compensation_order(rcomp, e.ctx->now_iso());

            auto o = make_ord("ord-rp-1", "NVDA", Action::Buy, 5, "110", core::format_iso_utc(ny("2026-12-09", 9, 40)),
                              OrderStatus::Cancelled, storage::TifType::Day);
            o.leg_type = storage::LegType::Spot;
            o.comp_id = rcomp.id;
            o.mkt_reprice_requested = true;
            o.mkt_reprice_anchor_price = px("120");
            e.ctx->db().save_order(o);

            // 1) Active reject_backoff -> must NOT mark mkt_reprice_done!
            e.ctx->backoff().record("NVDA", Action::Buy, core::RejectCategory::Other, "temp", e.clock.now_mono_ms());
            (void)engine::drive_open_mkt_reprices(*e.ctx, *e.gw);
            CHECK_FALSE(e.ctx->db().get_order_by_id(o.id)->mkt_reprice_done);
            CHECK(e.ctx->db().get_order_by_id(o.id)->mkt_reprice_requested);

            // 2) Clear backoff, broker explicitly rejects -> emits open_mkt_reprice_failed (NOT open_mkt_repriced!)
            e.ctx->backoff().clear("NVDA", Action::Buy);
            e.mock->results.push_back(m4a::result(broker::OrderOutcome::Rejected, "ord-rej", "rejected"));
            const auto evs = engine::drive_open_mkt_reprices(*e.ctx, *e.gw);
            REQUIRE(evs.size() == 1U);
            CHECK(evs[0].type == "open_mkt_reprice_failed");
        }

        // V-P1-07 + D03-P2-1: resuming Bot A on 2330 NEVER unfreezes sibling Bot B on 2330!
        {
            m4a::Env e(BrokerType::PaperTw, tpe("2026-12-09", 9, 30), false);
            auto make_tw_bot = [&](const std::string& id) {
                storage::BotConfig b;
                b.id = id;
                b.name = id;
                b.symbol = "2330";
                b.budget_usd = money("1000000");
                b.total_shares = sh(1000);
                b.avg_cost = px("1000");
                b.trailing_armed = true;
                b.trailing_high_price = px("1100");
                e.ctx->db().save_bot(b, e.ctx->now_iso());
                return b;
            };
            const auto ba = make_tw_bot("bot-a");
            const auto bb = make_tw_bot("bot-b");
            const auto ev_a = engine::buy_pause_for_unknown_corporate_action(*e.ctx, ba.id, px("980"), px("1000"));
            (void)engine::buy_pause_for_unknown_corporate_action(*e.ctx, bb.id, px("980"), px("1000"));
            // D03-P2-1: holding-bot warning must NOT contradict itself by claiming trailing exit is still active!
            CHECK(ev_a.payload.value("reason", std::string()).find("移動停利照常保護") == std::string::npos);
            CHECK(engine::is_bot_corp_action_exit_frozen(*e.ctx, ba));
            CHECK(engine::is_bot_corp_action_exit_frozen(*e.ctx, bb));

            engine::UpdateBotRequest req;
            req.buy_paused = false;
            (void)engine::update_bot(*e.ctx, ba.id, req);
            CHECK_FALSE(engine::is_bot_corp_action_exit_frozen(*e.ctx, ba));
            CHECK(engine::is_bot_corp_action_exit_frozen(*e.ctx, bb));  // Bot B MUST remain frozen!
        }
    }

    TEST_CASE("V-P1-08, V-P1-09, D06-P2-3 & D06-P2-4: ETF idem atomicity, AccountManager live-first isolation, archived PnL & comp_id backfill") {
        // V-P1-08: queue_basket writes idem:<key> inside atomic() transaction & replays without duplicate comps
        {
            m4a::Env e(BrokerType::Paper, ny("2026-12-09", 21, 0), false);
            auto pools = e.ctx->pools();
            pools.broker_cash_usd = money("50000");
            (void)e.ctx->save_pools(pools, true);
            m4b::set_quote(e, "NVDA", "100");
            m4b::set_quote(e, "MSFT", "200");
            engine::etf::CreateEtfRequest cr;
            cr.name = "AI Core";
            cr.ticker = "AICR";
            engine::etf::ConstituentInput c1;
            c1.symbol = "NVDA";
            c1.target_weight_pct = ratio("50");
            engine::etf::ConstituentInput c2;
            c2.symbol = "MSFT";
            c2.target_weight_pct = ratio("50");
            cr.constituents = {c1, c2};
            const auto created = engine::etf::create_custom_etf(*e.ctx, cr);
            const std::string etf_id = created.at("id").get<std::string>();

            engine::etf::TradeRequest tr;
            tr.action = storage::EtfTradeAction::Buy;
            tr.budget = money("2000");
            tr.queue_for_open = true;
            tr.idempotency_key = "etf-q-idem-20261209";
            const Json r1 = engine::etf::trade_custom_etf(*e.ctx, *e.gw, etf_id, tr);
            CHECK(r1.value("queued", false));
            CHECK(storage::get_idempotency_result(e.ctx->db(), tr.idempotency_key).has_value());
            const std::size_t comp_cnt = e.ctx->db().list_compensation_orders_safe(std::string("queued")).valid.size();
            const Json r2 = engine::etf::trade_custom_etf(*e.ctx, *e.gw, etf_id, tr);
            CHECK(r2.value("idempotent_replay", false));
            CHECK(e.ctx->db().list_compensation_orders_safe(std::string("queued")).valid.size() == comp_cnt);
        }

        // D06-P2-3: corrupt archived_custom_etf_realized_pnl_usd MUST throw CodecError (Fail-Closed!)
        {
            m4a::Env e(BrokerType::Paper, ny("2026-12-09", 11, 0), false);
            e.ledger->set_kv("archived_custom_etf_realized_pnl_usd", "not-a-number", e.ctx->now_iso());
            CHECK_THROWS_AS((void)e.ledger->archived_custom_etf_realized_pnl(), storage::codec::CodecError);
        }

        // D06-P2-4: schema migration backfills NULL orders.comp_id from JSON payload
        {
            const auto p = std::filesystem::temp_directory_path() / "gt_d06_p2_4_backfill.db";
            std::error_code ec;
            std::filesystem::remove(p, ec);
            {
                auto db = storage::SqliteDb::open(p);
                storage::apply_ledger_schema(db);
                db.exec("INSERT INTO orders(id, broker_order_id, bot_id, comp_id, symbol, status, notional_usd, data, created_at) "
                        "VALUES ('o1', NULL, NULL, NULL, 'NVDA', 'submitted', 100.0, "
                        "'{\"id\":\"o1\",\"broker_order_id\":\"BRK-1\",\"comp_id\":\"comp-leg-99\"}', '2026-12-09T10:00:00Z')");
                storage::apply_ledger_schema(db);
                auto st = db.prepare("SELECT broker_order_id, comp_id FROM orders WHERE id='o1'");
                REQUIRE(st.step());
                CHECK(st.col_text(0) == "BRK-1");
                CHECK(st.col_text(1) == "comp-leg-99");
            }
            std::filesystem::remove(p, ec);
        }

        // V-P1-09: corrupt Paper SQLite file on disk MUST NOT block ShioajiLive startup in AccountManager::start()!
        {
            const auto dir = std::filesystem::temp_directory_path() / "gt_v_p1_09_iso";
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
            std::filesystem::create_directories(dir, ec);
            {
                std::ofstream bad(dir / "grid_trader_paper.db", std::ios::binary);
                bad << "THIS IS NOT A VALID SQLITE DATABASE FILE!!!";
            }
            storage::DataStoreOptions opt;
            opt.data_dir = dir;
            opt.mode = storage::OpenMode::ReadWrite;
            storage::DataStore store(opt);
            core::ManualClock clk(ny("2026-12-09", 11, 0), 1000);
            market::TwseCalendarRegistry cal;
            asio::thread_pool pool(2);
            engine::AccountManagerDeps md;
            md.store = &store;
            md.executor = pool.get_executor();
            md.clock = &clk;
            md.calendar = &cal;
            md.marker_dir = dir;
            md.accounts = {BrokerType::Paper, BrokerType::ShioajiLive};
            md.brokers = [&](BrokerType a) -> std::shared_ptr<broker::IBroker> {
                auto b = std::make_shared<m4a::MockBroker>(a);
                b->healthy = true;
                return b;
            };
            engine::AccountManager mgr(std::move(md));
            CHECK_NOTHROW((void)mgr.start());
            CHECK_FALSE(mgr.has(BrokerType::Paper));       // corrupt Paper safely skipped
            CHECK(mgr.has(BrokerType::ShioajiLive));       // Live started & recovered!
            mgr.shutdown();
            pool.join();
            store.close();
            std::filesystem::remove_all(dir, ec);
        }
    }

    TEST_CASE("D01 Bank-Grade Audit P2-01..P2-04 & P3-02 regressions") {
        // D01-P2-01: unkeyed US settlement fallback with settled T-1 sell + posted T+0 sell must NOT double-count on sync
        {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 11, 0), false);
            e.mock->live_balance_check = true;
            e.set_cash(money("2000"));
            storage::OrderFill f1;
            f1.id = "f-p201-t1";
            f1.order_id = "ord-p201-t1";
            f1.broker_order_id = "brk-p201-t1";
            f1.symbol = "NVDA";
            f1.action = "SELL";
            f1.delta_qty = Shares::of(10);
            f1.cum_filled_qty = Shares::of(10);
            f1.fill_price = px("100");
            f1.notional_usd = money("1000");
            f1.created_at = core::format_iso_utc(ny("2026-12-07", 11, 0));  // T-1 (already settled into total=$2000)
            REQUIRE(e.ledger->record_order_fill(f1));
            storage::OrderFill f2 = f1;
            f2.id = "f-p201-t0";
            f2.order_id = "ord-p201-t0";
            f2.broker_order_id = "brk-p201-t0";
            f2.created_at = core::format_iso_utc(ny("2026-12-08", 10, 30));  // T+0 (already in unkeyed recv=$1000)
            REQUIRE(e.ledger->record_order_fill(f2));

            broker::BrokerAccountBalance bal;
            bal.currency = "USD";
            bal.total_cash = money("2000");
            bal.available_cash = money("3000");
            bal.pending_receivable = money("1000");
            bal.pending_settlement = money("1000");
            bal.settlement_verified = true;
            bal.buy_settlements_prefunded = true;
            e.mock->balance = bal;

            const auto res = engine::apply_verified_balance_sync(*e.ctx, bal, std::nullopt, true, true);
            CHECK(res["ok"].get<bool>());
            CHECK(e.ctx->pools().broker_cash_usd == money("3000"));  // NEVER $4,000!
        }

        // D01-P2-02: seed_live_balance_cache without total_cash must NOT clear post_snap on UPWARD avail jump
        {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-09", 11, 0), false);
            e.ctx->balance().last_observed_avail = money("10000");
            e.ctx->balance().post_snap.emplace_back(
                "ord-p202", engine::PostSnapBuy{money("2000"), money("2000"), Shares::of(20), e.ctx->mono_ms(),
                                                money("10000"), false});
            e.clock.advance_ms(35'000);
            broker::BrokerAccountBalance bal;
            bal.currency = "USD";
            bal.available_cash = money("12000");  // external deposit (+$2,000)
            bal.settlement_verified = true;
            bal.buy_settlements_prefunded = true;
            engine::seed_live_balance_cache(*e.ctx, bal, std::nullopt, false);
            CHECK(e.ctx->balance().post_snap.size() == 1);  // still kept!

            // Downward drop (below recorded_at_avail by > $0.05) after 30s clears it
            bal.available_cash = money("9500");
            engine::seed_live_balance_cache(*e.ctx, bal, std::nullopt, false);
            CHECK(e.ctx->balance().post_snap.empty());
        }

        // D01-P2-03: TW live queued manual spot BUY & enqueue_compensation BUY reserve statutory 0.1425% fee
        {
            m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-09", 15, 0), false);  // after TW close -> queues
            e.set_cash(money("500000"));
            e.settings.tw_fee_discount = ratio("0.28");
            broker::BrokerAccountBalance bal;
            bal.currency = "TWD";
            bal.available_cash = money("500000");
            bal.total_cash = money("500000");
            bal.settlement_verified = true;
            e.mock->balance = bal;
            e.mock->quotes["2330"] = px("1000");

            engine::ManualOrderRequest sr;
            sr.symbol = "2330";
            sr.action = Action::Buy;
            sr.quantity = Shares::of(100);
            sr.order_type = storage::OrderKind::Lmt;
            sr.limit_price = px("1000");
            sr.idempotency_key = "idem-p203-spot";
            const auto spot_res = engine::place_spot_order(*e.ctx, *e.gw, sr);
            REQUIRE(spot_res.value("queued", false));
            // Gross = 100,000; statutory 0.1425% fee = 142 (vs discounted 39) -> budget_cap_usd = 100,142!
            CHECK(spot_res["compensation"]["budget_cap_usd"].get<double>() == doctest::Approx(100142.0));

            engine::CompRequest cr;
            cr.source = storage::CompSource::Spot;
            cr.symbol = "2330";
            cr.action = Action::Buy;
            cr.order_type = storage::OrderKind::Lmt;
            cr.limit_price = px("1000");
            cr.quantity = Shares::of(100);
            const auto comp = engine::enqueue_compensation(*e.ctx, cr);
            CHECK(comp.budget_cap_usd == money("100142"));
        }

        // D01-P2-04: TW live acknowledge_cash_deficit consumes tw_fee_rebate_absorbed so later withdrawal isn't masked
        {
            m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-09", 14, 0), false);
            e.mock->live_balance_check = true;
            e.settings.tw_fee_discount = ratio("0.28");
            e.settings.cash_reconcile_tolerance_usd = money("1");
            e.set_cash(money("200000"));  // local expects 200,000

            storage::OrderFill f;
            f.id = "f-p204-1";
            f.order_id = "ord-p204-1";
            f.broker_order_id = "brk-p204-1";
            f.symbol = "2330";
            f.action = "BUY";
            f.delta_qty = Shares::of(100);
            f.cum_filled_qty = Shares::of(100);
            f.fill_price = px("1000");
            f.notional_usd = money("100000");
            f.fee_usd = money("39");  // discounted 0.28x (statutory 142 -> gap = 103 + 1 = 104)
            f.created_at = core::format_iso_utc(tpe("2026-12-09", 10, 0));
            REQUIRE(e.ledger->record_order_fill(f));

            broker::BrokerAccountBalance bal;
            bal.currency = "TWD";
            bal.total_cash = money("295000");      // real withdrawal of 5,000 -> net = 295,000 - 100,142 = 194,858
            bal.available_cash = money("295000");
            bal.pending_payable = money("100142");
            bal.pending_settlement = money("-100142");
            bal.settlement_rows = {{"2026-12-11", money("-100142"), std::int64_t{2}, "TWD"}};
            bal.settlement_verified = true;
            e.mock->balance = bal;

            const auto ack = engine::acknowledge_cash_deficit(*e.ctx, "轉出生活費", true, "idem-p204-ack");
            CHECK(ack["ok"].get<bool>());
            CHECK(e.ctx->pools().broker_cash_usd == money("194858"));

            // Subsequent real external withdrawal of NT$80 (inside the old 104 rebate budget!) MUST report mismatch!
            bal.total_cash = money("294920");
            bal.available_cash = money("294920");
            e.mock->balance = bal;
            engine::invalidate_live_balance_cache(*e.ctx);
            const auto rep = engine::build_cash_report(*e.ctx, e.ctx->settings(), 0, 0);
            CHECK(rep.status == "mismatch");
            CHECK_FALSE(rep.json.value("fee_rebate_adjusted", false));
        }

        // D01-P3-02: withdraw_skimmed_cash rejects cross-kind idempotency key collision
        {
            m4a::Env e(BrokerType::Paper, ny("2026-12-09", 11, 0), false);
            auto pools = e.ctx->pools();
            pools.skimmed_cash_pool_usd = money("500");
            e.ctx->save_pools(pools, true);
            storage::save_idempotency_result(e.ctx->db(), "idem-cross-kind",
                                             Json{{"kind", "ack_cash_deficit"}, {"result", Json{{"ok", true}}}},
                                             e.ctx->now_iso());
            CHECK_THROWS_AS(engine::withdraw_skimmed_cash(*e.ctx, money("100"), "bank", "idem-cross-kind"),
                            engine::EngineError);
            CHECK(e.ctx->pools().skimmed_cash_pool_usd == money("500"));
        }

        // Live ShioajiUS 2026-12-11 regression: 0.15% buying-power earmark vs 0.08% promo rate & intraday LMT fill buffer
        {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-11", 9, 33), false);
            e.mock->live_balance_check = true;
            e.settings.fee_rate_pct = core::Ratio::from_raw(8'000'000);  // 0.08% promo
            e.set_cash(money("22937.67"));

            // Yesterday T-1 fill ($1,376.10) already deducted from broker total_cash ($27,776.44), still in settlements()
            storage::OrderFill f_prev;
            f_prev.id = "fill-dec10";
            f_prev.order_id = "ord-dec10";
            f_prev.broker_order_id = "brk-dec10";
            f_prev.symbol = "SPCX";
            f_prev.action = "BUY";
            f_prev.delta_qty = Shares::of(10);
            f_prev.cum_filled_qty = Shares::of(10);
            f_prev.fill_price = px("137.50");
            f_prev.notional_usd = money("1375.00");
            f_prev.fee_usd = money("1.10");
            f_prev.created_at = "2026-12-10T18:30:58Z";
            REQUIRE(e.ledger->record_order_fill(f_prev));

            // Today fill: 35 SPCX LMT 138.23 filled at 138.1399 ($4,834.90 + $3.87 = $4,838.77)
            auto ord_fill = make_ord("ord-dec11-f", "SPCX", Action::Buy, 35, "138.23", "2026-12-11T14:32:00Z",
                                     OrderStatus::Filled, storage::TifType::Day);
            ord_fill.filled_quantity = Shares::of(35);
            ord_fill.fill_price = px("138.1399");
            ord_fill.booked_fee_usd = money("3.87");
            ord_fill.fee_usd = money("3.87");
            e.ledger->save_order(ord_fill);
            storage::OrderFill f_today;
            f_today.id = "fill-dec11";
            f_today.order_id = ord_fill.id;
            f_today.broker_order_id = ord_fill.broker_order_id;
            f_today.symbol = "SPCX";
            f_today.action = "BUY";
            f_today.delta_qty = Shares::of(35);
            f_today.cum_filled_qty = Shares::of(35);
            f_today.fill_price = px("138.1399");
            f_today.notional_usd = money("4834.90");
            f_today.fee_usd = money("3.87");
            f_today.created_at = "2026-12-11T14:32:10Z";
            REQUIRE(e.ledger->record_order_fill(f_today));

            // 9 active Submitted BUY LMT orders matching exact live portfolio ($11,252.51 notional)
            const std::pair<int, const char*> open_buys[] = {
                {10, "126.00"}, {10, "124.00"}, {10, "122.00"}, {10, "120.00"}, {7, "113.00"},
                {24, "123.00"}, {7, "131.95"},  {7, "123.11"},  {7, "114.87"},
            };
            int idx = 0;
            for (const auto& [q, p] : open_buys) {
                auto o = make_ord("ord-open-" + std::to_string(++idx), "SPCX", Action::Buy, q, p,
                                  "2026-12-11T14:32:08Z", OrderStatus::Submitted, storage::TifType::Day);
                e.ledger->save_order(o);
            }

            broker::BrokerAccountBalance bal;
            bal.currency = "USD";
            bal.total_cash = money("27776.44");
            bal.available_cash = money("11661.73");  // $27,776.44 - $4,845.31 - $11,269.40 (SinoPac 0.15%)
            bal.pending_payable = money("1376.10");
            bal.pending_settlement = money("-1376.10");
            bal.settlement_verified = true;
            bal.buy_settlements_prefunded = true;
            e.mock->balance = bal;

            const auto rep = engine::build_cash_report(*e.ctx, e.settings, 9, 0);
            CHECK(rep.status == "matched");
            CHECK(rep.adjusted_diff.value_or(money("-999")) == Money{});
            const auto gate = engine::evaluate_buy_cash_gate(*e.ctx, money("100"));
            CHECK(gate.allowed);
            CHECK(gate.effective_free == money("11661.73"));

            // Real external withdrawal ($50) with identical open orders & fills MUST still trigger CashMismatch!
            bal.total_cash = money("27726.44");
            bal.available_cash = money("11611.73");
            e.mock->balance = bal;
            engine::invalidate_live_balance_cache(*e.ctx);
            const auto rep_wd = engine::build_cash_report(*e.ctx, e.settings, 9, 0);
            CHECK(rep_wd.status == "mismatch");
            CHECK(rep_wd.adjusted_diff.value_or(Money{}) == money("-50.00"));
            const auto gate_wd = engine::evaluate_buy_cash_gate(*e.ctx, money("100"));
            CHECK_FALSE(gate_wd.allowed);
            CHECK(gate_wd.block_code == engine::BlockCode::CashMismatch);
        }
    }
}
