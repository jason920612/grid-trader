// GridTrader route C - M4-C1 custom-ETF synthetic NAV (strategy_engine.py _evaluate_etf_virtual_nav,
// _get_split_adjusted_base_price_checked, _get_etf_symbol_base_date, _quote_effective_et_date,
// _classify_quote_base_source, _effective_base_price_et_date).
//
//   NAV        chain-linked: base_nav x sum(w x price / adjusted base) / sum(w), rounded ONCE to 2 dp (exact 128-bit
//              accumulation of the weighted price relatives at 1e-12, then one half-even rounding).
//   held       a constituent without a usable quote, or with an unverified split history, holds the NAV at the
//              stored base_nav (never a guessed jump).  A constituent without a base price counts as a neutral 1.0x at
//              its full target weight (so a 10 % holding doubling adds +10 %, not +100 %) but keeps the NAV unverified.
//   splits     base price / product of the split ratios dated (base date, quote date] from the MarketDataProvider
//              (EngineDeps::market_data, persisted split history); verified only when the split sync date covers
//              the quote date.  No provider = split-free: verified for a paper sandbox only, real accounts fail CLOSED.
//   divergence a pre-market broker quote dated after the effective base date is cross-checked against the latest
//              Yahoo print (no network): a split-like ratio >= 1.35x - or no Yahoo print at all while verification
//              is required - marks the constituent unverified.
#pragma once

#include "engine/etf/etf_common.hpp"

#include <set>
#include <string>
#include <vector>

namespace gt::engine::etf {

// 1.35x expressed in Ratio raw units (the split-like divergence threshold).
inline constexpr Ratio kSplitDivergence = Ratio::from_raw(135'000'000);

struct SplitAdjusted {
    Px price;               // adjusted base price (0 when no base price)
    Ratio factor = Ratio::from_units(1);
    bool verified{true};
};

std::string effective_base_date(EngineContext& ctx, const storage::AppSettings* s = nullptr);  // _effective_base_price_et_date
std::string symbol_base_date(const storage::CustomEtf& etf, const std::string& symbol);
std::string quote_effective_date(EngineContext& ctx, const feeds::Quote* q, const std::string& fallback,
                                 const storage::AppSettings* s = nullptr);
std::string classify_base_source(const feeds::Quote* q);  // override | yahoo | shioaji_us | shioaji_tw | snapshot
// _require_split_verification: real accounts always; a paper account only with live Yahoo data (offline sandbox not).
bool require_split_verification(EngineContext& ctx);
bool usable_nav_quote(EngineContext& ctx, const feeds::Quote& q);
// Product of split ratios with since < date <= until ("" until = every later split); 1 when offline.
Ratio split_factor(EngineContext& ctx, const std::string& symbol, const std::string& since, const std::string& until,
                   const storage::AppSettings* s = nullptr);
// _get_split_adjusted_base_price_checked: verified only when the split sync covers min(until, effective base date)
// (or the base session is that date itself); audit P0-3 fail-closed for real accounts (also without a provider).
SplitAdjusted split_adjusted_base(EngineContext& ctx, const storage::CustomEtf& etf, const std::string& symbol,
                                  const std::string& until, const storage::AppSettings* s = nullptr);
// max(a, b) / min(a, b) of two prices as a Ratio multiplier (1 when either is <= 0).
Ratio price_divergence(Px a, Px b);
// _compute_live_vs_yahoo_divergence_ratio: the divergence after a split known between the two quote dates.
Ratio live_vs_yahoo_divergence(EngineContext& ctx, const std::string& symbol, const feeds::Quote& q, const feeds::Quote& yq,
                               const std::string& eff_date, const storage::AppSettings* s = nullptr);

struct NavEval {
    Px nav;                // virtual NAV (2 dp)
    Px return_pct;         // nav - 100 (2 dp)
    bool held{false};      // NOT verified
    std::vector<std::string> missing;     // missing quotes (or missing base prices when only those are missing)
    std::vector<std::string> unverified;  // unverified split history
};

NavEval evaluate_virtual_nav(EngineContext& ctx, const storage::CustomEtf& etf, const QuoteMap& quotes,
                             const std::set<std::string>& bypass_removed = {}, const storage::AppSettings* s = nullptr);

}  // namespace gt::engine::etf
