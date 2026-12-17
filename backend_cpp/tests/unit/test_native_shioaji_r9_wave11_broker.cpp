// Wave R11 Broker, Native Protocol, SSE, Disposition, Sidecar & API/Snapshot regression suite (Round 9 + AG R9):
//   R9-01 (P0: unsequenced duplicate deals 5+5=10 == order_qty=10 > deal_quantity=5 quarantined; genuine 5+5 backed
//     by deal_quantity=10 accepted; sequenced deals with lagging deal_quantity=5 accepted; null dq + dup quarantined)
//   R9-02 (P1: missing-price deal [1@null, 0.5@120, 0.5@120] clears st.deals[] so later deals never masquerade as prefix)
//   R9-08 (P1: SSE frame overflow occurring WHILE GET /us_halts is in flight prevents stale GET from restoring coverage)
//   R9-11 (P2: contradictory outer status=false/error + inner status=true & non-string symbol -> OutcomeUnknown)
//   R9-13 + AG-R9-P3-2 (P2/P3: covers_qty_safe overflow safety, remember_trade_locked rejects absurd qty, US Filled+Q+c>0)
//   R9-14 (P2: ShioajiUSBroker >256 live halts overflow proactively invokes request_halt_resync & auto-heals on snapshot)
//   R9-15 (P2: try_account_summary_nonblocking skips immediately when ConfigDb or SecretsStore mutex is held)
//   R9-16 + R9-17 (P2: same-version stale overlay never overwrites base health/valuation; live kill_latched overrides
//     stale snapshot; fallback_summary on unreadable DB reports kill_switch=true + kill_switch_unknown=true)
//   R9-19 (P2: SidecarRpc fails closed on non-object error, error+result contradiction, and missing result)
//   R9-20 (P3: ShioajiBrokerBase::cancel_order_with_hint surfaces explicit ambiguous message & forwards alt_order_date)
#include "m3_env.hpp"
#include "m4b_support.hpp"
#include "m4c_api_support.hpp"
#include "native_mock_v181.hpp"

#include "api/dashboard_live.hpp"
#include "api/dto.hpp"
#include "api/routes_accounts.hpp"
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

class ScriptedTransport : public IShioajiTransport {
public:
    ShioajiTransportKind transport_kind{ShioajiTransportKind::Http};
    SidecarTier tier_val{SidecarTier::Sim};
    std::function<RpcResult(const std::string&, const FeedJson&)> handler;
    std::function<void(const std::string&)> on_resync_req;
    std::mutex mu;
    std::vector<std::pair<std::string, FeedJson>> calls;
    std::map<std::string, SidecarRpc::EventHandler> handlers;
    std::atomic<int> resync_reqs{0};

