// Unit & integration tests for Phase 2 shared per-market watchlist, stock universe cache, fetchers, and screener API.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest_include.hpp"

#include "m3_mock_http.hpp"
#include "m4a_support.hpp"
#include "m4c_api_support.hpp"

#include "api/dashboard_live.hpp"
#include "api/screener_service.hpp"
#include "broker/shioaji_common.hpp"
#include "engine/position_protections.hpp"
#include "engine/reconcile.hpp"
#include "market/feeds/screener_catalog.hpp"
#include "market/feeds/screener_fetcher.hpp"
#include "storage/screener_store.hpp"

#include <algorithm>
#include <chrono>
#include <future>

using namespace gt;
using engine::Json;

namespace {

class ScriptedScreenerHttp final : public feeds::IHttpClient {
public:
    feeds::HttpResult perform(const feeds::HttpRequestSpec& req) override {
        feeds::HttpResult r;
        r.outcome = feeds::HttpOutcome::Ok;
        r.status = 200;
        if (req.url.find("fc.yahoo.com") != std::string::npos) {
            r.status = 404;
            r.set_cookies = {"A3=d=AQABBTestCookie; Expires=Tue, 01 Jan 2030 00:00:00 GMT"};
            // Header callback strips attributes, mimic clean name=value
            r.set_cookies = {"A3=d=AQABBTestCookie"};
            return r;
        }
        if (req.url.find("/v1/test/getcrumb") != std::string::npos) {
            r.body = "TESTCRUMB123";
            return r;
        }
        if (req.url.find("/v7/finance/quote") != std::string::npos) {
            if (req.url.find("2330.TW") != std::string::npos) {
                r.body = R"({"quoteResponse":{"result":[
                    {"symbol":"2330.TW","regularMarketPrice":1050.0,"regularMarketChangePercent":2.44,"fiftyTwoWeekHigh":1200.0},
                    {"symbol":"5274.TWO","regularMarketPrice":3800.0,"regularMarketChangePercent":-1.20,"fiftyTwoWeekHigh":5000.0}
                ]}})";
            } else {
                r.body = R"({"quoteResponse":{"result":[
                    {"symbol":"NVDA","regularMarketPrice":140.0,"regularMarketChangePercent":3.5,"fiftyTwoWeekHigh":200.0,
                     "trailingPE":35.5,"priceToBook":28.4,"dividendYield":0.03,"marketCap":3400000000000,"regularMarketVolume":45000000},
                    {"symbol":"JNJ","regularMarketPrice":155.0,"regularMarketChangePercent":-0.4,"fiftyTwoWeekHigh":175.0,
                     "trailingPE":16.2,"priceToBook":5.1,"dividendYield":3.25,"marketCap":375000000000,"regularMarketVolume":6000000},
                    {"symbol":"SMH","regularMarketPrice":240.0,"regularMarketChangePercent":2.1,"fiftyTwoWeekHigh":280.0,
                     "trailingPE":26.0,"dividendYield":0.42,"regularMarketVolume":5000000}
                ]}})";
            }
            return r;
        }
        if (req.url.find("/v10/finance/quoteSummary/NVDA") != std::string::npos) {
            r.body = R"({"quoteSummary":{"result":[{"financialData":{
                "revenueGrowth":{"raw":0.945},"grossMargins":{"raw":0.748},"returnOnEquity":{"raw":1.15}
            }}]}})";
            return r;
        }
        if (req.url.find("/v10/finance/quoteSummary/JNJ") != std::string::npos) {
            r.body = R"({"quoteSummary":{"result":[{"financialData":{
                "revenueGrowth":{"raw":0.052},"grossMargins":{"raw":0.691},"returnOnEquity":{"raw":0.245}
            }}]}})";
            return r;
        }
        if (req.url.find("STOCK_DAY_ALL") != std::string::npos) {
            r.body = R"([
                {"Code":"2330","Name":"台積電","TradeVolume":"35000000","ClosingPrice":"1050.00","Change":"25.00"},
                {"Code":"0050","Name":"元大台灣50","TradeVolume":"12000000","ClosingPrice":"195.00","Change":"2.00"},
                {"Code":"031234","Name":"某認購權證","TradeVolume":"1000","ClosingPrice":"1.50","Change":"0.10"}
            ])";
            return r;
        }
        if (req.url.find("BWIBBU_ALL") != std::string::npos) {
            r.body = R"([{"Code":"2330","Name":"台積電","PEratio":"24.50","DividendYield":"1.55","PBratio":"6.86"}])";
            return r;
        }
        if (req.url.find("t187ap03_L") != std::string::npos) {
            r.body = R"([{"公司代號":"2330","公司簡稱":"台積電","產業別":"24","已發行普通股數或TDR原股發行股數":"25932000000"}])";
            return r;
        }
        if (req.url.find("t187ap05_L") != std::string::npos) {
            r.body = R"JSON([{"公司代號":"2330","公司名稱":"台積電","產業別":"半導體業","營業收入-去年同月增減(%)":"34.80"}])JSON";
            return r;
        }
        if (req.url.find("t187ap17_L") != std::string::npos) {
            r.body = R"JSON([{"公司代號":"2330","公司名稱":"台積電","毛利率(%)(營業毛利)/(營業收入)":"57.80"}])JSON";
            return r;
        }
        if (req.url.find("tpex_mainboard_daily_close_quotes") != std::string::npos) {
            r.body = R"([
                {"SecuritiesCompanyCode":"5274","CompanyName":"信驊","Close":"3800.00","Change":"-50.00","TradingShares":"400000"},
                {"SecuritiesCompanyCode":"00679B","CompanyName":"元大美債20年","Close":"29.80","Change":"0.10","TradingShares":"50000000"},
                {"SecuritiesCompanyCode":"728888","CompanyName":"櫃買權證","Close":"0.50","Change":"0.00","TradingShares":"1000"}
            ])";
            return r;
        }
        if (req.url.find("tpex_mainboard_peratio_analysis") != std::string::npos) {
            r.body = R"([{"SecuritiesCompanyCode":"5274","CompanyName":"信驊","PriceEarningRatio":"45.00","YieldRatio":"1.20","PriceBookRatio":"22.50"}])";
            return r;
        }
        if (req.url.find("mopsfin_t187ap03_O") != std::string::npos) {
            r.body = R"([{"SecuritiesCompanyCode":"5274","CompanyAbbreviation":"信驊","SecuritiesIndustryCode":"24","IssueShares":"37800000"}])";
            return r;
        }
        if (req.url.find("mopsfin_t187ap05_O") != std::string::npos) {
            r.body = R"JSON([{"公司代號":"5274","公司名稱":"信驊","產業別":"半導體業","營業收入-去年同月增減(%)":"82.40"}])JSON";
            return r;
        }
        if (req.url.find("mopsfin_t187ap06_O_ci") != std::string::npos) {
            r.body = R"([{"SecuritiesCompanyCode":"5274","CompanyName":"信驊","營業收入":"5000000","營業毛利（毛損）淨額":"3250000"}])";
            return r;
        }
        r.status = 404;
        return r;
    }
};

}  // namespace

