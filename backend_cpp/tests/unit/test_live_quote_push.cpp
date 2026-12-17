// Real-time WebSocket quote push + Shioaji US/TW tick ingestion parity regressions.
#include "doctest_include.hpp"
#include "m2_http_client.hpp"
#include "m3_env.hpp"
#include "m3_mock_http.hpp"
#include "m4c_api_support.hpp"

#include "api/app_server.hpp"
#include "api/quote_push_hub.hpp"
#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

using namespace gt;
using namespace gt::broker;
using Json = nlohmann::json;

namespace {

core::Px px(const char* s) { return core::parse_px(s).value(); }

FeedJson obj(std::initializer_list<std::pair<const char*, FeedJson>> kv) {
    FeedJson j = FeedJson::object();
    for (const auto& [k, v] : kv) j[k] = v;
    return j;
}

feeds::Quote make_us_quote(const std::string& sym, const char* price, std::int64_t ts_ms) {
    feeds::Quote q;
    q.symbol = sym;
    q.price = px(price);
    q.prev_close = px("100.00");
    q.change_pct = feeds::pct_change(q.price, q.prev_close);
    q.high_52w = px("150.00");
    q.low_52w = px("80.00");
    q.drawdown_pct = feeds::pct_change(q.price, q.high_52w);
    q.ts_utc_ms = ts_ms;
    q.source = feeds::QuoteSource::ShioajiUs;
    q.high_52w_is_live = true;
    q.rth_session_ready = true;
    q.origin = feeds::QuoteOrigin::StreamTick;
    return q;
}

}  // namespace

