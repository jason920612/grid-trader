// GridTrader route C - Phase 2 live stock universe & financial screener fetchers (TWSE/TPEx OpenAPI + Yahoo v7/v10).
#pragma once

#include "market/feeds/http_client.hpp"
#include "storage/screener_store.hpp"

#include <atomic>
#include <string>
#include <vector>

namespace gt::feeds {

struct ScreenerFetchResult {
    bool ok{false};
    std::vector<storage::ScreenerStock> rows;
    storage::ScreenerRefreshMask refreshed_mask{};
    std::string error;
};

// Fetch full TWSE listed + TPEx OTC stocks & ETFs (~2,000+ rows) with price, change%, PE, PB, Yield%, Rev YoY%,
// Gross Margin%, ROE%, Market Cap, and Volume, plus optional 52W drawdown enrichment via Yahoo v7 batch.
ScreenerFetchResult fetch_tw_screener_universe(IHttpClient& http, const std::string& now_iso,
                                               const std::atomic<bool>* stop_flag = nullptr);

// Fetch US valuations + prices + 52W drawdown via Yahoo cookie+crumb v7 batch for `symbols`, then gently enrich top
// non-ETF symbols with Yahoo v10 financialData (Revenue YoY%, Gross Margin%, ROE%).
ScreenerFetchResult fetch_us_screener_universe(IHttpClient& http, const std::vector<storage::ScreenerStock>& seed_universe,
                                               const std::string& now_iso, const std::atomic<bool>* stop_flag = nullptr);

}  // namespace gt::feeds