TEST_SUITE("phase2.screener_and_watchlist") {
    TEST_CASE("TWSE + TPEx OpenAPI fetcher filters warrants and computes PE, PB, Yield, RevYoY, GrossMargin, ROE, MarketCap, 52W DD") {
        ScriptedScreenerHttp http;
        const auto res = feeds::fetch_tw_screener_universe(http, "2026-12-08T02:00:00Z");
        REQUIRE(res.ok);
        REQUIRE(res.rows.size() == 4);  // 2330, 0050, 5274, 00679B (both warrants 031234 & 728888 excluded!)

        const auto find = [&](const std::string& sym) -> const storage::ScreenerStock& {
            auto it = std::find_if(res.rows.begin(), res.rows.end(), [&](const auto& r) { return r.symbol == sym; });
            REQUIRE(it != res.rows.end());
            return *it;
        };

        const auto& tsmc = find("2330");
        CHECK(tsmc.name == "台積電");
        CHECK(tsmc.sector == "半導體業");
        CHECK(tsmc.asset_type == "stock");
        CHECK(tsmc.price_raw == std::optional<std::int64_t>(10'500'000));  // 1050.0000
        CHECK(tsmc.pe_bp == std::optional<std::int64_t>(2450));
        CHECK(tsmc.pb_bp == std::optional<std::int64_t>(686));
        CHECK(tsmc.dividend_yield_bp == std::optional<std::int64_t>(155));
        CHECK(tsmc.revenue_yoy_bp == std::optional<std::int64_t>(3480));
        CHECK(tsmc.gross_margin_bp == std::optional<std::int64_t>(5780));
        CHECK(tsmc.roe_bp == std::optional<std::int64_t>(2800));           // 6.86 / 24.50 * 100 = 28.00%
        CHECK(tsmc.market_cap_m == std::optional<std::int64_t>(27'228'600));  // 1050 * 25.932B / 1M
        CHECK(tsmc.drawdown_52w_bp == std::optional<std::int64_t>(-1250)); // (1050-1200)/1200 = -12.50%

        const auto& aspeed = find("5274");
        CHECK(aspeed.exchange == "TPEX");
        CHECK(aspeed.sector == "半導體業");
        CHECK(aspeed.gross_margin_bp == std::optional<std::int64_t>(6500));  // 3250000 / 5000000 = 65.00%
        CHECK(aspeed.roe_bp == std::optional<std::int64_t>(5000));           // 22.5 / 45.0 * 100 = 50.00%
        CHECK(aspeed.drawdown_52w_bp == std::optional<std::int64_t>(-2400)); // (3800-5000)/5000 = -24.00%

        const auto& etf0050 = find("0050");
        CHECK(etf0050.asset_type == "etf");
        CHECK(etf0050.sector == "ETF");
        const auto& bond = find("00679B");
        CHECK(bond.asset_type == "etf");
        CHECK(bond.sector == "債券ETF");
    }

    TEST_CASE("US Yahoo v7/v10 cookie+crumb fetcher populates valuations, 52W drawdown, growth, gross margin, and ROE") {
        ScriptedScreenerHttp http;
        std::vector<storage::ScreenerStock> seed;
        for (const auto& s : feeds::builtin_us_screener_seed()) {
            if (s.symbol == "NVDA" || s.symbol == "JNJ" || s.symbol == "SMH") seed.push_back(s);
        }
        REQUIRE(seed.size() == 3);
        const auto res = feeds::fetch_us_screener_universe(http, seed, "2026-12-08T02:00:00Z");
        REQUIRE(res.ok);

        const auto find = [&](const std::string& sym) -> const storage::ScreenerStock& {
            auto it = std::find_if(res.rows.begin(), res.rows.end(), [&](const auto& r) { return r.symbol == sym; });
            REQUIRE(it != res.rows.end());
            return *it;
        };

        const auto& nvda = find("NVDA");
        CHECK(nvda.price_raw == std::optional<std::int64_t>(1'400'000));
        CHECK(nvda.drawdown_52w_bp == std::optional<std::int64_t>(-3000));  // (140-200)/200 = -30.00%
        CHECK(nvda.pe_bp == std::optional<std::int64_t>(3550));
        CHECK(nvda.revenue_yoy_bp == std::optional<std::int64_t>(9450));
        CHECK(nvda.gross_margin_bp == std::optional<std::int64_t>(7480));
        CHECK(nvda.roe_bp == std::optional<std::int64_t>(11500));
        CHECK(nvda.market_cap_m == std::optional<std::int64_t>(3'400'000));

        const auto& jnj = find("JNJ");
        CHECK(jnj.dividend_yield_bp == std::optional<std::int64_t>(325));
        CHECK(jnj.roe_bp == std::optional<std::int64_t>(2450));
    }

    TEST_CASE("ScreenerStore filtering, presets, sectors, and pagination") {
        m4a::TempDir dir;
        storage::ScreenerStore store(dir.path() / "screener.db");
        ScriptedScreenerHttp http;
        std::vector<storage::ScreenerStock> seed;
        for (const auto& s : feeds::builtin_us_screener_seed()) {
            if (s.symbol == "NVDA" || s.symbol == "JNJ" || s.symbol == "SMH") seed.push_back(s);
        }
        const auto res = feeds::fetch_us_screener_universe(http, seed, "2026-12-08T02:00:00Z");
        REQUIRE(res.ok);
        store.upsert_batch(core::Market::US, res.rows, "2026-12-08T02:00:00Z");

        // Preset high_yield -> matches JNJ (yield 3.25%, PE 16.2) only
        storage::ScreenerQuery q1;
        q1.market = core::Market::US;
        q1.preset = "high_yield";
        const auto p1 = store.query(q1);
        REQUIRE(p1.total == 1);
        CHECK(p1.items[0].symbol == "JNJ");

        // Preset deep_dip_quality (ROE >= 12%, drawdown <= -12%) -> matches NVDA (-30%) only (JNJ is -11.43%)
        storage::ScreenerQuery q2;
        q2.market = core::Market::US;
        q2.preset = "deep_dip_quality";
        const auto p2 = store.query(q2);
        REQUIRE(p2.total == 1);
        CHECK(p2.items[0].symbol == "NVDA");

        // Preset high_growth_tech (Rev YoY >= 15%, GM >= 40%) -> matches NVDA only
        storage::ScreenerQuery q3;
        q3.market = core::Market::US;
        q3.preset = "high_growth_tech";
        const auto p3 = store.query(q3);
        REQUIRE(p3.total == 1);
        CHECK(p3.items[0].symbol == "NVDA");

        // Sector count list
        const auto secs = store.list_sectors(core::Market::US);
        CHECK(secs.size() == 3);
    }

    TEST_CASE("HTTP API: cross-account per-market watchlist sync + screener query + auto-metadata + market isolation") {
        m4capi::Rig rig;

        // 1) Initial GET /api/screener/stocks works offline immediately from built-in curated seed (~200+ US, ~80+ TW)
        auto us_scr = rig.call("GET", "/api/screener/stocks?q=NVDA", {}, "paper");
        REQUIRE(us_scr.status == 200);
        CHECK(us_scr.json["market"] == "US");
        REQUIRE(us_scr.json["items"].size() >= 1);
        CHECK(us_scr.json["items"][0]["symbol"] == "NVDA");
        CHECK(us_scr.json["items"][0]["name"] == "輝達");
        CHECK(us_scr.json["items"][0]["in_watchlist"] == false);

        auto tw_scr = rig.call("GET", "/api/screener/stocks?sector=%E5%8D%8A%E5%B0%8E%E9%AB%94%E6%A5%AD", {}, "paper_tw");
        REQUIRE(tw_scr.status == 200);
        CHECK(tw_scr.json["market"] == "TW");
        CHECK(tw_scr.json["total"].get<std::int64_t>() >= 10);

        // 2) Add NVDA on `paper` -> auto-fills name "輝達" & sector "半導體", AND syncs immediately to `shioaji_live`!
        auto add_us = rig.post("/api/watchlist", Json{{"symbol", "NVDA"}}, "paper");
        REQUIRE(add_us.status == 200);
        CHECK(add_us.json["added"][0]["symbol"] == "NVDA");
        CHECK(add_us.json["added"][0]["name_zh"] == "輝達");
        CHECK(add_us.json["added"][0]["sector"] == "半導體");

        auto wl_live_us = rig.call("GET", "/api/watchlist", {}, "shioaji_live");
        REQUIRE(wl_live_us.status == 200);
        bool found_nvda_live = false;
        for (const auto& item : wl_live_us.json) {
            if (item["symbol"] == "NVDA") found_nvda_live = true;
        }
        CHECK(found_nvda_live);

        // Screener now reports NVDA as in_watchlist == true!
        auto us_scr2 = rig.call("GET", "/api/screener/stocks?q=NVDA", {}, "shioaji_live");
        REQUIRE(us_scr2.status == 200);
        CHECK(us_scr2.json["items"][0]["in_watchlist"] == true);

        // Market isolation: NVDA must NOT appear in TW watchlist, and TW code rejected on US account!
        auto wl_tw = rig.call("GET", "/api/watchlist", {}, "paper_tw");
        REQUIRE(wl_tw.status == 200);
        for (const auto& item : wl_tw.json) CHECK(item["symbol"] != "NVDA");
        CHECK(rig.post("/api/watchlist", Json{{"symbol", "2330"}}, "paper").status == 400);
        CHECK(rig.post("/api/watchlist", Json{{"symbol", "NVDA"}}, "paper_tw").status == 400);

        // 3) Remove NVDA from `shioaji_sim` -> removed from `paper` & `shioaji_live` too!
        auto del_us = rig.call("DELETE", "/api/watchlist/NVDA", {}, "shioaji_sim");
        REQUIRE(del_us.status == 200);
        CHECK(del_us.json["removed"] == true);
        auto wl_paper_after = rig.call("GET", "/api/watchlist", {}, "paper");
        for (const auto& item : wl_paper_after.json) CHECK(item["symbol"] != "NVDA");

        // 4) Presets & offline refresh routes respond cleanly
        auto presets = rig.call("GET", "/api/screener/presets", {}, "paper_tw");
        REQUIRE(presets.status == 200);
        CHECK(presets.json["presets"].size() == 5);
        auto ref = rig.post("/api/screener/refresh", Json::object(), "paper");
        REQUIRE(ref.status == 200);
        CHECK(ref.json["ok"] == true);

        // 5) P2-7: atomic batch add — if ANY symbol is invalid, ZERO symbols in the batch are persisted!
        auto bad_batch = rig.post("/api/watchlist", Json{{"symbols", Json::array({"AAPL", "2330"})}}, "paper");
        CHECK(bad_batch.status == 400);
        auto wl_after_bad = rig.call("GET", "/api/watchlist", {}, "paper");
        REQUIRE(wl_after_bad.status == 200);
        for (const auto& item : wl_after_bad.json) CHECK(item["symbol"] != "AAPL");

        // Oversized batch (> kMaxWatchlistSymbols) rejected immediately with HTTP 400
        Json huge = Json::array();
        for (int i = 0; i < 125; ++i) huge.push_back("S" + std::to_string(i));
        CHECK(rig.post("/api/watchlist", Json{{"symbols", huge}}, "paper").status == 400);
    }
}

