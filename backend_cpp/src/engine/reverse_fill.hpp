// GridTrader route C - M4-C2 manual-fill reversal (strategy_engine.py reverse_manual_fill, P1-1 / P1-2 / P1-3 / P2-1 /
// P2-2): undoes an operator's mistaken `mark_filled` from the v3 snapshot review_resolution.cpp stores.
//
//   refused   not a manual fill / already reversed / no or incomplete snapshot; the order moved after the manual fill
//             (later broker fills or price corrections: |delta| >= 0.02); the owner moved (bot: later orders, cycle,
//             shares, cost, PnL, skim, fees, grid config, leg states; ETF constituent: later orders or holdings;
//             manual position: shares / cost / PnL) - never a fragile incremental fallback.
//   restores  ONLY the per-order isolated deltas captured inside the original fill transaction: broker cash and the
//             skim pool (a skim already withdrawn is taken from broker cash: broker + skim stays conserved), the
//             bot's dynamic position / cycle / leg state (user config edits are kept; dead staged ids sanitized, the
//             reversed order's own leg -> unknown), the ETF constituent / manual position snapshot, compensating
//             negative cashflow / manual realized-PnL rows on a SELL, the order's fill rows above the pre-fill
//             quantity and its cumulative fields; the order goes back to needs_review.
// Everything happens in ONE LedgerDb::atomic transaction; `order_resolved` is emitted after commit.
#pragma once

#include "engine/engine_context.hpp"

#include <string>

namespace gt::engine {

// strategy_engine.reverse_manual_fill (strategy_engine.py 7834-8259); ValueError -> EngineError.  Atomic (one
// LedgerDb::atomic transaction), emits / returns what Python returns ({"ok": true, "order": ...} etc.).
Json reverse_manual_fill(EngineContext& ctx, const std::string& order_id, const std::string& note, const Json& expected_revision);

}  // namespace gt::engine
