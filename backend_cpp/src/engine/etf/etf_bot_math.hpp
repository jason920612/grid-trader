// GridTrader route C - M4-C1 custom-ETF basket math (exact fixed-point port of backend/engine/etf_bot.py
// _buy_cost / affordable_shares / plan_basket_buy / round_up_budget / allocate_rebalancing_sell and
// CustomETFBotMixin._etf_leg_specs / _etf_min_fee).
//
//   buy cost     ceil((qty x price + max(qty x price x fee_rate, min_fee)) to the cent) - the cash upper bound
//   affordable   the largest whole share count whose buy cost fits the budget (cost is monotonic in qty)
//   basket buy   one batch budget split by target weight into whole shares; keep_every_leg (trigger time) gives a
//                constituent that slipped under one share 1 share paid by the legs most above their own budget,
//                never overspending the batch
//   rebalancing  whole shares to sell so the rest of the basket moves toward its target weights without buying:
//   sell         dropped constituents (weight 0) first, then the over-weight ones scaled by their excess, then the
//                rest; leftovers handed out one share at a time; a partial take-profit never closes the whole position
// Weights are rationals (target pct / sum of target pcts); value distribution runs at 1e-4 money precision.
#pragma once

#include "engine/engine_context.hpp"

#include <map>
#include <string>
#include <tuple>
#include <vector>

namespace gt::engine::etf {

struct LegSpec {
    std::string symbol;
    std::string name_zh;
    std::int64_t w_num{0};  // constituent target pct (Ratio raw)
    std::int64_t w_den{1};  // sum of the positive target pcts (Ratio raw)
    Px price;               // reference price (scaled)
    Px limit_price;         // worst price we would pay (slippage + tick)
};

// Upper bound of the cash a buy needs (cents, rounded up).  fee_rate is a plain multiplier (0.0008 = 80'000 raw).
Money buy_cost(Shares qty, Px unit_price, Ratio fee_rate, Money min_fee);
Shares affordable_shares(Money budget, Px unit_price, Ratio fee_rate, Money min_fee);
// budget x weight (the leg's share of a batch), floored at 1e-4.
Money leg_budget(Money budget, const LegSpec& s);
std::vector<storage::EtfBasketLeg> plan_basket_buy(Money budget, const std::vector<LegSpec>& specs, Ratio fee_rate,
                                                   Money min_fee, bool keep_every_leg = false);
// ceil(amount x 1.02 / step) x step (step 100 TWD / 10 USD).
Money round_up_budget(Money amount, bool twd);

struct SellHolding {
    std::string symbol;
    Shares held;
    Shares sellable;
    Px price;
    Ratio target_weight_pct;
};
// symbol -> whole shares to sell (insertion order of `holdings` is preserved in the returned vector).
std::vector<std::pair<std::string, Shares>> allocate_rebalancing_sell(const std::vector<SellHolding>& holdings,
                                                                      Ratio sell_ratio_pct);

// _etf_min_fee: TW max(odd-lot min fee, 0); US $0.01.
Money etf_min_fee(EngineContext& ctx, const storage::AppSettings& s);
// _etf_leg_specs: rows with a positive weight; price x scale (scale_num / scale_den, 1/1 = none); limit snapped UP.
std::vector<LegSpec> leg_specs(EngineContext& ctx, const std::vector<storage::EtfConstituent>& constituents,
                               const std::map<std::string, Px>& prices, Ratio slippage_pct, std::int64_t scale_num = 1,
                               std::int64_t scale_den = 1);

}  // namespace gt::engine::etf
