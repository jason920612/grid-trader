// Scripted transport and dated TW/US trades shared by the R16 and R17 broker cases.
#pragma once
#include "m3_env.hpp"
#include "m4b_support.hpp"
#include "native_mock_v181.hpp"
#include "broker/native/native_protocol.hpp"
#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"

namespace native_broker_fixture {
using namespace gt;
using namespace gt::broker;
using namespace gt::broker::native;
using core::Shares;
using m4a::px;

inline FeedJson opened(int login = 1) {
    auto accounts = native_test::default_accounts_json();
    return FeedJson{{"session_id", "fixture"}, {"login_id", login}, {"accounts", accounts},
                    {"stock_account", accounts[0]}, {"us_account", accounts[1]}, {"us_halts", FeedJson::array()},
                    {"halt_coverage_ok", true}, {"halt_snapshot_gen", login}, {"publish_seq", login}, {"watermark_seq", 0}};
}

struct Transport final : IShioajiTransport {
    std::function<RpcResult(const std::string&, const FeedJson&)> handler;
    std::atomic<int> process{1};
    std::atomic<int> syncs{0};
    std::atomic<bool> is_ready{true};
    tl::expected<FeedJson, std::string> start() override { return FeedJson::object(); }
    void stop() override {}
    RpcResult call(const std::string& method, FeedJson p, int) override {
        if (method == "order.sync") ++syncs;
        return handler(method, p);
    }
    void add_event_handler(const std::string&, SidecarRpc::EventHandler) override {}
    void add_restart_handler(const std::string&, std::function<void(int)>) override {}
    void remove_handlers(const std::string&) override {}
    bool ready() const override { return is_ready.load(); }
    int generation() const override { return process.load(); }
    SidecarTier tier() const noexcept override { return SidecarTier::Sim; }
    ShioajiTransportKind kind() const noexcept override { return ShioajiTransportKind::Python; }
    std::string last_error() const override { return {}; }
};

struct Fixture {
    std::shared_ptr<Transport> tr = std::make_shared<Transport>();
    core::ManualClock clock{m4a::ny("2026-12-15", 10, 0), 100'000};
    m3test::MockHttp http;
    market::QuoteBoard board;
    market::TwseCalendarRegistry cal;
    feeds::MarketDataProvider md{feeds::MdpOptions{core::Market::US, 60'000, true, true}, http, clock, cal};
    SessionPool pool;
    ShioajiCredentials simulated{"mock", "mock", "", "", "", true};
    ShioajiDeps deps() { return ShioajiDeps{tr, md, board, clock, cal, pool}; }
    std::unique_ptr<ShioajiBrokerBase> make(bool tw) {
        if (tw) return std::make_unique<ShioajiTWBroker>(deps(), simulated);
        return std::make_unique<ShioajiUSBroker>(deps(), simulated);
    }
};

inline FeedJson trade(bool tw, const std::string& id, const std::string& state = "Submitted", int dealt = 0, int cancelled = 0) {
    auto row = tw ? native_test::tw_trade_json(id, state, 3, dealt, cancelled)
                  : native_test::us_trade_json(id, state, "10", std::to_string(dealt), std::to_string(cancelled));
    row["order"]["trade_date"] = "20261215";
    row["status"].erase("order_ts");
    // The US helper defaults to the limit price. Filled reports must agree with their executions.
    if (!tw && dealt > 0) row["status"]["avg_price"] = "180.000000";
    if (dealt > 0) row["status"]["deals"] = FeedJson::array({{{"seq", "A"}, {"quantity", dealt}, {"price", 180}}});
    return row;
}

inline BrokerOrderRequest request(bool tw) {
    BrokerOrderRequest req;
    req.symbol = core::Symbol(tw ? "2330" : "AAPL");
    req.action = core::Action::Buy;
    req.quantity = Shares::of(tw ? 3000 : 10);
    req.order_type = core::OrderType::Lmt;
    req.tif = tw ? storage::TifType::Rod : storage::TifType::Day;
    req.limit_price = core::OrderPx::snap(px(tw ? "600" : "180.25"), px(tw ? "1" : "0.01"), core::Round::HalfEven).value();
    return req;
}

inline std::shared_ptr<SessionSnapshot> snapshot(const std::string& url) {
    auto snap = std::make_shared<SessionSnapshot>();
    snap->session_id = "fixture";
    snap->login_id = snap->lease_epoch = snap->daemon_gen = 1;
    snap->simulation = true;
    snap->endpoint.base_url = url;
    snap->endpoint.auth_header = "Bearer mock";
    snap->instance_id = "inst-v181-01";
    const auto accounts = native_test::default_accounts_json();
    const auto selector = [&](std::size_t index) {
        const auto& a = accounts.at(index);
        return AccountSelector{wire_str(a.at("account_type")), wire_str(a.at("broker_id")), wire_str(a.at("account_id")), {}, true};
    };
    snap->s_acct = selector(0);
    snap->h_acct = selector(1);
    return snap;
}
}  // namespace native_broker_fixture
