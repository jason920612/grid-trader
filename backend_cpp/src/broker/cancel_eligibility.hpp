#pragma once

#include "broker/broker_types.hpp"
#include "core/civil_time.hpp"
#include "market/status_map.hpp"

namespace gt::broker {

// Both callers must additionally match the unique, dated target. A price dispute can
// mask a working status as Unknown, but can never restore a terminal remainder.
inline bool can_waive_cancel_price_check(const BrokerTradeStatus& row) {
    return !row.broker_order_id.empty() && !row.symbol.empty() && row.has_action &&
           core::parse_iso_date(row.trade_date_ymd) && !is_terminal(row.status) && !row.no_open_remainder &&
           row.filled_qty >= core::Shares{} && row.order_qty > row.filled_qty &&
           !row.identity_conflict && !row.deal_conflict && !row.deal_data_anomaly &&
           !row.cancel_evidence_conflict && !row.unverified_cancel && !row.has_fractional_fill &&
           (!row.exact_filled_qty || *row.exact_filled_qty == core::Ratio::from_units(row.filled_qty.count())) &&
           !market::is_pending_submit_status(row.status_detail) && row.status_detail != kPendingSubmit &&
           row.status_detail != kInactivePending && row.status_detail != kPartialWithoutFill &&
           (row.filled_qty.is_positive() || (row.status != TradeStatus::PartiallyFilled &&
                                            !market::is_partial_fill_status(row.status_detail)));
}

}  // namespace gt::broker
