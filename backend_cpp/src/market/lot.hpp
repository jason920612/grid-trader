// GridTrader route C - Taiwan order quantity rules (calculator.py parity).
//
// The ONE Taiwan split rule (Wave 2 A5/B4): whole lots (qty / 1000) * 1000 as `Common` orders (chunked only by the
// exchange's 499-lot single-order cap) + the remainder qty % 1000 as ONE `IntradayOdd` order.  Whole lots are never
// moved onto the thin odd-lot book to save a minimum fee.
#pragma once

#include "core/enums.hpp"
#include "core/fixed.hpp"

#include <vector>

namespace gt::market {

inline constexpr std::int64_t kTwMaxCommonSharesPerOrder = 499'000;

struct TwLeg {
    core::Shares quantity;
    core::OrderLot lot;
    friend bool operator==(const TwLeg&, const TwLeg&) = default;
};

std::vector<TwLeg> split_tw_common_odd(core::Shares qty);
std::vector<core::Shares> split_common_lots_max499(core::Shares whole_shares);
bool is_valid_tw_order_qty(core::Shares qty) noexcept;     // 1..999 odd lot, or k*1000 <= 499'000
core::Shares snap_tw_order_qty(core::Shares qty) noexcept;  // largest valid atomic quantity <= qty

}  // namespace gt::market
