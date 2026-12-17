// GridTrader route C - M4-A operator review resolution (strategy_engine.py resolve_review_order + the C++ retry-cancel /
// adopt-broker-order actions).  Applies to unknown / needs_review / pending_submit / cancel_pending orders only.
//
//   mark_cancelled       confirmed unfilled: cancelled, leg unlocked (sibling aware), fractional ack kept, the
//                        unknown group frozen when it never had a broker id.
//   mark_filled          booked through the normal fill path (process_single_order_update, ONE transaction) with the
//                        operator's exact price / cumulative quantity / optional fee; strict sanity bounds (limit side,
//                        50 % fat-finger, fee <= max(10 % notional, 50)); a v3 manual-fill snapshot is stored for
//                        a later reversal; a broker id may be bound (never one another order already owns).
//   retry_cancel         re-sends the cancel of an order that may still be live (NeedsReview -> CancelPending).
//   adopt_broker_order   binds a broker order id to an unknown order (uniqueness enforced), then settles the broker's
//                        current status of that order.
// Idempotent per key (kind "resolve_review").
#pragma once

#include "engine/engine_context.hpp"

#include <optional>
#include <string>

namespace gt::engine {

enum class ReviewAction : std::uint8_t { MarkCancelled, MarkFilled, RetryCancel, AdoptBrokerOrder };

struct ReviewRequest {
    std::string order_id;
    ReviewAction action{ReviewAction::MarkCancelled};
    std::string note;
    std::optional<Px> fill_price;
    std::optional<Shares> filled_quantity;  // cumulative
    std::optional<Money> fee;
    std::string broker_order_id;
    std::string idempotency_key;
    bool fee_only{false};
    std::optional<Json> expected_revision{};
};

inline constexpr auto kReversedReview = "此筆本機人工補登已沖銷，未重複入帳。請重新整理，核對帳務後使用新的操作識別碼。";
std::string review_request_digest(const ReviewRequest& req);
Json review_revision(const storage::OrderRecord& row);
std::string verify_review_at_broker(EngineContext& ctx, const storage::OrderRecord& o, const ReviewRequest& req);
Json resolve_review_order(EngineContext& ctx, const ReviewRequest& req);

}  // namespace gt::engine
