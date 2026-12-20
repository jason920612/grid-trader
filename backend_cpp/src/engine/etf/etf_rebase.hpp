// GridTrader route C - M4-C1 custom-ETF base-NAV rebasing and valuation (strategy_engine.py _rebase_custom_etf_nav,
// _check_live_vs_yahoo_price_divergence, _resolve_valuation_quote, _enrich_custom_etf).
//
//   rebase     a weight / structure change re-anchors the chain-linked NAV: the NEW base prices are today's usable
//              quotes and the new base_nav is the current verified NAV, so history never jumps.  Refused (EngineError)
//              while an old or new constituent lacks a usable quote (once the ETF has history), while a split is
//              unverified, while a live quote diverges split-like (>= 1.35x) from Yahoo, or while the NAV itself is
//              held; a brand-new ETF (base 100, no base prices) is simply seeded with whatever quotes exist.
//   valuation per constituent market value (live: the valuation quote - cached stream first, never a placeholder;
//              no usable quote -> cost-basis fallback, flagged), unrealized PnL, actual weight and drift vs target,
//              NAV verification reason, open orders / review / queued counters.
#pragma once

#include "engine/etf/etf_nav.hpp"

#include <optional>
#include <string>
#include <vector>

namespace gt::engine::etf {

// Returns true when base prices were (re)written (the caller saves the ETF); throws EngineError when refused.
bool rebase_nav(EngineContext& ctx, storage::CustomEtf& etf, const QuoteMap& quotes,
                const std::vector<storage::EtfConstituent>* new_constituents, bool require_all_quotes);

// Blocks (EngineError) when a live broker quote and Yahoo's latest print differ split-like (>= 1.35x).
void check_live_vs_yahoo_divergence(EngineContext& ctx, const std::vector<std::string>& symbols, const QuoteMap& quotes,
                                    const std::string& action_label);

struct ConstituentValue {
    std::string symbol;
    Shares shares;
    Money cost;              // cost basis (0 when flat)
    Money market_value;      // 2 dp
    Money unrealized;
    Ratio unrealized_pct;
    Ratio actual_weight_pct;
    Ratio drift_pct;         // actual - target (2 dp)
    std::optional<Px> current_price;  // nullopt = no live valuation quote (cost fallback)
    std::optional<Ratio> change_pct;
    bool quote_unavailable{false};
    bool is_stale{false};
    bool is_override{false};
    Shares free_sell_shares;
    std::int64_t open_orders{0};
};

struct EtfValuation {
    std::vector<ConstituentValue> rows;
    Money total_market_value;
    Money total_cost;
    Shares total_shares;
    Money unrealized;
    Ratio unrealized_pct;
    Ratio day_change_pct;
    Ratio max_abs_drift_pct;
    NavEval nav;
    std::string nav_unverified_reason;
    std::int64_t open_orders{0};
    std::int64_t needs_review{0};
    bool has_unclear_orders{false};
    std::int64_t queued_comps{0};
    bool uses_cost_fallback{false};
    bool valuation_stale{false};
    std::optional<std::string> valuation_as_of;
};

// quotes: prefetched quotes (missing symbols are fetched from the broker); pre_nav skips re-evaluating NAV under lock.
EtfValuation value_etf(EngineContext& ctx, const storage::CustomEtf& etf, const QuoteMap* quotes = nullptr,
                       const NavEval* pre_nav = nullptr);
// _enrich_custom_etf: the CustomETF model dump + valuation fields.
Json enrich_custom_etf(EngineContext& ctx, const storage::CustomEtf& etf, const QuoteMap* quotes = nullptr,
                       const NavEval* pre_nav = nullptr);

}  // namespace gt::engine::etf
