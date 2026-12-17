#pragma once

#include "engine/engine_context.hpp"

#include <functional>
#include <map>
#include <vector>

namespace gt::engine {

// Construct every mutation from verified values in a single read snapshot. Execute only
// after all owners, fills, cashflows, allocations and related orders have passed validation.
using ReversalPlan = std::vector<std::function<void()>>;
void capture_reversal_principal(const storage::OrderRecord& order, Json& snap, Money correction);
std::int64_t reversal_version(const Json& snap);
bool allowed_v3_pre_kv_key(const std::string& k, const storage::OrderRecord& o);
std::map<std::string, Money> reversal_fill_gross(const std::vector<storage::OrderFill>& rows,
                                                 Shares pre_filled, const Json& snap);
void check_reversal_allocations(const storage::OrderRecord& order, const Json& kv, const Json& fills, Shares before);

struct ReversalDeltas {
    std::int64_t qty{0};
    std::int64_t excess_qty{0};
    Money excess_gross, excess_fee;
    Money gross, fee, realized, skimmed, broker_cash, skimmed_pool, manual_pnl;
    Px manual_fp;
    std::string suffix;
    std::string now;
};

void check_fill_attribution(const storage::OrderRecord& order, const Json& snap,
                            const std::vector<storage::OrderFill>& fills, const ReversalDeltas& d);

// Validate before any restoration writes. v3 bookkeeping uses exact, already rounded ledger amounts.
ReversalDeltas read_reversal_deltas(const storage::OrderRecord& order, const Json& snap, bool strict);

}  // namespace gt::engine
