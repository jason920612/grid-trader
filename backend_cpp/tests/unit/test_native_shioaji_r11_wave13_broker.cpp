// Wave R13 Broker, Native Protocol, Halt Ordering, Reserve, Sidecar RPC & API/Storage regression suite (Round 11 + AG R11):
//   R11-04 (P0: US/TW date-only order_datetime, trade_date, native canonical_trade_date & contradiction quarantine)
//   R11-06 (P0: cancel_order_with_hint refuses RPC on identity_conflict or hinted cache miss against conflicting cached ID)
//   R11-10 (P1: raw INTL/SUBBROKERAGE/US -> H and STOCK/TW -> S canonicalization in refresh_trades)
//   R11-11 (P1: native remember_trade_locked rejects malformed/zero-contradicting order.quantity & mixed sec/ms dup deals)
//   R11-12 (P1: native alias_by_current keyed by (TradeKey, day), place binds alias_override=cid, same-day conflict sets conflicted)
//   R11-13 (P1: native TW order.cancel HTTP POST enforces B/S alias, exact lot-scaled qty, date, !conflicted before POST)
//   R11-15 (P1: TW lot_mult_ keyed by (oid, day); prior-day odd-lot never poisons today's common-lot; ambiguous missing day quarantines)
//   R11-17 + NEW-R11-P1-2 (P1/P2: reused session.open emits publish_seq; relogin keeps publish_seq monotonic; attach replays buffered coverage)
//   R11-18 + NEW-R11-P2-1 (P2: explicit status:null & status:false + malformed/mismatched account/info -> OutcomeUnknown in both layers)
//   R11-19 (P2: SidecarRpc unsigned code UINT64_MAX / > INT_MAX stays outcome_unknown without wrapping to -1)
//   R11-21 (P2: equal-version N vs N+1 SQLite publication race detected via LedgerStamp; refuses stale N overlay overwrite)
//   R11-22 (P2: bounded <= 50ms SQLite busy timeout on nonblocking reads under EXCLUSIVE lock + restored busy_timeout_ms)
//   R11-23 + NEW-R11-P2-2 (P2: shared fold_live_kill_switch on BOTH GET /api/dashboard & POST /api/market/simulate + live_accounts key)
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
#include "storage/sqlite.hpp"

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

namespace {

class ScriptedTransport13 : public IShioajiTransport {
public:
    ShioajiTransportKind transport_kind{ShioajiTransportKind::Http};
    SidecarTier tier_val{SidecarTier::Sim};
    std::function<RpcResult(const std::string&, const FeedJson&)> handler;
    std::mutex mu;
    std::map<std::string, SidecarRpc::EventHandler> handlers;
    std::atomic<int> cancel_rpcs{0};

