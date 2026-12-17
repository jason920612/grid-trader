#pragma once

#include "engine/engine_context.hpp"

namespace gt::engine {

inline bool budget_child(const storage::QueuedCompensationOrder& c) {
    return c.id.ends_with("-rem") || c.id.ends_with("-retry");
}

bool has_comp_budget_cap(EngineContext& ctx, const storage::QueuedCompensationOrder& item);
Money remaining_comp_budget(EngineContext& ctx, const storage::QueuedCompensationOrder& item,
                            const storage::AppSettings& settings, Shares reported_sent = {});
Money reduced_comp_budget(EngineContext& ctx, const storage::QueuedCompensationOrder& item, Shares quantity,
                          const storage::AppSettings& settings);

}  // namespace gt::engine
