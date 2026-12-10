// GridTrader route C - M4-C1 synthetic custom-ETF / theme K-bars (strategy_engine.py _fetch_etf_constituent_kbars,
// _build_synthetic_etf_kbars, _compute_sma_points, get_custom_etf_kbars, get_bipartisan_theme_kbars).  No binary floating
// point: Python's float evaluation order is reproduced bit-exactly with feeds::pyfloat::Binary64 (integer binary64
// emulation), so every round() / int(round()) of the NAV, volume, SMA and statistics matches the Python reference.
//
//   alignment   constituent bars (live RTH quote stitched in) are clamped to the COMMON date range (a late listing
//               drops out until >= 2 common dates remain) and forward-filled (close, volume 0)
//   weighting   fixed-share buy-and-hold: shares_i = base_nav x (w_i / sum w) / base_i when every included constituent
//               has a base price (the series IS the virtual-NAV scale), else 100 x (w_i / sum w) / first displayed
//               price; per-bar float sums rounded to the cent (high / low widened to open / close), volume =
//               int(round(sum w_i x volume x close))
//   statistics  MA5 / MA20 / MA60 (float running sum) over the full history, 52-week high / low / drawdown only on the
//               verified NAV scale with 100 % coverage, period return / high / low / max drawdown / annualized
//               volatility (sample stdev of daily returns x sqrt(252), correctly rounded sqrt)
//   sources     paper: real bars first, deterministic synthetic bars only when NO constituent has real bars; live
//               accounts never fabricate bars ("unavailable").
#pragma once

#include "engine/etf/etf_common.hpp"

#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace gt::engine::etf {

struct SyntheticInput {
    std::vector<std::pair<std::string, Ratio>> specs;          // (symbol, target weight pct)
    std::map<std::string, std::vector<storage::KBar>> bars;    // per symbol
    QuoteMap live_quotes;
    int days{120};
    std::optional<std::map<std::string, Px>> base_prices;      // split-adjusted
    Px base_nav = Px::from_units(100);
    std::optional<Px> cost_basis_nav;
    std::string data_source = "unavailable";
    bool nav_held{false};
    std::vector<std::string> unverified_split;
    std::vector<std::string> extra_warnings;
};

struct SyntheticResult {
    std::string data_source;
    std::vector<storage::KBar> bars;  // displayed window
    std::vector<std::pair<std::string, Px>> ma5, ma20, ma60;
    std::vector<std::string> included, missing;
    Ratio coverage_pct;
    bool nav_anchored{false};
    bool uses_base_prices{false};
    Px base_nav;
    std::optional<Px> cost_basis_nav;
    Px high_52w, low_52w;
    Ratio drawdown_pct;
    std::string coverage_start;
    bool limited_by_listing{false};
    bool has_stats{false};
    Px period_open, period_close, period_high, period_low;
    Ratio period_return_pct, latest_change_pct, max_drawdown_pct;
    std::optional<Ratio> annualized_volatility_pct;
    std::vector<std::string> warnings;
    [[nodiscard]] Json to_json() const;
};

SyntheticResult build_synthetic_kbars(EngineContext& ctx, const SyntheticInput& in);
// Integer square root (floor) of a non-negative int64.
std::int64_t isqrt64(std::int64_t v) noexcept;

// (bars per symbol, overall source) - paper falls back to deterministic synthetic bars only when nothing is real.
std::pair<std::map<std::string, std::vector<storage::KBar>>, std::string> fetch_constituent_kbars(
    EngineContext& ctx, const std::vector<std::string>& symbols, int fetch_days);

std::optional<Json> get_custom_etf_kbars(EngineContext& ctx, const std::string& etf_id, int days = 120);
std::optional<Json> get_theme_kbars(EngineContext& ctx, const std::string& theme_id, int days = 120);
// _etf_52w_high: (synthetic 52-week NAV high, built from complete real bars?)
std::pair<Px, bool> synthetic_52w_high(EngineContext& ctx, const storage::CustomEtf& etf);

// get_watchlist custom-ETF row (strategy_engine SE:1631-1705, NAV verified only): constituent bars = the zero-network
// cached real bars (260) or, paper with none real, get_simulated_kbars_direct(260); _build_synthetic_etf_kbars(days 252,
// split-adjusted base prices, no cost basis); only a complete base-scale series yields the 24-close sparkline and the
// 52W high / low (bars + live NAV) / drawdown.
struct WatchlistEtfStats {
    std::vector<Px> sparkline;
    Px high_52w, low_52w;
    Ratio drawdown_pct;
};
WatchlistEtfStats watchlist_etf_stats(EngineContext& ctx, const storage::CustomEtf& etf, const QuoteMap& quotes, Px live_nav);

}  // namespace gt::engine::etf
