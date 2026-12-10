// M3 free market-data feeds, fully offline (scripted MockHttp, zero network): exact JSON float boundary, Yahoo chart
// (52W strictly 1 year, TW suffix fallback + memory, cooldowns / breaker), TWSE MIS (display only), TWSE
// holidaySchedule + TWT48U + TPEx ex-rights, FinMind / Stooq, MarketDataProvider cache / fallback / overrides /
// stitching / long history (fallback consistency, split guard, quiet zero-network path).
#include "doctest_include.hpp"

#include "core/civil_time.hpp"
#include "m3_mock_http.hpp"
#include "market/feeds/free_history.hpp"
#include "market/feeds/market_data_provider.hpp"
#include "market/feeds/tpex_openapi.hpp"
#include "market/feeds/twse_mis.hpp"
#include "market/feeds/twse_openapi.hpp"

#include <filesystem>
#include <random>

using namespace gt;
using m3test::MockHttp;
namespace fs = std::filesystem;

namespace {

core::Px px(const char* s) { return core::parse_px(s).value(); }
core::Ratio ratio(const char* s) { return core::parse_ratio(s).value(); }

std::int64_t ny_ms(const char* date, int h, int m) {
    return core::from_new_york(core::CivilDateTime{core::parse_iso_date(date).value(), {h, m, 0, 0}});
}

struct Bar {
    const char* date;
    const char* o;
    const char* h;
    const char* l;
    const char* c;
};

// A Yahoo /v8/finance/chart document (numbers written as JSON floats, like Yahoo).
std::string chart(core::Market m, const std::vector<Bar>& bars, const std::string& meta, const std::string& splits = "") {
    std::string ts, o, h, l, c, v;
    for (const Bar& b : bars) {
        const auto d = core::parse_iso_date(b.date).value();
        const std::int64_t t = core::to_utc_ms({d, {m == core::Market::US ? 14 : 1, 30, 0, 0}}, 0) / 1000;
        const auto add = [](std::string& s, const std::string& x) { s += (s.empty() ? "" : ",") + x; };
        add(ts, std::to_string(t));
        add(o, b.o);
        add(h, b.h);
        add(l, b.l);
        add(c, b.c);
        add(v, "1000");
    }
    return R"({"chart":{"result":[{"meta":{)" + meta + R"(},"timestamp":[)" + ts + R"(],"events":{"splits":{)" + splits +
           R"(}},"indicators":{"quote":[{"open":[)" + o + "],\"high\":[" + h + "],\"low\":[" + l + "],\"close\":[" + c +
           "],\"volume\":[" + v + "]}]}}],\"error\":null}}";
}

struct Tmp {
    fs::path p;
    Tmp() {
        std::random_device rd;
        p = fs::temp_directory_path() / ("gt_m3f_" + std::to_string(rd()) + std::to_string(rd()));
        fs::create_directories(p);
    }
    ~Tmp() {
        std::error_code ec;
        fs::remove_all(p, ec);
    }
};

const std::vector<Bar> kUsBars{{"2025-06-02", "100", "999", "90", "100"},  // older than 366 days: excluded from 52W
                               {"2025-12-10", "100", "110", "95", "105"},
                               {"2026-12-03", "104", "108", "103", "107.5"},
                               {"2026-12-04", "107", "109.5", "106", "108.25"}};

}  // namespace

TEST_SUITE("m3.feeds.json") {
    TEST_CASE("exact JSON boundary: floats become their source text; Python round(float(x), 2) bit-exact") {
        const auto j = feeds::parse_feed_json(R"({"a":612.4199829101562,"b":3,"c":[1e-5],"d":"x"})");
        CHECK(j["a"] == "612.4199829101562");
        CHECK(j["b"].is_number_integer());
        CHECK(j["c"][0] == "1e-5");
        CHECK(feeds::py_round_px("2.675") == px("2.67"));  // CPython round(2.675, 2) == 2.67 (binary below .675)
        CHECK(feeds::py_round_px("0.125") == px("0.12"));  // exact tie -> even
        CHECK(feeds::py_round_px("183.27000427246094") == px("183.27"));
        CHECK(feeds::exact_px("1.5e2") == px("150"));
        CHECK(feeds::exact_px("0.00005") == px("0.0000"));  // half-even at 4 dp, no binary float
        CHECK(feeds::py_int_of_float("12345.0") == 12345);
        CHECK_FALSE(feeds::py_float_is_finite("nan"));
        CHECK_FALSE(feeds::py_round_px("abc").has_value());
        CHECK_THROWS_AS(feeds::parse_feed_json("{bad"), feeds::FeedParseError);
        CHECK_THROWS_AS(feeds::parse_feed_json("[[[[1]]]]", 3), feeds::FeedParseError);
    }
}

