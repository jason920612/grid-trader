// GridTrader route C - FinMind / Stooq fallback daily bars (see free_history.hpp).
#include "market/feeds/free_history.hpp"

#include "core/text.hpp"
#include "market/feeds/feed_json_parse.hpp"

namespace gt::feeds {
namespace {

std::optional<core::Px> px2(std::string_view text) {
    if (!py_float_is_finite(text)) return std::nullopt;
    return py_round_px(text, 2);
}

std::string strip_tw_suffix(std::string sym) {
    sym = core::text::ascii_upper(core::text::py_strip(sym));
    for (const std::string_view suf : {std::string_view(".TWO"), std::string_view(".TW")}) {
        if (sym.size() > suf.size() && sym.compare(sym.size() - suf.size(), suf.size(), suf) == 0) {
            return sym.substr(0, sym.size() - suf.size());
        }
    }
    return sym;
}

HttpRequestSpec history_request(std::string url) {
    HttpRequestSpec rq;
    rq.url = std::move(url);
    rq.headers = {{"User-Agent", std::string(kLongUserAgent)}};
    rq.connect_timeout_ms = 3000;
    rq.total_timeout_ms = 12'000;
    rq.max_body_bytes = std::size_t{12} << 20U;  // multi-year daily history (FinMind / TWSE / TPEx): per-feed cap
    return rq;
}

}  // namespace

std::vector<KBar> parse_finmind_payload(std::string_view body) {
    std::vector<KBar> bars;
    FeedJson doc;
    try {
        doc = parse_feed_json(body);
    } catch (const FeedParseError&) {
        return bars;
    }
    if (!doc.is_object() || !doc.contains("data") || !doc["data"].is_array()) return bars;
    for (const FeedJson& row : doc["data"]) {
        if (!row.is_object()) continue;
        const auto text = [&row](const char* k) -> std::string {
            const auto it = row.find(k);
            return it == row.end() ? std::string("0") : number_text(*it).value_or("0");
        };
        const auto date = row.find("date");
        if (date == row.end() || !date->is_string()) continue;
        const auto o = px2(text("open")), h = px2(text("max")), l = px2(text("min")), c = px2(text("close"));
        const auto v = py_int_of_float(text("Trading_Volume"));
        if (!o || !h || !l || !c || !v) continue;
        bars.push_back(KBar{date->get<std::string>().substr(0, 10), *o, *h, *l, *c, *v});
    }
    return sanitize_kbars(bars);
}

std::vector<KBar> parse_stooq_csv(std::string_view body) {
    std::vector<KBar> bars;
    if (core::text::ascii_lower(body.substr(0, 4)) != "date") return bars;
    std::size_t pos = body.find('\n');
    while (pos != std::string_view::npos && pos + 1 < body.size()) {
        const std::size_t next = body.find('\n', pos + 1);
        std::string_view line = body.substr(pos + 1, next == std::string_view::npos ? std::string_view::npos : next - pos - 1);
        pos = next;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        std::vector<std::string> cols;
        std::size_t s = 0;
        while (true) {
            const std::size_t comma = line.find(',', s);
            cols.emplace_back(line.substr(s, comma == std::string_view::npos ? std::string_view::npos : comma - s));
            if (comma == std::string_view::npos) break;
            s = comma + 1;
        }
        if (cols.size() < 5) continue;
        const auto o = px2(cols[1]), h = px2(cols[2]), l = px2(cols[3]), c = px2(cols[4]);
        const std::int64_t v = cols.size() > 5 ? py_int_of_float(cols[5]).value_or(0) : 0;
        if (!o || !h || !l || !c) continue;
        bars.push_back(KBar{cols[0], *o, *h, *l, *c, v});
    }
    return sanitize_kbars(bars);
}

std::vector<KBar> fetch_finmind_tw_daily(IHttpClient& http, const std::string& symbol) {
    const std::string code = strip_tw_suffix(symbol);
    if (code.empty()) return {};
    const HttpResult r = http.perform(history_request(
        "https://api.finmindtrade.com/api/v4/data?" +
        build_query({{"dataset", "TaiwanStockPrice"}, {"data_id", code}, {"start_date", "1990-01-01"}})));
    return r.ok_200() ? parse_finmind_payload(r.body) : std::vector<KBar>{};
}

std::vector<KBar> fetch_stooq_us_daily(IHttpClient& http, const std::string& symbol) {
    std::string s = core::text::ascii_lower(core::text::py_strip(symbol));
    for (char& ch : s) {
        if (ch == '.') ch = '-';
    }
    if (s.empty()) return {};
    const HttpResult r = http.perform(history_request("https://stooq.com/q/d/l/?s=" + url_quote(s + ".us") + "&i=d"));
    return r.ok_200() ? parse_stooq_csv(r.body) : std::vector<KBar>{};
}

std::vector<NamedFetcher> default_history_fallbacks(IHttpClient& http, core::Market market) {
    switch (market) {
        case core::Market::TW:
            return {NamedFetcher{"finmind", [&http](const std::string& s) { return fetch_finmind_tw_daily(http, s); }}};
        case core::Market::US:
            return {NamedFetcher{"stooq", [&http](const std::string& s) { return fetch_stooq_us_daily(http, s); }}};
    }
    return {};
}

}  // namespace gt::feeds
