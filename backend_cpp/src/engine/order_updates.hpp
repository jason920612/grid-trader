// GridTrader route C - M4-A broker order status reconciliation (strategy_engine.py _process_single_order_update /
// _handle_broker_order_callback): one broker report (push callback, sync_open_orders poll, list_all_trades match or
// an operator's manual fill) -> ledger state through core::can_transition.
//
//   * idempotent: the fill delta is the CUMULATIVE filled_qty minus what is booked, and order_fills
//     UNIQUE(order_id, cum_filled_qty) turns a replayed report into a no-op (no double booking, no second fee);
//   * a fill is ALWAYS settled, even on an order the ledger already closed (P0-3 late-fill recovery);
//   * a booked tentative price is corrected once the confirmed average arrives (tentative_price.hpp);
//   * a TERMINAL report with a fractional (non-integer) cumulative fill goes to needs_review (whole-share ledger);
//   * cancelled / rejected -> terminal + leg unlocked (+ bot rejection back-off for an asynchronous reject);
//   * Shioaji `Inactive` (unknown + inactive_pending) keeps everything reserved and locked;
//   * any other `unknown` report -> needs_review (fail closed) with an alert.
// The fill settlement (fill row + order + owner + pools + ledger) is ONE LedgerDb::atomic() transaction; events are
// emitted only after it committed.
#pragma once

#include "broker/broker_types.hpp"
#include "engine/engine_context.hpp"

#include <optional>

namespace gt::engine {

struct CaptureDeltas {  // per-order settlement deltas measured INSIDE the fill transaction (manual-fill snapshots)
    Money broker_cash;
    Money skimmed_pool;
    Money manual_realized_pnl;
    // M4-C2 (reverse_manual_fill): the owner's state right after the fill, taken inside the same transaction (Python
    // capture_deltas post_etf_json / post_bot_json / post_manual_pos_json); exactly one is set, JSON null = row absent.
    std::optional<Json> post_etf_json;
    std::optional<Json> post_bot_json;
    std::optional<Json> post_manual_pos_json;
};

std::optional<EngineEvent> process_single_order_update(EngineContext& ctx, const broker::BrokerTradeStatus& upd,
                                                       std::optional<Money> manual_fee_override = std::nullopt,
                                                       CaptureDeltas* capture = nullptr);
// Broker push callback: never throws (errors are logged), pushes the resulting event.
void handle_broker_order_callback(EngineContext& ctx, const broker::BrokerTradeStatus& upd);

}  // namespace gt::engine
