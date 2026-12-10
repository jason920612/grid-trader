// GridTrader route C - TWSE MIS free real-time quotes (backend/brokers/free_market_data.py fetch_twse_mis_quotes /
// parse_twse_mis_payload; shioaji_quota._fetch_mis_batch).
//
//   GET https://mis.twse.com.tw/stock/api/getStockInfo.jsp?ex_ch=tse_2330.tw|otc_6488.tw&json=1&delay=0
//   (at most 50 symbols per request; the rest are dropped exactly like Python).
//   msgArray row: c code, z last ("-" when no trade yet -> best bid b, else best ask a: DISPLAY ONLY), y reference,
//   o open (> 0 => RTH session ready), tlong epoch ms, u / w limit up / down, multi-level "_"-joined books.
//   Every MIS quote is display_only = true and source twse_mis: is_tradable_source() refuses it for orders.
#pragma once

#include "core/clock.hpp"
#include "market/feeds/feed_json_parse.hpp"
#include "market/feeds/feed_types.hpp"
#include "market/feeds/http_client.hpp"

#include <map>
#include <optional>
#include <string>
#include <vector>

namespace gt::feeds {

struct MisQuote {
    Quote quote;                       // display_only = true, source = twse_mis, high/low 52W = last (not live)
    std::optional<core::Px> limit_up;  // u
    std::optional<core::Px> limit_down;  // w
    std::optional<core::Px> best_bid;  // first level of b
    std::optional<core::Px> best_ask;  // first level of a
    bool traded{false};                // z was a real trade price (not the bid / ask stand-in)
};

struct MisRequestItem {
    std::string code;
    bool otc{false};  // otc_ prefix instead of tse_
};

// _mis_float: "" / "-" / non-positive / garbage -> nullopt; "1050.0000_1045.0000_" -> first level.
std::optional<core::Px> mis_price(const FeedJson& raw);
std::vector<MisQuote> parse_twse_mis_payload(const FeedJson& payload, std::int64_t now_utc_ms);
std::string twse_mis_url(const std::vector<MisRequestItem>& items);

class TwseMisClient {
public:
    TwseMisClient(IHttpClient& http, const core::IClock& clock) : http_(http), clock_(clock) {}
    // code -> quote; {} on any transport / status / parse failure (callers back off).
    std::map<std::string, MisQuote> fetch(const std::vector<MisRequestItem>& items);

private:
    IHttpClient& http_;
    const core::IClock& clock_;
};

}  // namespace gt::feeds
