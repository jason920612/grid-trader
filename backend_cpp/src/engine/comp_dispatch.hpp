#pragma once

#include "engine/comp_rejection.hpp"

namespace gt::engine {

inline bool working_at_broker(const storage::OrderRecord& o) {
    return !o.broker_order_id.empty() &&
           (o.status == core::OrderStatus::Submitted || o.status == core::OrderStatus::PartiallyFilled);
}

// A partially filled cancellation consumed the full dispatch. Only a rejected
// remainder is eligible for another submission.
inline Shares dispatched_quantity(const storage::OrderRecord& o) {
    if (working_at_broker(o)) return o.quantity;
    if (!o.broker_order_id.empty() && (o.status == core::OrderStatus::Cancelled || o.status == core::OrderStatus::Expired) &&
        !o.reject_category) return o.quantity;
    return o.filled_quantity;
}

}  // namespace gt::engine