    tl::expected<FeedJson, std::string> start() override { return FeedJson::object(); }
    void stop() override {}
    RpcResult call(const std::string& method, FeedJson params, int) override {
        if (method == "order.cancel") ++cancel_rpcs;
        if (handler) return handler(method, params);
        return FeedJson::object();
    }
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

struct BrokerHarness13 {
    std::shared_ptr<ScriptedTransport13> tr = std::make_shared<ScriptedTransport13>();
    core::ManualClock clock{ny("2026-12-15", 10, 0), 100'000};
    m3test::MockHttp http;
    market::QuoteBoard board;
    market::TwseCalendarRegistry cal;
    feeds::MarketDataProvider md{feeds::MdpOptions{core::Market::US, 60'000, true, true}, http, clock, cal};
    SessionPool pool;
    ShioajiCredentials creds{"k", "s", "", "", "", true};

    ShioajiDeps deps() { return ShioajiDeps{tr, md, board, clock, cal, pool}; }
};

std::shared_ptr<SessionSnapshot> make_mock_snap(const std::string& base_url) {
    auto snap = std::make_shared<SessionSnapshot>();
    snap->session_id = "sid-r13";
    snap->login_id = 1;
    snap->lease_epoch = 1;
    snap->daemon_gen = 1;
    snap->simulation = true;
    snap->endpoint.base_url = base_url;
    snap->endpoint.auth_header = "Bearer mock-tok";
    snap->instance_id = "inst-v181-01";
    snap->s_acct = AccountSelector{"S", "9A95", "0123456", "P0001", true};
    snap->h_acct = AccountSelector{"H", "9A95", "0123456", "P0001", true};
    return snap;
}

}  // namespace

TEST_SUITE("native_shioaji_r11_wave13_broker") {

TEST_CASE("W13-B1: R11-04 date meta & conflict; R11-06 cancel RPC refusal; R11-10 INTL/STOCK; R11-15 TW day-keyed lot_mult") {
    // 1. R11-04 (P0): date-only order_datetime, trade_date, canonical_trade_date, and contradiction quarantine!
    {
        BrokerTradeStatus st;
        const FeedJson w_ok = {{"order_id", "D1"}};
        const FeedJson ord_ok = {{"id", "D1"}, {"action", "Buy"}, {"quantity", 10}, {"trade_date", "20261215"}};
        const FeedJson st_ok = {{"status", "Submitted"}, {"order_datetime", "2026-12-15"}};
        populate_trade_meta(ord_ok, st_ok, st, false);
        CHECK_FALSE(st.identity_conflict);
        CHECK(st.trade_date_ymd == "2026-12-15");

        BrokerTradeStatus st_bad;
        const FeedJson ord_bad = {{"id", "D2"}, {"action", "Buy"}, {"quantity", 10}, {"trade_date", "20261215"}};
        const FeedJson st_bad_j = {{"status", "Submitted"}, {"order_datetime", "2026-12-14"}};
        populate_trade_meta(ord_bad, st_bad_j, st_bad, false);
        CHECK(st_bad.identity_conflict);
        parse_trade_deals_and_status(w_ok, st_bad_j, px("100.00"), 1, true, "Submitted", st_bad);
        CHECK(st_bad.status == TradeStatus::Unknown);

        BrokerTradeStatus st_canon;
        const FeedJson st_conf = {{"status", "Submitted"}, {"canonical_trade_date", "CONFLICT"}};
        populate_trade_meta(FeedJson{{"id", "D3"}}, st_conf, st_canon, true);
        CHECK(st_canon.identity_conflict);
    }

    // 2. R11-10 (P1) + R11-06 (P0): raw INTL account_type accepted in refresh_trades; hinted cancel miss refuses RPC!
    {
        BrokerHarness13 h;
        h.tr->transport_kind = ShioajiTransportKind::Python;
        h.tr->handler = [](const std::string& m, const FeedJson&) -> RpcResult {
            if (m == "session.open") {
                return FeedJson{{"session_id", "sid-us"}, {"login_id", 1}, {"accounts", FeedJson::array()},
                                {"us_account", {{"broker_id", "9A95"}, {"account_id", "H1"}, {"signed", true}}}};
            }
            if (m == "order.sync") {
                return FeedJson{{"trades", FeedJson::array({
                    FeedJson{{"order_id", "U-REC"}, {"status", "Submitted"}, {"deal_quantity", 0}, {"cancel_quantity", 0},
                             {"trade", {{"contract", {{"code", "NVDA"}, {"exchange", "NASDAQ"}}},
                                        {"order", {{"id", "U-REC"}, {"action", "Buy"}, {"quantity", 5}, {"price", "100.00"},
                                                   {"account", {{"account_type", "INTL"}, {"broker_id", "9A95"}, {"account_id", "H1"}}}}},
                                        {"status", {{"status", "Submitted"}, {"order_datetime", "2026-12-14T15:00:00Z"},
                                                    {"deal_quantity", 0}, {"cancel_quantity", 0}, {"deals", FeedJson::array()}}}}}},
                    FeedJson{{"order_id", "U-CONF"}, {"status", "Submitted"}, {"deal_quantity", 0}, {"cancel_quantity", 0},
                             {"trade", {{"contract", {{"code", "AAPL"}, {"exchange", "NASDAQ"}}},
                                        {"order", {{"id", "U-CONF"}, {"action", "Buy"}, {"quantity", 5}, {"price", "100.00"},
                                                   {"trade_date", "20261215"},
                                                   {"account", {{"account_type", "SUBBROKERAGE"}, {"broker_id", "9A95"}, {"account_id", "H1"}}}}},
                                        {"status", {{"status", "Submitted"}, {"order_datetime", "2026-12-14T15:00:00Z"},
                                                    {"deal_quantity", 0}, {"cancel_quantity", 0}, {"deals", FeedJson::array()}}}}}},
                })}};
            }
            return FeedJson::object();
        };
        ShioajiUSBroker us(h.deps(), h.creds);
        REQUIRE(us.connect().connected);
        const auto multi = us.sync_open_orders_multi({"U-REC", "U-CONF"}, true);
        // R11-10: raw "INTL" was NOT dropped!
        REQUIRE(multi.count("U-REC") == 1U);
        CHECK(multi.at("U-REC")[0].status == TradeStatus::Submitted);
        // R11-04: U-CONF date contradiction was quarantined!
        REQUIRE(multi.count("U-CONF") == 1U);
        CHECK(multi.at("U-CONF")[0].identity_conflict);

        // R11-06: cancel U-REC with today's date hint (2026-12-15) against cached 2026-12-14 row -> MUST refuse RPC!
        IBroker::CancelTargetHint hint_today;
        hint_today.symbol = "NVDA";
        hint_today.action = "Buy";
        hint_today.quantity = 5;
        hint_today.order_date = "2026-12-15";
        const auto [ok1, msg1] = us.cancel_order_with_hint("U-REC", hint_today);
        CHECK_FALSE(ok1);
        CHECK(h.tr->cancel_rpcs.load() == 0);
        // R11-06: cancel U-CONF (identity_conflict=true) -> MUST also refuse RPC!
        const auto [ok2, msg2] = us.cancel_order_with_hint("U-CONF", IBroker::CancelTargetHint{});
        CHECK_FALSE(ok2);
        CHECK(h.tr->cancel_rpcs.load() == 0);
        (void)msg1;
        (void)msg2;
    }

    // 3. R11-15 (P1): TW lot_mult_ keyed by (oid, day); yesterday Odd(1) never poisons today's Common(1000)!
    {
        BrokerHarness13 h;
        h.tr->transport_kind = ShioajiTransportKind::Python;
        int sync_phase = 0;
        h.tr->handler = [&](const std::string& m, const FeedJson&) -> RpcResult {
            if (m == "session.open") {
                return FeedJson{{"session_id", "sid-tw"}, {"login_id", 1}, {"accounts", FeedJson::array()},
                                {"stock_account", {{"broker_id", "9A95"}, {"account_id", "S1"}, {"signed", true}}}};
            }
            if (m == "order.sync") {
                if (sync_phase == 0) {
                    return FeedJson{{"trades", FeedJson::array({
                        FeedJson{{"order_id", "TW-R15"}, {"status", "Cancelled"}, {"deal_quantity", 0}, {"cancel_quantity", 1},
                                 {"trade", {{"contract", {{"code", "2330"}}},
                                            {"order", {{"id", "TW-R15"}, {"action", "Buy"}, {"quantity", 1}, {"order_lot", "IntradayOdd"},
                                                       {"price", 600}, {"account", {{"account_type", "STOCK"}, {"broker_id", "9A95"}, {"account_id", "S1"}}}}},
                                            {"status", {{"status", "Cancelled"}, {"order_datetime", "2026-12-14 09:05:00"},
                                                        {"deal_quantity", 0}, {"cancel_quantity", 1}, {"deals", FeedJson::array()}}}}}},
                        FeedJson{{"order_id", "TW-R15"}, {"status", "Submitted"}, {"deal_quantity", 0}, {"cancel_quantity", 0},
                                 {"trade", {{"contract", {{"code", "2330"}}},
                                            {"order", {{"id", "TW-R15"}, {"action", "Buy"}, {"quantity", 1}, {"order_lot", "Common"},
                                                       {"price", 600}, {"account", {{"account_type", "STOCK"}, {"broker_id", "9A95"}, {"account_id", "S1"}}}}},
                                            {"status", {{"status", "Submitted"}, {"order_datetime", "2026-12-15 09:05:00"},
                                                        {"deal_quantity", 0}, {"cancel_quantity", 0}, {"deals", FeedJson::array()}}}}}},
                    })}};
                }
                if (sync_phase == 1) {
                    // Phase 1: today's report omits order_lot -> MUST recover Common (1000) from (TW-R15, 2026-12-15)!
                    return FeedJson{{"trades", FeedJson::array({
                        FeedJson{{"order_id", "TW-R15"}, {"status", "Submitted"}, {"deal_quantity", 0}, {"cancel_quantity", 0},
                                 {"trade", {{"contract", {{"code", "2330"}}},
                                            {"order", {{"id", "TW-R15"}, {"action", "Buy"}, {"quantity", 1},
                                                       {"price", 600}, {"account", {{"account_type", "S"}, {"broker_id", "9A95"}, {"account_id", "S1"}}}}},
                                            {"status", {{"status", "Submitted"}, {"order_datetime", "2026-12-15 09:10:00"},
                                                        {"deal_quantity", 0}, {"cancel_quantity", 0}, {"deals", FeedJson::array()}}}}}},
                    })}};
                }
                // Phase 2: undated report omitting order_lot when two cached days disagree (1 vs 1000) -> MUST quarantine!
                return FeedJson{{"trades", FeedJson::array({
                    FeedJson{{"order_id", "TW-R15"}, {"status", "Submitted"}, {"deal_quantity", 0}, {"cancel_quantity", 0},
                             {"trade", {{"contract", {{"code", "2330"}}},
                                        {"order", {{"id", "TW-R15"}, {"action", "Buy"}, {"quantity", 1},
                                                   {"price", 600}, {"account", {{"account_type", "S"}, {"broker_id", "9A95"}, {"account_id", "S1"}}}}},
                                        {"status", {{"status", "Submitted"}, {"deal_quantity", 0}, {"cancel_quantity", 0},
                                                    {"deals", FeedJson::array()}}}}}},
                })}};
            }
            return FeedJson::object();
        };
        ShioajiTWBroker tw(h.deps(), h.creds);
        REQUIRE(tw.connect().connected);
        const auto m0 = tw.sync_open_orders_multi({"TW-R15"}, true);
        REQUIRE(m0.count("TW-R15") == 1U);
        REQUIRE(m0.at("TW-R15").size() == 2U);
        sync_phase = 1;
        const auto m1 = tw.sync_open_orders_multi({"TW-R15"}, true);
        REQUIRE(m1.count("TW-R15") == 1U);
        REQUIRE(m1.at("TW-R15").size() == 1U);
        CHECK_FALSE(m1.at("TW-R15")[0].identity_conflict);
        CHECK(m1.at("TW-R15")[0].order_qty == Shares::of(1000));
        sync_phase = 2;
        const auto m2 = tw.sync_open_orders_multi({"TW-R15"}, true);
        REQUIRE(m2.count("TW-R15") == 1U);
        REQUIRE(m2.at("TW-R15").size() == 1U);
        CHECK(m2.at("TW-R15")[0].identity_conflict);
        CHECK(m2.at("TW-R15")[0].status == TradeStatus::Unknown);
    }
}

TEST_CASE("W13-B2: R11-11 native qty/ts validation; R11-12 day-keyed alias & conflict; R11-13 real TW HTTP cancel hint guard") {
    // 1. R11-11 + R11-12: remember_trade_locked rejects malformed qty, zero contradicting prior qty, mixed sec/ms dup deals;
    //    alias_by_current keyed by (TradeKey, day) isolates cross-day reuse!
    {
        NativeSessionState st;
        const AccountSelector acct{"S", "9A95", "0123456", "P0001", true};
        FeedJson base_d1 = native_test::tw_trade_json("T1", "Submitted", 2, 0, 0, "SQ1", "OR1");
        base_d1["status"]["order_ts"] = 1797213600;  // 2026-12-14 Taipei
        REQUIRE(remember_trade_locked(st, 1, base_d1, acct, "2026-12-14", "CID-D1"));
        CHECK(st.alias_by_current.count({make_trade_key(acct, "T1"), "2026-12-14"}) == 1U);

        // Malformed order.quantity ("bad") MUST reject!
        FeedJson bad_q = base_d1;
        bad_q["order"]["quantity"] = "bad";
        CHECK_FALSE(remember_trade_locked(st, 1, bad_q, acct, "2026-12-14", "CID-D1"));
        // Explicit order.quantity == 0 contradicting prior positive 2 MUST reject!
        FeedJson zero_q = base_d1;
        zero_q["order"]["quantity"] = 0;
        CHECK_FALSE(remember_trade_locked(st, 1, zero_q, acct, "2026-12-14", "CID-D1"));
        // R11-11 + R12-09 + R12-22: mixed sec/ms/us/ns unsequenced dup deals MUST all normalize identically & reject!
        for (std::int64_t ts2 : {1700000000000LL, 1700000000000000LL, 1700000000000000000LL}) {
            FeedJson dup_ts = base_d1;
            dup_ts["status"]["deal_quantity"] = nullptr;
            dup_ts["status"]["deals"] = FeedJson::array({
                {{"seq", ""}, {"quantity", 1}, {"price", 600}, {"ts", 1700000000}},
                {{"seq", ""}, {"quantity", 1}, {"price", 600}, {"ts", ts2}},
            });
            CHECK_FALSE(remember_trade_locked(st, 1, dup_ts, acct, "2026-12-14", "CID-D1"));
        }
        // R12-02 + R12-22: overcoverage (4+7>10) AND individually valid reports whose merged maxima contradict (6+6>10)!
        FeedJson ov_t = native_test::tw_trade_json("T-OV", "Cancelled", 10, 4, 7, "SQ9", "OR9");
        ov_t["status"]["order_ts"] = 1797213600;
        CHECK_FALSE(remember_trade_locked(st, 1, ov_t, acct, "2026-12-14"));
        FeedJson mm1 = native_test::tw_trade_json("T-MM", "PartiallyFilled", 10, 6, 2, "SQ8", "OR8");
        mm1["status"]["order_ts"] = 1797213600;
        REQUIRE(remember_trade_locked(st, 1, mm1, acct, "2026-12-14"));
        FeedJson mm2 = native_test::tw_trade_json("T-MM", "Cancelled", 10, 4, 6, "SQ8", "OR8");
        mm2["status"]["order_ts"] = 1797213600;
        CHECK_FALSE(remember_trade_locked(st, 1, mm2, acct, "2026-12-14"));
        CHECK(st.trades_by_alias.at(make_trade_key(acct, "T-MM")).conflicted);
        // Cross-day rollover keeps separate day key in alias_by_current!
        FeedJson d2 = native_test::tw_trade_json("T1", "Submitted", 1, 0, 0, "SQ2", "OR2");
        d2["status"]["order_ts"] = 1797300000;  // 2026-12-15 Taipei
        REQUIRE(remember_trade_locked(st, 1, d2, acct, "2026-12-15", "CID-D2"));
        CHECK(st.alias_by_current.at({make_trade_key(acct, "T1"), "2026-12-14"}) == "CID-D1");
        CHECK(st.alias_by_current.at({make_trade_key(acct, "T1"), "2026-12-15"}) == "CID-D2");
    }

    // 2. R11-13 (P1): actual native TW handle_order_cancel HTTP POST refuses mismatched hints/lot-qty & accepts B/S + exact lot qty!
    {
        native_test::MockShioajiV181Server srv;
        std::atomic<int> cancel_posts{0};
        std::atomic<int> trade_fetches{0};
        std::atomic<bool> dup_trades{false};
        std::atomic<bool> cancelled{false};
        srv.set_handler([&](const native_test::RecordedRequest& req) -> native_test::MockResponse {
            if (req.path == "/api/v1/order/cancel_order") {
                ++cancel_posts;
                cancelled.store(true);
                return {200, R"({"status":"ok"})"};
            }
            if (req.path == "/api/v1/order/trades") {
                ++trade_fetches;
                FeedJson t = native_test::tw_trade_json("TW-C1", cancelled.load() ? "Cancelled" : "Submitted", 1, 0,
                                                        cancelled.load() ? 1 : 0);
                t["order"]["action"] = "B";
                t["status"]["order_datetime"] = "2026-12-15 09:30:00";
                t["status"].erase("order_ts");
                if (dup_trades.load()) return {200, FeedJson::array({t, t}).dump()};
                return {200, FeedJson::array({t}).dump()};
            }
            return {200, "{}"};
        });
        core::ManualClock clk{ny("2026-12-15", 10, 0), 100'000};
        auto snap = make_mock_snap(srv.base_url());
        RequestFence fence{snap, clk.now_mono_ms() + 10'000, nullptr, nullptr, nullptr};
        NativeSessionState st;
        st.active_snap = snap;
        st.sse_live = true;
        st.s_baseline = true;
        st.s_baseline_day = "2026-12-15";
        st.s_health_ok = true;
        FeedJson seed = native_test::tw_trade_json("TW-C1", "Submitted", 1, 0, 0);
        seed["order"]["action"] = "B";
        seed["status"]["order_datetime"] = "2026-12-15 09:30:00";
        seed["status"].erase("order_ts");
        REQUIRE(remember_trade_locked(st, 1, seed, snap->s_acct, "2026-12-15"));

        ProtocolTiming timing;
        timing.tw_cancel_poll_step_ms = 5;
        timing.tw_cancel_poll_window_ms = 500;
        // Wrong share qty (500 vs 1 Common lot = 1000 shares) -> MUST refuse POST /api/v1/order/cancel!
        const auto bad_qty = handle_order_cancel(
            st, fence, clk,
            FeedJson{{"order_id", "TW-C1"}, {"market", "TW"}, {"symbol", "2330"}, {"action", "Buy"},
                     {"quantity", 500}, {"order_date", "2026-12-15"}},
            timing, false, {});
        CHECK_FALSE(bad_qty.has_value());
        CHECK(cancel_posts.load() == 0);
        // Wrong date (2026-12-14 vs 2026-12-15) -> MUST refuse POST /api/v1/order/cancel!
        const auto bad_day = handle_order_cancel(
            st, fence, clk,
            FeedJson{{"order_id", "TW-C1"}, {"market", "TW"}, {"symbol", "2330"}, {"action", "Buy"},
                     {"quantity", 1000}, {"order_date", "2026-12-14"}},
            timing, false, {});
        CHECK_FALSE(bad_day.has_value());
        CHECK(cancel_posts.load() == 0);
        // Conflicted tracked trade MUST bypass trusted_continuity fast path & refuse POST while live broker has same-day dup!
        st.trades_by_alias.at(make_trade_key(snap->s_acct, "TW-C1")).conflicted = true;
        dup_trades.store(true);
        const int tf_before = trade_fetches.load();
        const auto bad_conf = handle_order_cancel(
            st, fence, clk,
            FeedJson{{"order_id", "TW-C1"}, {"market", "TW"}, {"symbol", "2330"}, {"action", "Buy"},
                     {"quantity", 1000}, {"order_date", "2026-12-15"}},
            timing, false, {});
        CHECK_FALSE(bad_conf.has_value());
        CHECK(trade_fetches.load() > tf_before);  // proved fast path was bypassed!
        CHECK(cancel_posts.load() == 0);
        // Once live broker resolves duplicate -> Rule 6 re-verifies cleanly & matching B/Buy + exact 1000 sh POST succeeds!
        dup_trades.store(false);
        const auto ok_c = handle_order_cancel(
            st, fence, clk,
            FeedJson{{"order_id", "TW-C1"}, {"market", "TW"}, {"symbol", "2330"}, {"action", "Buy"},
                     {"quantity", 1000}, {"order_date", "2026-12-15"}},
            timing, false, {});
        REQUIRE(ok_c.has_value());
        CHECK(cancel_posts.load() == 1);
    }
}

TEST_CASE("W13-B3: R11-17 attach buffered coverage; R11-18/NEW-R11-P2-1 reserve account echo; R11-19 unsigned RPC code overflow") {
    // 1. R11-17 + R12-17 + R12-22: attach buffered coverage, same-session reuse, AND attached-peer relogin where
    //    coverage=false publish_seq=N+1 arrives BEFORE session snapshot publish_seq=N!
    {
        BrokerHarness13 h;
        h.tr->transport_kind = ShioajiTransportKind::Http;
        int open_calls = 0;
        h.tr->handler = [&](const std::string& m, const FeedJson&) -> RpcResult {
            if (m == "session.open") {
                ++open_calls;
                if (open_calls == 1) {
                    h.tr->emit_to_all("evt.halt", FeedJson{{"session_id", "sid-us"}, {"login_id", 1}, {"region", "US"},
                                                           {"scope", "coverage"}, {"publish_seq", 2}, {"halt_coverage_ok", false}});
                    return FeedJson{{"session_id", "sid-us"}, {"login_id", 1}, {"accounts", FeedJson::array()},
                                    {"us_account", {{"broker_id", "9A95"}, {"account_id", "H1"}, {"signed", true}}},
                                    {"us_halts", FeedJson::array()}, {"halt_coverage_ok", true},
                                    {"halt_snapshot_gen", 1}, {"publish_seq", 1}, {"watermark_seq", 0}};
                }
                // Reuse session.open returns older snapshot publish_seq=1 with halt_coverage_ok=true -> MUST NOT clobber seq=2!
                return FeedJson{{"session_id", "sid-us"}, {"login_id", 1}, {"accounts", FeedJson::array()},
                                {"us_account", {{"broker_id", "9A95"}, {"account_id", "H1"}, {"signed", true}}},
                                {"us_halts", FeedJson::array()}, {"halt_coverage_ok", true},
                                {"halt_snapshot_gen", 1}, {"publish_seq", 1}, {"watermark_seq", 0}};
            }
            return FeedJson::object();
        };
        ShioajiUSBroker us(h.deps(), h.creds);
        REQUIRE(us.connect().connected);
        CHECK_FALSE(us.is_halt_coverage_ok());
        // Same-session reuse with stale publish_seq=1 MUST preserve halt_coverage_ok=false!
        REQUIRE(us.connect().connected);
        CHECK_FALSE(us.is_halt_coverage_ok());
        h.tr->emit_to_all("evt.halt", FeedJson{{"session_id", "sid-us"}, {"login_id", 1}, {"region", "US"},
                                               {"scope", "coverage"}, {"publish_seq", 3}, {"halt_coverage_ok", true}});
        REQUIRE(us.login_id() == 1);
        REQUIRE(us.is_halt_coverage_ok());
        // Attached-peer relogin (login_id 1 -> 2): coverage=false publish_seq=5 arrives BEFORE evt.session snapshot seq=4!
        h.tr->emit_to_all("evt.halt", FeedJson{{"session_id", "sid-us"}, {"login_id", 2}, {"region", "US"},
                                               {"scope", "coverage"}, {"publish_seq", 5}, {"halt_coverage_ok", false}});
        REQUIRE(us.is_halt_coverage_ok());  // future generation is buffered
        h.tr->emit_to_all("evt.session", FeedJson{{"session_id", "sid-us"}, {"login_id", 2}, {"kind", "relogin"},
                                                  {"accounts", FeedJson::array()},
                                                  {"us_account", {{"broker_id", "9A95"}, {"account_id", "H1"}, {"signed", true}}},
                                                  {"us_halts", FeedJson::array()}, {"halt_coverage_ok", true},
                                                  {"halt_snapshot_gen", 2}, {"publish_seq", 4}, {"watermark_seq", 0}});
        CHECK(us.login_id() == 2);
        CHECK_FALSE(us.is_halt_coverage_ok());
    }

    // 2. R11-18 + NEW-R11-P2-1 (P2): explicit status:null & status:false + malformed/mismatched account/info -> OutcomeUnknown!
    {
        // Common layer (shioaji_quote_guards.cpp)
        CHECK(parse_reserve_response_checked(FeedJson{{"status", nullptr}}, "2330", Shares::of(1000)).kind ==
              ReserveOutcomeKind::OutcomeUnknown);
        CHECK(parse_reserve_response_checked(
                  FeedJson{{"status", false}, {"account", 123}, {"info", "insufficient"}}, "2330", Shares::of(1000))
                  .kind == ReserveOutcomeKind::OutcomeUnknown);

        // Native protocol layer (native_protocol_data.cpp)
        native_test::MockShioajiV181Server srv;
        int mode = 0;
        srv.set_handler([&](const native_test::RecordedRequest& req) -> native_test::MockResponse {
            if (req.path.find("/api/v1/contract") == 0) {
                return {200, R"({"security_type":"STK","region":"TW","exchange":"TSE","code":"2330"})"};
            }
            if (req.path == "/api/v1/order/reserve_stock") {
                if (mode == 0) return {200, R"({"status":null,"info":"ambiguous"})"};
                if (mode == 1) return {200, R"({"status":false,"account":123,"info":"bad_acct_type"})"};
                return {200, R"({"status":false,"account":{"account_type":"S","broker_id":"9A95","account_id":"WRONG"},"info":"wrong_acct"})"};
            }
            return {200, "{}"};
        });
        core::ManualClock clk{ny("2026-12-15", 10, 0), 100'000};
        auto snap = make_mock_snap(srv.base_url());
        RequestFence fence{snap, clk.now_mono_ms() + 10'000, nullptr, nullptr, nullptr};
        NativeSessionState st;
        st.active_snap = snap;
        st.contracts[{"TW", "2330"}] = CachedContract{"TW", "2330", "TSE", "STK", "2026-12-15",
                                                      FeedJson{{"security_type", "STK"}, {"region", "TW"}, {"exchange", "TSE"}, {"code", "2330"}}};
        const FeedJson p = {{"code", "2330"}, {"share", 1000}};
        for (int m : {0, 1, 2}) {
            mode = m;
            const auto r = handle_stock_reserve(st, fence, clk, p, {});
            REQUIRE_FALSE(r.has_value());
            CHECK(r.error().outcome_unknown());
        }
    }

    // 3. R11-19 (P2): SidecarRpc unsigned code UINT64_MAX / > INT_MAX MUST NOT wrap to -1 (stays outcome_unknown=true)!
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
        m4capi::TempDir td("r1119sock");
        const std::string sock_path = (td.path() / "rpc13.sock").string();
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
                    R"({"id":2,"error":{"code":18446744073709551615,"message":"u64max","data":{"outcome_unknown":false}}})",
                    R"({"id":3,"error":{"code":9999999999,"message":"over_i32","data":{"outcome_unknown":false}}})",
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
        REQUIRE(rpc.connect(ep, "r1119-test", 3'000).has_value());
        for (int i = 0; i < 2; ++i) {
            const auto r = rpc.call("order.place", FeedJson::object(), 3'000);
            REQUIRE_FALSE(r.has_value());
            CHECK(r.error().outcome_unknown());
        }
        rpc.close();
    }
}

TEST_CASE("W13-B4: R11-21 equal-version N vs N+1 stamp race; R11-22 SQLite EXCLUSIVE lock bound; R11-23/NEW-R11-P2-2 simulate kill fold") {
    // 1. R11-21 (P2): SQLite commits N+1 BEFORE after_command() bumps actor snapshot version N -> stale N overlay refused!
    {
        m4capi::Rig rig(false);
        auto& ctx = rig.srv->context();
        const std::string now_iso = "2026-12-15T16:00:00Z";
        const auto snap_n = ctx.actor(BrokerType::Paper).snapshot();
        REQUIRE(snap_n != nullptr);
        REQUIRE(snap_n->ledger_stamp.valid);
        REQUIRE(ctx.dashboards != nullptr);
        const api::Json ov_n = {
            {"connected", true},
            {"broker_healthy", true},
            {"summary", {{"total_holdings_value_usd", 88888.0}, {"total_net_worth_usd", 88888.0},
                         {"valuation_uses_cost_fallback", false}, {"valuation_stale", false}, {"valuation_as_of", now_iso}}},
        };
        ctx.dashboards->put_overlay(BrokerType::Paper, snap_n->version, ctx.clock.now_mono_ms(), ov_n, std::nullopt,
                                    snap_n->ledger_stamp);
        // R11-21 + R12-19 + R12-22: BOTH account_row AND full GET /api/dashboard cache-hit route reject equal-version
        // N vs N+1 SQLite stamp shift, and invalid/missing stamp marks valuation_stale=true!
        const api::Json cached_dash = {
            {"pools", {{"broker_cash_usd", 77777.0}}},
            {"summary", {{"total_holdings_value_usd", 88888.0}, {"total_net_worth_usd", 88888.0},
                         {"valuation_uses_cost_fallback", false}, {"valuation_stale", false}, {"valuation_as_of", now_iso}}},
        };
        ctx.dashboards->put(BrokerType::Paper, snap_n->version, ctx.clock.now_mono_ms(), cached_dash, std::nullopt,
                            snap_n->ledger_stamp);
        // Commit a ledger mutation directly WITHOUT calling after_command() -> version is STILL N, stamp is now N+1!
        auto p = ctx.store.ledger(BrokerType::Paper).get_pools(now_iso);
        p.broker_cash_usd = money("12345.00");
        (void)ctx.store.ledger(BrokerType::Paper).save_pools(p, std::nullopt, true, now_iso);
        CHECK(ctx.actor(BrokerType::Paper).snapshot()->version == snap_n->version);
        CHECK(ctx.store.ledger(BrokerType::Paper).mutation_stamp() != snap_n->ledger_stamp);

        const auto dash_resp = rig.call("GET", "/api/dashboard", {}, "paper");
        REQUIRE(dash_resp.status == 200);
        CHECK(dash_resp.json["pools"]["broker_cash_usd"] == 12345.0);  // NEVER served stale 77777.0!

        const api::Json row = api::account_row(ctx, BrokerType::Paper, BrokerType::Paper, now_iso, 0, nullptr, true, 50);
        CHECK(row["valuation_stale"] == true);
        CHECK(row["net_worth_native"] != 88888.0);
        CHECK(row["broker_cash_native"] == 12345.0);
        // Invalid pre_rendered_stamp MUST fail closed (not wildcard)!
        const api::Json row_inv = api::account_row(ctx, BrokerType::Paper, BrokerType::Paper, now_iso, 0,
                                                   &cached_dash, true, 50, snap_n->version, false, storage::LedgerStamp{});
        CHECK(row_inv["valuation_stale"] == true);
        CHECK(row_inv["net_worth_native"] != 88888.0);
    }

    // 2. R11-22 + R12-20 + R12-22: EXCLUSIVE SQLite lock bounds nonblocking reads & try_ledger_stamp_nonblocking <= 50ms,
    //    AND held-position overlay never blocks behind an ordinary WAL BEGIN IMMEDIATE write lock!
    {
        m4capi::TempDir td("r1122");
        storage::DataStore store(storage::DataStoreOptions{td.path(), "grid_trader.db", storage::OpenMode::ReadWrite,
                                                           storage::process_env(), 8000});
        const std::string now_iso = "2026-12-15T16:00:00Z";
        (void)store.ledger(BrokerType::Paper).get_pools(now_iso);
        CHECK(store.ledger(BrokerType::Paper).db().busy_timeout_ms() == 8000);

        store.ledger(BrokerType::Paper).db().exec("PRAGMA journal_mode = DELETE");
        storage::SqliteDb blk_ledger = storage::SqliteDb::open(store.ledger_path(BrokerType::Paper), {false, 500, false});
        blk_ledger.exec("BEGIN EXCLUSIVE");
        const auto t0 = std::chrono::steady_clock::now();
        const auto res = api::dto::try_account_summary_nonblocking(store, BrokerType::Paper, BrokerType::Paper, now_iso,
                                                                   api::dto::kDefaultUsdTwdRateRaw, 25);
        const auto t_mid = std::chrono::steady_clock::now();
        const auto st_nb = store.try_ledger_stamp_nonblocking(BrokerType::Paper, 25);
        const auto t_end = std::chrono::steady_clock::now();
        const auto ms_sum = std::chrono::duration_cast<std::chrono::milliseconds>(t_mid - t0).count();
        const auto ms_st = std::chrono::duration_cast<std::chrono::milliseconds>(t_end - t_mid).count();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t_end - t0).count();
        CHECK_FALSE(res.has_value());
        CHECK_FALSE(st_nb.has_value());
        // Each 25ms nonblocking call is bounded well below 500ms (even under Windows 15.6ms timer ticks), NEVER 8000ms!
        CHECK(ms_sum < 500);
        CHECK(ms_st < 500);
        CHECK(ms < 1'000);
        CHECK(store.ledger(BrokerType::Paper).db().busy_timeout_ms() == 8000);
        blk_ledger.exec("ROLLBACK");

        store.config().db().exec("PRAGMA journal_mode = DELETE");
        storage::SqliteDb blk_cfg = storage::SqliteDb::open(td.path() / "grid_trader.db", {false, 500, false});
        blk_cfg.exec("BEGIN EXCLUSIVE");
        const auto t1 = std::chrono::steady_clock::now();
        const auto leg = store.try_legacy_credentials_need_assignment_nonblocking(25);
        const auto ms2 = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t1).count();
        CHECK_FALSE(leg.has_value());
        CHECK(ms2 < 500);
        CHECK(store.config().db().busy_timeout_ms() == 8000);
        blk_cfg.exec("ROLLBACK");

        // R12-20 + R12-22: held-position compute_live_overlay succeeds WITHOUT blocking behind WAL BEGIN IMMEDIATE!
        m4capi::Rig rig_h(false);
        auto& ctx_h = rig_h.srv->context();
        storage::ManualPosition mp;
        mp.symbol = "NVDA"; mp.shares = Shares::of(10); mp.avg_cost = px("100.00"); mp.total_cost_basis = money("1000.00");
        ctx_h.store.ledger(BrokerType::Paper).save_manual_position(mp, now_iso);
        (void)rig_h.call("POST", "/api/market/simulate", R"({"symbol":"NVDA","price":120.0})", "paper");
        storage::SqliteDb ext_w = storage::SqliteDb::open(ctx_h.store.ledger_path(BrokerType::Paper), {false, 500, false});
        ext_w.exec("BEGIN IMMEDIATE");
        const auto t2 = std::chrono::steady_clock::now();
        const api::Json ov_row = api::account_row(ctx_h, BrokerType::Paper, BrokerType::Paper, now_iso, 0, nullptr, false, 400);
        const auto ms3 = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t2).count();
        ext_w.exec("ROLLBACK");
        CHECK(ms3 < 1'000);
        CHECK(ov_row["holdings_value_native"] == 1200.0);
    }

    // 3. R11-23 + NEW-R11-P2-2 (P2): embedded dashboard from POST /api/market/simulate folds live kill latch + live_accounts!
    {
        m4capi::Rig rig(false);
        auto& ctx = rig.srv->context();
        ctx.actor(BrokerType::Paper).engage_kill_latch_now();
        const auto sim = rig.call("POST", "/api/market/simulate", R"({"symbol":"AAPL","price":150.0})", "paper");
        REQUIRE(sim.status == 200);
        REQUIRE(sim.json.contains("dashboard"));
        CHECK(sim.json["dashboard"]["settings"]["kill_switch"] == true);
        CHECK(sim.json["dashboard"]["anti_default_guard"]["kill_switch_in_memory_latched"] == true);

        // NEW-R11-P2-2: fold_live_kill_switch checks "live_accounts" (NOT dead "accounts") even without latch!
        m4capi::Rig rig2(false);
        api::Json fake_body = {
            {"settings", {{"kill_switch", false}}},
            {"global_live_summary", {{"live_accounts", api::Json::array({{{"account_id", "shioaji_live"}, {"kill_switch_unknown", true}}})}}},
        };
        api::fold_live_kill_switch(rig2.srv->context(), BrokerType::ShioajiLive, fake_body);
        CHECK(fake_body["settings"]["kill_switch"] == true);
    }
}

}  // TEST_SUITE
