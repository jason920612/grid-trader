#pragma once
#include "engine/engine_context.hpp"

namespace gt::engine {

// Counts refer to the immediate portion only. The deferred order is a separate reservation.
Json execution_receipt(EngineContext* ctx, const std::vector<storage::OrderRecord>& rows, Shares requested,
                       const Json& blocked, bool force_summary);
void include_deferred(Json& receipt, const Json& scheduled);
// Timeout callers have only the thread-safe ledger. Never call through to the account actor from here.
std::optional<Json> saved_spot_receipt(storage::LedgerDb& db, const std::string& key, Shares requested,
                                       EngineContext* ctx = nullptr);

}  // namespace gt::engine
