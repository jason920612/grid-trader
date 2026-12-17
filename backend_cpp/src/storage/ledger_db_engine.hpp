#pragma once

#include "storage/ledger_db.hpp"
#include "storage/codec_comp.hpp"

namespace gt::storage {

// Preview and cancellation must agree on which failed parents can still resume.
bool cancellable_etf_remainder(LedgerDb& db, const QueuedCompensationOrder& parent);
bool comp_lineage_cancelled(LedgerDb& db, const QueuedCompensationOrder& item);
void retire_etf_remainder(LedgerDb& db, const QueuedCompensationOrder& item, const std::string& now);
// Both receipts are prepared outside the transaction. An absent leg is JSON null.
void defer_t1_sale(LedgerDb& db, const OrderRecord& order, const std::string& key,
                   const codec::Json& receipt, const std::string& now, const codec::Json& today = nullptr);
void finish_today_leg(LedgerDb& db, const std::string& accepted_id, const std::string& now,
                      const OrderRecord* uncertain_leg = nullptr, const codec::Json& remaining_receipt = nullptr);
// Called within the order update transaction. The caller has deducted existing sell reservations.
void resolve_t1_sale(LedgerDb& db, const OrderRecord& order, Shares available, const std::string& now,
                     bool session_expired = false);
// R30-S2-P1-01: identifies legacy pre-R31 independent split child comps (|today_rem / |today / |t1, day 0)
// whose rolled_order_ids mistakenly linked the accepted sibling leg rather than an expired rolled parent.
bool is_legacy_independent_split_link(const QueuedCompensationOrder& c, const OrderRecord& orig);

}  // namespace gt::storage
