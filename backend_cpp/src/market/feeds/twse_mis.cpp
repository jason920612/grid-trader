// GridTrader route C - TWSE MIS quotes (see twse_mis.hpp).
#include "market/feeds/twse_mis.hpp"

#include "core/text.hpp"

namespace gt::feeds {

std::optional<core::Px> mis_price(const FeedJson& raw) {
    std::string s;
    if (raw.is_string()) s = raw.get<std::string>();
    else if (const auto t = number_text(raw)) s = *t;
    s = std::string(core::text::py_strip(s));
    if (s.empty() || s == "-") return std::nullopt;
    const std::size_t us = s.find('_');
    if (us != std::string::npos) s = s.substr(0, us);
    const auto px = exact_px(s);
    if (!px || !px->is_positive()) return std::nullopt;
    return *px;
}

std::vector<MisQuote> parse_twse_mis_payload(const FeedJson& payload, std::int64_t now_utc_ms) {
    std::vector<MisQuote> out;
    if (!payload.is_object()) return out;
    const auto it = payload.find("msgArray");
    if (it == payload.end() || !it->is_array()) return out;
    const auto field = [](const FeedJson& row, const char* key) -> std::optional<core::Px> {
        const auto f = row.find(key);
        return f == row.end() ? std::nullopt : mis_price(*f);
    };
    for (const FeedJson& row : *it) {
        if (!row.is_object()) continue;
        const auto c = row.find("c");
        if (c == row.end() || !c->is_string()) continue;
        const std::string code = core::text::ascii_upper(core::text::py_strip(c->get<std::string>()));
        if (code.empty()) continue;
        MisQuote m;
        m.best_bid = field(row, "b");
        m.best_ask = field(row, "a");
        m.limit_up = field(row, "u");
        m.limit_down = field(row, "w");
        const auto prev = field(row, "y");
        std::optional<core::Px> last = field(row, "z");
        m.traded = last.has_value();
        if (!last) last = m.best_bid ? m.best_bid : m.best_ask;  // display only stand-in
        if (!last) continue;
        std::int64_t ts = 0;
        if (const auto tl = row.find("tlong"); tl != row.end()) {
            if (const auto t = number_text(*tl)) {
                if (const auto ms = py_int_of_float(*t); ms && *ms > 0 && *ms <= now_utc_ms) ts = *ms;
            }
        }
        Quote& q = m.quote;
        q.symbol = code;
        q.price = r2(*last);
        q.prev_close = prev ? r2(*prev) : r2(*last);
        q.change_pct = prev ? pct_change(*last, *prev) : core::Ratio{};
        q.high_52w = r2(*last);
        q.low_52w = r2(*last);
        q.drawdown_pct = core::Ratio{};
        q.ts_utc_ms = ts;
        q.source = QuoteSource::TwseMis;
        q.origin = QuoteOrigin::Snapshot;  // display only: never tradable anyway
        q.is_stale = ts == 0 || now_utc_ms - ts > 900'000;
        q.high_52w_is_live = false;
        q.rth_session_ready = !q.is_stale && field(row, "o").has_value();
        q.display_only = true;
        out.push_back(std::move(m));
    }
    return out;
}

std::string twse_mis_url(const std::vector<MisRequestItem>& items) {
    std::string ex;
    for (std::size_t i = 0; i < items.size() && i < 50; ++i) {
        if (!ex.empty()) ex.push_back('|');
        ex += (items[i].otc ? "otc_" : "tse_") + items[i].code + ".tw";
    }
    return "https://mis.twse.com.tw/stock/api/getStockInfo.jsp?ex_ch=" + url_quote(ex, "|_") + "&json=1&delay=0";
}

std::map<std::string, MisQuote> TwseMisClient::fetch(const std::vector<MisRequestItem>& items) {
    std::map<std::string, MisQuote> out;
    if (items.empty()) return out;
    HttpRequestSpec rq;
    rq.url = twse_mis_url(items);
    rq.headers = {{"User-Agent", std::string(kLongUserAgent)}};
    rq.total_timeout_ms = 5000;
    const HttpResult r = http_.perform(rq);
    if (!r.ok_200()) return out;
    try {
        for (MisQuote& m : parse_twse_mis_payload(parse_feed_json(r.body), clock_.now_utc_ms())) {
            out[m.quote.symbol] = std::move(m);
        }
    } catch (const FeedParseError&) {
        out.clear();
    }
    return out;
}

}  // namespace gt::feeds
