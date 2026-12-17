// Self-healing active broker API reconciliation regression suite (Rule 6: No Degrade & Abandon).
#include "broker/shioaji_tw.hpp"
#include "broker/sidecar_rpc.hpp"
#include "engine/bot_legs.hpp"
#include "engine/comp_exec.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/etf/etf_comp.hpp"
#include "engine/etf/etf_crud.hpp"
#include "engine/intents.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_sync.hpp"
#include "engine/order_updates.hpp"
#include "engine/review_resolution.hpp"
#include "engine/spot_orders.hpp"
#include "engine/unknown_orders.hpp"
#include "m3_env.hpp"
#include "m4a_support.hpp"
#include "m4b_support.hpp"

#include <doctest/doctest.h>

#include <string>
#include <vector>

namespace {

using namespace gt;
using core::Action;
using core::BrokerType;
using core::CompStatus;
using core::OrderStatus;
using core::Shares;
using m4a::money;
using m4a::ny;
using m4a::px;
using m4a::ratio;

Shares sh(std::int64_t n) { return Shares::of(n); }

storage::OrderRecord make_ord(const std::string& id, const std::string& sym, Action act, std::int64_t qty,
                              const char* limit, const std::string& iso, OrderStatus st = OrderStatus::Submitted,
                              storage::TifType tif = storage::TifType::Day) {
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
    o.submitted_et_date = "2026-12-08";
    o.effective_et_date = "2026-12-08";
    return o;
}

storage::QueuedCompensationOrder make_spot_comp(const std::string& id, const std::string& sym, Action act, std::int64_t qty,
                                                const char* limit, const std::string& iso) {
    storage::QueuedCompensationOrder c;
    c.id = id;
    c.source = storage::CompSource::Spot;
    c.symbol = sym;
    c.action = act;
    c.order_type = storage::OrderKind::Lmt;
    c.tif = storage::TifType::Day;
    c.quantity = sh(qty);
    c.original_trigger_price = px(limit);
    c.max_buy_limit_price = px(limit);
    c.cap_mode = storage::CapMode::Fixed;
    c.budget_cap_usd = money("5000");
    c.max_chase_pct = ratio("5");
    c.max_drop_pct = ratio("5");
    c.slippage_limit_pct = ratio("0.5");
    c.status = CompStatus::Queued;
    c.created_at = iso;
    c.target_et_date = "2026-12-08";
    return c;
}

storage::BotConfig make_t3_bot(const std::string& id, const std::string& sym, std::int64_t shares,
                               core::TierStatus t3_st, const std::string& staged_id, const std::string& iso) {
    storage::BotConfig b;
    b.id = id; b.name = sym + " " + id; b.symbol = sym;
    b.budget_usd = money("10000"); b.reference_high = px("130");
    b.status = core::BotStatus::Trailing; b.cycle_count = 1;
    b.total_shares = sh(shares); b.avg_cost = px("100"); b.total_cost_basis = money(std::to_string(shares * 100).c_str());
    b.trailing_armed = true; b.trailing_high_price = px("130");
    b.created_at = iso; b.updated_at = iso;
    b.tp_tiers.resize(3);
    b.tp_tiers[0].tier = 1; b.tp_tiers[1].tier = 2; b.tp_tiers[2].tier = 3;
    b.tp_tiers[2].exit_active = true; b.tp_tiers[2].status = t3_st; b.tp_tiers[2].staged_order_id = staged_id;
    return b;
}

}  // namespace

