// GridTrader route C - free long-history fallbacks (backend/brokers/free_market_data.py):
//
//   FinMind (TW)  GET https://api.finmindtrade.com/api/v4/data?dataset=TaiwanStockPrice&data_id=<code>&start_date=1990-01-01
//                 rows json.data[]: date, open, max, min, close, Trading_Volume.  NOT split-adjusted.
//   Stooq (US)    GET https://stooq.com/q/d/l/?s=<sym lower, '.'->'-'>.us&i=d  CSV Date,Open,High,Low,Close,Volume.
// Both round OHLC with Python round(float(x), 2), then sanitize_kbars.  The market data provider accepts a fallback
// series only when it agrees with the recent Yahoo closes (bars_overlap_consistent, 2 %): an unadjusted price
// history never pollutes the split-adjusted cache.
#pragma once

#include "core/enums.hpp"
#include "market/feeds/feed_types.hpp"
#include "market/feeds/http_client.hpp"

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace gt::feeds {

std::vector<KBar> parse_finmind_payload(std::string_view body);
std::vector<KBar> parse_stooq_csv(std::string_view body);
std::vector<KBar> fetch_finmind_tw_daily(IHttpClient& http, const std::string& symbol);
std::vector<KBar> fetch_stooq_us_daily(IHttpClient& http, const std::string& symbol);

using HistoryFetcher = std::function<std::vector<KBar>(const std::string& symbol)>;
struct NamedFetcher {
    std::string name;  // "finmind" | "stooq" | test names
    HistoryFetcher fetch;
};
// default_history_fallbacks: TW -> [finmind], US -> [stooq].
std::vector<NamedFetcher> default_history_fallbacks(IHttpClient& http, core::Market market);

}  // namespace gt::feeds
