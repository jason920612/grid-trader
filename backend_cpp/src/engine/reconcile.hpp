// GridTrader route C - M4-A position & cash reconciliation (strategy_engine.py reconcile_positions).
//
// Local shares (bots, custom ETF bot constituents, manual positions, custom ETF constituents) are compared with the
// broker positions EXACTLY (whole + fractional shares, fixed point; any drift > 1e-6 share is a mismatch, fractional
// remainders reported); the broker's yd_quantity (T+1 sellable) is reported alongside, never treated as 0 when
// unknown.  The cash half is cash_sync.hpp.  needs_review orders always make the account `mismatch`.
// The report shape matches Python's _last_reconciliation dict; an account_mismatch event is emitted on drift.
#pragma once

#include "engine/engine_context.hpp"

namespace gt::engine {

Json invalidate_reconciliation(EngineContext& ctx, const std::string& message);
Json reconcile_positions(EngineContext& ctx);

}  // namespace gt::engine