TEST_SUITE("self_healing_reconcile") {
    TEST_CASE("SH-1: unknown comp auto-heals Failed -> Executed on broker API fill + legacy note migration + intent status") {
        // 1a) Live open comp hits RPC timeout -> Unknown -> Failed(unknown_reconcile) -> API confirms Filled -> Executed
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 10, 0), false);
        e.set_cash(money("50000"));
        e.mock->quotes["SPCX"] = px("137.50");
        auto comp = make_spot_comp("comp-ca0ece04", "SPCX", Action::Buy, 10, "137.50", e.ctx->now_iso());
        e.ledger->save_compensation_order(comp, e.ctx->now_iso());

        e.mock->results.push_back(m4a::result(broker::OrderOutcome::Unknown, "", "RPC timeout order.place",
                                              broker::BrokerErrorCode::OutcomeUnknown));
        (void)engine::process_compensation_queue(*e.ctx, *e.gw, true);

        const auto failed_comp = e.ledger->get_compensation_order(comp.id);
        REQUIRE(failed_comp.has_value());
        CHECK(failed_comp->status == CompStatus::Failed);
        CHECK(failed_comp->wait_code == "unknown_reconcile");
        const auto orders_after_unk = e.ledger->find_orders_by_comp_id(comp.id);
        REQUIRE(orders_after_unk.size() == 1U);
        CHECK(orders_after_unk[0].status == OrderStatus::Unknown);
        CHECK(orders_after_unk[0].broker_order_id.empty());

        // Intents initially show needs_review while unknown
        const auto intents_before = engine::list_intents(*e.ctx);
        REQUIRE(!intents_before.empty());
        CHECK(intents_before[0].state == engine::IntentState::NeedsReview);

        // Broker API subsequently returns the real filled trade
        broker::BrokerTradeStatus tr;
        tr.broker_order_id = "2d69c01e";
        tr.symbol = "SPCX";
        tr.action = Action::Buy;
        tr.has_action = true;
        tr.status = broker::TradeStatus::Filled;
        tr.order_qty = sh(10);
        tr.filled_qty = sh(10);
        tr.limit_price = px("137.50");
        tr.avg_fill_price = px("137.50");
        tr.order_type = storage::OrderKind::Lmt;
        tr.tif = storage::TifType::Day;
        tr.order_datetime_ms = e.ctx->now_ms();
        e.mock->all_trades = {tr};
        e.mock->statuses["2d69c01e"] = tr;

        (void)engine::sync_broker_orders(*e.ctx);

        const auto healed_ord = e.ledger->get_order_by_id(orders_after_unk[0].id);
        REQUIRE(healed_ord.has_value());
        CHECK(healed_ord->status == OrderStatus::Filled);
        CHECK(healed_ord->broker_order_id == "2d69c01e");
        CHECK(healed_ord->filled_quantity == sh(10));

        const auto healed_comp = e.ledger->get_compensation_order(comp.id);
        REQUIRE(healed_comp.has_value());
        CHECK(healed_comp->status == CompStatus::Executed);
        CHECK(healed_comp->wait_code.empty());
        CHECK(healed_comp->resolution_note.find("狀態不明") == std::string::npos);
        CHECK(e.saw("compensation_reconciled"));

        const auto intents_after = engine::list_intents(*e.ctx);
        REQUIRE(!intents_after.empty());
        CHECK(intents_after[0].state == engine::IntentState::Filled);

        // 1b) Legacy already-existing Failed comp (empty wait_code, "狀態不明" in note) also auto-heals on first sync!
        auto legacy = make_spot_comp("comp-legacy-unk", "NVDA", Action::Buy, 5, "100.00", e.ctx->now_iso());
        legacy.status = CompStatus::Failed;
        legacy.wait_code.clear();
        legacy.resolution_note = "開盤買進補償狀態不明（已鎖定待對帳，不重送）：timeout";
        e.ledger->save_compensation_order(legacy, e.ctx->now_iso());
        auto leg_ord = make_ord("ord-legacy-1", "NVDA", Action::Buy, 5, "100.00", e.ctx->now_iso(), OrderStatus::Filled);
        leg_ord.comp_id = legacy.id;
        leg_ord.filled_quantity = sh(5);
        leg_ord.fill_price = px("100.00");
        e.ledger->save_order(leg_ord);

        (void)engine::sync_broker_orders(*e.ctx);
        const auto legacy_after = e.ledger->get_compensation_order(legacy.id);
        REQUIRE(legacy_after.has_value());
        CHECK(legacy_after->status == CompStatus::Executed);
    }

    TEST_CASE("SH-2: unknown comp confirmed Rejected -> transient auto-retry once, permanent confirmed note, manual cancel stays closed") {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 10, 0), false);
        e.set_cash(money("50000"));
        e.mock->quotes["AAPL"] = px("200.00");

        // 2a) Transient reject (RateLimited) -> creates ONE deterministic "{id}-retry" Queued row
        auto c_trans = make_spot_comp("comp-rej-trans", "AAPL", Action::Buy, 5, "200.00", e.ctx->now_iso());
        c_trans.status = CompStatus::Failed;
        c_trans.wait_code = "unknown_reconcile";
        c_trans.resolution_note = "開盤買進補償狀態不明（已鎖定待對帳，不重送）";
        e.ledger->save_compensation_order(c_trans, e.ctx->now_iso());

        auto o_trans = make_ord("ord-rej-trans", "AAPL", Action::Buy, 5, "200.00", e.ctx->now_iso(), OrderStatus::Rejected);
        o_trans.comp_id = c_trans.id;
        o_trans.note = "開盤買進 | 券商回報：rate limit exceeded 429";
        e.ledger->save_order(o_trans);

        (void)engine::sync_broker_orders(*e.ctx);
        const auto retry = e.ledger->get_compensation_order("comp-rej-trans-retry");
        REQUIRE(retry.has_value());
        CHECK(retry->status == CompStatus::Queued);
        CHECK(retry->retry_count == 1);
        const auto orig_after = e.ledger->get_compensation_order(c_trans.id);
        REQUIRE(orig_after.has_value());
        CHECK(orig_after->wait_code == "reconciled");
        CHECK(orig_after->resolution_note.find("comp-rej-trans-retry") != std::string::npos);

        // Idempotent: second sync never spawns duplicates
        (void)engine::sync_broker_orders(*e.ctx);
        CHECK(e.ledger->list_compensation_orders(std::string("queued")).size() == 1U);

        // 2b) Permanent reject (insufficient buying power / CashOrQuotaLimit) -> NO retry, note updated cleanly
        auto c_perm = make_spot_comp("comp-rej-perm", "AAPL", Action::Buy, 5, "200.00", e.ctx->now_iso());
        c_perm.status = CompStatus::Failed;
        c_perm.wait_code = "unknown_reconcile";
        c_perm.resolution_note = "開盤買進補償狀態不明";
        e.ledger->save_compensation_order(c_perm, e.ctx->now_iso());
        auto o_perm = make_ord("ord-rej-perm", "AAPL", Action::Buy, 5, "200.00", e.ctx->now_iso(), OrderStatus::Rejected);
        o_perm.comp_id = c_perm.id;
        o_perm.note = "開盤買進 | 券商回報：購買力不足 insufficient funds";
        e.ledger->save_order(o_perm);

        // 2c) PositionProtection comp (`comp-pprot-*`) MUST NOT spawn a rogue `-retry` row
        auto c_pprot = make_spot_comp("comp-pprot-r1-0", "AAPL", Action::Sell, 5, "195.00", e.ctx->now_iso());
        c_pprot.status = CompStatus::Failed;
        c_pprot.wait_code = "unknown_reconcile";
        c_pprot.resolution_note = "開盤賣出補償狀態不明";
        e.ledger->save_compensation_order(c_pprot, e.ctx->now_iso());
        auto o_pprot = make_ord("ord-rej-pprot", "AAPL", Action::Sell, 5, "195.00", e.ctx->now_iso(), OrderStatus::Rejected);
        o_pprot.comp_id = c_pprot.id;
        o_pprot.note = "止損 | 券商回報：rate limit exceeded 429";
        e.ledger->save_order(o_pprot);

        // 2d) Unlinked Unknown order closed via MarkCancelled (broker_order_id == "", filled == 0) MUST NOT become Executed
        auto c_mcan = make_spot_comp("comp-mcan", "AAPL", Action::Buy, 5, "200.00", e.ctx->now_iso());
        c_mcan.status = CompStatus::Failed;
        c_mcan.wait_code = "unknown_reconcile";
        c_mcan.resolution_note = "開盤買進補償狀態不明";
        e.ledger->save_compensation_order(c_mcan, e.ctx->now_iso());
        auto o_mcan = make_ord("ord-mcan", "AAPL", Action::Buy, 5, "200.00", e.ctx->now_iso(), OrderStatus::Unknown);
        o_mcan.broker_order_id.clear();
        o_mcan.comp_id = c_mcan.id;
        e.ledger->save_order(o_mcan);

        engine::ReviewRequest rr;
        rr.order_id = o_mcan.id;
        rr.action = engine::ReviewAction::MarkCancelled;
        (void)engine::resolve_review_order(*e.ctx, rr);

        (void)engine::sync_broker_orders(*e.ctx);
        CHECK_FALSE(e.ledger->get_compensation_order("comp-rej-perm-retry").has_value());
        CHECK_FALSE(e.ledger->get_compensation_order("comp-pprot-r1-0-retry").has_value());
        const auto perm_after = e.ledger->get_compensation_order(c_perm.id);
        REQUIRE(perm_after.has_value());
        CHECK(perm_after->status == CompStatus::Failed);
        CHECK(perm_after->wait_code == "reconciled");
        CHECK(perm_after->resolution_note.find("狀態不明") == std::string::npos);

        const auto mcan_after = e.ledger->get_compensation_order(c_mcan.id);
        REQUIRE(mcan_after.has_value());
        CHECK(mcan_after->status == CompStatus::CancelledUser);
        CHECK(mcan_after->wait_code == "reconciled");
        CHECK(mcan_after->resolution_note.find("未送達券商") != std::string::npos);
    }

    TEST_CASE("SH-3: NeedsReview working-order auto-recovery + Tier-3 Exiting restoration + safety guards + unlinked Spot NeedsReview") {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 11, 0), false);
        e.set_cash(money("50000"));
        e.mock->quotes["NVDA"] = px("120.00");

        // Setup bot with active Tier-3 exit
        const auto bot = make_t3_bot("bot-sh3", "NVDA", 20, core::TierStatus::Exiting, "BRK-ord-t3", e.ctx->now_iso());
        e.ledger->save_bot(bot, e.ctx->now_iso());

        auto o_t3 = make_ord("ord-t3", "NVDA", Action::Sell, 20, "119.00", e.ctx->now_iso(), OrderStatus::Submitted);
        o_t3.bot_id = bot.id;
        o_t3.leg_type = storage::LegType::TpTier;
        o_t3.leg_index = 3;
        o_t3.cycle_count = bot.cycle_count;
        e.ledger->save_order(o_t3);

        // 3a) Transient broker TradeStatus::Unknown -> NeedsReview + Tier-3 Unknown
        broker::BrokerTradeStatus unk;
        unk.broker_order_id = o_t3.broker_order_id;
        unk.symbol = "NVDA";
        unk.action = Action::Sell;
        unk.has_action = true;
        unk.order_datetime_ms = e.clock.now_utc_ms();
        unk.status = broker::TradeStatus::Unknown;
        unk.order_qty = sh(20);
        e.mock->statuses[o_t3.broker_order_id] = unk;
        (void)engine::sync_broker_orders(*e.ctx);
        CHECK(e.ledger->get_order_by_id(o_t3.id)->status == OrderStatus::NeedsReview);
        CHECK(e.ledger->get_bot(bot.id)->tp_tiers[2].status == core::TierStatus::Unknown);

        // Broker confirms order is still Submitted -> auto-recovers NeedsReview -> Submitted AND Tier-3 -> Exiting!
        e.mock->set_status(o_t3.broker_order_id, broker::TradeStatus::Submitted, 20, 0, std::nullopt, "NVDA", Action::Sell);
        (void)engine::sync_broker_orders(*e.ctx);
        CHECK(e.ledger->get_order_by_id(o_t3.id)->status == OrderStatus::Submitted);
        CHECK(e.ledger->get_bot(bot.id)->tp_tiers[2].status == core::TierStatus::Exiting);
        CHECK(e.saw("order_reconciled"));

        // 3b) NeedsReview with user_cancel_requested=true -> recovers straight to CancelPending & triggers broker cancel!
        auto o_uc = make_ord("ord-uc", "NVDA", Action::Buy, 5, "110.00", e.ctx->now_iso(), OrderStatus::NeedsReview);
        o_uc.user_cancel_requested = true;
        e.ledger->save_order(o_uc);
        e.mock->set_status(o_uc.broker_order_id, broker::TradeStatus::Submitted, 5, 0, std::nullopt, "NVDA");
        (void)engine::sync_broker_orders(*e.ctx);
        CHECK(e.ledger->get_order_by_id(o_uc.id)->status == OrderStatus::CancelPending);
        CHECK(e.mock->cancel_calls >= 1);

        // 3c) Safety guards: fractional fill & manual_fill_reversed MUST stay NeedsReview!
        auto o_frac = make_ord("ord-frac", "NVDA", Action::Buy, 5, "110.00", e.ctx->now_iso(), OrderStatus::NeedsReview);
        o_frac.last_fractional_qty = ratio("2.5");
        e.ledger->save_order(o_frac);
        e.mock->set_status(o_frac.broker_order_id, broker::TradeStatus::Submitted, 5, 0, std::nullopt, "NVDA");

        auto o_rev = make_ord("ord-rev", "NVDA", Action::Buy, 5, "110.00", e.ctx->now_iso(), OrderStatus::NeedsReview);
        o_rev.manual_fill_reversed = true;
        e.ledger->save_order(o_rev);
        e.mock->set_status(o_rev.broker_order_id, broker::TradeStatus::Submitted, 5, 0, std::nullopt, "NVDA");

        (void)engine::sync_broker_orders(*e.ctx);
        CHECK(e.ledger->get_order_by_id(o_frac.id)->status == OrderStatus::NeedsReview);
        CHECK(e.ledger->get_order_by_id(o_rev.id)->status == OrderStatus::NeedsReview);

        // 3d) Unlinked non-ETF Spot NeedsReview (same-day, empty broker_order_id) is bound by reconcile_unknown_orders!
        auto o_spot_nr = make_ord("ord-spot-nr", "MSFT", Action::Buy, 4, "400.00", e.ctx->now_iso(), OrderStatus::NeedsReview);
        o_spot_nr.broker_order_id.clear();
        o_spot_nr.leg_type = storage::LegType::Spot;
        e.ledger->save_order(o_spot_nr);
        broker::BrokerTradeStatus tr_s;
        tr_s.broker_order_id = "BRK-SPOT-NR";
        tr_s.symbol = "MSFT";
        tr_s.action = Action::Buy;
        tr_s.has_action = true;
        tr_s.status = broker::TradeStatus::Submitted;
        tr_s.order_qty = sh(4);
        tr_s.limit_price = px("400.00");
        tr_s.order_type = storage::OrderKind::Lmt;
        tr_s.tif = storage::TifType::Day;
        tr_s.order_datetime_ms = e.ctx->now_ms();
        e.mock->all_trades = {tr_s};
        e.mock->statuses["BRK-SPOT-NR"] = tr_s;
        (void)engine::sync_broker_orders(*e.ctx);
        const auto bound_spot = e.ledger->get_order_by_id(o_spot_nr.id);
        REQUIRE(bound_spot.has_value());
        CHECK(bound_spot->broker_order_id == "BRK-SPOT-NR");
        CHECK(bound_spot->status == OrderStatus::Submitted);
    }

    TEST_CASE("SH-4: Custom ETF basket pauses sibling legs on Leg-1 unknown and auto-resumes once API reconciles + transient reject requeue") {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 10, 0), false);
        e.set_cash(money("50000"));
        e.mock->quotes["NVDA"] = px("100.00");
        e.mock->quotes["AVGO"] = px("200.00");

        storage::CustomEtf etf;
        etf.id = "etf-sh4";
        etf.name = "AI Infra";
        etf.ticker = "AIINF";
        etf.created_at = e.ctx->now_iso();
        etf.updated_at = e.ctx->now_iso();
        storage::EtfConstituent c1;
        c1.symbol = "NVDA";
        c1.target_weight_pct = ratio("50");
        storage::EtfConstituent c2;
        c2.symbol = "AVGO";
        c2.target_weight_pct = ratio("50");
        etf.constituents = {c1, c2};
        e.ledger->save_custom_etf(etf, e.ctx->now_iso());

        auto make_etf_comp = [&](const std::string& id, const std::string& sym, std::int64_t qty, const char* ref_px,
                                 const std::string& created_iso) {
            storage::QueuedCompensationOrder c;
            c.id = id;
            c.source = storage::CompSource::CustomEtf;
            c.bot_id = etf.id;
            c.etf_basket_id = "bsk-sh4";
            c.symbol = sym;
            c.action = Action::Buy;
            c.leg_type = storage::LegType::CustomEtf;
            c.quantity = sh(qty);
            c.original_trigger_price = px(ref_px);
            c.budget_cap_usd = money("5000");
            c.max_chase_pct = ratio("5");
            c.slippage_limit_pct = ratio("0.5");
            c.tif = storage::TifType::Day;
            c.status = CompStatus::Queued;
            c.created_at = created_iso;
            c.target_et_date = "2026-12-08";
            return e.ledger->save_compensation_order(c, created_iso);
        };
        const auto leg1 = make_etf_comp("comp-bsk-sh4-1", "NVDA", 10, "100.00", "2026-12-08T14:00:01Z");
        const auto leg2 = make_etf_comp("comp-bsk-sh4-2", "AVGO", 5, "200.00", "2026-12-08T14:00:02Z");

        // Leg 1 hits Unknown -> Leg 2 MUST pause (Queued + basket_reconcile), NOT die as Failed!
        e.mock->results.push_back(m4a::result(broker::OrderOutcome::Unknown, "", "timeout", broker::BrokerErrorCode::OutcomeUnknown));
        (void)engine::etf::process_custom_etf_compensations(*e.ctx, *e.gw, true);
        CHECK(e.mock->place_calls == 1);
        CHECK(e.ledger->get_compensation_order(leg1.id)->status == CompStatus::Failed);
        const auto leg2_paused = e.ledger->get_compensation_order(leg2.id);
        REQUIRE(leg2_paused.has_value());
        CHECK(leg2_paused->status == CompStatus::Queued);
        CHECK(leg2_paused->wait_code == "basket_reconcile");

        // While Leg 1 is still Unknown, re-running process_custom_etf_compensations MUST NOT send Leg 2
        (void)engine::etf::process_custom_etf_compensations(*e.ctx, *e.gw, true);
        CHECK(e.mock->place_calls == 1);

        // Broker API confirms Leg 1 is Submitted -> sync heals Leg 1 -> Executed AND immediately wakes Leg 2!
        const auto leg1_orders = e.ledger->find_orders_by_comp_id(leg1.id);
        REQUIRE(leg1_orders.size() == 1U);
        broker::BrokerTradeStatus tr1;
        tr1.broker_order_id = "BRK-NVDA-1";
        tr1.symbol = "NVDA";
        tr1.action = Action::Buy;
        tr1.has_action = true;
        tr1.status = broker::TradeStatus::Submitted;
        tr1.order_qty = sh(10);
        tr1.limit_price = leg1_orders[0].limit_price;
        tr1.order_type = storage::OrderKind::Lmt;
        tr1.tif = storage::TifType::Day;
        tr1.order_datetime_ms = e.ctx->now_ms();
        e.mock->all_trades = {tr1};
        e.mock->statuses["BRK-NVDA-1"] = tr1;

        (void)engine::sync_broker_orders(*e.ctx);
        CHECK(e.ledger->get_compensation_order(leg1.id)->status == CompStatus::Executed);
        const auto leg2_woken = e.ledger->get_compensation_order(leg2.id);
        REQUIRE(leg2_woken.has_value());
        CHECK(leg2_woken->status == CompStatus::Queued);
        CHECK(leg2_woken->wait_code.empty());
        CHECK_FALSE(leg2_woken->next_retry_at.has_value());

        // Next cycle: Leg 2 hits transient RateLimited reject -> requeued cleanly (not permanently Failed), then succeeds!
        e.mock->results.push_back(m4a::result(broker::OrderOutcome::Rejected, "", "rate limit 429", broker::BrokerErrorCode::RateLimited));
        (void)engine::etf::process_custom_etf_compensations(*e.ctx, *e.gw, false);
        CHECK(e.mock->place_calls == 2);
        CHECK(e.ledger->get_compensation_order(leg2.id)->status == CompStatus::Queued);

        e.clock.advance_ms(300'000);  // clear RateLimited account-wide RejectBackoff & comp retry delay
        e.mock->results.push_back(m4a::result(broker::OrderOutcome::Submitted, "BRK-AVGO-2", "ok"));
        (void)engine::etf::process_custom_etf_compensations(*e.ctx, *e.gw, false);
        CHECK(e.mock->place_calls == 3);
        // A bare dispatch response cannot confirm a working order, even on the last leg.
    CHECK(e.ledger->get_compensation_order(leg2.id)->wait_code == "unknown_reconcile");
    e.mock->set_status("BRK-AVGO-2", broker::TradeStatus::Submitted, 5, 0, std::nullopt, "AVGO", Action::Buy);
    (void)engine::sync_broker_orders(*e.ctx);
    CHECK(e.ledger->get_compensation_order(leg2.id)->status == CompStatus::Executed);
    CHECK(e.mock->place_calls == 3);
    }

    TEST_CASE("SH-5: kRpcPlaceTimeoutMs > sidecar budget, spot execute_queued_spot unknown healing, and soft broker degraded probe") {
        // 5a) RPC place timeout must strictly exceed US sidecar timeout_ms (8000) + max_queue_ms (2500) = 10500 ms
        CHECK(broker::kRpcPlaceTimeoutMs >= 15'000);

        // 5b) execute_queued_spot with sent == 0 && unknown marks unknown_reconcile (never lies "Executed: 已送出 0 股")
        {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 10, 0), false);
            e.set_cash(money("50000"));
            e.mock->quotes["TSLA"] = px("300.00");
            auto c = make_spot_comp("comp-spot-unk", "TSLA", Action::Buy, 5, "300.00", e.ctx->now_iso());
            e.ledger->save_compensation_order(c, e.ctx->now_iso());
            e.mock->results.push_back(m4a::result(broker::OrderOutcome::Unknown, "", "timeout", broker::BrokerErrorCode::OutcomeUnknown));

            (void)engine::execute_queued_spot(*e.ctx, *e.gw, c.id);
            const auto after_unk = e.ledger->get_compensation_order(c.id);
            REQUIRE(after_unk.has_value());
            CHECK(after_unk->status == CompStatus::Failed);
            CHECK(after_unk->wait_code == "unknown_reconcile");

            const auto ords = e.ledger->find_orders_by_comp_id(c.id);
            REQUIRE(ords.size() == 1U);
            broker::BrokerTradeStatus tr;
            tr.broker_order_id = "BRK-TSLA-1";
            tr.symbol = "TSLA";
            tr.action = Action::Buy;
            tr.has_action = true;
            tr.status = broker::TradeStatus::Submitted;
            tr.order_qty = sh(5);
            tr.limit_price = ords[0].limit_price;
            tr.order_type = storage::OrderKind::Lmt;
            tr.tif = storage::TifType::Day;
            tr.order_datetime_ms = e.ctx->now_ms();
            e.mock->all_trades = {tr};
            e.mock->statuses["BRK-TSLA-1"] = tr;

            (void)engine::sync_broker_orders(*e.ctx);
            CHECK(e.ledger->get_compensation_order(c.id)->status == CompStatus::Executed);
        }

        // 5c) Soft-degraded broker (sdk_event transient degrade, connected_ == true) recovers via soft refresh_trades() probe
        // WITHOUT tearing down the shared session (logins[sid] stays 1)!
        {
            core::ManualClock clock(m4a::tpe("2026-12-08", 10, 0), 1'000'000);
            market::TwseCalendarRegistry cal;
            m3test::MockHttp http;
            market::QuoteBoard board;
            broker::SessionPool pool;
            feeds::MarketDataProvider md_tw(feeds::MdpOptions{core::Market::TW, 60'000, false, false}, http, clock, cal);
            auto sup = std::make_shared<broker::SidecarSupervisor>(m3test::sim_supervisor(5'000), clock);
            REQUIRE(sup->start().has_value());
            broker::ShioajiCredentials creds{"KEY-SH5", "SEC-SH5", "", "", "", true};
            broker::ShioajiTWBroker tw({sup, md_tw, board, clock, cal, pool}, creds, {});
            REQUIRE(tw.connect().connected);
            const std::string sid = tw.session_id();
            REQUIRE_FALSE(sid.empty());
            auto st0 = sup->call("fake.state", broker::FeedJson::object());
            REQUIRE(st0.has_value());
            REQUIRE((*st0)["logins"][sid] == 1);
            // Trigger soft degrade (connected_ stays true, degraded_ = true)
            REQUIRE(sup->call("fake.inject", broker::FeedJson{{"fault", "sdk_event"},
                                                              {"session_id", sid},
                                                              {"event_code", 12},
                                                              {"resp_code", 500},
                                                              {"info", "transient socket blip"}})
                        .has_value());
            REQUIRE(m3test::wait_for([&] { return tw.get_status().degraded; }));
            CHECK(tw.get_status().connected);
            CHECK_FALSE(tw.is_healthy());
            // ensure_connected() probes softly -> recovers immediately WITHOUT re-login!
            CHECK(tw.ensure_connected());
            CHECK(tw.is_healthy());
            CHECK_FALSE(tw.get_status().degraded);
            CHECK(tw.get_status().message.find("連線中斷") == std::string::npos);  // P2-3: last_error_ cleared
            auto st1 = sup->call("fake.state", broker::FeedJson::object());
            REQUIRE(st1.has_value());
            CHECK((*st1)["logins"][sid] == 1);
            sup->stop();
        }
    }

    TEST_CASE("SH-6: Chief Auditor P0-1, P1-1, P1-2, P2-1, P2-4 regressions") {
        // P0-1a: TW trimmed budget_cap_usd buy preserves planned_exec_qty across Unknown -> ZERO spurious -rem!
        {
            m4a::Env tw(BrokerType::ShioajiTwLive, m4a::tpe("2026-12-08", 10, 0), false);
            tw.set_cash(money("2000000"));
            tw.mock->quotes["2330"] = px("1000");
            auto c = make_spot_comp("comp-tw-trim", "2330", Action::Buy, 2000, "950", tw.ctx->now_iso());
            c.tif = storage::TifType::Rod;
            c.cap_mode = storage::CapMode::RefPlusPct;
            c.max_buy_limit_price.reset();
            c.max_chase_pct = ratio("20");
            c.budget_cap_usd = money("1005000");  // gap-up 950->1000 trims 2000 shares to ~1000 under budget_cap_usd!
            c.target_et_date = "2026-12-08";
            tw.ledger->save_compensation_order(c, tw.ctx->now_iso());

            tw.mock->results.push_back(m4a::result(broker::OrderOutcome::Unknown, "", "timeout", broker::BrokerErrorCode::OutcomeUnknown));
            (void)engine::process_compensation_queue(*tw.ctx, *tw.gw, true);
            const auto after_u = tw.ledger->get_compensation_order(c.id);
            REQUIRE(after_u.has_value());
            CHECK(after_u->status == CompStatus::Failed);
            REQUIRE(after_u->planned_exec_qty.has_value());
            CHECK(after_u->planned_exec_qty->count() < 2000);

            const auto ords = tw.ledger->find_orders_by_comp_id(c.id);
            REQUIRE(ords.size() == 1U);
            auto o = ords[0];
            o.broker_order_id = "TW-TRIM-1";
            o.status = OrderStatus::Submitted;
            tw.ledger->save_order(o);
            (void)engine::reconcile_unknown_comps(*tw.ctx);
            CHECK(tw.ledger->get_compensation_order(c.id)->status == CompStatus::Executed);
            CHECK_FALSE(tw.ledger->get_compensation_order("comp-tw-trim-rem").has_value());  // NO over-buy -rem!
        }

        // P0-1b & P0-1c: comp-pprot-* partial split AND operator MarkCancelled split leg NEVER spawn -rem!
        {
            m4a::Env tw(BrokerType::ShioajiTwLive, m4a::tpe("2026-12-08", 10, 0), false);
            tw.set_cash(money("2000000"));
            storage::ManualPosition mp;
            mp.symbol = "2330";
            mp.shares = sh(2000);
            mp.avg_cost = px("900");
            tw.ledger->save_manual_position(mp, tw.ctx->now_iso());

            auto cp = make_spot_comp("comp-pprot-r9-0", "2330", Action::Sell, 1500, "1000", tw.ctx->now_iso());
            cp.status = CompStatus::Failed;
            cp.wait_code = "unknown_reconcile";
            cp.planned_exec_qty = sh(1500);
            tw.ledger->save_compensation_order(cp, tw.ctx->now_iso());
            auto o0 = make_ord("ord-pp-0", "2330", Action::Sell, 1000, "1000", tw.ctx->now_iso(), OrderStatus::Filled, storage::TifType::Rod);
            o0.comp_id = cp.id;
            o0.filled_quantity = sh(1000);
            o0.fill_price = px("1000");
            auto o1 = make_ord("ord-pp-1", "2330", Action::Sell, 500, "1000", tw.ctx->now_iso(), OrderStatus::Rejected, storage::TifType::Rod);
            o1.comp_id = cp.id;
            tw.ledger->save_order(o0);
            tw.ledger->save_order(o1);

            auto cm = make_spot_comp("comp-tw-mcan-split", "2330", Action::Buy, 1500, "1000", tw.ctx->now_iso());
            cm.status = CompStatus::Failed;
            cm.wait_code = "unknown_reconcile";
            cm.planned_exec_qty = sh(1500);
            tw.ledger->save_compensation_order(cm, tw.ctx->now_iso());
            auto m0 = make_ord("ord-mc-0", "2330", Action::Buy, 1000, "1000", tw.ctx->now_iso(), OrderStatus::Submitted, storage::TifType::Rod);
            m0.comp_id = cm.id;
            auto m1 = make_ord("ord-mc-1", "2330", Action::Buy, 500, "1000", tw.ctx->now_iso(), OrderStatus::Unknown, storage::TifType::Rod);
            m1.broker_order_id.clear();
            m1.comp_id = cm.id;
            tw.ledger->save_order(m0);
            tw.ledger->save_order(m1);

            engine::ReviewRequest rr;
            rr.order_id = m1.id;
            rr.action = engine::ReviewAction::MarkCancelled;
            (void)engine::resolve_review_order(*tw.ctx, rr);

            (void)engine::reconcile_unknown_comps(*tw.ctx);
            CHECK(tw.ledger->get_compensation_order(cp.id)->status == CompStatus::Executed);
            CHECK_FALSE(tw.ledger->get_compensation_order("comp-pprot-r9-0-rem").has_value());
            CHECK(tw.ledger->get_compensation_order(cm.id)->status == CompStatus::Executed);
            CHECK_FALSE(tw.ledger->get_compensation_order("comp-tw-mcan-split-rem").has_value());
        }

        // P1-1: Late fill on parent order A marks child B1 of a Failed(unknown_reconcile) rolled comp with dup_cancel & user_cancel_requested!
        {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 11, 0), false);
            e.set_cash(money("50000"));
            auto parent = make_ord("ord-day1-a", "NVDA", Action::Buy, 10, "100", e.ctx->now_iso(), OrderStatus::Expired);
            e.ledger->save_order(parent);

            auto rolled = make_spot_comp("comp-rolled-fail", "NVDA", Action::Buy, 10, "100", e.ctx->now_iso());
            rolled.status = CompStatus::Failed;
            rolled.wait_code = "unknown_reconcile";
            rolled.rolled_order_ids = {parent.id};
            e.ledger->save_compensation_order(rolled, e.ctx->now_iso());

            auto child = make_ord("ord-day2-b1", "NVDA", Action::Buy, 10, "100", e.ctx->now_iso(), OrderStatus::Unknown);
            child.comp_id = rolled.id;
            e.ledger->save_order(child);

            // Late fill arrives on parent A
            broker::BrokerTradeStatus fill_a;
            fill_a.broker_order_id = parent.broker_order_id;
            fill_a.symbol = "NVDA";
            fill_a.action = Action::Buy;
            fill_a.has_action = true;
            fill_a.order_datetime_ms = e.clock.now_utc_ms();
            fill_a.status = broker::TradeStatus::Filled;
            fill_a.order_qty = sh(10);
            fill_a.filled_qty = sh(10);
            fill_a.avg_fill_price = px("100");
            (void)engine::process_single_order_update(*e.ctx, fill_a);

            const auto child_after = e.ledger->get_order_by_id(child.id);
            REQUIRE(child_after.has_value());
            CHECK(child_after->user_cancel_requested);
            CHECK(e.ledger->get_kv("dup_cancel:" + child.id).has_value());

            // Now broker confirms child B1 is live -> must recover straight to CancelPending (NOT Submitted!)
            broker::BrokerTradeStatus live_b;
            live_b.broker_order_id = child.broker_order_id;
            live_b.symbol = "NVDA";
            live_b.action = Action::Buy;
            live_b.has_action = true;
            live_b.order_datetime_ms = e.clock.now_utc_ms();
            live_b.status = broker::TradeStatus::Submitted;
            live_b.order_qty = sh(10);
            (void)engine::process_single_order_update(*e.ctx, live_b);
            CHECK(e.ledger->get_order_by_id(child.id)->status == OrderStatus::CancelPending);
        }

        // P1-2 & P2-4: Engine-initiated CancelPending (user_cancel_requested=false, cancel_attempts=1) on Tier-3
        // recovers from NeedsReview -> CancelPending (keeping user_cancel_requested=false & Tier-3 CancelPending)!
        {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 11, 0), false);
            const auto bot = make_t3_bot("bot-p12", "NVDA", 10, core::TierStatus::Unknown, "BRK-ord-eng-c", e.ctx->now_iso());
            e.ledger->save_bot(bot, e.ctx->now_iso());

            auto o = make_ord("ord-eng-c", "NVDA", Action::Sell, 10, "115", e.ctx->now_iso(), OrderStatus::NeedsReview);
            o.bot_id = bot.id;
            o.leg_type = storage::LegType::TpTier;
            o.leg_index = 3;
            o.cycle_count = 1;
            o.cancel_attempts = 1;
            o.user_cancel_requested = false;
            e.ledger->save_order(o);

            e.mock->set_status(o.broker_order_id, broker::TradeStatus::Submitted, 10, 0, std::nullopt, "NVDA", Action::Sell);
            (void)engine::sync_broker_orders(*e.ctx);
            const auto o_after = e.ledger->get_order_by_id(o.id);
            REQUIRE(o_after.has_value());
            CHECK(o_after->status == OrderStatus::CancelPending);
            CHECK_FALSE(o_after->user_cancel_requested);  // engine cancel never flipped to user cancel!
            CHECK(e.mock->cancel_calls >= 1);
            CHECK(e.ledger->get_bot(bot.id)->tp_tiers[2].status == core::TierStatus::CancelPending);
        }

        // P2-1: Broker rejection text containing "狀態不明" never causes infinite re-reconcile loop!
        {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 11, 0), false);
            auto c = make_spot_comp("comp-p21-loop", "NVDA", Action::Buy, 5, "100", e.ctx->now_iso());
            c.status = CompStatus::Failed;
            c.wait_code = "unknown_reconcile";
            c.resolution_note = "開盤買進補償狀態不明";
            e.ledger->save_compensation_order(c, e.ctx->now_iso());
            auto o = make_ord("ord-p21-loop", "NVDA", Action::Buy, 5, "100", e.ctx->now_iso(), OrderStatus::Rejected);
            o.comp_id = c.id;
            o.note = "開盤買進 | 券商回報：帳戶狀態不明請洽營業員";
            e.ledger->save_order(o);

            const auto evs1 = engine::reconcile_unknown_comps(*e.ctx);
            CHECK(evs1.size() == 1U);
            const auto evs2 = engine::reconcile_unknown_comps(*e.ctx);
            CHECK(evs2.empty());  // idempotent, zero infinite re-reconcile loop!
            CHECK(e.ledger->get_compensation_order(c.id)->wait_code == "reconciled");
        }

        // P1-A: Bot SELL trim in exec_sell() persists planned_exec_qty -> ZERO spurious TW -rem SELL!
        {
            m4a::Env tw(BrokerType::ShioajiTwLive, m4a::tpe("2026-12-08", 10, 0), false);
            tw.set_cash(money("2000000"));
            tw.mock->quotes["2330"] = px("1000");
            storage::BotConfig bot;
            bot.id = "bot-p1a";
            bot.name = "2330 P1A";
            bot.symbol = "2330";
            bot.budget_usd = money("2000000");
            bot.reference_high = px("1100");
            bot.status = core::BotStatus::Holding;
            bot.cycle_count = 1;
            bot.total_shares = sh(1000);  // dropped from 2000 -> 1000 before open!
            bot.avg_cost = px("900");
            bot.total_cost_basis = money("900000");
            bot.created_at = tw.ctx->now_iso();
            bot.updated_at = tw.ctx->now_iso();
            tw.ledger->save_bot(bot, tw.ctx->now_iso());

            auto cs = make_spot_comp("comp-p1a-sell", "2330", Action::Sell, 2000, "1000", tw.ctx->now_iso());
            cs.source = storage::CompSource::Bot;
            cs.bot_id = bot.id;
            cs.bot_name = bot.name;
            cs.leg_type = storage::LegType::ManualBot;
            cs.leg_index = 0;
            cs.cycle_count = 1;
            cs.tif = storage::TifType::Rod;
            cs.target_et_date = "2026-12-08";
            tw.ledger->save_compensation_order(cs, tw.ctx->now_iso());

            tw.mock->results.push_back(m4a::result(broker::OrderOutcome::Unknown, "", "timeout", broker::BrokerErrorCode::OutcomeUnknown));
            (void)engine::process_compensation_queue(*tw.ctx, *tw.gw, true);
            const auto after_u = tw.ledger->get_compensation_order(cs.id);
            REQUIRE(after_u.has_value());
            CHECK(after_u->status == CompStatus::Failed);
            REQUIRE(after_u->planned_exec_qty.has_value());
            CHECK(*after_u->planned_exec_qty == sh(1000));

            const auto ords = tw.ledger->find_orders_by_comp_id(cs.id);
            REQUIRE(ords.size() == 1U);
            auto o = ords[0];
            o.broker_order_id = "TW-P1A-1";
            o.status = OrderStatus::Submitted;
            tw.ledger->save_order(o);
            (void)engine::reconcile_unknown_comps(*tw.ctx);
            CHECK(tw.ledger->get_compensation_order(cs.id)->status == CompStatus::Executed);
            CHECK_FALSE(tw.ledger->get_compensation_order("comp-p1a-sell-rem").has_value());
        }

        // P1-B: Partial fill (delta > 0) on NeedsReview order preserves CancelPending + restores bot leg from Unknown!
        {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-08", 11, 0), false);
            e.set_cash(money("50000"));
            const auto bot = make_t3_bot("bot-p1b", "NVDA", 10, core::TierStatus::Unknown, "BRK-ord-p1b", e.ctx->now_iso());
            e.ledger->save_bot(bot, e.ctx->now_iso());

            auto o = make_ord("ord-p1b", "NVDA", Action::Sell, 10, "115", e.ctx->now_iso(), OrderStatus::NeedsReview);
            o.bot_id = bot.id;
            o.leg_type = storage::LegType::TpTier;
            o.leg_index = 3;
            o.cycle_count = 1;
            o.cancel_attempts = 1;
            o.user_cancel_requested = false;
            e.ledger->save_order(o);

            e.mock->set_status(o.broker_order_id, broker::TradeStatus::PartiallyFilled, 10, 4, px("116"), "NVDA", Action::Sell);
            (void)engine::sync_broker_orders(*e.ctx);
            const auto o_after = e.ledger->get_order_by_id(o.id);
            REQUIRE(o_after.has_value());
            CHECK(o_after->filled_quantity == sh(4));
            CHECK(o_after->status == OrderStatus::CancelPending);
            CHECK_FALSE(o_after->user_cancel_requested);
            CHECK(e.mock->cancel_calls >= 1);
            CHECK(e.ledger->get_bot(bot.id)->tp_tiers[2].status == core::TierStatus::CancelPending);
        }
    }
}