    tl::expected<FeedJson, std::string> start() override { return FeedJson::object(); }
    void stop() override {}
    RpcResult call(const std::string& method, FeedJson params, int) override {
        {
            const std::lock_guard<std::mutex> lk(mu);
            calls.emplace_back(method, params);
        }
        if (handler) return handler(method, params);
        return FeedJson::object();
    }
    void request_halt_resync(const std::string& sid) noexcept override {
        ++resync_reqs;
        if (on_resync_req) {
            try { on_resync_req(sid); } catch (...) {}
        }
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
    void emit_event(const std::string& method, const FeedJson& params) {
        std::vector<SidecarRpc::EventHandler> copy;
        {
            const std::lock_guard<std::mutex> lk(mu);
            for (const auto& [_, cb] : handlers) copy.push_back(cb);
        }
        for (const auto& cb : copy) cb(method, params);
    }
    [[nodiscard]] bool ready() const override { return true; }
    [[nodiscard]] int generation() const override { return 1; }
    [[nodiscard]] SidecarTier tier() const noexcept override { return tier_val; }
    [[nodiscard]] ShioajiTransportKind kind() const noexcept override { return transport_kind; }
    [[nodiscard]] std::string last_error() const override { return {}; }
};

struct BrokerHarness {
    std::shared_ptr<ScriptedTransport> tr = std::make_shared<ScriptedTransport>();
    core::ManualClock clock{ny("2026-12-15", 11, 0), 100'000};
    m3test::MockHttp http;
    market::QuoteBoard board;
    market::TwseCalendarRegistry cal;
    feeds::MarketDataProvider md{feeds::MdpOptions{core::Market::US, 60'000, true, true}, http, clock, cal};
    SessionPool pool;
    ShioajiCredentials creds{"key", "sec", "", "", "", true};

    ShioajiDeps deps() { return ShioajiDeps{tr, md, board, clock, cal, pool}; }
};

}  // namespace

TEST_SUITE("native.shioaji.r9.wave11.broker") {

TEST_CASE("W11-B1: R9-01 P0 unseq dup <= order_qty, R9-02 unpriced prefix clear, R9-20 ambiguous cancel wording") {
    // 1. R9-01 (P0): order_qty=10, explicit deal_quantity=5, unsequenced duplicate deals [5@100, 5@100] (sum=10==order_qty!)
    //    MUST quarantine as deal_conflict/Unknown instead of silently double-booking 10 shares!
    {
        BrokerTradeStatus st;
        st.broker_order_id = "DUP-5";
        st.order_qty = Shares::of(10);
        FeedJson w = {{"deal_quantity", 5}};
        FeedJson status = {{"status", "PartFilled"}, {"deal_quantity", 5},
                           {"deals", FeedJson::array({{{"quantity", 5}, {"price", "100.00"}, {"ts", 1765800001000LL}},
                                                      {{"quantity", 5}, {"price", "100.00"}, {"ts", 1765800001000LL}}})}};
        parse_trade_deals_and_status(w, status, px("100.00"), 1, true, "PartFilled", st);
        CHECK(st.deal_conflict);
        CHECK(st.status == TradeStatus::Unknown);
        CHECK(st.deal_data_anomaly);
        CHECK_FALSE(st.unverified_cancel);
        CHECK(st.deals.empty());
    }

    // 2. R9-01 positive control: genuine two identical unsequenced fills backed by deal_quantity=10 MUST succeed!
    {
        BrokerTradeStatus st;
        st.broker_order_id = "OK-10";
        st.order_qty = Shares::of(10);
        FeedJson w = {{"deal_quantity", 10}};
        FeedJson status = {{"status", "Filled"}, {"deal_quantity", 10},
                           {"deals", FeedJson::array({{{"quantity", 5}, {"price", "100.00"}, {"ts", 1765800001000LL}},
                                                      {{"quantity", 5}, {"price", "100.00"}, {"ts", 1765800001000LL}}})}};
        parse_trade_deals_and_status(w, status, px("100.00"), 1, true, "Filled", st);
        CHECK_FALSE(st.deal_conflict);
        CHECK(st.status == TradeStatus::Filled);
        CHECK(st.filled_qty == Shares::of(10));
        REQUIRE(st.exact_cum_gross.has_value());
        CHECK(*st.exact_cum_gross == money("1000.00"));
    }

    // 3. R9-01 sequenced deals with lagging deal_quantity=5 accepted; null deal_quantity + unseq dup quarantined!
    {
        BrokerTradeStatus seq_st;
        seq_st.order_qty = Shares::of(10);
        FeedJson w = {{"deal_quantity", 5}};
        FeedJson status = {{"status", "PartFilled"}, {"deal_quantity", 5},
                           {"deals", FeedJson::array({{{"seq", "1"}, {"quantity", 5}, {"price", "100.00"}},
                                                      {{"seq", "2"}, {"quantity", 5}, {"price", "100.00"}}})}};
        parse_trade_deals_and_status(w, status, px("100.00"), 1, true, "PartFilled", seq_st);
        CHECK_FALSE(seq_st.deal_conflict);
        CHECK(seq_st.filled_qty == Shares::of(10));

        BrokerTradeStatus null_st;
        null_st.order_qty = Shares::of(10);
        FeedJson wn = {{"deal_quantity", nullptr}};
        FeedJson sn = {{"status", "PartFilled"}, {"deal_quantity", nullptr},
                       {"deals", FeedJson::array({{{"quantity", 5}, {"price", "100.00"}},
                                                  {{"quantity", 5}, {"price", "100.00"}}})}};
        parse_trade_deals_and_status(wn, sn, px("100.00"), 1, true, "PartFilled", null_st);
        CHECK(null_st.deal_conflict);
        CHECK(null_st.status == TradeStatus::Unknown);
    }

    // 4. R9-02 (P1): [1@null, 0.5@120, 0.5@120] with avg_price=110 MUST clear st.deals[] & omit exact_cum_gross!
    {
        BrokerTradeStatus st;
        st.order_qty = Shares::of(2);
        FeedJson w = {{"deal_quantity", 2}};
        FeedJson status = {{"status", "Filled"}, {"deal_quantity", 2}, {"avg_price", "110.00"},
                           {"deals", FeedJson::array({{{"seq", "1"}, {"quantity", "1"}, {"price", nullptr}, {"ts", 1000}},
                                                      {{"seq", "2"}, {"quantity", "0.5"}, {"price", "120.00"}, {"ts", 1001}},
                                                      {{"seq", "3"}, {"quantity", "0.5"}, {"price", "120.00"}, {"ts", 1002}}})}};
        parse_trade_deals_and_status(w, status, px("110.00"), 1, true, "Filled", st);
        CHECK_FALSE(st.deal_conflict);
        CHECK(st.filled_qty == Shares::of(2));
        REQUIRE(st.avg_fill_price.has_value());
        CHECK(*st.avg_fill_price == px("110.00"));
        CHECK(st.deals.empty());
        CHECK_FALSE(st.exact_cum_gross.has_value());
    }

    // 5. R9-20 (P3): ambiguous -32021 cancel error translates to explicit ambiguity message + forwards alt_order_date!
    {
        BrokerHarness h;
        h.tr->transport_kind = ShioajiTransportKind::Python;
        FeedJson seen_cancel;
        h.tr->handler = [&](const std::string& m, const FeedJson& p) -> RpcResult {
            if (m == "session.open") {
                return FeedJson{{"session_id", "sid-tw"}, {"login_id", 1}, {"accounts", FeedJson::array()},
                                {"stock_account", {{"broker_id", "9A95"}, {"account_id", "S1"}, {"signed", true}}}};
            }
            if (m == "order.sync") return FeedJson{{"trades", FeedJson::array()}};
            if (m == "order.cancel") {
                seen_cancel = p;
                RpcError e;
                e.code = -32021;
                e.method = m;
                e.message = "ambiguous";
                e.data = FeedJson{{"outcome_unknown", false}, {"ambiguous", true}};
                return tl::unexpected(std::move(e));
            }
            return FeedJson::object();
        };
        ShioajiTWBroker tw(h.deps(), h.creds);
        REQUIRE(tw.connect().connected);
        IBroker::CancelTargetHint hint;
        hint.symbol = "2330";
        hint.action = "Buy";
        hint.quantity = 1000;
        hint.order_date = "2026-12-15";
        hint.alt_order_date = "2026-12-14";
        const auto [ok, msg] = tw.cancel_order_with_hint("TW-AMB", hint);
        CHECK_FALSE(ok);
        CHECK(msg.find("多筆同號委託") != std::string::npos);
        CHECK(msg.find("找不到") == std::string::npos);
        CHECK(seen_cancel.value("order_date", "") == "2026-12-15");
        CHECK(seen_cancel.value("alt_order_date", "") == "2026-12-14");
    }
}

TEST_CASE("W11-B2: R9-08 in-flight GET /us_halts cannot clear SSE frame overflow; R9-14 broker local overflow auto-resyncs") {
    // 1. R9-08 (P1): block first GET /api/v1/stream/us_halts until SSE delivers an oversized (>64KiB) frame,
    //    then release the stale clean GET -> halt_coverage_ok() MUST remain false!
    {
        gt::native_test::MockShioajiV181Server mock;
        std::atomic<int> halt_get_n{0};
        std::promise<void> get_entered_p, release_get_p;
        auto get_entered_f = get_entered_p.get_future();
        auto release_get_f = release_get_p.get_future();
        mock.set_handler([&](const gt::native_test::RecordedRequest& req) -> gt::native_test::MockResponse {
            if (req.path == "/api/v1/info") {
                return {200, FeedJson{{"version", "1.8.1"}, {"simulation", true}, {"instance_id", mock.instance_id()}}.dump()};
            }
            if (req.path == "/api/v1/health") {
                return {200, FeedJson{{"status", "healthy"}, {"version", "1.8.1"}, {"instance_id", mock.instance_id()},
                                      {"token_stale", false}}.dump()};
            }
            if (req.path == "/api/v1/auth/accounts") return {200, gt::native_test::default_accounts_json().dump()};
            if (req.path == "/api/v1/order/trade_cache_health") return {200, R"({"state":"Healthy","reasons":[]})"};
            if (req.path == "/api/v1/stream/subscribe/trade" || req.path == "/api/v1/stream/subscribe/halt_stk_us") {
                return {200, R"({"success":true,"subscribed":true})"};
            }
            if (req.path == "/api/v1/stream/us_halts") {
                const int n = ++halt_get_n;
                if (n == 1) {
                    get_entered_p.set_value();
                    (void)release_get_f.wait_for(std::chrono::seconds(5));
                    return {200, R"({"subscribed":true,"last_seq":5,"gaps":0,"ignored":0,"halts":[]})"};
                }
                return {200, R"({"subscribed":true,"last_seq":10,"gaps":0,"ignored":0,"halts":[]})"};
            }
            return {200, "{}"};
        });
        core::SystemClock clk;
        NativeTransportOptions opt;
        opt.tier = SidecarTier::Sim;
        opt.watchdog = false;
        opt.base_url_override = mock.base_url();
        NativeShioajiTransport tr(opt, clk);
        REQUIRE(tr.start().has_value());

        std::thread overflow_injector([&] {
            REQUIRE(get_entered_f.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
            REQUIRE(mock.wait_sse_clients(1, 5'000));
            // Push >64KiB single SSE line to trigger on_frame_overflow WHILE GET #1 is in flight!
            mock.push_sse("halt_stk_us", std::string(70'000, 'X'));
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            release_get_p.set_value();
        });
        const auto open_r = tr.call("session.open", FeedJson{{"api_key", "k"}, {"secret_key", "s"}, {"simulation", true}}, 15'000);
        overflow_injector.join();
        REQUIRE(open_r.has_value());
        // Stale GET #1 MUST NOT have marked halt_coverage_ok=true after the mid-flight SSE frame overflow!
        CHECK_FALSE(tr.halt_coverage_ok());
        CHECK_FALSE(open_r->value("halt_coverage_ok", true));

        // Now request a fresh resync (GET #2 with no overflow) -> coverage recovers to true!
        tr.request_halt_resync(open_r->value("session_id", ""));
        for (int i = 0; i < 60 && !tr.halt_coverage_ok(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        CHECK(tr.halt_coverage_ok());
        CHECK(halt_get_n.load() >= 2);
        tr.stop();
    }

    // 2. R9-14 (P2): ShioajiUSBroker local >256 live halts overflow proactively triggers transport->request_halt_resync!
    {
        BrokerHarness h;
        h.tr->handler = [&](const std::string& m, const FeedJson&) -> RpcResult {
            if (m == "session.open") {
                return FeedJson{{"session_id", "sid-ov"}, {"login_id", 1}, {"accounts", FeedJson::array()},
                                {"us_account", {{"broker_id", "9A95"}, {"account_id", "H1"}, {"signed", true}}},
                                {"halt_coverage_ok", true}, {"halt_snapshot_gen", 1}, {"watermark_seq", 0},
                                {"us_halts", FeedJson::array()}};
            }
            if (m == "order.sync") return FeedJson{{"trades", FeedJson::array()}};
            return FeedJson::object();
        };
        std::string resync_sid;
        h.tr->on_resync_req = [&](const std::string& sid) { resync_sid = sid; };
        ShioajiUSBroker us(h.deps(), h.creds);
        REQUIRE(us.connect().connected);
        CHECK(us.is_halt_coverage_ok());
        for (int seq = 1; seq <= 257; ++seq) {
            h.tr->emit_event("evt.halt", FeedJson{{"session_id", "sid-ov"}, {"login_id", 1}, {"region", "US"},
                                                  {"scope", "symbol"}, {"code", "NVDA"}, {"is_halted", false}, {"seq", seq}});
        }
        CHECK_FALSE(us.is_halt_coverage_ok());
        CHECK(h.tr->resync_reqs.load() == 1);
        CHECK(resync_sid == "sid-ov");
        // Transport delivers authoritative covering snapshot (watermark_seq=260 >= 257) -> broker auto-heals!
        h.tr->emit_event("evt.halt", FeedJson{{"session_id", "sid-ov"}, {"login_id", 1}, {"region", "US"},
                                              {"scope", "snapshot"}, {"snapshot_gen", 2}, {"watermark_seq", 260},
                                              {"halts", FeedJson::array()}, {"halt_coverage_ok", true}});
        CHECK(us.is_halt_coverage_ok());
    }
}

TEST_CASE("W11-B3: R9-11 reserve contradictions, R9-13/AG-R9-P3-2 cancel qty & US contract, R9-19 malformed RPC frames") {
    // 1. R9-11: contradictory outer status=false/error vs inner status=true, and non-string symbol -> OutcomeUnknown!
    {
        const FeedJson c1 = {{"status", false}, {"response", {{"status", true}, {"code", "2330"}, {"share", 1000}}}};
        CHECK(parse_reserve_response_checked(c1, "2330", Shares::of(1000)).kind == ReserveOutcomeKind::OutcomeUnknown);

        const FeedJson c2 = {{"error", "busy"}, {"response", {{"status", true}, {"code", "2330"}, {"share", 1000}}}};
        CHECK(parse_reserve_response_checked(c2, "2330", Shares::of(1000)).kind == ReserveOutcomeKind::OutcomeUnknown);

        const FeedJson c3 = {{"status", true}, {"contract", {{"code", "2330"}}}, {"symbol", 2330}, {"share", 1000}};
        CHECK(parse_reserve_response_checked(c3, "2330", Shares::of(1000)).kind == ReserveOutcomeKind::OutcomeUnknown);
    }

    // 2. R9-13 + AG-R9-P3-2: covers_qty_safe avoids overflow; remember_trade_locked rejects absurd > order_qty;
    //    US verify_us_cancel_evidence keeps Filled + deal==Q + cancel>0 as Unconfirmed (matching TW!).
    {
        const Ratio huge = ratio("90000000000");
        CHECK(covers_qty_safe(huge, huge, ratio("100")));
        CHECK_FALSE(covers_qty_safe(ratio("3"), ratio("2"), ratio("10")));

        NativeSessionState st;
        AccountSelector acct{"H", "9A95", "H1", "P1", true};
        const FeedJson clean_tr = {{"order", {{"id", "T1"}, {"action", "Buy"}, {"quantity", 10}, {"account", acct.to_json()}}},
                                   {"contract", {{"code", "NVDA"}}},
                                   {"status", {{"status", "Submitted"}, {"deal_quantity", 2}, {"cancel_quantity", 0}}}};
        REQUIRE(remember_trade_locked(st, 1, clean_tr, acct, "2026-12-15"));
        const FeedJson poisoned = {{"order", {{"id", "T1"}, {"action", "Buy"}, {"quantity", 10}, {"account", acct.to_json()}}},
                                   {"contract", {{"code", "NVDA"}}},
                                   {"status", {{"status", "PartFilled"}, {"deal_quantity", "90000000000"}, {"cancel_quantity", "90000000000"}}}};
        CHECK_FALSE(remember_trade_locked(st, 1, poisoned, acct, "2026-12-15"));
        CHECK(st.trades_by_alias.at(make_trade_key(acct, "T1")).deal_qty == ratio("2"));

        const FeedJson us_contra = {{"order", {{"id", "U1"}, {"action", "Buy"}, {"quantity", 10}, {"account", acct.to_json()}}},
                                    {"contract", {{"code", "NVDA"}}},
                                    {"status", {{"status", "Filled"}, {"deal_quantity", 10}, {"cancel_quantity", 1}}}};
        CHECK(verify_us_cancel_evidence(ratio("10"), ratio("0"), ratio("0"), us_contra, acct, "U1", true, true) ==
              CancelVerifyOutcome::Unconfirmed);
    }

    // 3. R9-19: SidecarRpc MUST fail closed (outcome_unknown=true) on non-object error, error+result, or missing result!
    {
        const std::vector<std::string> replies = {
            R"({"id":1,"result":{"protocol":"1.1","max_line_bytes":16777216}})",
            R"({"id":2,"error":"boom","result":{"ok":true}})",
            R"({"id":3,"error":["bad"]})",
            R"({"id":4})",
        };
        auto serve_stream = [&](auto& sock) {
            asio::streambuf buf;
            for (const auto& rep : replies) {
                asio::error_code ec;
                asio::read_until(sock, buf, '\n', ec);
                if (ec) break;
                std::istream is(&buf);
                std::string line;
                std::getline(is, line);
                const std::string out = rep + "\n";
                asio::write(sock, asio::buffer(out), ec);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        };
        asio::io_context srv_io;
        SidecarEndpoint ep;
        ep.token = "tok";
        std::thread srv;
#if defined(_WIN32)
        asio::ip::tcp::acceptor acc(srv_io, asio::ip::tcp::endpoint(asio::ip::make_address_v4("127.0.0.1"), 0));
        ep.unix_socket = false;
        ep.host = "127.0.0.1";
        ep.port = acc.local_endpoint().port();
        srv = std::thread([&] {
            asio::ip::tcp::socket sock(srv_io);
            acc.accept(sock);
            serve_stream(sock);
        });
#else
        m4capi::TempDir uds_dir("r919uds");
        ep.unix_socket = true;
        ep.path = (uds_dir.path() / "sidecar.sock").string();
        asio::local::stream_protocol::acceptor acc(srv_io, asio::local::stream_protocol::endpoint(ep.path));
        srv = std::thread([&] {
            asio::local::stream_protocol::socket sock(srv_io);
            acc.accept(sock);
            serve_stream(sock);
        });
#endif
        struct Joiner {
            std::thread& t;
            ~Joiner() { if (t.joinable()) t.join(); }
        } joiner{srv};
        SidecarRpc rpc;
        REQUIRE(rpc.connect(ep, "r919-test", 3'000).has_value());
        for (const char* m : {"sys.kill_gate", "order.place", "order.cancel"}) {
            const auto r = rpc.call(m, FeedJson::object(), 3'000);
            REQUIRE_FALSE(r.has_value());
            CHECK(r.error().code == -32603);
            CHECK(r.error().outcome_unknown());
        }
        rpc.close();
    }
}

TEST_CASE("W11-B4: R9-15 ConfigDb/SecretsStore nonblocking, R9-16 stale overlay guard, R9-17 live kill_latched & fallback_summary") {
    // 1. R9-15: held ConfigDb::atomic OR held SecretsStore mutex -> try_account_summary_nonblocking returns nullopt!
    {
        m4capi::TempDir td("r915");
        storage::DataStore store(storage::DataStoreOptions{td.path(), "grid_trader.db", storage::OpenMode::ReadWrite});
        const std::string now_iso = "2026-12-15T16:00:00Z";
        (void)store.ledger(BrokerType::ShioajiLive).get_pools(now_iso);

        std::promise<void> cfg_in, cfg_rel;
        auto cfg_in_f = cfg_in.get_future(), cfg_rel_f = cfg_rel.get_future();
        std::thread cfg_holder([&] {
            store.config().atomic([&] {
                cfg_in.set_value();
                cfg_rel_f.wait();
            });
        });
        cfg_in_f.wait();
        CHECK_FALSE(api::dto::try_account_summary_nonblocking(store, BrokerType::ShioajiLive, BrokerType::ShioajiLive, now_iso).has_value());
        cfg_rel.set_value();
        cfg_holder.join();

        std::promise<void> sec_in, sec_rel;
        auto sec_in_f = sec_in.get_future(), sec_rel_f = sec_rel.get_future();
        std::thread sec_holder([&] {
            auto lk = store.secrets().try_lock_guard();
            REQUIRE(lk.owns_lock());
            sec_in.set_value();
            sec_rel_f.wait();
        });
        sec_in_f.wait();
        CHECK_FALSE(api::dto::try_account_summary_nonblocking(store, BrokerType::ShioajiLive, BrokerType::ShioajiLive, now_iso).has_value());
        sec_rel.set_value();
        sec_holder.join();

        CHECK(api::dto::try_account_summary_nonblocking(store, BrokerType::ShioajiLive, BrokerType::ShioajiLive, now_iso).has_value());
    }

    // 2. R9-16 + R9-17: same-version stale overlay never overwrites base net_worth/health; live kill_latched overrides
    //    stale snapshot; fallback_summary on closed ledger fails closed (kill_switch=true, kill_switch_unknown=true)!
    {
        m4capi::Rig rig(false);
        auto& ctx = rig.srv->context();
        const std::string now_iso = "2026-12-15T16:00:00Z";
        const auto snap = ctx.actor(BrokerType::Paper).snapshot();
        REQUIRE(snap != nullptr);
        const api::Json stale_dash = {
            {"summary", {{"total_holdings_value_usd", 99999.0}, {"total_net_worth_usd", 99999.0},
                         {"valuation_uses_cost_fallback", false}, {"valuation_stale", false}, {"valuation_as_of", now_iso}}},
            {"broker", {{"connected", false}, {"healthy", false}, {"degraded", true}, {"account_id", "STALE"}, {"message", "stale_msg"}}},
            {"reconciliation", {{"status", "mismatch"}}},
        };
        const api::Json row_stale = api::account_row(ctx, BrokerType::Paper, BrokerType::Paper, now_iso, 0,
                                                     &stale_dash, true, 0, snap->version, /*pre_rendered_stale=*/true);
        CHECK(row_stale["valuation_stale"] == true);
        CHECK(row_stale["net_worth_native"] != 99999.0);
        CHECK(row_stale["broker_message"] != "stale_msg");

        // R9-17: engage live memory kill latch WITHOUT refreshing snapshot -> account_row MUST show kill_switch=true!
        ctx.actor(BrokerType::Paper).engage_kill_latch_now();
        const api::Json row_killed = api::account_row(ctx, BrokerType::Paper, BrokerType::Paper, now_iso, 0,
                                                      nullptr, true, 0, 0, false);
        CHECK(row_killed["kill_switch"] == true);
        CHECK(row_killed["kill_switch_state"] != "off");

        // R9-17: fallback_summary on unreadable/corrupt ledger MUST fail closed (kill_switch=true & kill_switch_unknown=true)!
        m4capi::TempDir td("r917");
        {
            std::ofstream bad(td.path() / "grid_trader_shioaji_live.db", std::ios::binary | std::ios::trunc);
            bad << "NOT-A-VALID-SQLITE-HEADER-CORRUPT-BYTES";
        }
        storage::DataStore bad_store(storage::DataStoreOptions{td.path(), "grid_trader.db", storage::OpenMode::ReadOnly});
        const api::Json fb = api::dto::account_summary(bad_store, BrokerType::ShioajiLive, BrokerType::ShioajiLive, now_iso);
        CHECK(fb["kill_switch"] == true);
        CHECK(fb["kill_switch_unknown"] == true);
        CHECK(fb["kill_switch_state"] == "unknown");
    }
}

}  // TEST_SUITE
