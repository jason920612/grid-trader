#pragma once

#include "broker/broker_types.hpp"
#include "broker/cancel_eligibility.hpp"
#include "engine/engine_context.hpp"
#include "market/status_map.hpp"

namespace gt::engine {

enum class FillWrite { Inserted, Duplicate, Failed };
[[nodiscard]] FillWrite record_execution(EngineContext& ctx, storage::OrderFill fill, const storage::OrderRecord* order = nullptr);
bool outstanding_evidence(EngineContext& ctx, const storage::OrderRecord& o);
bool divergent_booked_average(const storage::OrderRecord& o, const broker::BrokerTradeStatus& u);
bool conflicting_booked_price(const storage::OrderRecord& o, const broker::BrokerTradeStatus& u);

bool record_cancel_evidence(EngineContext& ctx, storage::OrderRecord& rec, const broker::BrokerCancelOutcome& co,
                            std::vector<EngineEvent>& events);
bool complete_deal_vector(const broker::BrokerTradeStatus& u);
Ratio observed_execution_quantity(const broker::BrokerTradeStatus& u);
void mark_price_lock(EngineContext& ctx, storage::OrderRecord& o, bool price_conflict);
inline bool incomplete_deal_coverage(const broker::BrokerTradeStatus& u) {
    return u.unpriced_deals_present || !complete_deal_vector(u) ||
        (u.priced_filled_qty != core::Ratio{} && u.priced_filled_qty != core::Ratio::from_units(u.filled_qty.count())) ||
        (u.deals_qty.is_positive() && u.deals_qty != u.filled_qty) ||
        ((u.deal_min_price || u.deal_max_price || u.sdk_deal_avg) &&
         !u.deals_qty.is_positive() && u.priced_filled_qty.is_zero() && u.deals.empty());
}
inline bool plain_direct_avg(const broker::BrokerTradeStatus& u) {
    return u.avg_fill_price && u.avg_fill_price->is_positive() && !u.unpriced_deals_present &&
        !u.deal_data_anomaly && !u.deal_conflict && !u.price_conflict && !u.cancel_evidence_conflict &&
        !u.raw_avg_fill_price && !u.exact_avg_fill_price && !u.exact_filled_qty && !u.exact_cum_gross &&
        !u.exact_cum_value && u.deals_qty == Shares{} && u.deals.empty() && u.priced_filled_qty.is_zero() &&
        !u.deal_min_price && !u.deal_max_price && !u.sdk_deal_avg;
}
bool proven_fill_price(const broker::BrokerTradeStatus& u, bool require_deals = false);
void normalize_fill_price(broker::BrokerTradeStatus& u, storage::OrderRecord& o, bool trusted_local);
bool materialize_legacy_execution(EngineContext& ctx, storage::OrderRecord& order);

inline bool partial_without_fill(const broker::BrokerTradeStatus& u) {
    return (u.status == broker::TradeStatus::PartiallyFilled || u.status_detail == broker::kPartialWithoutFill ||
            market::is_partial_fill_status(u.status_detail)) &&
           !u.filled_qty.is_positive() && (!u.exact_filled_qty || !u.exact_filled_qty->is_positive());
}

inline bool is_affirmatively_working_trade(const broker::BrokerTradeStatus& u, bool force_through_price_conflict = false) {
    if (u.price_conflict) return force_through_price_conflict && broker::can_waive_cancel_price_check(u);
    return !partial_without_fill(u) && (u.status == broker::TradeStatus::Submitted || u.status == broker::TradeStatus::PartiallyFilled) &&
           !market::is_pending_submit_status(u.status_detail) && u.status_detail != broker::kPendingSubmit && u.status_detail != broker::kInactivePending &&
           !u.unproven_working && !u.unverified_cancel && !u.identity_conflict && !u.deal_conflict && !u.deal_data_anomaly &&
           !u.cancel_evidence_conflict && !u.has_fractional_fill &&
           (!u.exact_filled_qty || *u.exact_filled_qty == core::Ratio::from_units(u.filled_qty.count()));
}

}  // namespace gt::engine
