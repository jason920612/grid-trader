// GridTrader route C - Taiwan intraday odd-lot (盤中零股) limit pricing from the separate odd-lot book
// (odd_lot_pricing.py + p0_guards._tw_odd_lot_adjusted_limit parity).
//
//   BUY : raise the common-based limit to the odd best ask (else the last odd print), never above
//         max(intended, common_ref * (1 + 1.5 %)).
//   SELL: lower it to the odd best bid, never below min(intended, common_ref * 0.99).
//   Book / print older than 180 s is ignored, and so is one with an unknown or NEGATIVE age (hardening vs Python,
//   red-team P1-3: a negative age means a broken clock / zone, never "fresh").  The adjusted price is then snapped
//   (BUY up, SELL down) and clamped into today's limit band in the safe direction only.
#pragma once

#include "core/enums.hpp"
#include "core/fixed.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace gt::market {

struct OddLotQuote {
    std::optional<core::Px> ask1;
    std::optional<core::Px> bid1;
    std::optional<core::Px> last;
    std::int64_t ask1_volume{0};
    std::int64_t bid1_volume{0};
    std::optional<std::int64_t> book_age_ms;
    std::optional<std::int64_t> trade_age_ms;
};

struct OddLotParams {
    core::Ratio max_buy_premium_pct = core::Ratio::from_raw(150'000'000);  // 1.5 %
    core::Ratio sell_floor_ratio = core::Ratio::from_raw(99'000'000);      // 0.99
    std::int64_t max_book_age_ms = 180'000;
    // Wave 0 P0-3: when true (all live engine calls), never convert a passive limit order into a marketable order
    // (BUY intended < common_ref or SELL intended > common_ref returns intended unchanged).
    bool require_marketable{false};
};

// Exact unrounded result of odd_lot_limit_price (Python returns a float) as a decimal string, for parity checks.
std::string odd_lot_limit_price_exact(core::Action action, core::Px intended_limit, core::Px common_ref,
                                      const std::optional<OddLotQuote>& odd, const OddLotParams& params = {});

// The executable price: intended unchanged when the book does not move it, else the adjusted price snapped
// (BUY up / SELL down) and clamped into [limit_down, limit_up] in the safe direction.
core::Px tw_odd_lot_adjusted_limit(core::Action action, core::Px intended_limit, core::Px common_ref,
                                   const std::optional<OddLotQuote>& odd, std::string_view symbol,
                                   std::optional<core::Px> limit_down, std::optional<core::Px> limit_up,
                                   const OddLotParams& params = {});

}  // namespace gt::market
