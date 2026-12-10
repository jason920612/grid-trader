// GridTrader route C - Phase 2 live stock universe & financial screener fetchers (see screener_fetcher.hpp).
// Strictly zero binary floats: all external numbers pass through parse_feed_json() -> exact fixed-point integers.
#include "market/feeds/screener_fetcher.hpp"

#include "core/fixed.hpp"
#include "core/text.hpp"
#include "market/feeds/feed_json_parse.hpp"

#include <algorithm>
#include <chrono>
#include <map>
#include <set>
#include <thread>

namespace gt::feeds {
namespace {

constexpr std::size_t kLargeFeedBodyBytes = std::size_t{20} << 20U;  // 20 MiB for TPEX_DAY (~13k rows)
constexpr int kFeedConnectTimeoutMs = 6000;
constexpr int kFeedTotalTimeoutMs = 20000;

bool stopping(const std::atomic<bool>* stop_flag) noexcept {
    return stop_flag != nullptr && stop_flag->load(std::memory_order_acquire);
}

std::string strip_commas(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (const char c : s) {
        if (c != ',' && c != ' ' && c != '\t' && c != '\r' && c != '\n' && c != '+') out.push_back(c);
    }
    return out;
}

// Parse a decimal string/number into 4dp Px raw.
std::optional<std::int64_t> parse_px4(const FeedJson& v) {
    const auto txt = number_text(v);
    if (!txt) return std::nullopt;
    const std::string clean = strip_commas(*txt);
    if (clean.empty() || clean == "-" || clean == "--" || clean == "N/A") return std::nullopt;
    if (const auto p = exact_px(clean)) return p->raw();
    return std::nullopt;
}

// Parse a decimal string/number directly into 2dp basis points (e.g. "18.52" -> 1852).
std::optional<std::int64_t> parse_bp2(const FeedJson& v) {
    const auto txt = number_text(v);
    if (!txt) return std::nullopt;
    const std::string clean = strip_commas(*txt);
    if (clean.empty() || clean == "-" || clean == "--" || clean == "N/A") return std::nullopt;
    const auto r = exact_ratio(clean);
    if (!r) return std::nullopt;
    return core::mul_div_or_throw(r->raw(), 1, 1'000'000, core::Round::HalfEven);
}

// Parse a Yahoo fractional ratio (e.g. 0.248 = 24.80%) into 2dp basis points (2480).
std::optional<std::int64_t> parse_frac_to_bp2(const FeedJson& v) {
    const auto txt = number_text(v);
    if (!txt) return std::nullopt;
    const std::string clean = strip_commas(*txt);
    if (clean.empty()) return std::nullopt;
    const auto r = exact_ratio(clean);
    if (!r) return std::nullopt;
    return core::mul_div_or_throw(r->raw(), 100, 1'000'000, core::Round::HalfEven);
}

std::optional<std::int64_t> parse_i64(const FeedJson& v) {
    const auto txt = number_text(v);
    if (!txt) return std::nullopt;
    const std::string clean = strip_commas(*txt);
    if (clean.empty() || clean == "-" || clean == "--") return std::nullopt;
    return py_int_of_float(clean);
}

std::string str_field(const FeedJson& obj, const char* key) {
    if (!obj.is_object() || !obj.contains(key) || !obj[key].is_string()) return {};
    return std::string(core::text::py_strip(obj[key].get<std::string>()));
}

// Map TWSE/TPEx 2-digit SecuritiesIndustryCode to canonical Traditional Chinese industry name.
std::string tw_industry_code_zh(std::string_view code) {
    static const std::map<std::string_view, const char*> kMap = {
        {"01", "水泥工業"}, {"02", "食品工業"}, {"03", "塑膠工業"}, {"04", "紡織纖維"},
        {"05", "電機機械"}, {"06", "電器電纜"}, {"08", "玻璃陶瓷"}, {"09", "造紙工業"},
        {"10", "鋼鐵工業"}, {"11", "橡膠工業"}, {"12", "汽車工業"}, {"14", "建材營造"},
        {"15", "航運業"}, {"16", "觀光餐旅"}, {"17", "金融保險業"}, {"18", "貿易百貨"},
        {"20", "其他"}, {"21", "化學工業"}, {"22", "生技醫療業"}, {"23", "油電燃氣業"},
        {"24", "半導體業"}, {"25", "電腦及週邊設備業"}, {"26", "光電業"}, {"27", "通信網路業"},
        {"28", "電子零組件業"}, {"29", "電子通路業"}, {"30", "資訊服務業"}, {"31", "其他電子業"},
        {"32", "文化創意業"}, {"33", "農業科技"}, {"34", "電子商務"}, {"35", "綠能環保"},
        {"36", "數位雲端"}, {"37", "運動休閒"}, {"38", "居家生活"},
    };
    const auto it = kMap.find(code);
    return it == kMap.end() ? std::string() : std::string(it->second);
}

// Keep real TW stocks (4 digits 1000..9999) and TW ETFs (00xxxx, incl. 00679B / 00980A); exclude warrants & ETNs.
bool is_valid_tw_screener_code(std::string_view sym, bool& is_etf) {
    if (sym.size() < 4 || sym.size() > 6) return false;
    if (sym.size() >= 4 && sym[0] == '0' && sym[1] == '0') {
        // 0050, 006208, 00679B, 00980A, etc. (exclude 02xxxx ETNs and 03xxxx+ warrants)
        for (std::size_t i = 0; i < sym.size(); ++i) {
            const char c = sym[i];
            const bool digit = c >= '0' && c <= '9';
            const bool last_alpha = (i + 1 == sym.size()) && (c >= 'A' && c <= 'Z');
            if (!digit && !last_alpha) return false;
        }
        is_etf = true;
        return true;
    }
    if (sym.size() == 4) {
        if (sym[0] < '1' || sym[0] > '9') return false;
        for (const char c : sym) {
            if (c < '0' || c > '9') return false;
        }
        is_etf = false;
        return true;
    }
    return false;
}

std::string yahoo_us_ticker(const std::string& sym) {
    std::string out = sym;
    for (char& c : out) {
        if (c == '.') c = '-';
    }
    return out;
}

void compute_derived_roe(storage::ScreenerStock& r) {
    if (!r.roe_bp && r.pe_bp && *r.pe_bp > 0 && r.pb_bp && *r.pb_bp > 0) {
        const std::int64_t roe = core::mul_div_or_throw(*r.pb_bp, 10'000, *r.pe_bp, core::Round::HalfEven);
        if (roe > -50'000 && roe < 50'000) r.roe_bp = roe;
    }
}

std::optional<FeedJson> fetch_open_json(IHttpClient& http, const std::string& url, const std::atomic<bool>* stop_flag,
                                        std::size_t max_bytes = kLargeFeedBodyBytes) {
    HttpRequestSpec rq;
    rq.url = url;
    rq.headers = {{"User-Agent", std::string(kLongUserAgent)}, {"Accept", "application/json"}};
    rq.connect_timeout_ms = kFeedConnectTimeoutMs;
    rq.total_timeout_ms = kFeedTotalTimeoutMs;
    rq.max_body_bytes = max_bytes;
    rq.cancel_flag = stop_flag;
    const HttpResult r = http.perform(rq);
    if (!r.ok_200()) return std::nullopt;
    try {
        return parse_feed_json(r.body);
    } catch (const FeedParseError&) {
        return std::nullopt;
    }
}

struct YahooAuth {
    std::string cookie;
    std::string crumb;
    bool ok() const noexcept { return !cookie.empty() && !crumb.empty(); }
};

YahooAuth fetch_yahoo_auth(IHttpClient& http, const std::atomic<bool>* stop_flag) {
    YahooAuth a;
    if (stopping(stop_flag)) return a;
    HttpRequestSpec c1;
    c1.url = "https://fc.yahoo.com";
    c1.headers = {{"User-Agent", std::string(kLongUserAgent)}};
    c1.connect_timeout_ms = 5000;
    c1.total_timeout_ms = 8000;
    c1.cancel_flag = stop_flag;
    const HttpResult r1 = http.perform(c1);
    for (const auto& ck : r1.set_cookies) {
        if (!a.cookie.empty()) a.cookie += "; ";
        a.cookie += ck;
    }
    if (a.cookie.empty() || stopping(stop_flag)) return a;

    HttpRequestSpec c2;
    c2.url = "https://query1.finance.yahoo.com/v1/test/getcrumb";
    c2.headers = {{"User-Agent", std::string(kLongUserAgent)}, {"Cookie", a.cookie}};
    c2.connect_timeout_ms = 5000;
    c2.total_timeout_ms = 8000;
    c2.cancel_flag = stop_flag;
    const HttpResult r2 = http.perform(c2);
    if (r2.ok_200()) {
        const std::string cr = std::string(core::text::py_strip(r2.body));
        if (!cr.empty() && cr.size() < 64 && cr.find('<') == std::string::npos) a.crumb = cr;
    }
    return a;
}

bool apply_yahoo_v7_batch(IHttpClient& http, const YahooAuth& auth, const std::vector<std::string>& yahoo_tickers,
                          std::map<std::string, storage::ScreenerStock*>& by_yahoo_ticker,
                          const std::atomic<bool>* stop_flag) {
    if (!auth.ok() || yahoo_tickers.empty()) return false;
    bool all_chunks_ok = true;
    constexpr std::size_t kChunk = 50;
    for (std::size_t start = 0; start < yahoo_tickers.size(); start += kChunk) {
        if (stopping(stop_flag)) return false;
        std::string joined;
        const std::size_t end = std::min(start + kChunk, yahoo_tickers.size());
        for (std::size_t i = start; i < end; ++i) {
            if (i > start) joined.push_back(',');
            joined += yahoo_tickers[i];
        }
        HttpRequestSpec rq;
        rq.url = "https://query1.finance.yahoo.com/v7/finance/quote?symbols=" + url_quote(joined, ",.-") +
                 "&crumb=" + url_quote(auth.crumb);
        rq.headers = {{"User-Agent", std::string(kLongUserAgent)}, {"Cookie", auth.cookie}, {"Accept", "application/json"}};
        rq.connect_timeout_ms = 5000;
        rq.total_timeout_ms = 12000;
        rq.cancel_flag = stop_flag;
        const HttpResult res = http.perform(rq);
        if (!res.ok_200()) {
            all_chunks_ok = false;
            continue;
        }
        FeedJson doc;
        try {
            doc = parse_feed_json(res.body);
        } catch (const FeedParseError&) {
            all_chunks_ok = false;
            continue;
        }
        if (!doc.contains("quoteResponse") || !doc["quoteResponse"].contains("result") ||
            !doc["quoteResponse"]["result"].is_array()) {
            all_chunks_ok = false;
            continue;
        }
        for (const auto& q : doc["quoteResponse"]["result"]) {
            if (!q.is_object()) continue;
            const std::string sym = core::text::ascii_upper(str_field(q, "symbol"));
            const auto it = by_yahoo_ticker.find(sym);
            if (it == by_yahoo_ticker.end() || it->second == nullptr) continue;
            storage::ScreenerStock& row = *it->second;
            if (q.contains("regularMarketPrice")) {
                if (auto p = parse_px4(q["regularMarketPrice"]); p && *p > 0) row.price_raw = *p;
            }
            if (q.contains("regularMarketChangePercent")) {
                if (auto c = parse_bp2(q["regularMarketChangePercent"])) row.change_pct_bp = *c;
            }
            if (q.contains("fiftyTwoWeekHigh")) {
                if (auto h = parse_px4(q["fiftyTwoWeekHigh"]); h && *h > 0) {
                    row.high_52w_raw = *h;
                    if (row.price_raw && *row.price_raw > 0) {
                        const std::int64_t diff = *row.price_raw - *h;
                        const std::int64_t dd = core::mul_div_or_throw(diff, 10'000, *h, core::Round::HalfEven);
                        row.drawdown_52w_bp = dd > 0 ? 0 : dd;
                    }
                }
            }
            if (row.market == core::Market::US) {
                if (q.contains("trailingPE")) {
                    if (auto pe = parse_bp2(q["trailingPE"]); pe && *pe > 0) row.pe_bp = *pe;
                }
                if (q.contains("priceToBook")) {
                    if (auto pb = parse_bp2(q["priceToBook"]); pb && *pb > 0) row.pb_bp = *pb;
                }
                if (q.contains("dividendYield")) {
                    if (auto dy = parse_bp2(q["dividendYield"]); dy && *dy >= 0) row.dividend_yield_bp = *dy;
                } else if (q.contains("trailingAnnualDividendYield")) {
                    if (auto dy = parse_frac_to_bp2(q["trailingAnnualDividendYield"]); dy && *dy >= 0) {
                        row.dividend_yield_bp = *dy;
                    }
                }
                if (q.contains("marketCap")) {
                    if (auto mc = parse_i64(q["marketCap"]); mc && *mc > 0) row.market_cap_m = *mc / 1'000'000;
                }
                if (q.contains("regularMarketVolume")) {
                    if (auto vol = parse_i64(q["regularMarketVolume"]); vol && *vol >= 0) row.volume = *vol;
                }
                compute_derived_roe(row);
            }
        }
    }
    return all_chunks_ok;
}

}  // namespace

ScreenerFetchResult fetch_tw_screener_universe(IHttpClient& http, const std::string& now_iso,
                                               const std::atomic<bool>* stop_flag) {
    ScreenerFetchResult res;
    std::map<std::string, storage::ScreenerStock> by_sym;
    std::map<std::string, std::int64_t> issued_shares;

    const auto ensure_row = [&](const std::string& raw_code, const std::string& name, const char* exch)
        -> storage::ScreenerStock* {
        const std::string sym = core::text::ascii_upper(core::text::py_strip(raw_code));
        bool is_etf = false;
        if (!is_valid_tw_screener_code(sym, is_etf)) return nullptr;
        auto& r = by_sym[sym];
        if (r.symbol.empty()) {
            r.market = core::Market::TW;
            r.symbol = sym;
            r.asset_type = is_etf ? "etf" : "stock";
            r.exchange = exch;
            if (is_etf) r.sector = (!sym.empty() && sym.back() == 'B') ? "債券ETF" : "ETF";
            r.updated_at = now_iso;
        }
        if (!name.empty() && r.name.empty()) r.name = name;
        return &r;
    };

    bool twse_day_ok = false;
    bool twse_val_ok = false;
    bool twse_info_ok = false;
    bool twse_rev_ok = false;
    bool twse_gm_ok = false;
    bool tpex_day_ok = false;
    bool tpex_val_ok = false;
    bool tpex_info_ok = false;
    bool tpex_rev_ok = false;
    bool tpex_gm_ok = false;

    // 1. TWSE daily close quotes (all listed stocks + ETFs)
    if (!stopping(stop_flag)) {
        if (const auto doc = fetch_open_json(http, "https://openapi.twse.com.tw/v1/exchangeReport/STOCK_DAY_ALL", stop_flag);
            doc && doc->is_array()) {
            twse_day_ok = !doc->empty();
            for (const auto& item : *doc) {
                auto* r = ensure_row(str_field(item, "Code"), str_field(item, "Name"), "TWSE");
                if (!r) continue;
                const auto close = item.contains("ClosingPrice") ? parse_px4(item["ClosingPrice"]) : std::nullopt;
                const auto chg = item.contains("Change") ? parse_px4(item["Change"]) : std::nullopt;
                if (close && *close > 0) {
                    r->price_raw = *close;
                    if (chg) {
                        const std::int64_t prev = *close - *chg;
                        if (prev > 0) r->change_pct_bp = core::mul_div_or_throw(*chg, 10'000, prev, core::Round::HalfEven);
                    }
                }
                if (item.contains("TradeVolume")) r->volume = parse_i64(item["TradeVolume"]);
            }
        }
    }

    // 2. TWSE PE / PB / Dividend Yield
    if (!stopping(stop_flag)) {
        if (const auto doc = fetch_open_json(http, "https://openapi.twse.com.tw/v1/exchangeReport/BWIBBU_ALL", stop_flag);
            doc && doc->is_array()) {
            twse_val_ok = !doc->empty();
            for (const auto& item : *doc) {
                auto* r = ensure_row(str_field(item, "Code"), str_field(item, "Name"), "TWSE");
                if (!r) continue;
                if (item.contains("PEratio")) {
                    if (auto pe = parse_bp2(item["PEratio"]); pe && *pe > 0) r->pe_bp = *pe;
                }
                if (item.contains("PBratio")) {
                    if (auto pb = parse_bp2(item["PBratio"]); pb && *pb > 0) r->pb_bp = *pb;
                }
                if (item.contains("DividendYield")) {
                    if (auto dy = parse_bp2(item["DividendYield"]); dy && *dy >= 0) r->dividend_yield_bp = *dy;
                }
                compute_derived_roe(*r);
            }
        }
    }

    // 3. TWSE company basics (industry code + issued common shares for Market Cap)
    if (!stopping(stop_flag)) {
        if (const auto doc = fetch_open_json(http, "https://openapi.twse.com.tw/v1/opendata/t187ap03_L", stop_flag);
            doc && doc->is_array()) {
            twse_info_ok = !doc->empty();
            for (const auto& item : *doc) {
                auto* r = ensure_row(str_field(item, "公司代號"), str_field(item, "公司簡稱"), "TWSE");
                if (!r) continue;
                const std::string ind = tw_industry_code_zh(str_field(item, "產業別"));
                if (!ind.empty() && r->asset_type != "etf") r->sector = ind;
                if (item.contains("已發行普通股數或TDR原股發行股數")) {
                    if (auto sh = parse_i64(item["已發行普通股數或TDR原股發行股數"]); sh && *sh > 0) {
                        issued_shares[r->symbol] = *sh;
                    }
                }
            }
        }
    }

    // 4. TWSE monthly revenue YoY% + Chinese industry label
    if (!stopping(stop_flag)) {
        if (const auto doc = fetch_open_json(http, "https://openapi.twse.com.tw/v1/opendata/t187ap05_L", stop_flag);
            doc && doc->is_array()) {
            twse_rev_ok = !doc->empty();
            for (const auto& item : *doc) {
                auto* r = ensure_row(str_field(item, "公司代號"), str_field(item, "公司名稱"), "TWSE");
                if (!r) continue;
                const std::string ind = str_field(item, "產業別");
                if (!ind.empty() && r->asset_type != "etf") r->sector = ind;
                if (item.contains("營業收入-去年同月增減(%)")) {
                    if (auto yoy = parse_bp2(item["營業收入-去年同月增減(%)"])) r->revenue_yoy_bp = *yoy;
                }
            }
        }
    }

    // 5. TWSE profitability analysis (Gross Margin %)
    if (!stopping(stop_flag)) {
        if (const auto doc = fetch_open_json(http, "https://openapi.twse.com.tw/v1/opendata/t187ap17_L", stop_flag);
            doc && doc->is_array()) {
            twse_gm_ok = !doc->empty();
            for (const auto& item : *doc) {
                auto* r = ensure_row(str_field(item, "公司代號"), str_field(item, "公司名稱"), "TWSE");
                if (!r) continue;
                if (item.contains("毛利率(%)(營業毛利)/(營業收入)")) {
                    if (auto gm = parse_bp2(item["毛利率(%)(營業毛利)/(營業收入)"])) r->gross_margin_bp = *gm;
                }
            }
        }
    }

    // 6. TPEx daily close quotes (OTC stocks + OTC bond/stock ETFs; warrants filtered out)
    if (!stopping(stop_flag)) {
        if (const auto doc = fetch_open_json(http, "https://www.tpex.org.tw/openapi/v1/tpex_mainboard_daily_close_quotes", stop_flag);
            doc && doc->is_array()) {
            tpex_day_ok = !doc->empty();
            for (const auto& item : *doc) {
                auto* r = ensure_row(str_field(item, "SecuritiesCompanyCode"), str_field(item, "CompanyName"), "TPEX");
                if (!r) continue;
                const auto close = item.contains("Close") ? parse_px4(item["Close"]) : std::nullopt;
                const auto chg = item.contains("Change") ? parse_px4(item["Change"]) : std::nullopt;
                if (close && *close > 0) {
                    r->price_raw = *close;
                    if (chg) {
                        const std::int64_t prev = *close - *chg;
                        if (prev > 0) r->change_pct_bp = core::mul_div_or_throw(*chg, 10'000, prev, core::Round::HalfEven);
                    }
                }
                if (item.contains("TradingShares")) r->volume = parse_i64(item["TradingShares"]);
            }
        }
    }

    // 7. TPEx PE / PB / Dividend Yield
    if (!stopping(stop_flag)) {
        if (const auto doc = fetch_open_json(http, "https://www.tpex.org.tw/openapi/v1/tpex_mainboard_peratio_analysis", stop_flag);
            doc && doc->is_array()) {
            tpex_val_ok = !doc->empty();
            for (const auto& item : *doc) {
                auto* r = ensure_row(str_field(item, "SecuritiesCompanyCode"), str_field(item, "CompanyName"), "TPEX");
                if (!r) continue;
                if (item.contains("PriceEarningRatio")) {
                    if (auto pe = parse_bp2(item["PriceEarningRatio"]); pe && *pe > 0) r->pe_bp = *pe;
                }
                if (item.contains("PriceBookRatio")) {
                    if (auto pb = parse_bp2(item["PriceBookRatio"]); pb && *pb > 0) r->pb_bp = *pb;
                }
                if (item.contains("YieldRatio")) {
                    if (auto dy = parse_bp2(item["YieldRatio"]); dy && *dy >= 0) r->dividend_yield_bp = *dy;
                }
                compute_derived_roe(*r);
            }
        }
    }

    // 8. TPEx company basics (industry + issued shares) & monthly revenue YoY%
    if (!stopping(stop_flag)) {
        if (const auto doc = fetch_open_json(http, "https://www.tpex.org.tw/openapi/v1/mopsfin_t187ap03_O", stop_flag);
            doc && doc->is_array()) {
            tpex_info_ok = !doc->empty();
            for (const auto& item : *doc) {
                auto* r = ensure_row(str_field(item, "SecuritiesCompanyCode"), str_field(item, "CompanyAbbreviation"), "TPEX");
                if (!r) continue;
                const std::string ind = tw_industry_code_zh(str_field(item, "SecuritiesIndustryCode"));
                if (!ind.empty() && r->asset_type != "etf") r->sector = ind;
                if (item.contains("IssueShares")) {
                    if (auto sh = parse_i64(item["IssueShares"]); sh && *sh > 0) issued_shares[r->symbol] = *sh;
                }
            }
        }
    }
    if (!stopping(stop_flag)) {
        if (const auto doc = fetch_open_json(http, "https://www.tpex.org.tw/openapi/v1/mopsfin_t187ap05_O", stop_flag);
            doc && doc->is_array()) {
            tpex_rev_ok = !doc->empty();
            for (const auto& item : *doc) {
                auto* r = ensure_row(str_field(item, "公司代號"), str_field(item, "公司名稱"), "TPEX");
                if (!r) continue;
                const std::string ind = str_field(item, "產業別");
                if (!ind.empty() && r->asset_type != "etf") r->sector = ind;
                if (item.contains("營業收入-去年同月增減(%)")) {
                    if (auto yoy = parse_bp2(item["營業收入-去年同月增減(%)"])) r->revenue_yoy_bp = *yoy;
                }
            }
        }
    }
    if (!stopping(stop_flag)) {
        if (const auto doc = fetch_open_json(http, "https://www.tpex.org.tw/openapi/v1/mopsfin_t187ap06_O_ci", stop_flag);
            doc && doc->is_array()) {
            tpex_gm_ok = !doc->empty();
            for (const auto& item : *doc) {
                auto* r = ensure_row(str_field(item, "SecuritiesCompanyCode"), str_field(item, "CompanyName"), "TPEX");
                if (!r) continue;
                const auto rev = item.contains("營業收入") ? parse_i64(item["營業收入"]) : std::nullopt;
                const auto gp = item.contains("營業毛利（毛損）淨額") ? parse_i64(item["營業毛利（毛損）淨額"])
                                                                       : (item.contains("營業毛利（毛損）")
                                                                              ? parse_i64(item["營業毛利（毛損）"])
                                                                              : std::nullopt);
                if (rev && *rev > 0 && gp) {
                    r->gross_margin_bp = core::mul_div_or_throw(*gp, 10'000, *rev, core::Round::HalfEven);
                }
            }
        }
    }

    // R2 P2-2: reject if ANY core endpoint in a market that returned data failed (not just when daily quotes succeeded).
    if (stopping(stop_flag)) {
        res.error = "已中止台股清單更新";
        return res;
    }
    const bool twse_core_ok = twse_day_ok && twse_val_ok && twse_info_ok;
    const bool tpex_core_ok = tpex_day_ok && tpex_val_ok && tpex_info_ok;
    const bool twse_any = twse_day_ok || twse_val_ok || twse_info_ok;
    const bool tpex_any = tpex_day_ok || tpex_val_ok || tpex_info_ok;
    const bool twse_partial = twse_any && !twse_core_ok;
    const bool tpex_partial = tpex_any && !tpex_core_ok;
    if ((!twse_core_ok && !tpex_core_ok) || twse_partial || tpex_partial || by_sym.empty()) {
        res.error = "TWSE / TPEx OpenAPI 核心端點暫時不完整，已略過覆寫以保留完整快取";
        return res;
    }

    // Compute exact Market Cap (TWD millions) = Close (4dp) * IssuedShares / (10^4 * 10^6)
    // P2-3: leave unknown stock sector empty so ScreenerStore preserves any prior valid industry label.
    // P3-13: skip TDR codes (91xx) whose issued share field reflects foreign parent shares, not TDR units.
    for (auto& [sym, r] : by_sym) {
        if (r.sector.empty() && r.asset_type == "etf") r.sector = "ETF";
        const bool is_tdr = sym.size() == 4 && sym[0] == '9' && sym[1] == '1';
        if (!is_tdr && r.price_raw && *r.price_raw > 0) {
            if (const auto it = issued_shares.find(sym); it != issued_shares.end() && it->second > 0) {
                r.market_cap_m = core::mul_div_or_throw(*r.price_raw, it->second, 10'000'000'000LL, core::Round::HalfEven);
            }
        }
    }

    // Optional lightweight 52W High / Drawdown enrichment for top 250 TW stocks + ETFs (5 Yahoo v7 batch calls).
    bool tw_52w_ok = false;
    if (!stopping(stop_flag)) {
        const YahooAuth yauth = fetch_yahoo_auth(http, stop_flag);
        if (yauth.ok() && !stopping(stop_flag)) {
            std::vector<storage::ScreenerStock*> ranked;
            ranked.reserve(by_sym.size());
            for (auto& [sym, r] : by_sym) ranked.push_back(&r);
            std::sort(ranked.begin(), ranked.end(), [](const auto* a, const auto* b) {
                const std::int64_t ma = a->market_cap_m.value_or(0);
                const std::int64_t mb = b->market_cap_m.value_or(0);
                if (ma != mb) return ma > mb;
                return a->volume.value_or(0) > b->volume.value_or(0);
            });
            const std::size_t cap = std::min<std::size_t>(ranked.size(), 250);
            std::vector<std::string> ysyms;
            std::map<std::string, storage::ScreenerStock*> ymap;
            ysyms.reserve(cap);
            for (std::size_t i = 0; i < cap; ++i) {
                const std::string yt = ranked[i]->symbol + (ranked[i]->exchange == "TPEX" ? ".TWO" : ".TW");
                ysyms.push_back(yt);
                ymap[yt] = ranked[i];
            }
            tw_52w_ok = apply_yahoo_v7_batch(http, yauth, ysyms, ymap, stop_flag);
        }
    }

    if (stopping(stop_flag)) {
        res.error = "已中止台股清單更新";
        return res;
    }
    res.refreshed_mask.price_vol = true;
    res.refreshed_mask.valuation = true;
    res.refreshed_mask.drawdown_52w = tw_52w_ok;
    res.refreshed_mask.growth_margin = (!twse_core_ok || (twse_rev_ok && twse_gm_ok)) &&
                                       (!tpex_core_ok || (tpex_rev_ok && tpex_gm_ok));
    res.rows.reserve(by_sym.size());
    for (auto& [sym, r] : by_sym) res.rows.push_back(std::move(r));
    res.ok = true;
    return res;
}

ScreenerFetchResult fetch_us_screener_universe(IHttpClient& http, const std::vector<storage::ScreenerStock>& seed_universe,
                                               const std::string& now_iso, const std::atomic<bool>* stop_flag) {
    ScreenerFetchResult res;
    if (seed_universe.empty()) {
        res.error = "美股選股種子清單為空";
        return res;
    }
    const YahooAuth auth = fetch_yahoo_auth(http, stop_flag);
    if (!auth.ok()) {
        res.error = stopping(stop_flag) ? "已中止美股清單更新" : "無法取得 Yahoo Finance 驗證金鑰（稍後將自動重試）";
        return res;
    }

    res.rows = seed_universe;
    std::vector<std::string> tickers;
    std::map<std::string, storage::ScreenerStock*> by_ticker;
    tickers.reserve(res.rows.size());
    for (auto& r : res.rows) {
        r.updated_at = now_iso;
        const std::string yt = yahoo_us_ticker(r.symbol);
        tickers.push_back(yt);
        by_ticker[yt] = &r;
    }
    const bool v7_all_ok = apply_yahoo_v7_batch(http, auth, tickers, by_ticker, stop_flag);

    // Enrich top 90 US stocks (by market cap) with Yahoo v10 financialData (Revenue YoY%, Gross Margin%, ROE%).
    std::vector<storage::ScreenerStock*> stocks;
    for (auto& r : res.rows) {
        if (r.asset_type == "stock") stocks.push_back(&r);
    }
    std::sort(stocks.begin(), stocks.end(), [](const auto* a, const auto* b) {
        return a->market_cap_m.value_or(0) > b->market_cap_m.value_or(0);
    });
    const std::size_t enrich_cap = std::min<std::size_t>(stocks.size(), 90);
    int consec_err = 0;
    bool v10_aborted = false;
    int v10_ok_cnt = 0;
    for (std::size_t i = 0; i < enrich_cap && consec_err < 5; ++i) {
        if (stopping(stop_flag)) break;
        storage::ScreenerStock& r = *stocks[i];
        HttpRequestSpec rq;
        rq.url = "https://query1.finance.yahoo.com/v10/finance/quoteSummary/" + url_quote(yahoo_us_ticker(r.symbol)) +
                 "?modules=financialData&crumb=" + url_quote(auth.crumb);
        rq.headers = {{"User-Agent", std::string(kLongUserAgent)}, {"Cookie", auth.cookie}, {"Accept", "application/json"}};
        rq.connect_timeout_ms = 4000;
        rq.total_timeout_ms = 8000;
        rq.cancel_flag = stop_flag;
        const HttpResult hr = http.perform(rq);
        if (!hr.ok_200()) {
            ++consec_err;
            if (hr.status == 429) {
                v10_aborted = true;
                break;
            }
            continue;
        }
        consec_err = 0;
        ++v10_ok_cnt;
        try {
            const FeedJson doc = parse_feed_json(hr.body);
            if (!doc.contains("quoteSummary") || !doc["quoteSummary"].contains("result") ||
                !doc["quoteSummary"]["result"].is_array() || doc["quoteSummary"]["result"].empty()) {
                continue;
            }
            const auto& root = doc["quoteSummary"]["result"][0];
            if (!root.is_object() || !root.contains("financialData") || !root["financialData"].is_object()) continue;
            const auto& fd = root["financialData"];
            const auto read_raw_frac = [&](const char* k) -> std::optional<std::int64_t> {
                if (!fd.contains(k) || !fd[k].is_object() || !fd[k].contains("raw")) return std::nullopt;
                return parse_frac_to_bp2(fd[k]["raw"]);
            };
            if (auto rev = read_raw_frac("revenueGrowth")) r.revenue_yoy_bp = *rev;
            if (auto gm = read_raw_frac("grossMargins")) r.gross_margin_bp = *gm;
            if (auto roe = read_raw_frac("returnOnEquity")) r.roe_bp = *roe;
        } catch (const FeedParseError&) {
            continue;
        }
        if (i + 1 < enrich_cap && !stopping(stop_flag)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(80));
        }
    }
    if (consec_err >= 5) v10_aborted = true;

    if (stopping(stop_flag)) {
        res.ok = false;
        res.error = "已中止美股清單更新";
        return res;
    }
    int priced = 0;
    for (const auto& r : res.rows) {
        if (r.price_raw && *r.price_raw > 0) ++priced;
    }
    // R2 P2-2: only overwrite column groups whose upstream succeeded completely; coalesce any failed group!
    res.refreshed_mask.price_vol = v7_all_ok;
    res.refreshed_mask.valuation = v7_all_ok;
    res.refreshed_mask.drawdown_52w = v7_all_ok;
    res.refreshed_mask.growth_margin = !v10_aborted && v10_ok_cnt > 0;
    res.ok = priced > 0;
    if (!res.ok) res.error = "美股財報報價更新未取得有效資料";
    return res;
}

}  // namespace gt::feeds
