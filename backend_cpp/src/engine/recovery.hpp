// GridTrader route C - M4-A startup crash recovery (strategy_engine.py __init__ kill-marker restore +
// recover_on_startup, hardened for the C++ gateway's PendingSubmit pre-write).
//
//   1. a kill-latch marker left by the previous process re-engages the kill switch FIRST;
//   2. deferred unsent rollbacks are retried;
//   3. every PendingSubmit row (the process died between the durable pre-write and the broker's answer: the order
//      MAY have reached the exchange) is reconciled against the broker's full trade list BEFORE any new order may
//      be submitted - a unique match binds the broker id and settles it;
//   4. a PendingSubmit row that is still unresolved becomes Unknown (reservation + leg stay locked, alert pushed):
//      it is never deleted and never re-sent; the operator resolves it (review_resolution.hpp);
//   5. a full order sync runs, then the gateway is opened (EngineContext::set_recovery_complete).
#pragma once

#include "engine/engine_context.hpp"

#include <vector>

namespace gt::engine {

struct RecoveryReport {
    bool kill_marker_restored{false};
    std::int64_t pending_found{0};
    std::int64_t pending_bound{0};
    std::int64_t pending_to_unknown{0};
    std::vector<EngineEvent> events;
};

RecoveryReport run_startup_recovery(EngineContext& ctx);

}  // namespace gt::engine
