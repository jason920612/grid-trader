// Wave R12 Broker, Native Protocol, Halt Ordering, Reserve, Sidecar RPC & API/Storage regression suite (Round 10 + AG R10):
//   R10-01 (P0: zero/empty/invalid-price backfill on unsequenced deal [5@0, 5@100] quarantined as deal_conflict)
//   R10-02 (P1: partial-price deals [99@null, 1@98] without official avg_price never leak partial 98 as full avg_fill_price)
//   R10-05 (P1: native remember_trade_locked rejects unsequenced dup/zero-price backfill & positive deal_qty with order_qty==0)
//   R10-06 + R10-07 (P1: cross-day distinct-date recycled broker_order_id sync, rollover, cancel hint disambiguation & per-ID same-day isolation)
//   R10-10 + AG-R10-P2-2 (P2: publish_seq drops out-of-order snapshot after coverage=false; on_streams_lost triggers request_halt_resync)
//   R10-12 (P2: non-bool nested reserve status & status=false + non-string code stay OutcomeUnknown in both layers)
//   R10-14 + R10-15 + R10-16 + AG-R10-P2-1 + AG-R10-P3-2 (P2/P3: single-shot non-blocking DataStore handles, cross-version
//     account_row protection, cached/stale dashboard live kill_latched fold, non-blocking legacy_credentials check)
//   R10-18 + AG-R10-P3-1 (P2/P3: malformed JSON-RPC error object & error:null+result -> outcome_unknown; non-bool ambiguous safe)
#include "m3_env.hpp"
#include "m4b_support.hpp"
#include "m4c_api_support.hpp"
#include "native_mock_v181.hpp"

#include "api/dashboard_live.hpp"
#include "api/dto.hpp"
#include "api/routes_accounts.hpp"
#include "api/routes_dashboard.hpp"
#include "broker/native/native_protocol.hpp"
#include "broker/native/native_transport.hpp"
#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"
#include "broker/sidecar_rpc.hpp"

#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#if !defined(_WIN32)
#include <asio/local/stream_protocol.hpp>
#endif
#include <asio/read_until.hpp>
#include <asio/streambuf.hpp>
#include <asio/write.hpp>

#include <atomic>
#include <chrono>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace gt;
using namespace gt::broker;
using namespace gt::broker::native;
using core::Action;
using core::BrokerType;
using core::Money;
using core::Px;
using core::Ratio;
using core::Shares;
using m4a::money;
using m4a::ny;
using m4a::px;
using m4a::ratio;

namespace {

class ScriptedTransport12 : public IShioajiTransport {
public:
    ShioajiTransportKind transport_kind{ShioajiTransportKind::Http};
    SidecarTier tier_val{SidecarTier::Sim};
    std::function<RpcResult(const std::string&, const FeedJson&)> handler;
    std::mutex mu;
    std::map<std::string, SidecarRpc::EventHandler> handlers;
    std::atomic<int> resync_reqs{0};

