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

}  // namespace

core::OrderStatus map_shioaji_status(std::string_view raw_status, core::Shares filled_qty, core::Shares order_qty) {
    using S = core::OrderStatus;
    const std::string s = last_component_lower(raw_status);
    const std::int64_t filled = filled_qty.count();
    const std::int64_t ordered = order_qty.count();
    if (contains(s, "filled") && !contains(s, "part")) return S::Filled;
    if (contains(s, "part")) return S::PartiallyFilled;
    if (contains(s, "inactive")) return filled > 0 ? S::PartiallyFilled : S::Unknown;
    if (contains(s, "cancel") || contains(s, "expire")) return S::Cancelled;
    if (contains(s, "fail") || contains(s, "reject")) return S::Rejected;
    if (ordered > 0 && filled >= ordered) return S::Filled;
    if (filled > 0) return S::PartiallyFilled;
    return S::Submitted;
}

bool is_inactive_status(std::string_view raw_status) {
    return contains(core::text::ascii_lower(core::text::py_strip(raw_status)), "inactive");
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
