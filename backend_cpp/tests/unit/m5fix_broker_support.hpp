// M5-Fix group BROKER test fixtures (P1-E P2-7 P2-10 P2-12: US trigger-grade source, adapter quote caches, UTF-8
// sanitizing, subscription retry).  Everything here is header-only (inline / templates) in namespace m5fix_broker so the
// group's P1 block can be moved verbatim into test_m5_audit_fix.cpp next to the other groups' blocks.
#pragma once

#include "m3_env.hpp"
#include "m5_support.hpp"

#include "broker/broker_factory.hpp"
#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"
#include "core/text.hpp"
#include "engine/bot_evaluate.hpp"
#include "engine/bot_rules.hpp"
#include "engine/subscriptions.hpp"
#include "engine/trailing_exit.hpp"
#include "market/feeds/yahoo_client.hpp"
#include "storage/codec_common.hpp"

#include <cstdint>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace m5fix_broker {

using namespace m5;

// ------------------------------------------------------------------------------------------------------ P1-E
// A Yahoo v8 chart answer: two daily bars (yesterday, today) + meta.regularMarketPrice / regularMarketTime (epoch s).
inline std::string yahoo_chart_json(const std::string& price, std::int64_t rmt_s, std::int64_t today_s) {
    const std::string y = std::to_string(today_s - 86'400), t = std::to_string(today_s);
    return R"({"chart":{"result":[{"meta":{"currency":"USD","regularMarketPrice":)" + price + R"(,"regularMarketTime":)" +
           std::to_string(rmt_s) + R"(},"timestamp":[)" + y + "," + t +
           R"(],"indicators":{"quote":[{"open":[120,110],"high":[121,125],"low":[119,100],"close":[120,)" + price +
           R"(],"volume":[1000,2000]}]}}],"error":null}})";
}

// What a Shioaji US adapter serves once quote.snapshots times out: a Yahoo fetch of the LIVE US market data exactly as
// BrokerFactory wires it for shioaji_live / shioaji_sim / ibkr (paper = the paper market data), the chart's print being
// `age_ms` old at `now` (the market data reads the injected clock).
inline feeds::Quote factory_yahoo_quote(const std::string& sym, const char* price, std::int64_t now, std::int64_t age_ms,
                                        bool paper = false) {
    m3test::MockHttp http;
    core::ManualClock clock(now, 1'000'000);
    market::TwseCalendarRegistry cal;
    market::QuoteBoard board;
    broker::BrokerFactory factory(broker::BrokerFactoryConfig{}, clock, cal, http, board);
    http.on("/v8/finance/chart/" + sym, 200, yahoo_chart_json(price, (now - age_ms) / 1000, now / 1000));
    return factory.market_data(paper, core::Market::US).get_raw_quote_no_override(sym);
}

// The MockBroker answers get_quote(q.symbol) with exactly `q` (e.g. the adapter's Yahoo fallback).
inline void serve_quote(Env& e, const feeds::Quote& q) {
    const std::lock_guard<std::mutex> lock(e.mock->mu);
    e.mock->full_quotes[q.symbol] = q;
}

// ------------------------------------------------------------------------------------------------ P2 fixtures
inline feeds::FeedJson obj(std::initializer_list<std::pair<const char*, feeds::FeedJson>> kv) {
    feeds::FeedJson j = feeds::FeedJson::object();
    for (const auto& [k, v] : kv) j[k] = v;
    return j;
}

// The REAL fake_sidecar.py (sim tier) with ONE QuoteBoard shared by every adapter built on the rig - what BrokerFactory
// does for the live and the sim tier (P2-7).  No subscription is made unless a test asks for one (no ticker threads).
struct SidecarRig {
    m3test::MockHttp http;
    core::SystemClock clock;
    market::TwseCalendarRegistry cal;
    market::QuoteBoard board;
    broker::SessionPool pool;
    feeds::MarketDataProvider md_tw{feeds::MdpOptions{core::Market::TW, 60'000, true, false}, http, clock, cal};
    feeds::MarketDataProvider md_us{feeds::MdpOptions{core::Market::US, 60'000, true, false}, http, clock, cal};
    std::shared_ptr<broker::SidecarSupervisor> sup = std::make_shared<broker::SidecarSupervisor>(m3test::sim_supervisor(300), clock);
    broker::ShioajiCredentials creds{"FAKE-KEY", "FAKE-SECRET", "", "", "", true};
    SidecarRig() {
        const auto hello = sup->start();
        REQUIRE_MESSAGE(hello.has_value(), (hello ? std::string() : hello.error()));
    }
    broker::ShioajiDeps tw_deps() { return broker::ShioajiDeps{sup, md_tw, board, clock, cal, pool}; }
    broker::ShioajiDeps us_deps() { return broker::ShioajiDeps{sup, md_us, board, clock, cal, pool}; }
    void inject(feeds::FeedJson f) { REQUIRE(sup->call("fake.inject", std::move(f)).has_value()); }
};

// A bare ShioajiBrokerBase (its sidecar is never started) that hands a test-made sidecar event to the shared event
// handling (ShioajiBrokerBase::on_event) - e.g. an sdk_event text the fake sidecar cannot produce (P2-10).
class EventProbeBroker final : public broker::ShioajiBrokerBase {
public:
    explicit EventProbeBroker(broker::ShioajiDeps deps)
        : ShioajiBrokerBase(std::move(deps), broker::ShioajiCredentials{"K", "S", "", "", "", true}, core::Market::TW) {}
    [[nodiscard]] core::BrokerType broker_type() const noexcept override { return core::BrokerType::ShioajiTwSim; }
    broker::BrokerConnectionStatus get_status() override {
        broker::BrokerConnectionStatus st;
        fill_status_common(st);
        return st;
    }
    feeds::Quote get_quote(const std::string&) override { return {}; }
    feeds::KbarsResult get_kbars_with_source(const std::string&, int, bool, bool, const std::string&) override { return {}; }
    broker::BrokerOrderResult place_order(const broker::BrokerOrderRequest&) override { return {}; }
    void deliver(const std::string& method, const feeds::FeedJson& params) { on_event(method, params); }

protected:
    [[nodiscard]] std::string account_kind() const override { return "stock"; }
    [[nodiscard]] std::string label() const override { return "永豐台股"; }
    void on_connected(const feeds::FeedJson&) override {}
    std::optional<broker::BrokerTradeStatus> parse_trade(const feeds::FeedJson&) override { return std::nullopt; }
};

struct ProbeRig {
    m3test::MockHttp http;
    core::ManualClock clock{ny("2026-12-08", 11), 1'000'000};
    market::TwseCalendarRegistry cal;
    market::QuoteBoard board;
    broker::SessionPool pool;
    feeds::MarketDataProvider md{feeds::MdpOptions{core::Market::TW, 60'000, false, false}, http, clock, cal};
    EventProbeBroker probe{broker::ShioajiDeps{std::make_shared<broker::SidecarSupervisor>(m3test::sim_supervisor(), clock), md,
                                               board, clock, cal, pool}};
};

}  // namespace m5fix_broker
