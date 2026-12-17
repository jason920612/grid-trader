// GridTrader route C - M4-A broker-confirmed cancel flow + kill-all (strategy_engine.py _request_cancel_order,
// cancel_order_by_id, _list_cancellable_orders, emergency_cancel_all_open_orders, _compute_cancel_retry_iso,
// _maybe_emit_cancel_failed_alert, _cancel_old_cycle_open_orders, _hold_bot_leg_after_user_cancel).
//
//   * CancelPending is written atomically BEFORE broker->cancel_order (funds / shares stay reserved); only a broker
//     report of `cancelled` makes it terminal - a fill racing the cancel is settled normally;
//   * a failed / timed-out / throwing cancel (outcome unknown) keeps the order CancelPending and schedules an
//     exponential retry (15 s -> 300 s cap, never gives up), alerting from the 3rd attempt (Tier 3 immediately);
//   * NeedsReview -> CancelPending is allowed (an order under review may still be live at the exchange);
//   * kill-all: in-memory latch FIRST, then the persisted flag (verified read-back, marker fallback), then every
//     staged leg withdrawn and every open / possibly-live order cancelled.  M5-Fix P2-11: one failing order never
//     stops the others, and an order whose ledger flow fails before its broker cancel (unwritable / locked SQLite, a
//     corrupt row) is still cancelled directly at the broker (reported failed: no CancelPending was recorded).
#pragma once

#include "broker/broker_types.hpp"
#include "engine/engine_context.hpp"

#include <map>
#include <optional>
#include <string>
#include <vector>

namespace gt::engine {

struct CancelResult {
    bool confirmed{false};                     // broker confirmed cancelled / expired
    bool pending{false};                       // CancelPending (or no broker id yet), reservation kept
    bool failed{false};                        // the broker refused / timed out the cancel request (retry scheduled)
    bool broker_cancel_sent{false};            // R12-16: true ONLY when transport reports cancel actually dispatched
    bool broker_cancel_outcome_unknown{false}; // R12-16: true when dispatch timed out / transport lost mid-flight
    std::vector<EngineEvent> events;
    broker::CancelDispatchState dispatch{broker::CancelDispatchState::Unsent};
    bool ledger_update_failed{false};

    void set_dispatch(broker::CancelDispatchState state) noexcept {
        dispatch = state;
        broker_cancel_sent = state == broker::CancelDispatchState::Dispatched;
        broker_cancel_outcome_unknown = state == broker::CancelDispatchState::Unknown;
    }
};

void add_cancel_dispatch(Json& result, broker::CancelDispatchState state);
std::string cancel_dispatch_message(broker::CancelDispatchState state);
std::optional<storage::OrderRecord> find_cancel_order(EngineContext& ctx, const std::string& id);

// Largest whole-share observation survives restarts and stale terminal callbacks.
Ratio cancel_fill_floor(EngineContext& ctx, const storage::OrderRecord& order);
void remember_observed_qty(EngineContext& ctx, const storage::OrderRecord& order, Ratio qty);

CancelResult request_cancel_order(EngineContext& ctx, const std::string& order_id, const std::string& reason,
                                  bool force_through_price_conflict = false);
// M5-Fix P2-11: request_cancel_order for one order of a sweep (bot pause / buy halt): an order whose cancel flow throws
// is logged and skipped (nullopt) so it never stops the cancels of the others.  (The kill sweep goes further: when the
// ledger flow fails before the broker cancel went out it still cancels straight at the broker.)
std::optional<CancelResult> try_cancel_order(EngineContext& ctx, const std::string& order_id, const std::string& reason);
// User cancel (ends the intent): throws EngineError when the order is unknown or terminal.
Json cancel_order_by_id(EngineContext& ctx, const std::string& order_id, const std::string& reason = "使用者手動撤單");
std::vector<storage::OrderRecord> list_cancellable_orders(EngineContext& ctx, const std::optional<std::string>& bot_id,
                                                          Json* unverifiable,
                                                          std::vector<storage::CorruptRow>* corrupt_out = nullptr);
Json emergency_cancel_all_open_orders(EngineContext& ctx, const std::string& reason);
// Kill switch engaged by the operator / risk monitor: latch, persist (marker fallback), withdraw + cancel everything.
Json engage_kill_switch(EngineContext& ctx, const std::string& reason);
// Explicit unlock: clears the DB flag, the latch (if no newer kill) and the marker.
void unlock_kill_switch(EngineContext& ctx, std::optional<std::uint64_t> expected_epoch = std::nullopt);

std::string compute_cancel_retry_iso(EngineContext& ctx, std::int64_t attempts);
bool cancel_cooldown_active(EngineContext& ctx, const storage::OrderRecord& o);
std::optional<EngineEvent> maybe_emit_cancel_failed_alert(EngineContext& ctx, storage::OrderRecord& rec,
                                                          const std::string& fallback);
std::vector<EngineEvent> cancel_old_cycle_open_orders(EngineContext& ctx, const std::string& bot_id, std::int64_t prev_cycle);
void remember_cycle_cancel(EngineContext& ctx, const std::string& bot_id, const std::string& order_id);
std::vector<EngineEvent> retry_cycle_cancels(EngineContext& ctx, const std::optional<std::string>& bot_id = std::nullopt);
// _hold_bot_leg_after_user_cancel: a user cancel sticks for the rest of the trading day (ordinary leg: user_hold_date;
// custom-ETF basket: only that constituent's etf_leg).  Returns the held-through trading date, if any.
std::optional<std::string> hold_bot_leg_after_user_cancel(EngineContext& ctx, const storage::OrderRecord& order);
std::optional<std::string> hold_bot_leg_after_user_cancel(EngineContext& ctx, const std::optional<std::string>& bot_id,
                                                          std::optional<storage::LegType> leg_type, std::int64_t leg_index,
                                                          std::optional<std::int64_t> cycle_count, const std::string& symbol);
// Background retry of stuck CancelPending / cancel-intended orders still working at the broker.
std::vector<EngineEvent> retry_stuck_cancels(EngineContext& ctx,
                                             const std::map<std::string, broker::BrokerTradeStatus>& updates);
std::vector<EngineEvent> retry_stuck_cancels_multi(
    EngineContext& ctx, const std::map<std::string, std::vector<broker::BrokerTradeStatus>>& updates_multi);

}  // namespace gt::engine
