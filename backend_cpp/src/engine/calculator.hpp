// GridTrader route C - M4-A exact fixed-point port of backend/engine/calculator.py (the grid / tier / skim / preview
// half; fees, ticks and lots live in src/market and are golden-verified since M1).
//
//   normalize_weights            round(w * 100 / sum, 4)            (equal split when the sum is <= 0)
//   compute_tranche_plan         deep_dip: T1 = current x (1 - d1%), T2+ step down from the T1 anchor;
//                                swing_high: every trigger = max(ref high, current) x (1 - d%);
//                                TW triggers snapped DOWN on the TWSE / TPEx tick ladder, US round(px, 2);
//                                planned shares = floor(allocated / (trigger x (1 + fee rate)))
//   compute_tp_tiers             3-tier take-profit schedule preserving filled / in-flight tiers, zero zombie
//                                shares (sum of remaining unfilled shares == total shares)
//   compute_profit_skim          proceeds / fee / realized profit / principal / skimmed / compounded
//   estimate_preview             the create-bot preview (plan + tiers after T1 + tiers all filled)
//
// Fee rates are plain multipliers in Ratio units (0.0008 = 80'000 raw).  Every rounding is ONE exact rounding of the
// exact rational value (Python rounds binary floats: they can only differ on an exact tie / integer edge, listed by
// tools/parity/gen_golden_m4a.py in tests/golden/KNOWN_DIFFERENCES_M4A.md).
#pragma once

#include "core/enums.hpp"
#include "core/fixed.hpp"
#include "storage/domain_models.hpp"

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gt::engine::calc {

using core::Money;
using core::Px;
using core::Ratio;
using core::Shares;

inline constexpr Ratio kTwStatutoryFeeRate = Ratio::from_raw(142'500);  // 0.001425 (multiplier)

std::vector<Ratio> normalize_weights(const std::vector<Ratio>& weights);

// _effective_buy_fee_rate: TW 0.001425 x clamp(discount, 0, 1); US max(fee_rate_pct, 0) / 100.
Ratio effective_buy_fee_rate(core::Market market, const storage::AppSettings& s);
// _effective_roundtrip_cost_rate: 2 x buy rate (+ TW SELL tax rate: 0 bond ETF, ETF rate, stock rate).
Ratio effective_roundtrip_cost_rate(core::Market market, const storage::AppSettings& s, std::string_view symbol);

// price x (1 - pct / 100) / price x (1 + pct / 100), snapped like calculator.py: TW round_tw_price(direction), US
// round(px, 2).  `down` selects the TW direction (Floor / Ceil); US always rounds to nearest cent.
Px scale_down_pct(Px price, Ratio pct, core::Market market, std::string_view symbol, bool tw_round_down);
Px scale_up_pct(Px price, Ratio pct, core::Market market, std::string_view symbol, bool tw_round_down);

struct TranchePlanInput {
    Money budget;
    std::vector<Ratio> tranche_weights;
    std::vector<Ratio> buy_drops_pct;
    storage::AnchorMode anchor_mode{storage::AnchorMode::DeepDip};
    Px reference_high;
    Px current_price;
    std::optional<Px> t1_anchor_price;
    Ratio fee_rate = Ratio::from_raw(80'000);  // 0.0008
    core::Market market{core::Market::US};
    std::string symbol;
};
std::vector<storage::TrancheState> compute_tranche_plan(const TranchePlanInput& in);
std::string tranche_plan_untradable_reason(const std::vector<storage::TrancheState>& tranches,
                                           storage::AnchorMode anchor_mode);

std::array<Shares, 3> split_whole_shares_three_tiers(Shares total);

struct TpTierInput {
    Shares total_shares;
    Px avg_cost;
    Ratio tp1_pct;
    Ratio tp2_pct;
    Ratio trailing_stop_pct;
    Px trailing_high_price;
    bool trailing_armed{false};
    const std::vector<storage::TakeProfitTierState>* existing{nullptr};
    core::Market market{core::Market::US};
    std::string symbol;
};
std::vector<storage::TakeProfitTierState> compute_tp_tiers(const TpTierInput& in);

struct ProfitSkim {
    Money gross_proceeds;
    Money fee;
    Money net_proceeds;
    Money cost_basis;
    Money realized_profit;
    Money principal_returned;
    Money profit_skimmed;
    Money profit_compounded;
};
ProfitSkim compute_profit_skim(Shares shares_sold, Px avg_cost, Px sell_price, Ratio skim_ratio_pct,
                               Ratio fee_rate = Ratio::from_raw(80'000),
                               std::optional<Money> total_fee_override = std::nullopt,
                               std::optional<Money> gross_proceeds_override = std::nullopt);

struct PreviewInput {
    TranchePlanInput plan;
    Ratio tp1_pct;
    Ratio tp2_pct;
    Ratio trailing_stop_pct;
};
struct Preview {
    std::vector<std::int64_t> immediate_tranches;
    Money immediate_cost;
    std::string untradable_reason;
    Px current_price;
    Px reference_high;
    std::vector<storage::TrancheState> tranches;
    Shares total_planned_shares;
    Money total_deployed;
    Money total_estimated_fee;
    Money leftover_cash;
    Px blended_avg_cost_all_filled;
    std::vector<storage::TakeProfitTierState> tp_preview_after_t1;
    std::vector<storage::TakeProfitTierState> tp_preview_all_filled;
};
Preview estimate_preview(const PreviewInput& in);

}  // namespace gt::engine::calc
