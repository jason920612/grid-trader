// GridTrader route C - Taiwan order quantity rules (see lot.hpp).
#include "market/lot.hpp"

namespace gt::market {

std::vector<core::Shares> split_common_lots_max499(core::Shares whole_shares) {
    std::vector<core::Shares> out;
    std::int64_t rem = whole_shares.count();
    while (rem > 0) {
        const std::int64_t chunk = rem < kTwMaxCommonSharesPerOrder ? rem : kTwMaxCommonSharesPerOrder;
        out.push_back(core::Shares::of(chunk));
        rem -= chunk;
    }
    return out;
}

std::vector<TwLeg> split_tw_common_odd(core::Shares qty) {
    const std::int64_t q = qty.count() < 0 ? 0 : qty.count();
    std::vector<TwLeg> out;
    for (const core::Shares c : split_common_lots_max499(core::Shares::of(q / 1000 * 1000))) {
        out.push_back(TwLeg{c, core::OrderLot::Common});
    }
    if (q % 1000 != 0) out.push_back(TwLeg{core::Shares::of(q % 1000), core::OrderLot::IntradayOdd});
    return out;
}

bool is_valid_tw_order_qty(core::Shares qty) noexcept {
    const std::int64_t q = qty.count();
    return (q >= 1 && q <= 999) || (q >= 1000 && q <= kTwMaxCommonSharesPerOrder && q % 1000 == 0);
}

core::Shares snap_tw_order_qty(core::Shares qty) noexcept {
    const std::int64_t q = qty.count();
    if (q <= 0) return core::Shares::of(0);
    if (q <= 999) return qty;
    return core::Shares::of(q / 1000 * 1000);
}

}  // namespace gt::market
