// GridTrader route C - Taiwan brokerage commission + securities transaction tax (calculator.py parity:
// _calc_single_tw_leg_fee / optimize_tw_order_legs / compute_tw_order_fees).
//
//   commission = max(floor(gross * 0.1425% * discount + 1e-9), min fee)   min fee: Common NT$20, IntradayOdd NT$1
//   SELL tax   = floor(gross * rate + 1e-9)    stock 0.3%, ETF 0.1%, bond ETF 0%
// All arithmetic is exact fixed point; Python's float rounding is reproduced except at exact half-cent ties
// (tracked in the golden known-difference table).
#pragma once

#include "core/enums.hpp"
#include "core/fixed.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <tl/expected.hpp>

namespace gt::market {

struct TwFeeParams {
    core::Ratio fee_discount = core::Ratio::from_raw(20'000'000);       // 0.2 (2 折)
    core::Money odd_lot_min_fee = core::Money::from_raw(10'000);         // NT$1
    core::Money common_lot_min_fee = core::Money::from_raw(200'000);     // NT$20
    core::Ratio stock_tax_rate_pct = core::Ratio::from_raw(30'000'000);  // 0.3 %
    core::Ratio etf_tax_rate_pct = core::Ratio::from_raw(10'000'000);    // 0.1 %
    std::optional<core::Money> gross_override;                           // C2: exact cumulative deal gross
};

inline constexpr core::Ratio kTwStatutoryFeeRatePct = core::Ratio::from_raw(14'250'000);  // 0.1425 %

// The rebate is unavailable at settlement. Compute the minimum once per exchange order.
core::Money tw_settlement_commission(core::Shares original_lot, core::Money gross);
core::Money tw_buy_leg_reserve(core::Shares original_lot, core::Money gross, core::Money booked_fee);

struct TwLegFee {
    core::Shares quantity;
    core::OrderLot lot{core::OrderLot::Common};
    core::Money gross;
    core::Money raw_commission;  // rounded to 4 decimals
    bool hit_min_fee{false};
    core::Money commission;
    core::Money tax;
    core::Money total_fees;
};

enum class TwLotStrategy : std::uint8_t { Empty, SingleCommon, MultiCommon499Cap, CommonPlusOdd, SingleOdd };
std::string_view to_string(TwLotStrategy s) noexcept;

struct TwOrderPlan {
    std::vector<TwLegFee> legs;
    TwLotStrategy strategy{TwLotStrategy::Empty};
    std::string label_zh;
    core::Money gross;
    core::Money commission;
    core::Money tax;
    core::Money total_fees;
    core::Money net_settlement;
};

struct TwFeeBreakdown {
    core::Action action{core::Action::Buy};
    core::Shares quantity;
    core::Px unit_price;                 // rounded to 0.01
    core::Twd gross;
    core::Ratio applied_fee_rate_pct;    // effective commission / gross in percent, 4 decimals
    core::Twd commission;
    core::Twd tax;
    core::Twd total_fees;
    core::Twd net_settlement;
    core::Twd cash_delta;                // -net (BUY) / +net (SELL)
    std::optional<TwLotStrategy> strategy;  // absent for the empty (qty/price <= 0) breakdown
    std::string lot_summary_zh;
    std::vector<TwLegFee> legs;
};

TwLegFee tw_leg_fee(core::Action action, core::Shares quantity, core::Px unit_price, core::OrderLot lot,
                    std::string_view symbol, const TwFeeParams& params);
// Error (Chinese message, Python ValueError text) for MKT / IOC / FOK with a non-1000-multiple quantity.
tl::expected<TwOrderPlan, std::string> optimize_tw_order_legs(core::Action action, core::Shares quantity,
                                                              core::Px unit_price, std::string_view symbol,
                                                              const TwFeeParams& params,
                                                              core::OrderType order_type = core::OrderType::Lmt,
                                                              core::Tif tif = core::Tif::Rod);
TwFeeBreakdown compute_tw_order_fees(core::Action action, core::Shares quantity, core::Px unit_price,
                                     std::string_view symbol, const TwFeeParams& params,
                                     core::OrderType order_type = core::OrderType::Lmt, core::Tif tif = core::Tif::Rod,
                                     std::optional<core::OrderLot> actual_order_lot = std::nullopt);

}  // namespace gt::market
