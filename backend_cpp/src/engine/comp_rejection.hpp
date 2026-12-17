#pragma once
#include "engine/engine_context.hpp"

namespace gt::engine {

bool rejected_remainder(const storage::OrderRecord& o);
std::string rejection_wait_code(core::RejectCategory category);
bool retry_owner_active(EngineContext& ctx, const storage::QueuedCompensationOrder& item, bool split);
void stop_rejected_basket_leg(EngineContext& ctx, const storage::QueuedCompensationOrder& item);

// Called inside the transaction that commits a broker-confirmed zero-fill rejection.
// The original Executed row remains a record of dispatch. Only the rejected child can be retried.
std::optional<EngineEvent> reconcile_executed_rejection(EngineContext& ctx, const storage::OrderRecord& o);

}  // namespace gt::engine
