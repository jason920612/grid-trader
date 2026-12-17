// GridTrader route C - Shioaji status / exception semantics (see status_map.hpp).
#include "market/status_map.hpp"

#include "core/text.hpp"

#include <algorithm>
#include <array>

namespace gt::market {
namespace {

using core::text::contains;

std::string last_component_lower(std::string_view raw) {
    std::string s = core::text::ascii_lower(core::text::py_strip(raw));
    const auto dot = s.rfind('.');
    if (dot != std::string::npos) s = s.substr(dot + 1);
    return s;
}

std::string compact_status_token(std::string_view raw) {
    std::string base = core::text::ascii_lower(core::text::py_strip(raw));
    if (base.starts_with("status.") || base.starts_with("orderstatus.")) base.erase(0, base.find('.') + 1);
    std::string out;
    out.reserve(base.size());
    for (char c : base) {
        if (c == '_' || c == '-' || c == ' ' || c == '\t') continue;
        out.push_back(c);
    }
    return out;
}

bool partial_token(std::string_view token) {
    return token == "partfilled" || token == "partiallyfilled";
}

}  // namespace

bool is_partial_fill_status(std::string_view raw_status) {
    return partial_token(compact_status_token(raw_status));
}

core::OrderStatus map_shioaji_status(std::string_view raw_status, core::Shares filled_qty, core::Shares order_qty) {
    using S = core::OrderStatus;
    const std::string s = compact_status_token(raw_status);
    const std::int64_t filled = filled_qty.count();
    const std::int64_t ordered = order_qty.count();
    // C01: exact normalized token matching so non-terminal PendingCancel/Cancelling NEVER maps to terminal Cancelled!
    if (s == "filled") return S::Filled;
    if (partial_token(s)) return filled > 0 ? S::PartiallyFilled : S::Unknown;
    if (s == "inactive") return filled > 0 ? S::PartiallyFilled : S::Unknown;
    if (s == "cancelled" || s == "canceled" || s == "expired") return S::Cancelled;
    if (s == "failed" || s == "rejected") return S::Rejected;
    if (s == "pendingcancel" || s == "pendingcancelation" || s == "pendingcancellation" || s == "cancelling" ||
        s == "canceling" || s == "cancelsubmitted" || s == "cancelrequested" || s == "cancelsent" ||
        s == "precancel" || s == "waitcancel" || s == "cancelpending") {
        return filled > 0 ? S::PartiallyFilled : S::Submitted;
    }
    if (contains(s, "cancel") || contains(s, "expire")) return S::Unknown;
    if (ordered > 0 && filled >= ordered) return S::Filled;
    if (filled > 0) return S::PartiallyFilled;
    if (s == "submitted" || s == "presubmitted" || s == "working" || s == "open") return S::Submitted;
    return S::Unknown;
}

bool is_inactive_status(std::string_view raw_status) {
    return compact_status_token(raw_status) == "inactive";
}

bool is_pending_submit_status(std::string_view raw_status) {
    return compact_status_token(raw_status) == "pendingsubmit";
}

std::pair<bool, std::string> balance_fetch_ok(std::optional<std::string_view> raw_status) {
    if (!raw_status) return {true, ""};
    const std::string raw(core::text::py_strip(*raw_status));
    if (raw.empty()) return {true, ""};
    return {last_component_lower(raw) == "fetched", raw};
}

std::string_view to_string(PlaceErrorKind k) noexcept {
    switch (k) {
        case PlaceErrorKind::SystemMaintenance: return "system_maintenance";
        case PlaceErrorKind::CaExpired: return "ca_expired";
        case PlaceErrorKind::OutcomeUnknown: return "outcome_unknown";
        case PlaceErrorKind::RateLimited: return "rate_limited";
        case PlaceErrorKind::Auth: return "auth";
        case PlaceErrorKind::Definite: return "definite";
        case PlaceErrorKind::Ambiguous: return "ambiguous";
    }
    return "";
}

std::string_view error_code_for_kind(PlaceErrorKind k) noexcept {
    switch (k) {
        case PlaceErrorKind::SystemMaintenance: return "system_maintenance";
        case PlaceErrorKind::CaExpired: return "ca_expired";
        case PlaceErrorKind::RateLimited: return "rate_limited";
        case PlaceErrorKind::OutcomeUnknown: return "outcome_unknown";
        case PlaceErrorKind::Auth:
        case PlaceErrorKind::Definite:
        case PlaceErrorKind::Ambiguous:
            return "";
    }
    return "";
}

PlaceErrorKind classify_place_order_exception(std::span<const std::string> names, std::optional<std::int64_t> status_code,
                                              std::optional<std::int64_t> http_status) {
    auto is = [&names](std::string_view n) { return std::find(names.begin(), names.end(), n) != names.end(); };
    if (is("OrderOutcomeUnknownError")) return PlaceErrorKind::OutcomeUnknown;
    if (is("SystemMaintenance")) return PlaceErrorKind::SystemMaintenance;
    if (is("CaExpiredError")) return PlaceErrorKind::CaExpired;
    if (is("RateLimitError") || is("TooManyRequestsError") || is("MarketDataQueryUsageLimitError") ||
        status_code == 429 || http_status == 429) {
        return PlaceErrorKind::RateLimited;
    }
    if (is("AuthError") || is("TokenError")) return PlaceErrorKind::Auth;
    for (const std::string_view n : {"ShioajiValueError", "ShioajiTypeError", "AccountNotProvideError", "CaError",
                                     "AccountNotSignError", "BadRequestError", "ValidationError"}) {
        if (is(n)) return PlaceErrorKind::Definite;
    }
    return PlaceErrorKind::Ambiguous;
}

}  // namespace gt::market