TEST_SUITE("m3.feeds.yahoo") {
    TEST_CASE("quote: 52W strictly the last year, change vs previous close, splits, US pre/post query") {
        MockHttp http;
        core::ManualClock clock(ny_ms("2026-12-04", 16, 0), 1'000'000);
        const std::int64_t rmt = ny_ms("2026-12-04", 16, 0) / 1000;
        http.on("/chart/SMH?", 200,
                chart(core::Market::US, kUsBars, R"("regularMarketPrice":108.255,"regularMarketTime":)" + std::to_string(rmt) +
                                                     R"(,"postMarketPrice":108.9)",
                      R"("1717000000":{"date":1717000000,"numerator":4,"denominator":1})"));
        feeds::YahooClient y(http, core::Market::US, clock);
        const auto r = y.fetch_quote("SMH", "", "2026-12-04");
        REQUIRE(r.has_value());
        CHECK(r->quote.price == px("108.25"));  // round(108.255, 2) on the binary double
        CHECK(r->quote.prev_close == px("107.5"));
        CHECK(r->quote.high_52w == px("110"));  // the 999 high from 2025-06-02 is outside the year
        CHECK(r->quote.low_52w == px("95"));
        CHECK(r->quote.change_pct == ratio("0.7"));
        CHECK(r->quote.drawdown_pct == ratio("-1.59"));
        CHECK(r->quote.extended_session == feeds::ExtendedSession::Post);
        CHECK(r->quote.extended_price == px("108.9"));
        CHECK(r->quote.rth_session_ready);
        CHECK(r->bars.size() == 4U);
        REQUIRE(r->splits.size() == 1U);
        CHECK(r->splits[0].ratio == ratio("4"));
        CHECK(r->sync_date == "2026-12-04");
        CHECK(http.urls()[0].find("range=2y&interval=1d&includePrePost=true&events=split") != std::string::npos);
    }

    TEST_CASE("TW: .TW 404 -> .TWO wins and is remembered; not-found cooldown; outage breaker") {
        MockHttp http;
        core::ManualClock clock(core::from_taipei({core::parse_iso_date("2026-12-04").value(), {14, 0, 0, 0}}), 1'000'000);
        http.on("/chart/6533.TWO?", 200,
                chart(core::Market::TW, {{"2026-12-03", "50", "51", "49", "50.5"}, {"2026-12-04", "50.5", "52", "50", "51.2"}}, ""));
        feeds::YahooClient y(http, core::Market::TW, clock);
        REQUIRE(y.fetch_quote("6533", "", "2026-12-04").has_value());
        CHECK(http.count("/chart/6533.TW?") == 1);
        CHECK(y.remembered_tw_suffix("6533") == std::optional<std::string>(".TWO"));
        REQUIRE(y.fetch_quote("6533", "", "2026-12-04").has_value());
        CHECK(http.count("/chart/6533.TW?") == 1);  // remembered: only .TWO asked again
        CHECK(http.count("/chart/6533.TWO?") == 2);
        CHECK(y.fetch_quote("0000", "", "2026-12-04") == std::nullopt);  // 404 on both suffixes
        CHECK(y.is_symbol_not_found("0000"));
        CHECK(y.in_cooldown("0000"));
        http.on("/chart/2330", 503, "busy");
        for (int i = 0; i < 4; ++i) CHECK_FALSE(y.fetch_quote("2330", "", "2026-12-04").has_value());
        CHECK(y.breaker_open());
        const int before = static_cast<int>(http.urls().size());
        CHECK_FALSE(y.fetch_quote("2317", "", "2026-12-04").has_value());
        CHECK(static_cast<int>(http.urls().size()) == before);  // breaker: no request at all
        clock.advance_ms(31'000);
        CHECK_FALSE(y.breaker_open());
    }

    TEST_CASE("FX TWD=X: valid range, 600 s cache, 32.5 default") {
        MockHttp http;
        core::ManualClock clock(ny_ms("2026-12-04", 10, 0), 1'000'000);
        feeds::YahooClient y(http, core::Market::US, clock);
        CHECK(y.usd_twd_rate() == px("32.5"));  // 404 -> default
        http.on("/chart/TWD%3DX", 200, R"({"chart":{"result":[{"meta":{"regularMarketPrice":31.874}}]}})");
        clock.advance_ms(200'000);
        CHECK(y.usd_twd_rate() == px("31.87"));
        const auto n = http.count("TWD%3DX");
        CHECK(y.usd_twd_rate() == px("31.87"));
        CHECK(http.count("TWD%3DX") == n);  // cached
    }
}

TEST_SUITE("m3.feeds.twse") {
    TEST_CASE("TWSE MIS: '-' falls back to the bid (display only), limits, tlong; never tradable") {
        const std::string body =
            R"({"rtcode":"0000","msgArray":[{"c":"2330","z":"-","y":"1040.0000","b":"1045.0000_1044.0000_","a":"1046.0000_",)"
            R"("o":"1041.0000","u":"1140.0000","w":"936.0000","tlong":"1796607000000"},{"c":"6488","z":"350.5","y":"349"}]})";
        const auto qs = feeds::parse_twse_mis_payload(feeds::parse_feed_json(body), 1'796'607'100'000);
        REQUIRE(qs.size() == 2U);
        CHECK(qs[0].quote.price == px("1045"));
        CHECK_FALSE(qs[0].traded);
        CHECK(qs[0].quote.display_only);
        CHECK(qs[0].limit_up == px("1140"));
        CHECK(qs[0].limit_down == px("936"));
        CHECK(qs[0].quote.ts_utc_ms == 1'796'607'000'000);
        CHECK(qs[0].quote.rth_session_ready);
        CHECK_FALSE(qs[0].quote.high_52w_is_live);
        CHECK(qs[1].traded);
        CHECK(qs[1].quote.change_pct == ratio("0.43"));
        CHECK_FALSE(qs[1].quote.rth_session_ready);
        CHECK_FALSE(feeds::is_tradable_source(qs[0].quote.source));
        CHECK(feeds::twse_mis_url({{"2330", false}, {"6488", true}}).find("ex_ch=tse_2330.tw|otc_6488.tw&json=1&delay=0") !=
              std::string::npos);
        MockHttp http;
        core::ManualClock clock(1'796'607'100'000, 1);
        http.on("getStockInfo.jsp", 200, body);
        feeds::TwseMisClient mis(http, clock);
        CHECK(mis.fetch({{"2330", false}}).at("2330").quote.price == px("1045"));
        http.on("getStockInfo.jsp", 500, "");
        CHECK(mis.fetch({{"2330", false}}).empty());
    }

    TEST_CASE("holidaySchedule: first source with >= 5 holidays wins; applied to the shared calendar") {
        MockHttp http;
        http.on("rwd/zh/holidaySchedule", 200, R"({"data":[["元旦","2027-01-01","五",""],["和平紀念日","2027-03-01","一",""]]})");
        http.on("holidaySchedule?response=json&queryYear=116", 200,
                R"({"data":[["元旦","2027-01-01","五",""],["春節","2027-02-08","一",""],["春節","2027-02-09","二",""],)"
                R"(["春節","2027-02-10","三",""],["和平紀念日","2027-03-01","一",""],["兒童節","2027-04-05","一",""],)"
                R"(["結算交割","2027-02-05","五","僅辦理結算交割作業"],["開始交易","2027-02-11","四","開始交易"],)"
                R"(["跨年","2026-12-31","四",""]]})");
        const auto s = feeds::fetch_twse_holiday_schedule(http, 2027);
        REQUIRE(s.has_value());
        CHECK(s->source_url.find("queryYear=116") != std::string::npos);
        CHECK(s->holidays.size() == 6U);  // 2026-12-31 dropped (other year); 開始交易 is a trading day
        CHECK(s->settlement_only.size() == 1U);
        market::TwseCalendarRegistry reg;
        feeds::apply_twse_holiday_schedule(reg, *s);
        CHECK_FALSE(reg.snapshot()->is_trading_day(core::parse_iso_date("2027-02-09").value()));
        CHECK(reg.snapshot()->is_trading_day(core::parse_iso_date("2027-02-11").value()));
        MockHttp none;
        CHECK_FALSE(feeds::fetch_twse_holiday_schedule(none, 2027).has_value());
    }

    TEST_CASE("TWT48U_ALL + TPEx ex-rights: TWSE first wins, either source may fail") {
        MockHttp http;
        http.on("TWT48U_ALL", 200, R"([{"Date":"1151210","Code":"2330","Exdividend":"息"}])");
        http.on("tpex_exright_prepost", 200,
                R"([{"ExRrightsExDividendDate":"1151127","SecuritiesCompanyCode":"6488","StockDividendRatio":"0.1"},)"
                R"({"ExRrightsExDividendDate":"1151201","SecuritiesCompanyCode":"2330","ExRrightsExDividend":"權"}])");
        auto merged = feeds::fetch_tw_ex_rights_schedule(http);
        REQUIRE(merged.has_value());
        CHECK(merged->at("2330") == market::ExRightsRecord{"2026-12-10", "息"});
        CHECK(merged->at("6488").kind == "權");
        MockHttp twse_only;
        twse_only.on("TWT48U_ALL", 200, R"([{"Date":"1151210","Code":"2330","Exdividend":"息"}])");
        CHECK(feeds::fetch_tw_ex_rights_schedule(twse_only)->size() == 1U);
        MockHttp dead;
        CHECK_FALSE(feeds::fetch_tw_ex_rights_schedule(dead).has_value());
        CHECK(feeds::fetch_tpex_exright_preannounce(dead) == std::nullopt);
    }

    TEST_CASE("FinMind / Stooq parsers round like Python and sanitize") {
        const auto fm = feeds::parse_finmind_payload(
            R"({"data":[{"date":"2026-12-01","open":195.5,"max":196,"min":194.5,"close":195.35,"Trading_Volume":12345.0},)"
            R"({"date":"2026-12-02","open":0,"max":1,"min":1,"close":1,"Trading_Volume":1}]})");
        REQUIRE(fm.size() == 1U);  // the zero-open row is dropped
        CHECK(fm[0].close == px("195.35"));
        CHECK(fm[0].volume == 12345);
        const auto st = feeds::parse_stooq_csv("Date,Open,High,Low,Close,Volume\r\n2026-12-01,10,11,9,10.5,100\r\n2026-11-30,9,9.5,8.8,9.2,50\n");
        REQUIRE(st.size() == 2U);
        CHECK(st[0].time == "2026-11-30");  // ascending
        CHECK(feeds::parse_stooq_csv("No data").empty());
    }
}

TEST_SUITE("m3.feeds.mdp") {
    TEST_CASE("quotes: TTL cache, stale last-live, catalog fallback, overrides only for paper") {
        MockHttp http;
        core::ManualClock clock(ny_ms("2026-12-04", 16, 0), 1'000'000);
        market::TwseCalendarRegistry cal;
        http.on("/chart/SMH?", 200, chart(core::Market::US, kUsBars, R"("regularMarketPrice":108.25)"));
        feeds::MdpOptions o;
        o.market = core::Market::US;
        feeds::MarketDataProvider md(o, http, clock, cal);
        CHECK(md.get_quote("smh").price == px("108.25"));
        CHECK(md.get_quote("SMH").source == feeds::QuoteSource::Yahoo);
        CHECK(http.count("/chart/SMH?") == 1);  // cached within the 60 s TTL
        http.on("/chart/SMH?", 503, "down");
        clock.advance_ms(61'000);
        const auto stale = md.get_raw_quote_no_override("SMH");
        CHECK(stale.is_stale);
        CHECK(stale.price == px("108.25"));
        const auto fb = md.get_raw_quote_no_override("GRID");  // never fetched OK: catalog snapshot
        CHECK(fb.source == feeds::QuoteSource::Snapshot);
        CHECK(fb.price == px("156.36"));
        CHECK_FALSE(fb.high_52w_is_live);
        CHECK_THROWS_AS(md.set_override("SMH", px("120")), std::logic_error);
        o.allow_overrides = true;
        feeds::MarketDataProvider paper(o, http, clock, cal);
        const auto ov = paper.set_override("TSLA", px("123.456"));
        CHECK(ov.price == px("123.46"));
        CHECK(ov.is_override);
        CHECK(ov.source == feeds::QuoteSource::SimulatedTick);
        CHECK(paper.cached_or_fallback_quote("TSLA").price == px("123.46"));
        CHECK(paper.clear_all_overrides() == 1U);
    }

    TEST_CASE("stitch_live_quote_into_kbars: append / update from a fresh RTH quote, never from stale / snapshot") {
        market::MarketSessionInfo s;
        s.market = core::Market::US;
        s.is_rth = true;
        s.et_date_str = "2026-12-04";
        const std::vector<feeds::KBar> bars{{"2026-12-02", px("100"), px("101"), px("99"), px("100.5"), 10},
                                            {"2026-12-03", px("100.5"), px("102"), px("100"), px("101"), 20}};
        feeds::Quote q;
        q.price = px("103.456");
        q.ts_utc_ms = ny_ms("2026-12-04", 11, 0);
        const auto now = ny_ms("2026-12-04", 11, 5);
        auto out = feeds::stitch_live_quote_into_kbars(bars, &q, s, now);
        REQUIRE(out.size() == 3U);
        CHECK(out.back().time == "2026-12-04");
        CHECK(out.back().open == px("101"));
        CHECK(out.back().close == px("103.46"));
        CHECK(out.back().volume == 0);
        q.is_stale = true;
        CHECK(feeds::stitch_live_quote_into_kbars(bars, &q, s, now).size() == 2U);
        q.is_stale = false;
        q.source = feeds::QuoteSource::Snapshot;
        CHECK(feeds::stitch_live_quote_into_kbars(bars, &q, s, now).size() == 2U);
        q.source = feeds::QuoteSource::Yahoo;
        CHECK(feeds::stitch_live_quote_into_kbars(bars, &q, s, ny_ms("2026-12-04", 12, 0)).size() == 2U);  // > 900 s old
        q.is_override = true;
        s.is_rth = false;
        out = feeds::stitch_live_quote_into_kbars(bars, &q, s, now);
        REQUIRE(out.size() == 2U);
        CHECK(out.back().close == px("103.46"));  // override off-hours: last bar updated
        CHECK(out.back().high == px("103.46"));
    }

    TEST_CASE("long history: consistent fallback accepted, inconsistent refused, split blocks stale bars, quiet = no network") {
        Tmp t;
        storage::KbarStore store(t.p / "market_kbar_cache.sqlite3");
        MockHttp http;
        core::ManualClock clock(ny_ms("2026-12-04", 16, 0), 1'000'000);
        market::TwseCalendarRegistry cal;
        http.on("/chart/AAA?range=2y", 200, chart(core::Market::US, kUsBars, R"("regularMarketPrice":108.25)"));
        feeds::MdpOptions o;
        feeds::MarketDataProvider md(o, http, clock, cal, &store);
        const std::vector<feeds::KBar> old{{"2010-01-04", px("10"), px("11"), px("9"), px("10"), 1},
                                           {"2026-12-03", px("104"), px("108"), px("103"), px("107.5"), 1}};
        md.set_history_fallbacks({{"stooq", [&](const std::string&) { return old; }}});
        auto h = md.get_history_kbars_with_source("AAA", std::string("2000-01-01"));
        CHECK(h.history_source == "stooq");
        REQUIRE_FALSE(h.bars.empty());
        CHECK(h.bars.front().time == "2010-01-04");
        CHECK(store.load("US", "AAA")->meta.source == "stooq");
        // an unadjusted (10x) fallback never pollutes the cache
        http.on("/chart/BBB?range=2y", 200, chart(core::Market::US, kUsBars, R"("regularMarketPrice":108.25)"));
        md.set_history_fallbacks({{"finmind", [](const std::string&) {
                                       return std::vector<feeds::KBar>{
                                           {"2010-01-04", px("100"), px("110"), px("90"), px("100"), 1},
                                           {"2026-12-03", px("1040"), px("1080"), px("1030"), px("1075"), 1}};
                                   }}});
        h = md.get_history_kbars_with_source("BBB", std::string("2000-01-01"));
        CHECK(h.history_source == "unavailable");
        CHECK(h.bars.front().time == "2025-06-02");  // only the 2y Yahoo window
        CHECK_FALSE(store.load("US", "BBB").has_value());
        // a newer split than the persisted series: the refetch fails -> the old bars are NOT served
        store.save("US", "CCC", old, "yahoo", "2026-12-01", "", "2026-12-01T00:00:00+00:00");
        http.on("/chart/CCC?range=2y", 200,
                chart(core::Market::US, kUsBars, R"("regularMarketPrice":108.25)",
                      R"("1796000000":{"date":1796000000,"numerator":2,"denominator":1})"));
        md.set_history_fallbacks({});
        h = md.get_history_kbars_with_source("CCC", std::string("2000-01-01"));
        for (const auto& b : h.bars) CHECK(b.time != "2010-01-04");
        // quiet market (Saturday): a current persisted Yahoo series is served with ZERO network
        store.save("US", "DDD", {{"2026-12-03", px("10"), px("11"), px("9"), px("10"), 1}, {"2026-12-04", px("10"), px("11"), px("9"), px("10.5"), 1}},
                   "yahoo", "2026-12-04", "", "2026-12-04T22:00:00+00:00");
        clock.set_utc_ms(ny_ms("2026-12-05", 12, 0));
        http.clear_log();
        feeds::MarketDataProvider quiet(o, http, clock, cal, &store);
        CHECK(quiet.quiet_now());
        h = quiet.get_history_kbars_with_source("DDD", std::string("2000-01-01"));
        CHECK_FALSE(h.network);
        CHECK(h.bars.size() == 2U);
        CHECK(http.urls().empty());
    }
}
