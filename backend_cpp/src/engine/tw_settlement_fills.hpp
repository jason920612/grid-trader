#pragma once

#include "core/civil_time.hpp"
#include "engine/engine_context.hpp"
#include "market/settlement.hpp"
#include "market/fees_tw.hpp"

#include <map>
#include <tuple>

namespace gt::engine {

using market::tw_settlement_commission;

struct TwSettlementFill {
    storage::LedgerDb::RecentFillRow row;
    std::optional<core::CivilDate> settlement;
    Money commission(Money gross) const {
        return tw_settlement_commission(row.order_qty.is_positive() ? row.order_qty : row.delta_qty, gross);
    }
};

// A fill row is an increment. Both the fee floor and lot minimum belong to the order.
inline auto tw_settlement_fills(EngineContext& ctx, const market::TwseCalendar& cal, std::int64_t now,
                                bool include_history = false) {
    using Key = std::tuple<std::string, std::string, std::string>;
    std::map<Key, TwSettlementFill> groups;
    const auto since = include_history ? std::string{} : core::format_iso_utc(now - 28 * core::kMsPerDay);
    for (const auto& r : ctx.db().list_recent_order_fills(since)) {
        const auto day = market::tw_equity_fill_settlement_date_for_order(r.session_date, r.created_at, cal, 0, 0);
        const Key key{r.order_id.empty() ? r.fallback_id : "order:" + r.order_id,
                      day ? core::to_iso(*day) : std::string{}, r.action};
        auto [it, first] = groups.try_emplace(key);
        auto& g = it->second;
        if (first) {
            g.settlement = day;
            g.row = r;
        } else {
            g.row.notional_usd += r.notional_usd;
            g.row.fee_usd += r.fee_usd;
            g.row.delta_qty = g.row.delta_qty + r.delta_qty;
        }
    }
    return groups;
}

}  // namespace gt::engine
