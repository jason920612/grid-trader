// GridTrader route C - SinoPac US sub-brokerage fees (calculator.py compute_order_fees parity).
//
//   tiered commission: promo rate (0.08 %) on the part of the notional within the monthly promo quota ($50,000),
//                      overflow (list) rate (1 %) beyond it, optional overflow minimum, floor US$0.01
//   SELL regulatory:   FINRA TAF ceil(qty * $0.000166 * 100) / 100 capped at $8.30, SEC fee gross * rate / 1e6
#pragma once

#include "core/enums.hpp"
#include "core/fixed.hpp"

#include <optional>
#include <string>

namespace gt::market {

struct UsFeeParams {
    core::Money monthly_used_before;                                       // $0
    core::Money monthly_cap = core::Money::from_units(50'000);             // $50,000
    core::Ratio promo_fee_rate_pct = core::Ratio::from_raw(8'000'000);     // 0.08 %
    core::Ratio overflow_fee_rate_pct = core::Ratio::from_units(1);        // 1 %
    core::Money overflow_min_fee;                                          // $0
    core::Ratio taf_per_share = core::Ratio::from_raw(16'600);             // $0.000166
    core::Money taf_max = core::Money::from_raw(83'000);                   // $8.30
    core::Ratio sec_rate_per_million;                                      // $0 per $1M
    std::optional<core::Money> gross_override;  // NEW-P0-05: exact 6-dp/8-dp fill gross override (rounded to 2dp)
};

struct UsFeeBreakdown {
    core::Action action{core::Action::Buy};
    core::Shares quantity;
    core::Px unit_price;                 // rounded to 0.01
    core::Usd gross;
    core::Ratio applied_fee_rate_pct;    // percent value, 4 decimals (promo rate verbatim when gross is 0)
    bool is_overflow_rate{false};
    core::Usd monthly_used_before;
    core::Usd monthly_used_after;
    core::Usd monthly_cap;
    core::Usd commission;
    core::Usd taf_fee;
    core::Usd sec_fee;
    core::Usd total_fees;
    core::Usd net_settlement;
    core::Usd cash_delta;
    core::Usd overflow_notional;
    std::optional<std::string> warning;  // Chinese quota warning (identical text to Python)
};

UsFeeBreakdown compute_us_order_fees(core::Action action, core::Shares quantity, core::Px unit_price,
                                     const UsFeeParams& params = {});

}  // namespace gt::market
