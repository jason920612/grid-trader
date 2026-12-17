// GridTrader route C - Shioaji 1.8 status / exception semantics (backend/brokers/shioaji_common.py parity).
//
//   * Only explicit working states prove acceptance. PendingSubmit, Inactive and unknown zero-fill
//     tokens keep the reservation while awaiting a broker update.
//   * "definitely not sent" exception kinds come ONLY from exact class names (the sidecar's data.exc_mro) or an
//     explicit integer status_code / http_status == 429; message text is never parsed (no "429" substring match).
#pragma once

#include "core/enums.hpp"
#include "core/fixed.hpp"

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace gt::market {

core::OrderStatus map_shioaji_status(std::string_view raw_status, core::Shares filled_qty, core::Shares order_qty);
bool is_partial_fill_status(std::string_view raw_status);
bool is_inactive_status(std::string_view raw_status);
bool is_pending_submit_status(std::string_view raw_status);
// AccountBalance.status: (ok, raw_status).  Missing / empty status is tolerated; anything but "Fetched" is not.
std::pair<bool, std::string> balance_fetch_ok(std::optional<std::string_view> raw_status);

enum class PlaceErrorKind : std::uint8_t {
    SystemMaintenance, CaExpired, OutcomeUnknown, RateLimited, Auth, Definite, Ambiguous
};
std::string_view to_string(PlaceErrorKind k) noexcept;
// broker error_code for a kind ("" for auth / definite / ambiguous).
std::string_view error_code_for_kind(PlaceErrorKind k) noexcept;
PlaceErrorKind classify_place_order_exception(std::span<const std::string> exc_mro_names,
                                              std::optional<std::int64_t> status_code = std::nullopt,
                                              std::optional<std::int64_t> http_status = std::nullopt);

}  // namespace gt::market
