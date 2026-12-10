// GridTrader Stage 2.3 - Quantitative Historical-K-Bar + ATR(14) Classic Spot Grid AI Parameter Recommender.
// Strictly read-only, zero binary floats: all Bollinger, percentile, ATR(14), fee-multiple sizing, and conservative
// historical daily OHLC backtest calculations use exact fixed-point Px / Money / Ratio / Shares and U128 / I128.
#pragma once

#include "engine/classic_grid.hpp"
#include "storage/domain_models.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace gt::engine {

struct ClassicGridAiParams {
    std::string symbol;
    std::int64_t horizon_days{60};                       // allowed: 30 | 60 | 120
    Money budget_usd;                                    // > 0
    bool initial_buy_enabled{true};
    Ratio slippage_limit_pct = Ratio::from_raw(30'000'000);  // 0.30%, [0, 10]
    std::optional<Px> current_price;                     // paper-only override hint (ignored on live/sim)
};

// Pure read-only recommendation computed on the account strand from pre-fetched daily K-bars (fetching happens off-strand
// so external HTTP calls never block live order execution on the account strand).
Json recommend_classic_grid(EngineContext& ctx, const ClassicGridAiParams& req,
                            const std::vector<storage::KBar>& raw_bars, const std::string& data_source);

}  // namespace gt::engine
