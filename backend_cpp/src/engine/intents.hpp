// GridTrader route C - M4-B P1 order intents (exact port of backend/engine/p1_intents.py manual intents A1 / A9 / A11
// + p0_guards._roll_closure_cancelled_order / _reservation_target_closed).
//
// First principles (never violated here):
//   1. an intent never dies by itself: only a complete fill, a cancel from GridTrader or - for a MANUAL order - the
//      30-real-trading-day limit ends it.  Gaps, price bands, closures, the close, a temporary cash shortfall and the
//      same-day sell lock only make it wait;
//   2. price is the floor, time can wait: the rolled intent keeps the user's limit (BUY cap / SELL floor);
//   3. `user_cancel_requested` ENDS the intent: an order the user cancelled in GridTrader is never rolled, re-queued
//      or re-sent - not at the close, not after a closure, not by a compensation retry.
//
//   real trading day   TW: TWSE calendar minus observed closures (typhoon); US: NYSE.
//   roll at the close  a manual ROD / DAY limit (spot / manual_bot) still unfilled at the close rolls to the next real
//                      trading day as queued intent `{intent_id}-d{N}` (N = intent days used).  The whole-lot and the
//                      odd-lot leg of ONE intent share that row: the second leg's remainder is ADDED to it (once per
//                      order, `rolled_order_ids` dedup); a leg whose `-dN` row already left the queue rolls into
//                      `{intent_id}-d{N}-{order id}`.  Day 30 expires the intent (manual_intent_expired, no new order).
//   roll the queue     a queued reservation whose target date passed is moved to the next real trading day (counting
//                      the real trading days that passed against the 30-day budget of a manual intent).
//   closure re-queue   a manual limit the engine cancelled for an observed closure re-queues its unfilled remainder as
//                      `{intent_id}-c{YYYYMMDD}-{order id}` without consuming an intent day (a closure is not a
//                      trading day); target = the next real trading day, or the same day when the closure was reverted
//                      before the close.
#pragma once

#include "core/civil_time.hpp"
#include "engine/engine_context.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gt::engine {

// The lifecycle state of a manual intent as the UI / API reports it (derived from the comp row + its linked orders).
enum class IntentState : std::uint8_t { Pending, Active, PartiallyFilled, Filled, Cancelled, Expired, NeedsReview };
std::string_view to_string(IntentState s) noexcept;

struct IntentView {
    std::string intent_id;
    std::string symbol;
    core::Action action{core::Action::Buy};
    IntentState state{IntentState::Pending};
    std::int64_t days_used{0};
    std::int64_t max_days{0};
    std::optional<std::string> target_date;
    Shares requested;   // the open remainder of the latest row (+ the working orders)
    Shares filled;      // filled through every linked order
    bool user_cancel_requested{false};
    std::vector<std::string> comp_ids;
    std::vector<std::string> order_ids;
    [[nodiscard]] Json to_json() const;
};

bool is_real_trading_day(EngineContext& ctx, const core::CivilDate& d);
core::CivilDate next_real_trading_date(EngineContext& ctx, const core::CivilDate& after);
// Real trading days d with start <= d < end_exclusive (ISO dates; 0 when unparsable).
std::int64_t count_trading_days(EngineContext& ctx, const std::string& start_iso, const std::string& end_iso_exclusive);

// _roll_comp_forward: a queued reservation whose target date passed moves to the next real trading day; a manual
// intent that used its 30 real trading days expires (returns the manual_intent_expired event).
std::optional<EngineEvent> roll_comp_forward(EngineContext& ctx, storage::QueuedCompensationOrder& item,
                                             const market::MarketSessionInfo& session);
EngineEvent expire_manual_intent(EngineContext& ctx, storage::QueuedCompensationOrder& item, bool emit_now = true);
// _on_order_session_expired: called by the close-out for every DAY / ROD order expired at the close.
std::optional<EngineEvent> on_order_session_expired(EngineContext& ctx, storage::OrderRecord& order, bool emit_now = true);
// p0_guards._roll_closure_cancelled_order
std::optional<EngineEvent> roll_closure_cancelled_order(EngineContext& ctx, storage::OrderRecord& order);
// p0_guards._reservation_target_closed: the reservation's target date is an observed TW closure.
bool reservation_target_closed(EngineContext& ctx, const std::optional<std::string>& target);

// Rollover pass over every queued non-ETF reservation (process_compensation_queue step 1); returns pushed events.
std::vector<EngineEvent> roll_queued_intents(EngineContext& ctx, const market::MarketSessionInfo& session);
// Linked-order sync: every closed manual order (expired / cancelled with a closure) whose intent was not rolled yet.
std::vector<EngineEvent> sync_intent_orders(EngineContext& ctx);

// M5-Fix P1-C: "processed after the close" is no proof of a natural expiry - GridTrader may have been offline while the
// user cancelled in the broker app.  Each working intent-linked order therefore carries an engine-private "last seen
// working" stamp (ISO UTC) in the ledger kv_store under kIntentSeenWorkingPrefix + order id (the OrderRecord JSON
// stays identical to Python's; Python never reads these keys): written at submission and by every periodic sync the
// broker still lists it as submitted / partially filled, swept once the order is terminal or gone.  A broker-reported
// cancel on such an order rolls the intent only when (a) the broker's own status time or (b) that stamp is at most
// 60 s before the order's session close (or later); otherwise the intent ends with an alert.
inline constexpr std::string_view kIntentSeenWorkingPrefix = "intent_seen_working:";
inline constexpr std::int64_t kIntentAliveAtCloseMs = 60'000;
// The orders the close-of-day roll could re-queue (spot / manual_bot LMT ROD / DAY not cancelled in GridTrader) on a
// broker account (a paper order is expired by the in-process paper broker itself, never cancelled in a broker app).
bool intent_seen_tracked(EngineContext& ctx, const storage::OrderRecord& o);
// One kv upsert stamped now.  Bookkeeping only: a failure is logged, never thrown.
void stamp_intent_seen_working(EngineContext& ctx, const storage::OrderRecord& o);
// Rule (a) broker_status_time: the broker's own status / cancel time, ISO with an offset (naive / unparsable = absent);
// rule (b) the stamp.  Either at or after (session close - 60 s) -> true.  An unreadable stamp is no proof (false).
bool intent_alive_at_close(EngineContext& ctx, const storage::OrderRecord& o,
                           const std::optional<std::string>& broker_status_time);
// Drops every stamp whose order is terminal, missing or no longer tracked (sync path; never throws).
void sweep_intent_seen_working(EngineContext& ctx);
// Every manual intent (spot / manual_bot comps grouped by intent_id) with its derived lifecycle state.
std::vector<IntentView> list_intents(EngineContext& ctx);

}  // namespace gt::engine