TEST_CASE("phase2 P1-1: SessionPool prevents cross-market watchlist starvation") {
    broker::SessionPool pool;
    // US has 0 priority and wants 120 watchlist symbols -> capped at kMaxWatchlistStreamsPerMarket (35),
    // leaving TW with at least 115 streams (38+ TW odd-lot bots/positions!).
    const auto us_wl = pool.available_watchlist_streams("sess1", "us", 0);
    CHECK(us_wl == broker::SessionPool::kMaxWatchlistStreamsPerMarket);
    CHECK(pool.grant_streams("sess1", "us", us_wl) == us_wl);
    CHECK(pool.available_streams("sess1", "tw") >= 115);

    // Even if US has 70 priority streams and TW currently has 0 streams, US watchlist MUST preserve
    // kPeerPriorityReserve (60) for TW: headroom = 150 - 60 - 70 = 20 (< 35).
    CHECK(pool.available_watchlist_streams("sess2", "us", 70) == 20);

    // When TW uses 110 priority streams, US watchlist shrinks cleanly so total <= 150.
    CHECK(pool.grant_streams("sess3", "tw", 110) == 110);
    CHECK(pool.available_watchlist_streams("sess3", "us", 15) == 25);
    CHECK(pool.available_watchlist_streams("sess3", "us", 45) == 0);
}