TEST_SUITE("live_quote_push") {
    TEST_CASE("QuotePushHub isolates live vs sim tiers, coalesces bursts, clamps future ts, and skips send without WS clients") {
        api::QuotePushHub hub(25);
        std::mutex mu;
        std::vector<Json> sent;
        std::atomic<int> inv_us_live{0};
        std::atomic<int> inv_us_sim{0};
        std::atomic<int> inv_tw{0};
        std::atomic<bool> has_clients{true};

        api::QuotePushHub::Callbacks cb;
        cb.has_clients = [&] { return has_clients.load(); };
        cb.send = [&](std::string text) {
            const std::lock_guard<std::mutex> lock(mu);
            sent.push_back(Json::parse(text));
        };
        cb.invalidate_stream = [&](core::Market m, bool is_live) {
            if (m == core::Market::US) (is_live ? inv_us_live : inv_us_sim).fetch_add(1);
            else inv_tw.fetch_add(1);
        };
        cb.now_utc_ms = [] { return 1'796'655'000'000LL; };
        hub.start(std::move(cb));

        // 1) Rapid burst on live tier + older out-of-order live tick + sim tier isolated on its own frame
        hub.on_quote(core::BrokerType::ShioajiLive, make_us_quote("TSLA", "389.10", 1'796'655'000'100LL));
        hub.on_quote(core::BrokerType::ShioajiLive, make_us_quote("TSLA", "389.25", 1'796'655'000'200LL));
        hub.on_quote(core::BrokerType::ShioajiLive, make_us_quote("TSLA", "389.05", 1'796'655'000'150LL));  // older ts
        hub.on_quote(core::BrokerType::ShioajiLive, make_us_quote("SMH", "251.40", 1'796'655'000'210LL));
        // Sim tick with future timestamp must NOT interfere with live tier (Audit P2-3 + P3)!
        hub.on_quote(core::BrokerType::ShioajiSim, make_us_quote("TSLA", "389.99", 1'796'655'999'000LL));
        // Paper / IBKR accounts are ignored cleanly
        hub.on_quote(core::BrokerType::Paper, make_us_quote("TSLA", "100.00", 1'796'655'000'300LL));

        REQUIRE(m3test::wait_for([&] {
            const std::lock_guard<std::mutex> lock(mu);
            return sent.size() >= 2U;
        }, 5'000));
        {
            const std::lock_guard<std::mutex> lock(mu);
            REQUIRE(sent.size() == 2U);
            bool saw_live = false, saw_sim = false;
            for (const auto& msg : sent) {
                CHECK(msg["type"] == "quotes");
                CHECK(msg["market"] == "US");
                const std::string tier = msg["tier"].get<std::string>();
                if (tier == "live") {
                    saw_live = true;
                    REQUIRE(msg["quotes"].size() == 2U);
                    std::map<std::string, double> prices;
                    for (const auto& q : msg["quotes"]) prices[q["symbol"].get<std::string>()] = q["price"].get<double>();
                    CHECK(prices["TSLA"] == doctest::Approx(389.25));
                    CHECK(prices["SMH"] == doctest::Approx(251.40));
                } else if (tier == "sim") {
                    saw_sim = true;
                    REQUIRE(msg["quotes"].size() == 1U);
                    CHECK(msg["quotes"][0]["symbol"] == "TSLA");
                    CHECK(msg["quotes"][0]["price"].get<double>() == doctest::Approx(389.99));
                }
            }
            CHECK(saw_live);
            CHECK(saw_sim);
        }
        CHECK(inv_us_live.load() >= 1);
        CHECK(inv_us_sim.load() >= 1);
        CHECK(inv_tw.load() == 0);

        // 2) Audit P3: sim's future timestamp was clamped to now_utc_ms, so a real normal-ts sim tick STILL flows!
        hub.on_quote(core::BrokerType::ShioajiSim, make_us_quote("TSLA", "390.10", 1'796'655'000'500LL));
        REQUIRE(m3test::wait_for([&] {
            const std::lock_guard<std::mutex> lock(mu);
            return sent.size() >= 3U;
        }, 5'000));
        {
            const std::lock_guard<std::mutex> lock(mu);
            CHECK(sent.back()["tier"] == "sim");
            CHECK(sent.back()["quotes"][0]["price"].get<double>() == doctest::Approx(390.10));
        }

        // 3) Identical price repeated later -> deduped, no new WS batch!
        const std::size_t before_dup = [&] {
            const std::lock_guard<std::mutex> lock(mu);
            return sent.size();
        }();
        hub.on_quote(core::BrokerType::ShioajiLive, make_us_quote("TSLA", "389.25", 1'796'655'000'600LL));
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        {
            const std::lock_guard<std::mutex> lock(mu);
            CHECK(sent.size() == before_dup);
        }

        // 4) No WS clients connected -> DashboardCache still invalidated, zero WS frames serialized
        has_clients.store(false);
        const int inv_before = inv_us_live.load();
        hub.on_quote(core::BrokerType::ShioajiLive, make_us_quote("TSLA", "389.80", 1'796'655'000'800LL));
        REQUIRE(m3test::wait_for([&] { return inv_us_live.load() > inv_before; }, 5'000));
        {
            const std::lock_guard<std::mutex> lock(mu);
            CHECK(sent.size() == before_dup);
        }

        // 5) Concurrent producers during stop() (TSan safety)
        std::atomic<bool> stop_producers{false};
        std::thread p1([&] {
            for (int i = 0; i < 200 && !stop_producers.load(); ++i) {
                const std::string p = std::to_string(390 + (i % 50)) + ".00";
                hub.on_quote(core::BrokerType::ShioajiLive, make_us_quote("TSLA", p.c_str(), 1'796'655'001'000LL + i));
            }
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        hub.stop();
        stop_producers.store(true);
        p1.join();
    }

    TEST_CASE("ShioajiUSBroker and ShioajiTWBroker invoke on_live_quote outside mutex and enforce P1-1 trigger safety") {
        m3test::MockHttp http;
        core::SystemClock clock;
        market::TwseCalendarRegistry cal;
        market::QuoteBoard board;
        SessionPool pool;
        feeds::MarketDataProvider md_tw{feeds::MdpOptions{core::Market::TW, 60'000, true, false}, http, clock, cal};
        feeds::MarketDataProvider md_us{feeds::MdpOptions{core::Market::US, 60'000, true, false}, http, clock, cal};
        auto sup = std::make_shared<SidecarSupervisor>(m3test::sim_supervisor(400), clock);
        REQUIRE(sup->start().has_value());
        ShioajiCredentials creds{"FAKE-KEY", "FAKE-SECRET", "", "", "", true};

        std::mutex cb_mu;
        std::vector<std::pair<core::BrokerType, feeds::Quote>> received;
        LiveQuoteCallback on_live = [&](core::BrokerType acct, const feeds::Quote& q) {
            const std::lock_guard<std::mutex> lock(cb_mu);
            received.emplace_back(acct, q);
        };

        ShioajiTWBroker tw(ShioajiDeps{sup, md_tw, board, clock, cal, pool, on_live}, creds);
        ShioajiUSBroker us(ShioajiDeps{sup, md_us, board, clock, cal, pool, on_live}, creds);
        REQUIRE(tw.connect().connected);
        REQUIRE(us.connect().connected);
        const std::string sid = us.session_id();

        const std::int64_t t_now = clock.now_utc_ms();
        const auto iso_ago = [&](std::int64_t ms) { return core::format_iso_utc(t_now - ms); };
        // P1-1 branch A: close=null, updates_last=false, price=999 with NO prior cache -> MUST be dropped!
        REQUIRE(sup->call("fake.inject",
                          obj({{"fault", "push_tick"},
                               {"session_id", sid},
                               {"region", "US"},
                               {"code", "TSLA"},
                               {"simtrade", false},
                               {"raw_tick", obj({{"close", nullptr},
                                                 {"price", "999.00"},
                                                 {"updates_last", false},
                                                 {"open", "410.00"},
                                                 {"session", "Regular"},
                                                 {"datetime", iso_ago(5'000)}})}}))
                    .has_value());
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        CHECK_FALSE(board.snapshot(core::Symbol("TSLA"), core::OrderLot::Common).has_value());
        {
            const std::lock_guard<std::mutex> lock(cb_mu);
            CHECK(received.empty());
        }

        // P1-1 branch B: seed a stale cached tick on AAPL, then send close=null + updates_last=false -> MUST NOT
        // re-stamp stale cached price into QuoteBoard or upgrade it to fresh StreamTick!
        REQUIRE(sup->call("fake.inject",
                          obj({{"fault", "push_tick"},
                               {"session_id", sid},
                               {"region", "US"},
                               {"code", "AAPL"},
                               {"simtrade", false},
                               {"raw_tick", obj({{"close", "190.00"},
                                                 {"open", "189.00"},
                                                 {"stale", true},
                                                 {"session", "Regular"},
                                                 {"datetime", iso_ago(10'000)}})}}))
                    .has_value());
        REQUIRE(m3test::wait_for([&] {
            const std::lock_guard<std::mutex> lock(cb_mu);
            return received.size() == 1U;
        }, 5'000));
        CHECK(us.get_cached_quote("AAPL")->is_stale);
        CHECK_FALSE(board.snapshot(core::Symbol("AAPL"), core::OrderLot::Common).has_value());

        REQUIRE(sup->call("fake.inject",
                          obj({{"fault", "push_tick"},
                               {"session_id", sid},
                               {"region", "US"},
                               {"code", "AAPL"},
                               {"simtrade", false},
                               {"raw_tick", obj({{"close", nullptr},
                                                 {"price", "195.00"},
                                                 {"updates_last", false},
                                                 {"open", "189.00"},
                                                 {"stale", false},
                                                 {"session", "Regular"},
                                                 {"datetime", iso_ago(4'000)}})}}))
                    .has_value());
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        CHECK_FALSE(board.snapshot(core::Symbol("AAPL"), core::OrderLot::Common).has_value());
        CHECK(us.get_cached_quote("AAPL")->is_stale);
        CHECK(us.get_cached_quote("AAPL")->price == px("190.00"));
        {
            const std::lock_guard<std::mutex> lock(cb_mu);
            CHECK(received.size() == 1U);  // no bogus push!
        }

        // 1) Real US tick with close=null, price=452.45, updates_last=true, pct_chg=1.25, exchange_datetime only
        REQUIRE(sup->call("fake.inject",
                          obj({{"fault", "push_tick"},
                               {"session_id", sid},
                               {"region", "US"},
                               {"code", "SMH"},
                               {"simtrade", false},
                               {"raw_tick", obj({{"close", nullptr},
                                                 {"price", "452.45"},
                                                 {"updates_last", true},
                                                 {"open", "449.00"},
                                                 {"high", "453.00"},
                                                 {"low", "448.50"},
                                                 {"volume", 100},
                                                 {"price_chg", "5.59"},
                                                 {"pct_chg", "1.25"},
                                                 {"session", "Regular"},
                                                 {"exchange_datetime", iso_ago(5'000)}})}}))
                    .has_value());

        REQUIRE(m3test::wait_for([&] {
            const std::lock_guard<std::mutex> lock(cb_mu);
            return received.size() >= 2U;
        }, 5'000));
        {
            const std::lock_guard<std::mutex> lock(cb_mu);
            CHECK(received.back().first == core::BrokerType::ShioajiSim);
            CHECK(received.back().second.symbol == "SMH");
            CHECK(received.back().second.price == px("452.45"));
            CHECK(received.back().second.change_pct == core::parse_ratio("1.25").value());
            // R26-S1-P2-01: independent snapshot reference (449.22) takes precedence over derived price - price_chg (446.86).
            CHECK(received.back().second.prev_close == px("449.22"));
            CHECK(received.back().second.rth_session_ready);
            CHECK_FALSE(received.back().second.is_stale);
        }
        const auto bq = board.snapshot(core::Symbol("SMH"), core::OrderLot::Common);
        REQUIRE(bq.has_value());
        CHECK(bq->last == px("452.45"));

        // 2) Older stale tick (ts < prev_q->ts) must NOT overwrite fresh RTH quote!
        REQUIRE(sup->call("fake.inject",
                          obj({{"fault", "push_tick"},
                               {"session_id", sid},
                               {"region", "US"},
                               {"code", "SMH"},
                               {"simtrade", false},
                               {"raw_tick", obj({{"close", "440.00"},
                                                 {"open", "449.00"},
                                                 {"stale", true},
                                                 {"session", "Regular"},
                                                 {"datetime", iso_ago(6'000)}})}}))
                    .has_value());
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        CHECK(us.get_quote("SMH").price == px("452.45"));
        CHECK_FALSE(us.get_quote("SMH").is_stale);

        // 3) Extended-hours US tick updates UI via on_live_quote with extended_price, never reaches QuoteBoard!
        REQUIRE(sup->call("fake.inject",
                          obj({{"fault", "push_tick"},
                               {"session_id", sid},
                               {"region", "US"},
                               {"code", "SMH"},
                               {"simtrade", false},
                               {"raw_tick", obj({{"close", "452.45"},
                                                 {"ext_close", "454.10"},
                                                 {"open", "0"},
                                                 {"session", "AfterHours"},
                                                 {"datetime", iso_ago(1'000)}})}}))
                    .has_value());
        REQUIRE(m3test::wait_for([&] {
            const std::lock_guard<std::mutex> lock(cb_mu);
            return received.size() >= 3U;
        }, 5'000));
        {
            const std::lock_guard<std::mutex> lock(cb_mu);
            CHECK(received.back().second.extended_session == feeds::ExtendedSession::Post);
            CHECK(received.back().second.extended_price == std::optional<core::Px>(px("454.10")));
            CHECK_FALSE(received.back().second.rth_session_ready);
        }
        CHECK(board.snapshot(core::Symbol("SMH"), core::OrderLot::Common)->last == px("452.45"));  // untouched!

        // 4) TW common tick invokes on_live_quote; TW odd-lot tick does NOT invoke common quote callback
        const std::size_t before_tw = [&] {
            const std::lock_guard<std::mutex> lock(cb_mu);
            return received.size();
        }();
        REQUIRE(sup->call("fake.inject", obj({{"fault", "push_tick"}, {"session_id", sid}, {"code", "2330"}, {"close", "2265.00"}, {"intraday_odd", true}}))
                    .has_value());
        REQUIRE(sup->call("fake.inject", obj({{"fault", "push_tick"}, {"session_id", sid}, {"code", "2330"}, {"close", "2255.00"}, {"intraday_odd", false}}))
                    .has_value());
        REQUIRE(m3test::wait_for([&] {
            const std::lock_guard<std::mutex> lock(cb_mu);
            return received.size() > before_tw;
        }, 5'000));
        {
            const std::lock_guard<std::mutex> lock(cb_mu);
            CHECK(received.back().first == core::BrokerType::ShioajiTwSim);
            CHECK(received.back().second.symbol == "2330");
            CHECK(received.back().second.price == px("2255.00"));
        }
    }

    TEST_CASE("AppServer end-to-end pushes live quote batches with tier tag over RFC 6455 /ws") {
        m4capi::TempDir data{"data"};
        m4capi::TempDir dist{"dist"};
        std::filesystem::create_directories(dist.path());
        std::ofstream(dist.path() / "index.html") << "<!doctype html><title>GT</title>";
        api::AppServerConfig cfg;
        cfg.host = "127.0.0.1";
        cfg.port = 0;
        cfg.data_dir = data.path();
        cfg.static_dir = dist.path();
        cfg.monitor = false;
        cfg.offline = true;
        cfg.sidecars = false;
        cfg.seed_demo = false;
        cfg.quote_push_interval_ms = 20;
        cfg.market_http = std::make_shared<m3test::MockHttp>();
        cfg.telegram_http = std::make_shared<m3test::MockHttp>();
        cfg.env = [](std::string_view) -> std::optional<std::string> { return std::nullopt; };
        api::AppServer srv(cfg);
        srv.start();
        const std::uint16_t port = srv.port();

        const auto ticket_resp = m2test::request(port, "POST", "/api/auth/ws-ticket",
                                                 {{"Host", "127.0.0.1"}, {"Content-Type", "application/json"}}, "{}");
        REQUIRE(ticket_resp.status == 200);
        const std::string ticket = Json::parse(ticket_resp.body).at("ticket").get<std::string>();

        m2test::Conn ws(port);
        ws.send(m2test::ws_handshake("/ws?ticket=" + ticket, {{"Host", "127.0.0.1"}}));
        const auto hs = ws.read_response();
        REQUIRE(hs.status == 101);
        REQUIRE(m3test::wait_for([&] { return srv.http().ws_session_count() == 1U; }, 3'000));

        REQUIRE(srv.quote_push_hub() != nullptr);
        srv.quote_push_hub()->on_quote(core::BrokerType::ShioajiLive, make_us_quote("SPCX", "128.90", 1'796'655'100'000LL));

        const auto frame = ws.ws_read(5'000);
        REQUIRE(frame.has_value());
        CHECK(frame->first == 0x1U);
        const Json msg = Json::parse(frame->second);
        CHECK(msg["type"] == "quotes");
        CHECK(msg["market"] == "US");
        CHECK(msg["tier"] == "live");
        REQUIRE(msg["quotes"].is_array());
        REQUIRE(msg["quotes"].size() == 1U);
        CHECK(msg["quotes"][0]["symbol"] == "SPCX");
        CHECK(msg["quotes"][0]["price"].get<double>() == doctest::Approx(128.90));
        CHECK(msg["quotes"][0]["source"] == "shioaji_us");

        srv.stop();
    }

    TEST_CASE("ShioajiTWBroker & ShioajiUSBroker focused orderbook subscriptions & live book/trade callbacks") {
        using namespace broker;
        core::SystemClock clock;
        market::TwseCalendarRegistry cal;
        market::QuoteBoard board;
        SessionPool pool;
        m3test::MockHttp http;
        feeds::MarketDataProvider md_tw{feeds::MdpOptions{core::Market::TW, 60'000, true, false}, http, clock, cal};
        feeds::MarketDataProvider md_us{feeds::MdpOptions{core::Market::US, 60'000, true, false}, http, clock, cal};
        auto sup = std::make_shared<SidecarSupervisor>(m3test::sim_supervisor(400), clock);
        REQUIRE(sup->start().has_value());
        ShioajiCredentials creds{"FAKE-KEY-OB", "FAKE-SECRET-OB", "", "", "", true};

        std::mutex mu;
        std::vector<std::pair<core::BrokerType, LiveBookEvent>> books;
        std::vector<std::pair<core::BrokerType, LiveTradeEvent>> trades;
        LiveBookCallback on_bk = [&](core::BrokerType acct, const LiveBookEvent& b) {
            const std::lock_guard<std::mutex> lock(mu);
            books.emplace_back(acct, b);
        };
        LiveTradeCallback on_tr = [&](core::BrokerType acct, const LiveTradeEvent& t) {
            const std::lock_guard<std::mutex> lock(mu);
            trades.emplace_back(acct, t);
        };

        ShioajiTWBroker tw(ShioajiDeps{sup, md_tw, board, clock, cal, pool, {}, on_bk, on_tr}, creds);
        ShioajiUSBroker us(ShioajiDeps{sup, md_us, board, clock, cal, pool, {}, on_bk, on_tr}, creds);
        REQUIRE(tw.connect().connected);
        REQUIRE(us.connect().connected);

        // 1) TW common 5-level book focus -> receives 5-level L2 book & trades
        REQUIRE(tw.set_book_focus("2330", false));
        REQUIRE(m3test::wait_for([&] {
            const std::lock_guard<std::mutex> lock(mu);
            for (const auto& [a, b] : books) {
                if (a == core::BrokerType::ShioajiTwSim && b.symbol == "2330" && !b.intraday_odd) return true;
            }
            return false;
        }, 5'000));
        {
            const std::lock_guard<std::mutex> lock(mu);
            bool found = false;
            for (const auto& [a, b] : books) {
                if (a == core::BrokerType::ShioajiTwSim && b.symbol == "2330" && !b.intraday_odd) {
                    CHECK(b.depth_levels == 5U);
                    CHECK(b.bids.size() == 5U);
                    CHECK(b.asks.size() == 5U);
                    CHECK(b.source == "shioaji_tw_l2");
                    found = true;
                    break;
                }
            }
            CHECK(found);
        }

        // 2) TW intraday odd-lot 5-level book focus
        REQUIRE(tw.set_book_focus("2330", true));
        REQUIRE(m3test::wait_for([&] {
            const std::lock_guard<std::mutex> lock(mu);
            for (const auto& [a, b] : books) {
                if (a == core::BrokerType::ShioajiTwSim && b.symbol == "2330" && b.intraday_odd) return true;
            }
            return false;
        }, 5'000));

        // 3) US L1 BBO focus (SMH -> AAPL): verifies UsBidAsk subscribe, stream accounting, and clean unsubscribe
        REQUIRE(us.set_book_focus("SMH", false));
        CHECK(us.get_status().subscribed_count == 2);  // extra tick + bidask
        REQUIRE(m3test::wait_for([&] {
            const std::lock_guard<std::mutex> lock(mu);
            for (const auto& [a, b] : books) {
                if (a == core::BrokerType::ShioajiSim && b.symbol == "SMH") return true;
            }
            return false;
        }, 5'000));
        {
            const std::lock_guard<std::mutex> lock(mu);
            bool found = false;
            for (const auto& [a, b] : books) {
                if (a == core::BrokerType::ShioajiSim && b.symbol == "SMH") {
                    CHECK(b.depth_levels == 1U);
                    CHECK(b.bids.size() == 1U);
                    CHECK(b.asks.size() == 1U);
                    CHECK(b.source == "shioaji_us_l1");
                    CHECK_FALSE(b.stale);
                    found = true;
                    break;
                }
            }
            CHECK(found);
        }

        REQUIRE(us.set_book_focus("AAPL", false));
        CHECK(us.get_status().subscribed_count == 2);  // old SMH streams cleanly released (zero leak!)
        REQUIRE(m3test::wait_for([&] {
            const std::lock_guard<std::mutex> lock(mu);
            for (const auto& [a, b] : books) {
                if (a == core::BrokerType::ShioajiSim && b.symbol == "AAPL") return true;
            }
            return false;
        }, 5'000));
    }

    TEST_CASE("MarketBookHub REST /api/market/orderbook & coalesced RFC 6455 /ws orderbook push") {
        m4capi::TempDir data{"data"};
        m4capi::TempDir dist{"dist"};
        std::filesystem::create_directories(dist.path());
        std::ofstream(dist.path() / "index.html") << "<!doctype html><title>GT</title>";
        api::AppServerConfig cfg;
        cfg.host = "127.0.0.1";
        cfg.port = 0;
        cfg.data_dir = data.path();
        cfg.static_dir = dist.path();
        cfg.monitor = false;
        cfg.offline = true;
        cfg.sidecars = false;
        cfg.seed_demo = false;
        cfg.quote_push_interval_ms = 20;
        cfg.market_http = std::make_shared<m3test::MockHttp>();
        cfg.telegram_http = std::make_shared<m3test::MockHttp>();
        cfg.env = [](std::string_view) -> std::optional<std::string> { return std::nullopt; };
        api::AppServer srv(cfg);
        srv.start();
        const std::uint16_t port = srv.port();
        REQUIRE(srv.market_book_hub() != nullptr);

        // Invalid lot query returns 400
        const auto bad_lot = m2test::request(port, "GET", "/api/market/orderbook/2330?lot=weird",
                                             {{"Host", "127.0.0.1"}, {"X-Account-Id", "shioaji_tw_live"}});
        CHECK(bad_lot.status == 400);

        // Focus 2330 common via REST -> returns empty/quote snapshot and focuses hub on (TW, live, 2330, common)
        const auto init_resp = m2test::request(port, "GET", "/api/market/orderbook/2330?lot=common",
                                               {{"Host", "127.0.0.1"}, {"X-Account-Id", "shioaji_tw_live"}});
        REQUIRE(init_resp.status == 200);
        const Json init_j = Json::parse(init_resp.body);
        CHECK(init_j["symbol"] == "2330");
        CHECK(init_j["market"] == "TW");
        CHECK(init_j["lot"] == "common");

        // Open WebSocket and inject a 5-level TW book + 45 trades (cap at 40) + unfocused 2317 (suppressed!)
        const auto ticket_resp = m2test::request(port, "POST", "/api/auth/ws-ticket",
                                                 {{"Host", "127.0.0.1"}, {"Content-Type", "application/json"}}, "{}");
        REQUIRE(ticket_resp.status == 200);
        const std::string ticket = Json::parse(ticket_resp.body).at("ticket").get<std::string>();

        m2test::Conn ws(port);
        ws.send(m2test::ws_handshake("/ws?ticket=" + ticket, {{"Host", "127.0.0.1"}}));
        REQUIRE(ws.read_response().status == 101);
        REQUIRE(m3test::wait_for([&] { return srv.http().ws_session_count() == 1U; }, 3'000));

        broker::LiveBookEvent unfocused;
        unfocused.symbol = "2317";
        unfocused.depth_levels = 5;
        unfocused.ts_utc_ms = 1'796'655'100'000LL;
        unfocused.source = "shioaji_tw_l2";
        unfocused.bids = {{px("200"), 10, 0}};
        unfocused.asks = {{px("201"), 10, 0}};
        srv.market_book_hub()->on_book(core::BrokerType::ShioajiTwLive, unfocused);

        broker::LiveBookEvent focused;
        focused.symbol = "2330";
        focused.depth_levels = 5;
        focused.ts_utc_ms = 1'796'655'101'000LL;
        focused.source = "shioaji_tw_l2";
        focused.bids = {{px("1000"), 10, 2}, {px("995"), 20, -1}};
        focused.asks = {{px("1005"), 15, 0}, {px("1010"), 35, 3}};
        srv.market_book_hub()->on_book(core::BrokerType::ShioajiTwLive, focused);
        for (int i = 0; i < 45; ++i) {
            broker::LiveTradeEvent tr;
            tr.symbol = "2330";
            tr.price = px("1000");
            tr.volume = i + 1;
            tr.ts_utc_ms = 1'796'655'101'000LL + i * 100;
            tr.tick_type = (i % 2 == 0) ? 1 : 2;
            tr.bid_side_total_vol = 500;
            tr.ask_side_total_vol = 700;
            srv.market_book_hub()->on_trade(core::BrokerType::ShioajiTwLive, tr);
        }

        const auto frame = ws.ws_read(5'000);
        REQUIRE(frame.has_value());
        const Json msg = Json::parse(frame->second);
        CHECK(msg["type"] == "orderbook");
        CHECK(msg["market"] == "TW");
        CHECK(msg["tier"] == "live");
        CHECK(msg["symbol"] == "2330");
        CHECK(msg["lot"] == "common");
        const Json& ob = msg["orderbook"];
        CHECK(ob["total_bid_vol"].get<int>() == 30);
        CHECK(ob["total_ask_vol"].get<int>() == 50);
        CHECK(ob["bid_ratio_pct"].get<double>() == doctest::Approx(37.5));
        CHECK(ob["ask_ratio_pct"].get<double>() == doctest::Approx(62.5));
        CHECK(ob["spread"].get<double>() == doctest::Approx(5.0));
        CHECK(ob["trades"].size() == 40U);
        CHECK(ob["trades"][0]["volume"].get<int>() == 45);
        CHECK(ob["bid_side_total_vol"].get<int>() == 500);
        CHECK(ob["ask_side_total_vol"].get<int>() == 700);

        // REST snapshot matches and preserves sim/live tier isolation (ShioajiTwSim stays empty!)
        const auto sim_resp = m2test::request(port, "GET", "/api/market/orderbook/2330?lot=common",
                                              {{"Host", "127.0.0.1"}, {"X-Account-Id", "shioaji_tw_sim"}});
        REQUIRE(sim_resp.status == 200);
        CHECK(Json::parse(sim_resp.body)["bids"].empty());

        srv.stop();
    }
}
