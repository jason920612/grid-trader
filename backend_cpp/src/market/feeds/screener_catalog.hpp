// GridTrader route C - Phase 2 built-in curated US & TW seed universes for the stock picker & screener.
#pragma once

#include "storage/screener_store.hpp"

#include <vector>

namespace gt::feeds {

// ~220 curated US S&P 500 + Nasdaq 100 + popular thematic / broad / bond ETFs (works offline & enriched live via Yahoo).
[[nodiscard]] std::vector<storage::ScreenerStock> builtin_us_screener_seed();

// ~80 flagship TWSE / TPEx stocks & ETFs (instant offline seed; expanded to ~2,000+ full listed/OTC on live OpenAPI sync).
[[nodiscard]] std::vector<storage::ScreenerStock> builtin_tw_screener_seed();

}  // namespace gt::feeds
