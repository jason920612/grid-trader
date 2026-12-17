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

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

namespace gt::engine {

// R7-02: exact ledger / manual-PnL / sibling-sell-order mutations written during buy/sell price correction,
// captured directly inside the fill transaction so reverse_manual_fill() restores 100% of them atomically!
struct CorrectionCapture {
    std::vector<storage::CashflowEntry> cashflows;
    Money manual_realized_pnl_delta;
    Money held_gross_delta{};
    Json restated_sales = Json::array();
    // Defer quota changes until the origin has a complete, independently reversible snapshot.
    bool defer_cascade{false};
    std::map<std::string, std::vector<storage::LedgerDb::FeeSlice>> fee_history;
    std::vector<std::tuple<std::string, Money, Money, Money, Money>> affected_sell_orders;
    // (sell_order_id, pre_realized, pre_skimmed, post_realized, post_skimmed)
};

struct CaptureDeltas {  // per-order settlement deltas measured INSIDE the fill transaction (manual-fill snapshots)
    Money broker_cash;
    Money skimmed_pool;
    Money manual_realized_pnl;
    // M4-C2 (reverse_manual_fill): the owner's state right after the fill, taken inside the same transaction (Python
    // capture_deltas post_etf_json / post_bot_json / post_manual_pos_json); exactly one is set, JSON null = row absent.
    std::optional<Json> post_etf_json;
    std::optional<Json> post_bot_json;
    std::optional<Json> post_manual_pos_json;
    // R7-30: caller pre-fetches broker quote BEFORE LedgerDb::atomic() so zero external RPCs run under DB mutex!
    std::optional<Px> pre_fetched_quote_px;
    CorrectionCapture correction;
    // AG-R8-P1-4: explicit local order_id pinned by operator review resolution (avoids cross-day undated Catch-22).
    std::optional<std::string> target_order_id;
    // Only for a validated chronological slice. The complete report proves the observed quantity floor.
    std::optional<std::string> fill_created_at_override;
    std::optional<std::string> fill_deal_seq_override;
    Shares sync_report_qty{};
    bool terminal_confirmed{false};  // the complete report behind this slice proves a terminal state
    bool bill_overflow_fee{false};   // undated fills crossing the monthly quota (apply_sync_batch)
    // H23 + R7-33: when true, caller wraps process_single_order_update inside an outer LedgerDb::atomic() and invokes
    // ALL `post_commit` callbacks strictly AFTER outer commit (zero pre-commit WS/Telegram/cancel side effects!).
    bool defer_side_effects{false};
    std::vector<std::function<void()>> post_commit;
};

std::optional<EngineEvent> quarantine_identity_conflict(EngineContext& ctx, storage::OrderRecord& order,
                                                       const broker::BrokerTradeStatus& upd, const std::string& now,
                                                       bool has_id_conflict_kv, CaptureDeltas* capture);

std::optional<EngineEvent> quarantine_to_review(EngineContext& ctx, storage::OrderRecord& order, const std::string& now,
                                                const std::string& note_reason, const std::string& ev_reason,
                                                const std::string& kv_key, const std::string& kv_val,
                                                CaptureDeltas* capture);

std::optional<EngineEvent> process_single_order_update(EngineContext& ctx, const broker::BrokerTradeStatus& upd,
                                                       std::optional<Money> manual_fee_override = std::nullopt,
                                                       CaptureDeltas* capture = nullptr);
// Broker push callback: never throws (errors are logged), pushes the resulting event.
void reconcile_rolled_comps_on_fill(EngineContext& ctx, const storage::OrderRecord& order, Shares delta,
                                    const std::string& now, const storage::AppSettings& s,
                                    std::vector<EngineEvent>& alerts, std::vector<std::string>& cancel_child_oids);

void handle_broker_order_callback(EngineContext& ctx, const broker::BrokerTradeStatus& upd);

}  // namespace gt::engine
