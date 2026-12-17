// GridTrader route C - M4-B compensation finalization (strategy_engine.py _finalize_executed_comp_with_shortfall /
// _finalize_comp_with_existing_order / _restore_or_finalize_comp_item / _requeue_comp_waiting /
// _requeue_comp_pre_submit / _notify_comp_waiting_throttled / _requeue_after_broker_reject /
// _recover_stuck_processing_compensations / _emit_compensation_failed / evaluate_resting_compensation_orders).
//
//   executed   the row -> executed AND (TW split partially sent only) at most ONE deterministic remainder row
//              `{id}-rem` are written in ONE LedgerDb::atomic() transaction; alerts are emitted only after commit.
//   existing   a row whose orders already exist is NEVER re-sent: an unclear linked order (pending_submit / unknown /
//              needs_review) fails it for the operator; broker-reached orders (incl. cancelled) finalize it (with a
//              shortfall remainder); only rejected ones fail it.
//   restore    a row is put back to `queued` ONLY when zero orders exist for it (else finalized: no duplicate send).
//   waiting    a pre-submit block (quote not ready, band, same-day lock, broker reconnecting, disposition reserve
//              failed ...) never kills the intent: re-queued with a retry time, notified once then every 30 minutes.
//   rejected   allow at most three retries for transient refusals. Permanent refusals stop the remaining
//              split. If every child was rejected, detach the rows and requeue the same item atomically.
//   recovery   a `processing` row left by an interrupted run is repaired (finalized or re-queued) - never re-sent.
#pragma once

#include "engine/engine_context.hpp"

#include <optional>
#include <set>
#include <string>
#include <vector>

namespace gt::engine {

enum class RestoreOutcome : std::uint8_t { Restored, Finalized, FinalizedUnknown, Error };

// Re-read the row and its cancellation lineage together. A retired intent cannot be claimed or requeued.
bool claim_active_compensation(EngineContext& ctx, const std::string& id);
bool check_processing_compensation(EngineContext& ctx, const std::string& id);

std::vector<storage::OrderRecord> orders_for_comp(EngineContext& ctx, const std::string& comp_id);
// The first order linked to the row that is not a deferred unsent rollback.
std::optional<storage::OrderRecord> find_existing_comp_order(EngineContext& ctx, const std::string& comp_id);

EngineEvent emit_compensation_failed(EngineContext& ctx, const storage::QueuedCompensationOrder& item);
std::optional<EngineEvent> finalize_executed_with_shortfall(EngineContext& ctx, storage::QueuedCompensationOrder& item, Shares planned,
                                                            Shares sent, const std::string& base_desc, bool is_unknown,
                                                            const std::string& label_prefix = {}, bool clear_cash_deferred = false);
// Returns true when a linked order is unclear (the row failed for the operator).
bool finalize_with_existing_order(EngineContext& ctx, storage::QueuedCompensationOrder& item, const storage::OrderRecord& existing);
RestoreOutcome restore_or_finalize(EngineContext& ctx, storage::QueuedCompensationOrder& item, const std::string& restore_note);
RestoreOutcome requeue_waiting(EngineContext& ctx, storage::QueuedCompensationOrder& item, const std::string& note, std::int64_t delay_sec,
                               const std::optional<std::string>& wait_code = std::nullopt);
std::optional<EngineEvent> notify_waiting_throttled(EngineContext& ctx, const storage::QueuedCompensationOrder& item, const std::string& why);
[[nodiscard]] inline bool is_protective_t3(const storage::QueuedCompensationOrder& item) noexcept {
    return item.source == storage::CompSource::Bot && item.action == core::Action::Sell &&
           (item.is_trailing_stop || (item.leg_type == storage::LegType::TpTier && item.leg_index == 3));
}
std::optional<std::int64_t> rejection_retry_delay(const storage::QueuedCompensationOrder& item,
                                                   core::RejectCategory category, bool protective = false);
bool rejection_cooling_down(EngineContext& ctx, const storage::QueuedCompensationOrder& item);
bool requeue_after_broker_reject(EngineContext& ctx, storage::QueuedCompensationOrder& item, const std::string& message, core::Action side,
                                 core::RejectCategory category, bool allow_counting_retry = false);
std::vector<EngineEvent> recover_stuck_processing(EngineContext& ctx, bool* out_had_errors = nullptr);
std::vector<EngineEvent> migrate_legacy_resting(EngineContext& ctx);
// Proactively align unknown-outcome Failed compensation rows once broker API confirms every linked order's fate.
std::vector<EngineEvent> reconcile_unknown_comps(EngineContext& ctx);

}  // namespace gt::engine