    tl::expected<FeedJson, std::string> start() override { return FeedJson::object(); }
    void stop() override {}
    RpcResult call(const std::string& method, FeedJson params, int) override {
        if (handler) return handler(method, params);
        return FeedJson::object();
    }
    void request_halt_resync(const std::string&) noexcept override { ++resync_reqs; }
    void add_event_handler(const std::string& key, SidecarRpc::EventHandler cb) override {
        const std::lock_guard<std::mutex> lk(mu);
        handlers[key] = std::move(cb);
    }
    void add_restart_handler(const std::string&, std::function<void(int)>) override {}
    void remove_handlers(const std::string& key) override {
        const std::lock_guard<std::mutex> lk(mu);
        handlers.erase(key);
    }
    void emit_to_all(const std::string& method, const FeedJson& params) {
        std::vector<SidecarRpc::EventHandler> copy;
        {
            const std::lock_guard<std::mutex> lk(mu);
            for (const auto& [_, fn] : handlers) copy.push_back(fn);
        }
        for (const auto& fn : copy) fn(method, params);
    }
    [[nodiscard]] bool ready() const override { return true; }
    [[nodiscard]] int generation() const override { return 1; }
    [[nodiscard]] SidecarTier tier() const noexcept override { return tier_val; }
    [[nodiscard]] ShioajiTransportKind kind() const noexcept override { return transport_kind; }
    [[nodiscard]] std::string last_error() const override { return {}; }
};

struct BrokerHarness12 {
    std::shared_ptr<ScriptedTransport12> tr = std::make_shared<ScriptedTransport12>();
    core::ManualClock clock{ny("2026-12-15", 10, 0), 100'000};
    m3test::MockHttp http;
    market::QuoteBoard board;
    market::TwseCalendarRegistry cal;
    feeds::MarketDataProvider md{feeds::MdpOptions{core::Market::US, 60'000, true, true}, http, clock, cal};
    SessionPool pool;
    ShioajiCredentials creds{"k", "s", "", "", "", true};

    ShioajiDeps deps() { return ShioajiDeps{tr, md, board, clock, cal, pool}; }
};

}  // namespace

TEST_SUITE("native_shioaji_r10_wave12_broker") {

TEST_CASE("W12-B1: R10-01 zero-price unseq backfill quarantined; R10-02 partial-price avg cleared; AG-R10-P3-1 non-bool ambiguous") {
    // 1. R10-01 (P0): null deal_quantity + unsequenced [5@0, 5@100] (sum == order_qty == 10!) MUST quarantine!
    {
        BrokerTradeStatus st;
        st.order_qty = Shares::of(10);
        FeedJson w = {{"deal_quantity", nullptr}};
        FeedJson status = {{"status", "Filled"}, {"deal_quantity", nullptr}, {"avg_price", "100.00"},
                           {"deals", FeedJson::array({{{"seq", ""}, {"quantity", 5}, {"price", 0}, {"ts", 1000}},
                                                      {{"seq", ""}, {"quantity", 5}, {"price", 100}, {"ts", 1000}}})}};
        parse_trade_deals_and_status(w, status, px("100.00"), 1, true, "Filled", st);
        CHECK(st.deal_conflict);
        CHECK(st.status == TradeStatus::Unknown);
        CHECK(st.deals.empty());
    }
    // 1b. R10-01: non-numeric/invalid price resend ["bad", 100] on unsequenced deal also quarantines!
    {
        BrokerTradeStatus st;
        st.order_qty = Shares::of(10);
        FeedJson w = {{"deal_quantity", nullptr}};
        FeedJson status = {{"status", "Filled"}, {"deal_quantity", nullptr},
                           {"deals", FeedJson::array({{{"seq", ""}, {"quantity", 5}, {"price", "bad"}, {"ts", 1000}},
                                                      {{"seq", ""}, {"quantity", 5}, {"price", 100}, {"ts", 1000}}})}};
        parse_trade_deals_and_status(w, status, px("100.00"), 1, true, "Filled", st);
        CHECK(st.deal_conflict);
        CHECK(st.status == TradeStatus::Unknown);
    }
    // 2. R10-02 (P1): [99@null, 1@98] with official avg_price=null MUST NOT set avg_fill_price=98!
    {
        BrokerTradeStatus st;
        st.order_qty = Shares::of(100);
        FeedJson w = {{"deal_quantity", 100}};
        FeedJson status = {{"status", "Filled"}, {"deal_quantity", 100}, {"avg_price", nullptr},
                           {"deals", FeedJson::array({{{"seq", "1"}, {"quantity", 99}, {"price", nullptr}, {"ts", 1000}},
                                                      {{"seq", "2"}, {"quantity", 1}, {"price", "98.00"}, {"ts", 1001}}})}};
        parse_trade_deals_and_status(w, status, px("100.00"), 1, true, "Filled", st);
        CHECK_FALSE(st.deal_conflict);
        CHECK(st.price_is_tentative);
        CHECK(st.deals.empty());
        CHECK_FALSE(st.exact_avg_fill_price.has_value());
        CHECK_FALSE(st.exact_cum_gross.has_value());
        // Fallback is order_price (100.00), NEVER partial deal price (98.00)!
        REQUIRE(st.avg_fill_price.has_value());
        CHECK(*st.avg_fill_price == px("100.00"));
    }
    // 2b. R10-02 without order_price (Market order): quarantines as deal_conflict/Unknown instead of leaking partial 98!
    {
        BrokerTradeStatus st;
        st.order_qty = Shares::of(100);
        FeedJson w = {{"deal_quantity", 100}};
        FeedJson status = {{"status", "Filled"}, {"deal_quantity", 100}, {"avg_price", nullptr},
                           {"deals", FeedJson::array({{{"seq", "1"}, {"quantity", 99}, {"price", nullptr}, {"ts", 1000}},
                                                      {{"seq", "2"}, {"quantity", 1}, {"price", "98.00"}, {"ts", 1001}}})}};
        parse_trade_deals_and_status(w, status, std::nullopt, 1, true, "Filled", st);
        CHECK(st.deal_conflict);
        CHECK(st.status == TradeStatus::Unknown);
        CHECK_FALSE(st.avg_fill_price.has_value());
    }
    // 3. AG-R10-P3-1: non-bool data["ambiguous"] = "yes" does NOT throw nlohmann::json::type_error!
    {
        BrokerHarness12 h;
        h.tr->transport_kind = ShioajiTransportKind::Python;
        h.tr->handler = [](const std::string& m, const FeedJson&) -> RpcResult {
            if (m == "session.open") {
                return FeedJson{{"session_id", "sid-tw"}, {"login_id", 1}, {"accounts", FeedJson::array()},
                                {"stock_account", {{"broker_id", "9A95"}, {"account_id", "S1"}, {"signed", true}}}};
            }
            if (m == "order.sync") return FeedJson{{"trades", FeedJson::array()}};
            if (m == "order.cancel") {
                RpcError e;
                e.code = -32021;
                e.method = m;
                e.message = "not found";
                e.data = FeedJson{{"outcome_unknown", false}, {"ambiguous", "yes"}};
                return tl::unexpected(std::move(e));
            }
            return FeedJson::object();
        };
        ShioajiTWBroker tw(h.deps(), h.creds);
        REQUIRE(tw.connect().connected);
        const auto [ok, msg] = tw.cancel_order_with_hint("TW-NB", IBroker::CancelTargetHint{});
        CHECK_FALSE(ok);
        CHECK(msg.find("找不到") != std::string::npos);
    }
}

TEST_CASE("W12-B2: R10-05 native dup/zero-qty tracking; R10-06/07 cross-day rollover, multi-trade sync & hinted cancel") {
    // 1. R10-05 (P1): native remember_trade_locked rejects unsequenced dup [5@0, 5@100] & positive deal_qty with order_qty==0!
    {
        NativeSessionState st;
        const AccountSelector acct{"H", "9A95", "H1", "", true};
        const FeedJson dup_raw = {
            {"contract", {{"code", "NVDA"}}},
            {"order", {{"id", "U1"}, {"action", "Buy"}, {"quantity", 10}, {"account", acct.to_json()}}},
            {"status", {{"status", "PartFilled"}, {"deal_quantity", nullptr}, {"cancel_quantity", 0},
                        {"deals", FeedJson::array({{{"seq", ""}, {"quantity", 5}, {"price", 0}, {"ts", 1000}},
                                                   {{"seq", ""}, {"quantity", 5}, {"price", 100}, {"ts", 1000}}})}}},
        };
        CHECK_FALSE(remember_trade_locked(st, 1, dup_raw, acct, "2026-12-15"));
        CHECK(st.trades_by_alias.empty());

        const FeedJson zero_oq = {
            {"contract", {{"code", "NVDA"}}},
            {"order", {{"id", "U2"}, {"action", "Buy"}, {"quantity", 0}, {"account", acct.to_json()}}},
            {"status", {{"status", "PartFilled"}, {"deal_quantity", 5}, {"cancel_quantity", 0}}},
        };
        CHECK_FALSE(remember_trade_locked(st, 1, zero_oq, acct, "2026-12-15"));
        CHECK(st.trades_by_alias.empty());
    }
    // 2. R10-06 (P1): prior-day terminal trade rolls over cleanly to next day's recycled ID without permanent conflict!
    {
        NativeSessionState st;
        const AccountSelector acct{"H", "9A95", "H1", "", true};
        const FeedJson day1 = {
            {"contract", {{"code", "AAPL"}}},
            {"order", {{"id", "REC1"}, {"action", "Buy"}, {"quantity", 5}, {"account", acct.to_json()}}},
            {"status", {{"status", "Cancelled"}, {"deal_quantity", 0}, {"cancel_quantity", 5},
                        {"order_datetime", "2026-12-14T15:00:00Z"}}},
        };
        REQUIRE(remember_trade_locked(st, 1, day1, acct, "2026-12-14"));
        const FeedJson day2 = {
            {"contract", {{"code", "NVDA"}}},
            {"order", {{"id", "REC1"}, {"action", "Sell"}, {"quantity", 10}, {"account", acct.to_json()}}},
            {"status", {{"status", "Submitted"}, {"deal_quantity", 0}, {"cancel_quantity", 0},
                        {"order_datetime", "2026-12-15T15:00:00Z"}}},
        };
        CHECK(remember_trade_locked(st, 1, day2, acct, "2026-12-15"));
        const auto& active = st.trades_by_alias.at(make_trade_key(acct, "REC1"));
        CHECK(active.trading_day == "2026-12-15");
        CHECK(active.code == "NVDA");
        CHECK(st.archived_trades_by_day.count({make_trade_key(acct, "REC1"), "2026-12-14"}) == 1U);
    }
    // 3. R10-07 (P1): ShioajiTWBroker::refresh_trades preserves cross-day same-ID rows & isolates same-day dup per-ID!
    {
        BrokerHarness12 h;
        h.tr->transport_kind = ShioajiTransportKind::Python;
        auto mk_tw_wire = [](const std::string& oid, const std::string& code, const std::string& st_s,
                             const std::string& dt, int qty) {
            return FeedJson{
                {"order_id", oid},
                {"status", st_s},
                {"deal_quantity", 0},
                {"cancel_quantity", st_s == "Cancelled" ? qty : 0},
                {"trade",
                 {{"contract", {{"code", code}}},
                  {"order", {{"id", oid}, {"action", "Buy"}, {"quantity", qty}, {"order_lot", "Common"},
                             {"price", 100}, {"account", {{"account_type", "S"}, {"account_id", "S1"}, {"broker_id", "9A95"}}}}},
                  {"status", {{"status", st_s}, {"order_datetime", dt}, {"deal_quantity", 0},
                              {"cancel_quantity", st_s == "Cancelled" ? qty : 0}, {"deals", FeedJson::array()}}}}},
            };
        };
        h.tr->handler = [&](const std::string& m, const FeedJson&) -> RpcResult {
            if (m == "session.open") {
                return FeedJson{{"session_id", "sid-tw"}, {"login_id", 1}, {"accounts", FeedJson::array()},
                                {"stock_account", {{"broker_id", "9A95"}, {"account_id", "S1"}, {"signed", true}}}};
            }
            if (m == "order.sync") {
                return FeedJson{
                    {"trades", FeedJson::array({
                                   mk_tw_wire("REC-TW", "2330", "Cancelled", "2026-12-14 09:05:00", 1),
                                   mk_tw_wire("REC-TW", "2330", "Submitted", "2026-12-15 09:05:00", 2),
                                   mk_tw_wire("OK-1", "2317", "Submitted", "2026-12-15 09:10:00", 1),
                                   mk_tw_wire("SAME-DUP", "2454", "Submitted", "2026-12-15 09:15:00", 1),
                                   mk_tw_wire("SAME-DUP", "2454", "Submitted", "2026-12-15 09:16:00", 1),
                               })}};
            }
            return FeedJson::object();
        };
        ShioajiTWBroker tw(h.deps(), h.creds);
        REQUIRE(tw.connect().connected);
        // Entire batch succeeds! Unrelated OK-1 syncs cleanly; REC-TW has BOTH cross-day rows; SAME-DUP is quarantined per-ID!
        const auto multi = tw.sync_open_orders_multi({"REC-TW", "OK-1", "SAME-DUP"}, true);
        REQUIRE(multi.count("REC-TW") == 1U);
        CHECK(multi.at("REC-TW").size() == 2U);
        REQUIRE(multi.count("OK-1") == 1U);
        CHECK(multi.at("OK-1").size() == 1U);
        CHECK(multi.at("OK-1")[0].status == TradeStatus::Submitted);
        REQUIRE(multi.count("SAME-DUP") == 1U);
        CHECK(multi.at("SAME-DUP")[0].identity_conflict);
        CHECK(multi.at("SAME-DUP")[0].status == TradeStatus::Unknown);

        IBroker::CancelTargetHint h_today;
        h_today.symbol = "2330";
        h_today.action = "Buy";
        h_today.quantity = 2000;
        h_today.order_date = "2026-12-15";
        const auto sel_today = tw.get_order_status_with_hint("REC-TW", h_today);
        REQUIRE(sel_today.has_value());
        CHECK(sel_today->status == TradeStatus::Submitted);
        CHECK(sel_today->order_qty == Shares::of(2000));
    }
}

TEST_CASE("W12-B3: R10-10 publish_seq ordering; AG-R10-P2-2 on_streams_lost resync; R10-12 reserve; R10-18 RPC error framing") {
    // 1. R10-10 (P2) + AG-R10-P2-2 (P2): stale snapshot (publish_seq=1) after coverage=false (publish_seq=2) is dropped;
    //    on_streams_lost without snapshot proactively calls request_halt_resync!
    {
        BrokerHarness12 h;
        h.tr->transport_kind = ShioajiTransportKind::Http;
        h.tr->handler = [](const std::string& m, const FeedJson&) -> RpcResult {
            if (m == "session.open") {
                return FeedJson{{"session_id", "sid-us"}, {"login_id", 1}, {"accounts", FeedJson::array()},
                                {"us_account", {{"broker_id", "9A95"}, {"account_id", "H1"}, {"signed", true}}},
                                {"us_halts", FeedJson::array()}, {"halt_coverage_ok", true},
                                {"halt_snapshot_gen", 1}, {"publish_seq", 1}, {"watermark_seq", 0}};
            }
            return FeedJson::object();
        };
        ShioajiUSBroker us(h.deps(), h.creds);
        REQUIRE(us.connect().connected);
        CHECK(us.is_halt_coverage_ok());
        // Newer coverage=false arrives first (publish_seq=2), then older snapshot (publish_seq=1) arrives late -> MUST drop!
        h.tr->emit_to_all("evt.halt", FeedJson{{"session_id", "sid-us"}, {"login_id", 1}, {"region", "US"},
                                               {"scope", "coverage"}, {"publish_seq", 2}, {"halt_coverage_ok", false}});
        CHECK_FALSE(us.is_halt_coverage_ok());
        h.tr->emit_to_all("evt.halt", FeedJson{{"session_id", "sid-us"}, {"login_id", 1}, {"region", "US"},
                                               {"scope", "snapshot"}, {"snapshot_gen", 2}, {"publish_seq", 1},
                                               {"watermark_seq", 5}, {"halts", FeedJson::array()}, {"halt_coverage_ok", true}});
        CHECK_FALSE(us.is_halt_coverage_ok());
        // Peer relogin without us_halts snapshot -> on_streams_lost sets halt_coverage_ok=false AND triggers request_halt_resync!
        const int before_reqs = h.tr->resync_reqs.load();
        h.tr->emit_to_all("evt.session", FeedJson{{"kind", "relogin"}, {"session_id", "sid-us"}, {"login_id", 2},
                                                  {"lease_epoch", 2},
                                                  {"us_account", {{"broker_id", "9A95"}, {"account_id", "H1"}, {"signed", true}}}});
        CHECK_FALSE(us.is_halt_coverage_ok());
        CHECK(h.tr->resync_reqs.load() > before_reqs);
    }
    // 2. R10-12 (P2): non-bool nested status="false" & status=false + non-string code=123 MUST return OutcomeUnknown!
    {
        const FeedJson bad_nested_st = {{"status", true}, {"code", "2330"}, {"share", 1000},
                                        {"response", {{"status", "false"}, {"code", "2330"}, {"share", 1000}}}};
        CHECK(parse_reserve_response_checked(bad_nested_st, "2330", Shares::of(1000)).kind == ReserveOutcomeKind::OutcomeUnknown);
        const FeedJson bad_rej_code = {{"status", false}, {"code", 12345}, {"info", "insufficient"}};
        CHECK(parse_reserve_response_checked(bad_rej_code, "2330", Shares::of(1000)).kind == ReserveOutcomeKind::OutcomeUnknown);
    }
    // 3. R10-18 (P2): malformed JSON-RPC error object (code=0 or non-string message) & error:null+result -> outcome_unknown=true!
    {
        asio::io_context io;
        SidecarEndpoint ep;
        ep.token = "tok";
#if defined(_WIN32)
        asio::ip::tcp::acceptor acc(io, asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), 0));
        ep.unix_socket = false;
        ep.host = "127.0.0.1";
        ep.port = acc.local_endpoint().port();
#else
        m4capi::TempDir td("r1018sock");
        const std::string sock_path = (td.path() / "rpc12.sock").string();
        asio::local::stream_protocol::acceptor acc(io, asio::local::stream_protocol::endpoint(sock_path));
        ep.unix_socket = true;
        ep.path = sock_path;
#endif
        std::thread srv([&] {
            try {
#if defined(_WIN32)
                asio::ip::tcp::socket sock(io);
#else
                asio::local::stream_protocol::socket sock(io);
#endif
                acc.accept(sock);
                const std::vector<std::string> replies = {
                    R"({"id":1,"result":{"protocol":"1.1","max_line_bytes":16777216}})",
                    R"({"id":2,"error":{"code":0,"message":"bad","data":{"outcome_unknown":false}}})",
                    R"({"id":3,"error":{"code":-32000,"message":999,"data":{"outcome_unknown":false}}})",
                    R"({"id":4,"error":null,"result":{"ok":true}})",
                };
                asio::streambuf buf;
                for (const auto& line : replies) {
                    asio::error_code ec;
                    asio::read_until(sock, buf, '\n', ec);
                    if (ec) break;
                    std::istream is(&buf);
                    std::string req_line;
                    std::getline(is, req_line);
                    const std::string out = line + "\n";
                    asio::write(sock, asio::buffer(out), ec);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            } catch (...) {
            }
        });
        struct Joiner {
            std::thread& t;
            ~Joiner() { if (t.joinable()) t.join(); }
        } joiner{srv};
        SidecarRpc rpc;
        REQUIRE(rpc.connect(ep, "r1018-test", 3'000).has_value());
        for (int i = 0; i < 3; ++i) {
            const auto r = rpc.call("order.place", FeedJson::object(), 3'000);
            REQUIRE_FALSE(r.has_value());
            CHECK(r.error().outcome_unknown());
        }
        rpc.close();
    }
}

TEST_CASE("W12-B4: R10-14 non-blocking handles; R10-15 cross-version overlay; R10-16/AG-R10-P2-1 dashboard live kill_latched") {
    // 1. R10-14 + AG-R10-P3-2: try_acquire_nonblocking returns nullopt on unopened ledger, closed store, or locked ConfigDb!
    {
        m4capi::TempDir td("r1014");
        storage::DataStore store(storage::DataStoreOptions{td.path(), "grid_trader.db", storage::OpenMode::ReadWrite});
        // Unopened ledger -> MUST return nullopt without lazy-initializing SQLite!
        CHECK_FALSE(store.try_acquire_nonblocking(BrokerType::Paper).has_value());
        (void)store.ledger(BrokerType::Paper);
        CHECK(store.try_acquire_nonblocking(BrokerType::Paper).has_value());
        // Locked ConfigDb on another thread -> both try_acquire_nonblocking & try_legacy_credentials_need_assignment_nonblocking return nullopt!
        std::promise<void> held, release;
        auto fut = release.get_future();
        std::thread holder([&] {
            store.config().atomic([&] {
                held.set_value();
                fut.wait();
            });
        });
        held.get_future().wait();
        CHECK_FALSE(store.try_acquire_nonblocking(BrokerType::Paper).has_value());
        CHECK_FALSE(store.try_legacy_credentials_need_assignment_nonblocking().has_value());
        release.set_value();
        holder.join();
        // Closed store -> null-safe nullopt (zero nullptr deref)!
        store.close();
        CHECK_FALSE(store.try_acquire_nonblocking(BrokerType::Paper).has_value());
        CHECK_FALSE(store.try_legacy_credentials_need_assignment_nonblocking().has_value());
    }
    // 2. R10-15 + R10-16 + AG-R10-P2-1: cross-version overlay refused; cached dashboard still folds live kill_latched=true!
    {
        m4capi::Rig rig(false);
        auto& ctx = rig.srv->context();
        const std::string now_iso = "2026-12-15T16:00:00Z";
        const auto snap = ctx.actor(BrokerType::Paper).snapshot();
        REQUIRE(snap != nullptr);
        // Prime cached dashboard at current version with kill_switch=false!
        const api::Json cached_dash = {
            {"settings", {{"kill_switch", false}}},
            {"summary", {{"total_holdings_value_usd", 0.0}, {"total_net_worth_usd", 10000.0},
                         {"valuation_uses_cost_fallback", false}, {"valuation_stale", false}, {"valuation_as_of", now_iso}}},
            {"pools", {{"total_capital_usd", 10000.0}}},
        };
        REQUIRE(ctx.dashboards != nullptr);
        ctx.dashboards->put(BrokerType::Paper, snap->version, ctx.clock.now_mono_ms(), cached_dash, 0);
        // Engage live in-memory kill latch WITHOUT refreshing snapshot or evicting cache!
        ctx.actor(BrokerType::Paper).engage_kill_latch_now();
        // Call GET /api/dashboard over HTTP -> MUST fold settings.kill_switch == true!
        const auto resp = rig.call("GET", "/api/dashboard", {}, "paper");
        REQUIRE(resp.status == 200);
        REQUIRE(resp.json.contains("settings"));
        CHECK(resp.json["settings"]["kill_switch"] == true);
        // R10-15: cross-version pre-rendered overlay (version != snap->version) MUST set valuation_stale & refuse overwrite!
        const api::Json wrong_ver_dash = {
            {"broker", {{"connected", false}, {"healthy", false}, {"degraded", true}, {"message", "v_old_msg"}}},
            {"summary", {{"total_holdings_value_usd", 77777.0}, {"total_net_worth_usd", 77777.0},
                         {"valuation_uses_cost_fallback", false}, {"valuation_stale", false}, {"valuation_as_of", now_iso}}},
        };
        const api::Json row = api::account_row(ctx, BrokerType::Paper, BrokerType::Paper, now_iso, 0,
                                               &wrong_ver_dash, false, 0, snap->version + 99, false);
        CHECK(row["valuation_stale"] == true);
        CHECK(row["net_worth_native"] != 77777.0);
        CHECK(row["broker_message"] != "v_old_msg");
    }
}

}  // TEST_SUITE
