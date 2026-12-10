// GridTrader route C - registers the custom-ETF constituent fallback tables (etf_themes.hpp, exact port of
// backend/engine/etf_themes.py ETF_CONSTITUENT_FALLBACK_QUOTES / TW_ETF_CONSTITUENT_FALLBACK_QUOTES) as the market-data
// secondary fallback catalog, so feeds::fallback_quote follows paper.py _fallback_quote exactly:
//   US  WATCHLIST_CATALOG    -> ETF_CONSTITUENT_FALLBACK_QUOTES    -> {100, 120, 80}
//   TW  TW_WATCHLIST_CATALOG -> TW_ETF_CONSTITUENT_FALLBACK_QUOTES -> {100, 120, 80}   (never the US table)
// Process-wide and idempotent; call once at startup (server main, tests) before any quote is served.
#pragma once

namespace gt::engine::etf {

void install_etf_fallback_catalog();

}  // namespace gt::engine::etf
