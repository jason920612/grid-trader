// GridTrader route C - broker DTO helpers (see broker_types.hpp).
#include "broker/broker_types.hpp"

#include "core/civil_time.hpp"

namespace gt::broker {

std::string_view to_string(OrderOutcome v) noexcept {
    switch (v) {
        case OrderOutcome::Submitted: return "submitted";
        case OrderOutcome::Filled: return "filled";
        case OrderOutcome::Rejected: return "rejected";
        case OrderOutcome::Unknown: return "unknown";
    }
    return "unknown";
}

std::string_view to_string(TradeStatus v) noexcept {
    switch (v) {
        case TradeStatus::Submitted: return "submitted";
        case TradeStatus::PartiallyFilled: return "partially_filled";
        case TradeStatus::Filled: return "filled";
        case TradeStatus::Cancelled: return "cancelled";
        case TradeStatus::Rejected: return "rejected";
        case TradeStatus::Unknown: return "unknown";
    }
    return "unknown";
}

std::string_view to_string(BrokerErrorCode v) noexcept {
    switch (v) {
        case BrokerErrorCode::None: return "";
        case BrokerErrorCode::SystemMaintenance: return "system_maintenance";
        case BrokerErrorCode::CaExpired: return "ca_expired";
        case BrokerErrorCode::RateLimited: return "rate_limited";
        case BrokerErrorCode::OutcomeUnknown: return "outcome_unknown";
        case BrokerErrorCode::ClosingAuctionRestricted: return "closing_auction_restricted";
        case BrokerErrorCode::BrokerUnhealthy: return "broker_unhealthy";
        case BrokerErrorCode::KillSwitch: return "kill_switch";
    }
    return "";
}

bool is_terminal(TradeStatus s) noexcept {
    switch (s) {
        case TradeStatus::Filled:
        case TradeStatus::Cancelled:
        case TradeStatus::Rejected:
            return true;
        case TradeStatus::Submitted:
        case TradeStatus::PartiallyFilled:
        case TradeStatus::Unknown:
            return false;
    }
    return false;
}

core::OrderStatus to_order_status(TradeStatus s) noexcept {
    switch (s) {
        case TradeStatus::Submitted: return core::OrderStatus::Submitted;
        case TradeStatus::PartiallyFilled: return core::OrderStatus::PartiallyFilled;
        case TradeStatus::Filled: return core::OrderStatus::Filled;
        case TradeStatus::Cancelled: return core::OrderStatus::Cancelled;
        case TradeStatus::Rejected: return core::OrderStatus::Rejected;
        case TradeStatus::Unknown: return core::OrderStatus::Unknown;
    }
    return core::OrderStatus::Unknown;
}

bool is_atc(const BrokerOrderRequest& r) noexcept {
    return r.order_type == core::OrderType::Atc || r.tif == TifType::Atc;
}

BrokerOrderRequest normalized_atc(BrokerOrderRequest r) noexcept {
    if (!is_atc(r)) return r;
    if (r.order_type == core::OrderType::Atc) r.order_type = core::OrderType::Lmt;
    r.tif = TifType::Atc;
    return r;
}

core::Money fee_2dp(core::Money gross, core::Ratio pct) {
    // gross [1e-4] * pct [1e-8 percent] / 1e8 / 100 -> [1e-4]; / 100 more -> cents, rounded exactly once.
    const std::int64_t cents = core::mul_div_or_throw(gross.raw(), pct.raw(), core::Ratio::kScale * 100 * 100,
                                                      core::Round::HalfEven);
    return core::Money::from_raw(core::checked_mul(cents, 100));
}

bool DispositionInfo::needs_prepay(core::Shares qty) const noexcept {
    return needs_prepay_with_daily(qty, qty);
}

bool DispositionInfo::needs_prepay_with_daily(core::Shares single_qty, core::Shares daily_total_qty) const noexcept {
    if (!active()) return false;
    if (prepay_ratio.is_positive()) return true;
    // D05-F4 (P3-1): overflow-free exact comparison of shares vs cap_lots * 1000.
    const auto exceeds_lots = [](std::int64_t q, std::int64_t cap_lots) noexcept {
        return cap_lots > 0 && (q / 1000 > cap_lots || (q / 1000 == cap_lots && q % 1000 > 0));
    };
    const std::int64_t sq = single_qty.count() > 0 ? single_qty.count() : 0;
    const std::int64_t dq = daily_total_qty.count() > 0 ? daily_total_qty.count() : 0;
    return exceeds_lots(sq, max_lots_single_order) || exceeds_lots(dq, max_lots_total_orders);
}

CaStatus ca_status_fields(std::optional<std::int64_t> expire_utc_ms, bool expired_flag, std::int64_t now_utc_ms) {
    CaStatus s;
    s.warning = expired_flag;
    s.expired = expired_flag;
    if (!expire_utc_ms) return s;
    const std::int64_t ms = *expire_utc_ms - now_utc_ms;
    std::int64_t days = ms / core::kMsPerDay;
    if (ms % core::kMsPerDay != 0 && ms < 0) --days;  // floor
    s.days_left = days;
    s.expired = expired_flag || ms <= 0;
    s.expire_at = core::to_iso(core::to_taipei(*expire_utc_ms).local.date);
    s.warning = s.expired || days <= kCaExpiryWarningDays;
    return s;
}

std::string fmt_money2(core::Px v) {
    std::string s = core::format_scaled_fixed(v.raw(), core::Px::kDecimals, 2, core::Round::HalfEven);
    const bool neg = !s.empty() && s.front() == '-';
    if (neg) s.erase(0, 1);
    const std::size_t dot = s.find('.');
    std::string ip = s.substr(0, dot), out;
    for (std::size_t i = 0; i < ip.size(); ++i) {
        if (i > 0 && (ip.size() - i) % 3 == 0) out.push_back(',');
        out.push_back(ip[i]);
    }
    return (neg ? "-" : "") + out + (dot == std::string::npos ? std::string() : s.substr(dot));
}

std::string fmt_qty(core::Shares q) { return core::format_grouped(q.count()); }

}  // namespace gt::broker
