// GridTrader route C - M4-A OrderGateway: THE single mandatory chokepoint for every broker order submission
// (strategy_engine.py _submit_order + the pre-write / result handling every _execute_* caller repeats).
//
//   0. startup recovery must have reconciled every PendingSubmit row             -> Blocked(RecoveryPending)
//   1. kill latch (lock-free) + persisted DB kill switch (fail closed)          -> Blocked(KillSwitch)
//   2. reject back-off of (symbol, side) + order guards (session, TW auction /    -> Blocked(...)
//      pre-open / odd lot / tick / band, broker == ledger, broker health)
//   3. BUY: anti-default cash gate (min(local, broker avail, broker total) - reservations - unsettled payables);
//      SELL: free shares (reservations, TW T+0 / T+1).  The cash gate NEVER sees a SELL.
//   4. SYNCHRONOUS pre-write of the OrderRecord as PendingSubmit (+ the leg lock) inside LedgerDb::atomic(): the
//      row is durable BEFORE broker->place_order runs, so a crash can never lose the knowledge that an order may
//      have been sent (startup recovery reconciles it); the kill latch is re-checked after this I/O.
//   5. broker->place_order():
//        definite refusal (OrderOutcome::Rejected)     -> Rejected atomically, reservation released (terminal
//                                                          status + leg revert), reject back-off + bot rejection
//        outcome unknown (Unknown / no broker id / a     -> Unknown, reservation KEPT locked, order_unknown alert;
//          throwing adapter)                                NEVER retried blindly
//        accepted                                        -> Submitted with the broker id, leg -> submitted
//        synchronous fill (paper)                        -> fill recorded + settled in the same transaction
// A definitely-unsent block after the pre-write deletes the PendingSubmit row again (deferred + retried when SQLite
// is momentarily locked: _rollback_unsent_order / _flush_unsent_rollbacks).
#pragma once

#include "broker/broker_types.hpp"
#include "engine/cash_gate.hpp"
#include "engine/engine_context.hpp"
#include "engine/reservations.hpp"

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace gt::engine {

struct SubmitIntent {
    storage::OrderRecord draft;  // fully described order; id / timestamps / session dates filled in when empty
    OrderOrigin origin{OrderOrigin::Spot};
    ReservationExclusions ex;     // cash gate exclusions (the order itself is always excluded)
    std::string exclude_comp_id;  // share reservation exclusion (the comp row being executed)
    bool lock_leg{true};          // bot tranche / tier: lock the leg in the pre-write transaction
    bool bypass_session{false};   // caller already proved the session (queued reservation flush)
    // M5-Fix P1-A: a user action with an engine-leg origin (the manual one-tap BUY locking a waiting tranche is
    // BotTranche for the reject back-off): the cash gate treats it as user-initiated for its forced-refresh throttle.
    bool user_action{false};
    // Local ledger writes only, in the PendingSubmit transaction.
    std::function<void(const storage::OrderRecord&)> persist_pending{};
};

enum class SubmitKind : std::uint8_t { Blocked, Rejected, Unknown, Submitted, Filled, Cancelled };
std::string_view to_string(SubmitKind k) noexcept;

struct SubmitOutcome {
    SubmitKind kind{SubmitKind::Blocked};
    storage::OrderRecord order;
    std::optional<BlockCode> block_code;
    std::string message;
    std::optional<core::RejectCategory> reject_category;
    std::vector<EngineEvent> events;  // already emitted (and notified where Python pushes)
};

class OrderGateway {
public:
    explicit OrderGateway(EngineContext& ctx) : ctx_(ctx) {}
    SubmitOutcome submit(SubmitIntent intent);

private:
    SubmitOutcome blocked(SubmitIntent& in, BlockCode code, std::string message);
    // Post-broker bookkeeping (order_gateway_result.cpp): Rejected / Unknown / Submitted / synchronous Filled.
    SubmitOutcome finish(SubmitIntent& in, const broker::BrokerOrderResult& res, const CashGateResult& gate,
                         const FeeQuote& est);
    bool should_push_rejection(const std::string& owner, core::Action side, core::RejectCategory cat);
    EngineContext& ctx_;
    std::map<std::string, std::int64_t> reject_notify_last_;  // owner:side:category -> mono ms
};

// _rollback_unsent_order: delete a definitely-unsent PendingSubmit row and unlock its leg (sibling aware).  On a DB
// error the rollback is queued and retried by flush_unsent_rollbacks() (every sync tick).
bool rollback_unsent_order(EngineContext& ctx, const storage::OrderRecord& order);
std::int64_t flush_unsent_rollbacks(EngineContext& ctx);

// _tw_mkt_buy_reserve_price: today's contract limit-up (snapped down); 0 when unknown -> callers fail closed.
Px tw_mkt_buy_reserve_price(EngineContext& ctx, const std::string& symbol);
// _queued_mkt_buy_reserve_price (TW only): an off-hours MKT BUY executes at the open bounded by its own gap-chase guard,
// so it reserves ref x (1 + max chase %) x (1 + 0.3 % slippage) snapped UP on the tick ladder; 0 when ref <= 0.
Px queued_mkt_buy_reserve_price(EngineContext& ctx, const std::string& symbol, Px ref, const storage::AppSettings& s);

}  // namespace gt::engine