TEST_CASE("phase2 P2-3, P2-4 & P3-1: partial/aborted fetch rejected, stale metrics cleared, LIKE escaped") {
    struct PartialHttp final : public feeds::IHttpClient {
        feeds::HttpResult perform(const feeds::HttpRequestSpec& req) override {
            feeds::HttpResult r;
            r.outcome = feeds::HttpOutcome::Ok;
            if (req.url.find("STOCK_DAY_ALL") != std::string::npos) {
                r.status = 200;
                r.body = R"JSON([{"Code":"2330","Name":"台積電","ClosingPrice":"1000","Change":"0","TradeVolume":"100"}])JSON";
            } else {
                r.status = 503;  // BWIBBU_ALL & t187ap03_L down!
            }
            return r;
        }
    };
    PartialHttp partial_http;
    const auto partial_res = feeds::fetch_tw_screener_universe(partial_http, "2026-12-08T01:00:00Z");
    CHECK_FALSE(partial_res.ok);

    // Aborted refresh (stop_flag = true) must return ok == false
    ScriptedScreenerHttp ok_http;
    std::atomic<bool> stop_now{true};
    CHECK_FALSE(feeds::fetch_tw_screener_universe(ok_http, "2026-12-08T01:00:00Z", &stop_now).ok);
    CHECK_FALSE(feeds::fetch_us_screener_universe(ok_http, feeds::builtin_us_screener_seed(), "2026-12-08T01:00:00Z", &stop_now).ok);

    // Store: full refresh clears stale PE/ROE/drawdown while preserving known sector against empty/"其他"
    const m4a::TempDir tmp;
    storage::ScreenerStore st(tmp.path() / "screener_p2.db");
    storage::ScreenerStock initial;
    initial.market = core::Market::TW;
    initial.symbol = "2330";
    initial.name = "台積電";
    initial.sector = "半導體業";
    initial.asset_type = "stock";
    initial.price_raw = 10'000'000;
    initial.pe_bp = 2000;
    initial.roe_bp = 2500;
    initial.drawdown_52w_bp = -1500;
    st.upsert_batch(core::Market::TW, {initial}, "2026-12-08T00:00:00Z");

    // Next full refresh: company turned loss-making (pe=nullopt, roe=nullopt), dropped from top-250 52W, sector blank
    storage::ScreenerStock next;
    next.market = core::Market::TW;
    next.symbol = "2330";
    next.name = "台積電";
    next.sector = "";
    next.asset_type = "stock";
    next.price_raw = 9'500'000;
    st.upsert_batch(core::Market::TW, {next}, "2026-12-08T12:00:00Z");

    const auto got = st.find_one(core::Market::TW, "2330");
    REQUIRE(got.has_value());
    CHECK(got->sector == "半導體業");          // P2-3: real sector preserved!
    CHECK_FALSE(got->pe_bp.has_value());       // P2-4: stale PE cleared!
    CHECK_FALSE(got->roe_bp.has_value());      // P2-4: stale ROE cleared!
    CHECK_FALSE(got->drawdown_52w_bp.has_value());  // P2-4: stale drawdown cleared!

    // R2 P2-2: secondary-source failure mask preserves prior drawdown & growth_margin while updating core valuation!
    storage::ScreenerStock with_sec = initial;
    with_sec.revenue_yoy_bp = 3200;
    with_sec.gross_margin_bp = 5400;
    st.upsert_batch(core::Market::TW, {with_sec}, "2026-12-08T13:00:00Z");
    storage::ScreenerRefreshMask partial_mask;
    partial_mask.drawdown_52w = false;
    partial_mask.growth_margin = false;
    st.upsert_batch(core::Market::TW, {next}, "2026-12-08T14:00:00Z", partial_mask);
    const auto got2 = st.find_one(core::Market::TW, "2330");
    REQUIRE(got2.has_value());
    CHECK_FALSE(got2->pe_bp.has_value());                      // valuation updated -> cleared
    CHECK(got2->drawdown_52w_bp == std::optional<std::int64_t>(-1500));  // failed Yahoo 52W preserved!
    CHECK(got2->revenue_yoy_bp == std::optional<std::int64_t>(3200));    // failed rev endpoint preserved!
    CHECK(got2->gross_margin_bp == std::optional<std::int64_t>(5400));   // failed gm endpoint preserved!

    // P3-1: LIKE wildcards '%' and '_' must be escaped literally
    storage::ScreenerQuery wild;
    wild.market = core::Market::TW;
    wild.q = "%";
    CHECK(st.query(wild).total == 0);
    wild.q = "____";
    CHECK(st.query(wild).total == 0);
}

