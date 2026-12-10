// GridTrader route C - QueuedCompensationOrder <-> Pydantic JSON (backend/models.py), declaration order.
// Decoding applies _upgrade_legacy_comp_execution_mode ("semi_auto" -> "full_auto").  Legacy "resting_limit" rows
// decode verbatim (Pydantic keeps them); their migration to "queued" is an explicit ledger operation
// (LedgerDb::migrate_legacy_resting_compensations), exactly like strategy_engine.evaluate_resting_compensation_orders.
#pragma once

#include "storage/codec_common.hpp"
#include "storage/domain_models.hpp"

#include <string>
#include <string_view>

namespace gt::storage::codec {

QueuedCompensationOrder decode_comp(const Json& j);
Json encode_comp(const QueuedCompensationOrder& c);
QueuedCompensationOrder comp_from_text(std::string_view text);
std::string comp_to_text(const QueuedCompensationOrder& c);

}  // namespace gt::storage::codec