TEST_CASE("phase2 P2-5: ScreenerService enforces cooldown even after failed refreshes and cross-market throttle") {
    struct FailHttp final : public feeds::IHttpClient {
        feeds::HttpResult perform(const feeds::HttpRequestSpec&) override {
            feeds::HttpResult r;
            r.outcome = feeds::HttpOutcome::Transport;
            r.error = "simulated down";
            return r;
        }
    };
    const m4a::TempDir tmp;
    core::ManualClock clk(1'796'700'000'000LL, 10'000LL);
    auto http = std::make_shared<FailHttp>();
    api::ScreenerService svc(tmp.path() / "screener_rl.db", http, clk, false);
    // Simulate a failed refresh (last_refresh stays empty, fail_streak increments!)
    CHECK_FALSE(svc.refresh_sync(core::Market::US));
    const auto r1 = svc.trigger_refresh(core::Market::US);
    CHECK(r1.started);
    // Wait until background thread completes or stop immediately; check immediate second trigger is throttled!
    const auto r2 = svc.trigger_refresh(core::Market::US);
    CHECK_FALSE(r2.started);
    // Cross-market immediate trigger within 60s must also be rejected!
    const auto r3 = svc.trigger_refresh(core::Market::TW);
    CHECK_FALSE(r3.started);
    svc.stop();
}

TEST_CASE("watchlist live fallback: GET /api/watchlist returns 200 without 503 when live strand is busy") {
    m4capi::Rig rig;
    // Warm up live actor first, then pin its single-threaded strand (simulating a long monitor balance/settlement probe).
    REQUIRE(rig.call("GET", "/api/watchlist", {}, "shioaji_live").status == 200);

    std::promise<void> entered_p;
    auto entered_f = entered_p.get_future();
    std::promise<void> release_p;
    auto release_f = release_p.get_future().share();
    rig.srv->manager().actor(core::BrokerType::ShioajiLive).post_async([&](engine::EngineContext&, engine::OrderGateway&) {
        entered_p.set_value();
        (void)release_f.wait_for(std::chrono::seconds(6));
    });
    REQUIRE(entered_f.wait_for(std::chrono::seconds(2)) == std::future_status::ready);

    // 1) Cache hit while strand busy -> returns 200 immediately
    const auto cached_hit = rig.call("GET", "/api/watchlist", {}, "shioaji_live");
    CHECK(cached_hit.status == 200);
    CHECK(cached_hit.json.is_array());
    CHECK(cached_hit.json.size() >= 9U);

    // 2) Cold cache miss while strand is STILL blocked -> falls back to off-strand cached rows (never 503!)
    rig.srv->context().dashboards->invalidate(core::BrokerType::ShioajiLive);
    const auto cold_fallback = rig.call("GET", "/api/watchlist", {}, "shioaji_live");
    CHECK(cold_fallback.status == 200);
    CHECK(cold_fallback.json.is_array());
    CHECK(cold_fallback.json.size() >= 9U);

    release_p.set_value();
    // Drain strand cleanly before Rig destructor
    std::promise<void> drained_p;
    auto drained_f = drained_p.get_future();
    rig.srv->manager().actor(core::BrokerType::ShioajiLive).post_async(
        [&](engine::EngineContext&, engine::OrderGateway&) { drained_p.set_value(); });
    CHECK(drained_f.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
}

TEST_CASE("quote-tick invalidation preserves busy-strand /api/dashboard & /api/watchlist and lock-free /api/position-protections") {
    m4capi::Rig rig;
    // Seed a manual TP protection plan on paper and verify lock-free snapshot update even while strand is later blocked.
    const auto buy = rig.post("/api/spot/order",
                              Json{{"symbol", "TSLA"}, {"action", "BUY"}, {"order_type", "MKT"}, {"quantity", 10}, {"tif", "DAY"}},
                              "paper", m4capi::idem("wl-pprot-buy-1"));
    REQUIRE(buy.status == 200);
    const Json rule{{"kind", "take_profit"},
                    {"trigger_price", 500.0},
                    {"qty_mode", "percent"},
                    {"qty_pct", 100.0},
                    {"exec_type", "market"}};
    const auto put = rig.call("PUT", "/api/position-protections/TSLA",
                              Json{{"rules", Json::array({rule})}}.dump(), "paper");
    REQUIRE(put.status == 200);

    // Pin paper strand for 2.5s and verify GET /api/position-protections reads AccountSnapshot immediately (< 800 ms).
    std::promise<void> p_entered;
    auto p_entered_f = p_entered.get_future();
    std::promise<void> p_release;
    auto p_release_f = p_release.get_future().share();
    rig.srv->manager().actor(core::BrokerType::Paper).post_async([&](engine::EngineContext&, engine::OrderGateway&) {
        p_entered.set_value();
        (void)p_release_f.wait_for(std::chrono::milliseconds(2500));
    });
    REQUIRE(p_entered_f.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    const auto t_p0 = std::chrono::steady_clock::now();
    const auto p_list = rig.call("GET", "/api/position-protections", {}, "paper");
    const auto p_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t_p0).count();
    CHECK(p_list.status == 200);
    REQUIRE(p_list.json.is_array());
    REQUIRE(p_list.json.size() == 1U);
    CHECK(p_list.json[0]["symbol"] == "TSLA");
    CHECK(p_ms < 800);
    p_release.set_value();

    // Warm live /api/dashboard and /api/watchlist, then simulate streaming quote invalidation (invalidate_quotes).
    REQUIRE(rig.call("GET", "/api/dashboard", {}, "shioaji_live").status == 200);
    REQUIRE(rig.call("GET", "/api/watchlist", {}, "shioaji_live").status == 200);
    auto* caches = rig.srv->context().dashboards;
    REQUIRE(caches != nullptr);
    const auto live_snap = rig.srv->manager().actor(core::BrokerType::ShioajiLive).snapshot();
    REQUIRE(live_snap != nullptr);
    const std::int64_t mono_now = rig.srv->context().clock.now_mono_ms();
    caches->invalidate_quotes(core::BrokerType::ShioajiLive);
    CHECK_FALSE(caches->get(core::BrokerType::ShioajiLive, live_snap->version, mono_now).has_value());
    CHECK_FALSE(caches->get_watchlist(core::BrokerType::ShioajiLive, mono_now, 2'000, false).has_value());
    CHECK(caches->get_stale(core::BrokerType::ShioajiLive, live_snap->version, mono_now, 120'000).has_value());
    CHECK(caches->get_watchlist(core::BrokerType::ShioajiLive, mono_now, 120'000, true).has_value());

    // Block shioaji_live strand for 6.5s (> 2500ms x 2) so both /api/dashboard and /api/watchlist hit busy-strand fallback!
    std::promise<void> l_entered;
    auto l_entered_f = l_entered.get_future();
    std::promise<void> l_release;
    auto l_release_f = l_release.get_future().share();
    rig.srv->manager().actor(core::BrokerType::ShioajiLive).post_async([&](engine::EngineContext&, engine::OrderGateway&) {
        l_entered.set_value();
        (void)l_release_f.wait_for(std::chrono::milliseconds(6500));
    });
    REQUIRE(l_entered_f.wait_for(std::chrono::seconds(2)) == std::future_status::ready);

    const auto t_prot0 = std::chrono::steady_clock::now();
    const auto live_prot = rig.call("GET", "/api/position-protections", {}, "shioaji_live");
    const auto prot_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t_prot0).count();
    CHECK(live_prot.status == 200);
    CHECK(live_prot.json.is_array());
    CHECK(prot_ms < 800);

    const auto live_dash = rig.call("GET", "/api/dashboard", {}, "shioaji_live");
    CHECK(live_dash.status == 200);
    CHECK(live_dash.json.contains("pools"));
    CHECK(live_dash.json.contains("summary"));

    const auto live_wl = rig.call("GET", "/api/watchlist", {}, "shioaji_live");
    CHECK(live_wl.status == 200);
    CHECK(live_wl.json.is_array());
    CHECK(live_wl.json.size() >= 9U);

    l_release.set_value();
    std::promise<void> drained_p;
    auto drained_f = drained_p.get_future();
    rig.srv->manager().actor(core::BrokerType::ShioajiLive).post_async(
        [&](engine::EngineContext&, engine::OrderGateway&) { drained_p.set_value(); });
    CHECK(drained_f.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
}

TEST_CASE("D06 P1-1: AccountSnapshot advances and /api/position-protections + /api/dashboard stay healthy under corrupt order row") {
    m4capi::Rig rig;
    const auto buy = rig.post("/api/spot/order",
                              Json{{"symbol", "TSLA"}, {"action", "BUY"}, {"order_type", "MKT"}, {"quantity", 10}, {"tif", "DAY"}},
                              "paper", m4capi::idem("p11-snap-buy"));
    REQUIRE(buy.status == 200);
    const Json r1{{"kind", "take_profit"}, {"trigger_price", 500.0}, {"qty_mode", "percent"}, {"qty_pct", 100.0}, {"exec_type", "market"}};
    REQUIRE(rig.call("PUT", "/api/position-protections/TSLA", Json{{"rules", Json::array({r1})}}.dump(), "paper").status == 200);
    const auto snap_before = rig.srv->manager().actor(core::BrokerType::Paper).snapshot();
    REQUIRE(snap_before != nullptr);
    const std::uint64_t ver_before = snap_before->version;

    // Inject a corrupt open_order row so buy_reservations() throws CodecError inside snapshot/dashboard.
    auto& ledger = rig.srv->context().store.ledger(core::BrokerType::Paper);
    ledger.db().exec(
        "INSERT INTO orders(id, broker_order_id, bot_id, comp_id, symbol, status, notional_usd, data, created_at) "
        "VALUES ('ord-corrupt-p11', '', NULL, NULL, 'TSLA', 'submitted', 100.0, '{broken_json', '2026-12-12T00:00:00Z')");

    // Updating protections MUST advance snapshot version and reflect the new 520.0 trigger instead of freezing at 500.0.
    const Json r2{{"kind", "take_profit"}, {"trigger_price", 520.0}, {"qty_mode", "percent"}, {"qty_pct", 100.0}, {"exec_type", "market"}};
    const auto put2 = rig.call("PUT", "/api/position-protections/TSLA", Json{{"rules", Json::array({r2})}}.dump(), "paper");
    REQUIRE(put2.status == 200);
    const auto snap_after = rig.srv->manager().actor(core::BrokerType::Paper).snapshot();
    REQUIRE(snap_after != nullptr);
    CHECK(snap_after->version > ver_before);
    CHECK(snap_after->snapshot_degraded);

    const auto list = rig.call("GET", "/api/position-protections", {}, "paper");
    REQUIRE(list.status == 200);
    REQUIRE(list.json.size() == 1U);
    CHECK(list.json[0]["rules"][0]["trigger_price"].get<double>() == doctest::Approx(520.0));
    CHECK(list.header("x-gridtrader-snapshot-degraded") == "1");

    // Dashboard must NOT 500 and must fail-closed local_free_cash_usd == 0 on corrupt reservation rows.
    const auto dash = rig.call("GET", "/api/dashboard", {}, "paper");
    REQUIRE(dash.status == 200);
    CHECK(dash.json["anti_default_guard"]["local_free_cash_usd"].get<double>() == doctest::Approx(0.0));
    CHECK(dash.json["anti_default_guard"]["effective_free_cash_usd"].get<double>() == doctest::Approx(0.0));
    CHECK(dash.json["anti_default_guard"]["cash_block_active"] == true);

    // Health endpoint must reveal degraded snapshot instead of reporting healthy.
    const auto health = rig.call("GET", "/api/health", {}, "paper");
    REQUIRE(health.status == 200);
    CHECK(health.json["status"] == "degraded");
    CHECK(health.json.contains("snapshot_degraded_accounts"));
}

TEST_CASE("D06 P1-2: corrupt pos_prot row is surfaced by reconcile/health and cleanly deleted with orphan comp cleanup") {
    m4capi::Rig rig;
    auto& ledger = rig.srv->context().store.ledger(core::BrokerType::Paper);
    storage::ManualPosition mp;
    mp.symbol = "NVDA";
    mp.shares = core::Shares::of(10);
    mp.avg_cost = core::Px::from_units(100);
    mp.total_cost_basis = core::Money::from_units(1000);
    ledger.save_manual_position(mp, "2026-12-12T00:00:00Z");

    storage::QueuedCompensationOrder orphan;
    orphan.id = "comp-pprot-rdead-0";
    orphan.symbol = "NVDA";
    orphan.action = core::Action::Sell;
    orphan.quantity = core::Shares::of(5);
    orphan.original_trigger_price = core::Px::from_units(95);
    orphan.status = core::CompStatus::Queued;
    orphan.created_at = "2026-12-12T00:00:00Z";
    ledger.save_compensation_order(orphan, "2026-12-12T00:00:00Z");
    ledger.set_kv("pos_prot:NVDA", "{corrupt_protection_json", "2026-12-12T00:00:00Z");

    // Reconcile on strand must detect the corrupt protection plan in corrupt_rows_count & corrupt_protections_count.
    const Json rec = rig.srv->manager().actor(core::BrokerType::Paper).post_sync(
        [](engine::EngineContext& ctx, engine::OrderGateway&) {
            ctx.touch();
            return engine::reconcile_positions(ctx);
        });
    CHECK(rec["status"] == "mismatch");
    CHECK(rec["corrupt_rows_count"].get<std::size_t>() >= 1U);
    CHECK(rec["corrupt_protections_count"].get<std::size_t>() == 1U);

    const auto list_before = rig.call("GET", "/api/position-protections", {}, "paper");
    REQUIRE(list_before.status == 200);
    CHECK(list_before.header("x-gridtrader-snapshot-degraded") == "1");
    CHECK(list_before.header("x-gridtrader-corrupt-protections").find("NVDA") != std::string::npos);

    const auto health_before = rig.call("GET", "/api/health", {}, "paper");
    REQUIRE(health_before.status == 200);
    CHECK(health_before.json["status"] == "degraded");
    CHECK(health_before.json.contains("corrupt_protection_accounts"));

    // PUT refuses auto-overwrite while corrupt; DELETE cleans KV + orphan comp-pprot-* so re-PUT succeeds!
    const Json sl_rule{{"kind", "stop_loss"}, {"trigger_price", 90.0}, {"qty_mode", "percent"}, {"qty_pct", 100.0}, {"exec_type", "market"}};
    CHECK(rig.call("PUT", "/api/position-protections/NVDA", Json{{"rules", Json::array({sl_rule})}}.dump(), "paper").status == 400);

    const auto del = rig.call("DELETE", "/api/position-protections/NVDA", {}, "paper");
    REQUIRE(del.status == 200);
    CHECK(del.json.value("removed_corrupt", false) == true);
    CHECK_FALSE(ledger.get_kv("pos_prot:NVDA").has_value());
    const auto comp_after = ledger.get_compensation_order("comp-pprot-rdead-0");
    REQUIRE(comp_after.has_value());
    CHECK(comp_after->status == core::CompStatus::CancelledUser);

    const auto put_ok = rig.call("PUT", "/api/position-protections/NVDA", Json{{"rules", Json::array({sl_rule})}}.dump(), "paper");
    REQUIRE(put_ok.status == 200);
    const auto snap_clean = rig.srv->manager().actor(core::BrokerType::Paper).snapshot();
    REQUIRE(snap_clean != nullptr);
    CHECK_FALSE(snap_clean->snapshot_degraded);
    CHECK(snap_clean->corrupt_protection_plans.empty());
}
