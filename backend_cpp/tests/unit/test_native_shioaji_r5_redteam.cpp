// Wave R7 End-to-End Red-Team regression suite covering ALL Round 5 findings from Codex gpt-6.3-astra Max &
// Antigravity Chief Auditor PLUS the 2026-12-15 22:32 CST live VPS strand-stall / dashboard-storm incident:
//   R6-RT-P1-03, P1-01 (Python + Native KillSwitch last-mile), P1-02 (NeedsReview cancel & empty-symbol action),
//   P1-03, P2-02, P2-10, P2-12, R6-P2-03, R6-P3-01 (Disposition & reserve checks),
//   R6-RT-P1-02, P1-04, P2-03, P1-05A/C, P2-04, P2-07 (Halt peer relogin, snapshot vs live seq, TW IOC null dq, wm),
//   2026-12-15 22:32 CST incident (run_read timeout cancellation + DashboardCache single-flight & get_any_stale).
#include "m3_env.hpp"
#include "m4b_support.hpp"
#include "native_mock_v181.hpp"

#include "api/dashboard_live.hpp"
#include "api/write_guard.hpp"
#include "broker/native/native_http_client.hpp"
#include "broker/native/native_protocol.hpp"
#include "broker/native/native_sse.hpp"
#include "broker/native/native_transport.hpp"
#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"
#include "broker/sidecar_supervisor.hpp"
#include "engine/account_actor.hpp"
#include "engine/disposition.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_gateway.hpp"
#include "engine/order_sync.hpp"
#include "engine/order_updates.hpp"

#include <asio/io_context.hpp>
#include <atomic>
#include <chrono>
#include <climits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace gt;
using namespace gt::broker;
using namespace gt::broker::native;
using namespace gt::native_test;
using core::Action;
using core::BrokerType;
using core::Money;
using core::OrderStatus;
using core::Px;
using core::Ratio;
using core::Shares;
using m4a::money;
using m4a::ny;
using m4a::px;
using m4a::ratio;
using m4a::tpe;

namespace {

storage::OrderRecord mk_ord(m4a::Env& e, const std::string& id, const std::string& bid, const std::string& sym,
                            Action a, std::int64_t qty, const char* lmt, OrderStatus st = OrderStatus::Submitted) {
    storage::OrderRecord o;
    o.id = id;
    o.broker_order_id = bid;
    o.broker_type = e.ctx->account();
    o.symbol = sym;
    o.action = a;
    o.order_type = storage::OrderKind::Lmt;
    o.tif = core::market_of(o.broker_type) == core::Market::TW ? storage::TifType::Rod : storage::TifType::Day;
    o.leg_type = storage::LegType::Spot;
    o.quantity = Shares::of(qty);
    o.limit_price = px(lmt);
    o.status = st;
    o.submitted_et_date = e.ctx->session().et_date_str;
    o.created_at = e.ctx->now_iso();
    o.updated_at = e.ctx->now_iso();
    e.ledger->save_order(o);
    return o;
}

void seed_cash(m4a::Env& e, const char* amt) {
    auto p = e.ctx->pools();
    p.broker_cash_usd = money(amt);
    (void)e.ctx->save_pools(p, true);
}

storage::BotConfig mk_bot(const std::string& id, const std::string& sym, BrokerType acct) {
    storage::BotConfig b;
    b.id = id;
    b.name = sym + " 測試機器人";
    b.symbol = sym;
    b.broker_mode = acct;
    b.status = core::BotStatus::Monitoring;
    b.budget_usd = money("1000000");
    return b;
}

}  // namespace

TEST_SUITE("native.shioaji.r5.redteam") {

TEST_CASE("R7-1: R6-RT-P1-03 -32026 -> BlockCode::KillSwitch & P1-01 Python + Native pre-dispatch kill gates") {
    // 1. R6-RT-P1-03: BrokerErrorCode::KillSwitch from place_order rolls back cleanly to BlockCode::KillSwitch
    //    WITHOUT counting as RejectCategory::Other or failing queued comp / pausing bots!
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
    seed_cash(e, "20000");
    e.mock->quotes["AAPL"] = px("100");
    e.mock->results.push_back(m4a::result(OrderOutcome::Rejected, "", "全域急停（Kill Switch）已啟動，已於送出前攔截",
                                          BrokerErrorCode::KillSwitch));
    engine::OrderGateway gw(*e.ctx);
    engine::SubmitIntent in;
    in.draft.id = "ord-r7-ks1";
    in.draft.broker_type = BrokerType::ShioajiLive;
    in.draft.symbol = "AAPL";
    in.draft.action = Action::Buy;
    in.draft.order_type = storage::OrderKind::Lmt;
    in.draft.tif = storage::TifType::Day;
    in.draft.leg_type = storage::LegType::Spot;
    in.draft.quantity = Shares::of(10);
    in.draft.limit_price = px("100");
    in.draft.status = OrderStatus::PendingSubmit;
    in.draft.created_at = e.ctx->now_iso();
    in.draft.updated_at = e.ctx->now_iso();
    in.draft.submitted_et_date = e.ctx->session().et_date_str;
    const auto out = gw.submit(in);
    CHECK(out.kind == engine::SubmitKind::Blocked);
    CHECK(out.block_code == engine::BlockCode::KillSwitch);
    CHECK_FALSE(e.ledger->get_order_by_id("ord-r7-ks1").has_value());  // cleanly rolled back, NOT Rejected!

    // 2. P1-01 Native HTTP client last-mile pre-connect kill_flag check
    std::atomic<bool> kf{true};
    NativeEndpoint ep;
    ep.base_url = "http://127.0.0.1:1";
    NativeHttpRequest req;
    req.method = "POST";
    req.path = "/api/v1/order/place_order";
    req.is_mutation = true;
    req.kill_flag = &kf;
    const NativeHttpResponse resp = perform_native_http(ep, req);
    CHECK(resp.kill_aborted);
    CHECK_FALSE(resp.dispatched);

    // 3. P1-01 Python default transport (SidecarSupervisor + fake_sidecar.py): queued 2nd order.place aborted with -32026!
    core::SystemClock clk;
    auto sup = std::make_shared<SidecarSupervisor>(m3test::sim_supervisor(60'000), clk);
    auto hello = sup->start();
    REQUIRE(hello.has_value());
    auto open = sup->call("session.open", FeedJson{{"api_key", "k1"}, {"secret_key", "s1"}, {"simulation", true}});
    REQUIRE(open.has_value());
    const std::string sid = open->at("session_id").get<std::string>();
    REQUIRE(sup->call("fake.configure", FeedJson{{"order_mode", "fill"}, {"order_place_delay_ms", 400}}).has_value());

    std::atomic<bool> kill_latch{false};
    auto latch_sp = std::shared_ptr<const std::atomic<bool>>(&kill_latch, [](const std::atomic<bool>*) {});

    FeedJson p1{{"session_id", sid}, {"account", "us"}, {"code", "AAPL"}, {"action", "Buy"},
                {"price", "190"}, {"quantity", 1}, {"price_type", "LMT"}, {"time_in_force", "DAY"}};
    FeedJson p2 = p1;
    RpcResult r1;
    RpcResult r2;
    std::thread t1([&] { r1 = sup->call_guarded("order.place", p1, 10'000, latch_sp); });
    std::this_thread::sleep_for(std::chrono::milliseconds(60));  // ensure p1 occupies Python order-lane worker
    std::thread t2([&] { r2 = sup->call_guarded("order.place", p2, 10'000, latch_sp); });
    std::this_thread::sleep_for(std::chrono::milliseconds(60));  // p2 is now queued behind p1 inside sidecar.py!
    sup->set_kill_gate("us", true);                              // out-of-band sys.kill_gate on reader thread!
    t1.join();
    t2.join();
    CHECK(r1.has_value());
    REQUIRE_FALSE(r2.has_value());
    CHECK(r2.error().code == -32026);
    CHECK_FALSE(r2.error().outcome_unknown());
    auto st = sup->call("fake.state", FeedJson::object());
    REQUIRE(st.has_value());
    CHECK(st->at("place_calls").get<int>() == 1);  // ONLY p1 reached FakeBroker; queued p2 NEVER ran!
    // Cancels remain unblocked under active kill gate!
    auto cancel_res = sup->call("order.cancel", FeedJson{{"session_id", sid}, {"account", "us"},
                                                         {"order_id", r1->at("order_id")}});
    CHECK(cancel_res.has_value());
    sup->stop();
}

TEST_CASE("R7-2: P1-02 manual cancel preserves NeedsReview quarantine; empty-symbol action mismatch quarantined") {
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
    seed_cash(e, "20000");
    auto o = mk_ord(e, "ord-nr-keep", "BRK-NR1", "AAPL", Action::Buy, 10, "100", OrderStatus::NeedsReview);
    e.ledger->set_kv("unverified_cancel:" + o.id, "unverified_cancel", e.ctx->now_iso());

    BrokerTradeStatus live_st;
    live_st.broker_order_id = "BRK-NR1";
    live_st.symbol = "AAPL";
    live_st.action = Action::Buy;
    live_st.has_action = true;
    live_st.order_datetime_ms = ny("2026-12-15", 10, 0);
    live_st.status = TradeStatus::Submitted;
    live_st.order_qty = Shares::of(10);
    e.mock->statuses["BRK-NR1"] = live_st;

    const auto cres = engine::cancel_order_by_id(*e.ctx, o.id, "manual cancel retry");
    CHECK(cres.at("cancel_pending").get<bool>());
    auto after = e.ledger->get_order_by_id(o.id);
    REQUIRE(after.has_value());
    CHECK(after->status == OrderStatus::NeedsReview);  // MUST NOT downgrade to CancelPending!
    CHECK(after->user_cancel_requested);
    CHECK(after->cancel_attempts == 1);
    CHECK(e.ledger->get_kv("unverified_cancel:" + o.id).has_value());

    // Empty-symbol report with explicit contradicting action (Sell vs local Buy) MUST quarantine & block retry!
    auto o2 = mk_ord(e, "ord-act-mm", "BRK-ACT1", "AAPL", Action::Buy, 10, "100", OrderStatus::Submitted);
    BrokerTradeStatus bad;
    bad.broker_order_id = "BRK-ACT1";
    bad.symbol = "";  // empty symbol!
    bad.action = Action::Sell;
    bad.has_action = true;
    bad.status = TradeStatus::Submitted;
    bad.order_qty = Shares::of(10);
    auto ev = engine::process_single_order_update(*e.ctx, bad);
    REQUIRE(ev.has_value());
    CHECK(ev->type == "order_needs_review");
    auto after2 = e.ledger->get_order_by_id(o2.id);
    REQUIRE(after2.has_value());
    CHECK(after2->status == OrderStatus::NeedsReview);
    // retry_stuck_cancels MUST also skip empty-symbol contradicting action
    e.mock->cancel_calls = 0;
    after2->user_cancel_requested = true;
    after2->next_cancel_retry_at = core::format_iso_utc(e.ctx->now_ms() - 5'000);
    e.ledger->save_order(*after2);
    std::map<std::string, BrokerTradeStatus> upd_map{{"BRK-ACT1", bad}};
    (void)engine::retry_stuck_cancels(*e.ctx, upd_map);
    CHECK(e.mock->cancel_calls == 0);
}

TEST_CASE("R7-3: P1-03 -32000 unsent, P2-02 belated ms reject, P2-10 no double-count, R6-P2-03/R6-P3-01") {
    // 1. P1-03 + R6-P3-01: parse_reserve_response_checked never leaks "status=False"
    const auto r_clean = parse_reserve_response_checked(FeedJson{{"response", FeedJson{{"status", false}, {"info", ""}}}});
    CHECK(r_clean.kind == ReserveOutcomeKind::Rejected);
    CHECK(r_clean.message.find("status=False") == std::string::npos);
    CHECK(r_clean.message.find("status!=true") == std::string::npos);

    // 2. P1-03: ShioajiTWBroker::reserve_stock_checked with -32000 & explicit outcome_unknown=false -> DefinitelyUnsent
    //    AND R6-P2-03: INT64_MAX + 1 in list_reserved_stocks fails closed (nullopt) without signed overflow UB!
    class StubTransport : public IShioajiTransport {
    public:
        FeedJson next_summary;
        RpcResult next_reserve = tl::unexpected(
            RpcError{-32000, "scheduler stopping", FeedJson{{"outcome_unknown", false}}, false, false, "stock.reserve"});
        tl::expected<FeedJson, std::string> start() override { return FeedJson::object(); }
        void stop() override {}
        RpcResult call(const std::string& method, FeedJson, int) override {
            if (method == "session.open") {
                return FeedJson{{"session_id", "sid-tw"}, {"login_id", 1}, {"lease_epoch", 1}, {"simulation", true},
                                {"stock_account", FeedJson{{"account_id", "0123456"}, {"signed", true}}}};
            }
            if (method == "stock.reserve_summary") return next_summary;
            if (method == "contract.fetch") return FeedJson{{"contracts", FeedJson::array()}};
            if (method == "session.ca_expiry") return FeedJson{{"expire_at", nullptr}};
            return FeedJson::object();
        }
        RpcResult call_guarded(const std::string&, FeedJson, int, std::shared_ptr<const std::atomic<bool>>) override {
            return next_reserve;
        }
        void add_event_handler(const std::string&, SidecarRpc::EventHandler) override {}
        void add_restart_handler(const std::string&, std::function<void(int)>) override {}
        void remove_handlers(const std::string&) override {}
        bool ready() const override { return true; }
        int generation() const override { return 1; }
        SidecarTier tier() const noexcept override { return SidecarTier::Sim; }
        ShioajiTransportKind kind() const noexcept override { return ShioajiTransportKind::Http; }
        std::string last_error() const override { return {}; }
    };
    auto st_tr = std::make_shared<StubTransport>();
    core::ManualClock fclk(tpe("2026-12-15", 10, 0), 10'000);
    m3test::MockHttp free_http;
    market::TwseCalendarRegistry cal;
    market::QuoteBoard board;
    feeds::MarketDataProvider md(feeds::MdpOptions{core::Market::TW, 60'000, false, false}, free_http, fclk, cal, nullptr, &board);
    SessionPool pool;
    ShioajiCredentials creds{"k", "s", "", "", "", true};
    ShioajiTWBroker tw_brk(ShioajiDeps{st_tr, md, board, fclk, cal, pool}, creds);
    REQUIRE(tw_brk.connect().connected);
    const auto res_out = tw_brk.reserve_stock_checked("2330", Shares::of(6000));
    CHECK(res_out.kind == ReserveOutcomeKind::DefinitelyUnsent);
    CHECK_FALSE(res_out.outcome_unknown());

    st_tr->next_summary = FeedJson{
        {"stocks", FeedJson::array({FeedJson{{"contract", FeedJson{{"code", "2330"}}}, {"reserved_share", INT64_MAX}},
                                    FeedJson{{"contract", FeedJson{{"code", "2330"}}}, {"reserved_share", 1}}})}};
    CHECK_FALSE(tw_brk.list_reserved_stocks().has_value());  // overflow rejected fail-closed!

    // 3. P2-02: belated older rejection timestamp (09:00:00.100 < dispatched 09:00:00.900) MUST NOT clear pending!
    m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-15", 9, 0) + 900, false);
    DispositionInfo di;
    di.level = 1;
    di.prepay_ratio = ratio("1");
    e.mock->dispositions["2330"] = di;
    e.mock->reserve_outcome_kind = ReserveOutcomeKind::OutcomeUnknown;
    e.mock->reserve_result = {false, "pending"};
    e.mock->reserved_stocks = std::map<std::string, Shares>{{"2330", Shares::of(0)}};
    e.mock->reserve_details = std::vector<ReserveStockDetailItem>{};
    const auto first_r = engine::ensure_disposition_sell_reserve(*e.ctx, "2330", Shares::of(6000));
    CHECK_FALSE(first_r.ok);
    // Belated older rejection from 09:00:00.100 arrives!
    ReserveStockDetailItem old_rej;
    old_rej.symbol = "2330";
    old_rej.shares = Shares::of(6000);
    old_rej.status = false;
    old_rej.ts_utc_ms = tpe("2026-12-15", 9, 0) + 100;
    e.mock->reserve_details = std::vector<ReserveStockDetailItem>{old_rej};
    e.mock->reserve_outcome_kind = ReserveOutcomeKind::Accepted;
    e.mock->reserve_result = {true, "ok"};
    e.mock->reserves.clear();
    const auto second_r = engine::ensure_disposition_sell_reserve(*e.ctx, "2330", Shares::of(6000));
    CHECK_FALSE(second_r.ok);
    CHECK(e.mock->reserves.empty());  // pending NOT cleared by older belated rejection!

    // 4. P2-10: sync_disposition_holds does NOT double-count Submitted buy tranche (17 filled + 2 working = 19 <= 20 lots)
    m4a::Env e2(BrokerType::ShioajiTwLive, tpe("2026-12-15", 10, 0), false);
    DispositionInfo di2;
    di2.level = 1;
    di2.max_lots_single_order = 5;
    di2.max_lots_total_orders = 20;
    di2.prepay_ratio = Ratio{};
    e2.mock->dispositions["2330"] = di2;
    storage::BotConfig b = mk_bot("bot-p210", "2330", BrokerType::ShioajiTwLive);
    storage::TrancheState tr;
    tr.index = 1;
    tr.planned_shares = Shares::of(2000);
    tr.status = core::TrancheStatus::Submitted;
    tr.staged_order_id = "ord-work2";
    b.tranches.push_back(tr);
    e2.ledger->save_bot(b, e2.ctx->now_iso());
    // 17 lots filled today + 2 lots working order = 19 lots <= 20 lots
    auto fo = mk_ord(e2, "ord-fill17", "BF17", "2330", Action::Buy, 17000, "100", OrderStatus::Filled);
    storage::OrderFill f17{"f17", fo.id, "BF17", "2330", "BUY", Shares::of(17000), Shares::of(17000), px("100"),
                           money("1700000"), money("100"), e2.ctx->now_iso()};
    e2.ledger->record_order_fill(f17);
    auto wo = mk_ord(e2, "ord-work2", "BW2", "2330", Action::Buy, 2000, "100", OrderStatus::Submitted);
    wo.bot_id = b.id;
    e2.ledger->save_order(wo);
    e2.mock->cancel_calls = 0;
    (void)engine::sync_disposition_holds(*e2.ctx);
    auto b_after = e2.ledger->get_bot(b.id);
    REQUIRE(b_after.has_value());
    CHECK_FALSE(b_after->disposition_buy_hold);
    CHECK(e2.mock->cancel_calls == 0);
}

TEST_CASE("R7-4: R6-RT-P1-02 peer relogin halts, P1-04 seq-11 vs snap-10, P2-03 empty {}, P1-05C TW IOC null dq, P2-07 wm") {
    // 1. P2-03 + R7-14: empty {} halt_stk_us SSE payload emits halt_malformed=true (degrades coverage, never bumps valid_frame_count)
    NativeReportIdentity rep_id;
    const auto empty_halt = normalize_sse_event("sid", "halt_stk_us", FeedJson::object(), 1000, rep_id, 1000);
    REQUIRE(empty_halt.has_value());
    CHECK(empty_halt->is_halt);
    CHECK(empty_halt->halt_malformed);

    // 2. P1-05C: TW IOC with deal_quantity: null + valid deals[] + cancel_quantity confirms Cancelled cleanly!
    AccountSelector s_acct{"S", "9A95", "0123456", "", true};
    FeedJson raw_ioc{
        {"contract", {{"code", "2330"}}},
        {"order", {{"id", "tw-ioc-1"}, {"action", "Sell"}, {"quantity", 2}, {"time_in_force", "IOC"},
                   {"order_lot", "Common"}, {"account", s_acct.to_json()}}},
        {"status", {{"status", "Cancelled"}, {"deal_quantity", nullptr}, {"cancel_quantity", 1},
                    {"order_quantity", 0}, {"deals", FeedJson::array({{{"seq", "d1"}, {"quantity", 1}, {"price", "100"}}})}}},
    };
    CHECK(verify_tw_cancel_evidence(Ratio::from_units(2), Ratio{}, Ratio{}, raw_ioc, s_acct, "tw-ioc-1", true) ==
          CancelVerifyOutcome::ConfirmedCancelled);
    // Malformed deals[] with null deal_quantity still fails closed!
    FeedJson bad_ioc = raw_ioc;
    bad_ioc["status"]["deals"] = FeedJson::array({{{"seq", "d1"}, {"quantity", "garbage"}, {"price", "100"}}});
    CHECK(verify_tw_cancel_evidence(Ratio::from_units(2), Ratio{}, Ratio{}, bad_ioc, s_acct, "tw-ioc-1", true) ==
          CancelVerifyOutcome::Unconfirmed);

    // 3. R6-RT-P1-02 + P1-04: shared TW+US peer relogin preserves US halts!
    MockShioajiV181Server srv;
    srv.set_handler([&](const RecordedRequest& r) -> MockResponse {
        if (r.method == "GET" && r.path == "/api/v1/info") {
            return {200, FeedJson{{"version", "1.8.1"}, {"simulation", true}, {"instance_id", srv.instance_id()}}.dump()};
        }
        if (r.method == "GET" && r.path == "/api/v1/health") {
            return {200, FeedJson{{"status", "healthy"}, {"version", "1.8.1"}, {"instance_id", srv.instance_id()},
                                  {"token_stale", false}}.dump()};
        }
        if (r.method == "GET" && r.path == "/api/v1/auth/accounts") return {200, default_accounts_json().dump()};
        if (r.method == "POST" && r.path == "/api/v1/order/trade_cache_health") return {200, R"({"state":"Healthy","reasons":[]})"};
        if (r.method == "POST" && r.path == "/api/v1/stream/subscribe/halt_stk_us") return {200, R"({"success":true})"};
        if (r.method == "GET" && r.path == "/api/v1/stream/us_halts") {
            const FeedJson h = FeedJson::array({{{"scope", "Symbol"}, {"exchange", "NASDAQ"}, {"code", "NVDA"},
                                                 {"tradable_status", 2}, {"seq", 10}}});
            return {200, FeedJson{{"subscribed", true}, {"last_seq", 10}, {"gaps", 0}, {"ignored", 0}, {"halts", h}}.dump()};
        }
        if (r.method == "POST" && r.path == "/api/v1/order/trades") return {200, "[]"};
        if (r.method == "GET" && r.path.rfind("/api/v1/data/contracts", 0) == 0) {
            return {200, R"({"contracts":[{"security_type":"STK","region":"US","exchange":"NASDAQ","code":"NVDA","currency":"USD"}]})"};
        }
        return {404, R"({"code":404,"message":"not found"})"};
    });
    core::SystemClock clk;
    m3test::MockHttp free_http;
    market::TwseCalendarRegistry cal;
    market::QuoteBoard board;
    feeds::MarketDataProvider md_us(feeds::MdpOptions{core::Market::US, 60'000, false, false}, free_http, clk, cal, nullptr, &board);
    feeds::MarketDataProvider md_tw(feeds::MdpOptions{core::Market::TW, 60'000, false, false}, free_http, clk, cal, nullptr, &board);
    SessionPool pool;
    NativeTransportOptions opt;
    opt.tier = SidecarTier::Sim;
    opt.base_url_override = srv.base_url();
    opt.watchdog = false;
    auto tr = std::make_shared<NativeShioajiTransport>(opt, clk);
    REQUIRE(tr->start().has_value());
    ShioajiCredentials creds{"k", "s", "", "", "", true};
    ShioajiUSBroker us_brk(ShioajiDeps{tr, md_us, board, clk, cal, pool}, creds);
    ShioajiTWBroker tw_brk(ShioajiDeps{tr, md_tw, board, clk, cal, pool}, creds);
    REQUIRE(us_brk.connect().connected);
    REQUIRE(tw_brk.connect().connected);
    CHECK(us_brk.is_halted("NVDA"));

    // TW peer triggers forced relogin -> US peer handles evt.session(relogin) & MUST KEEP NVDA halted!
    tw_brk.request_relogin();
    REQUIRE(tw_brk.connect().connected);
    CHECK(us_brk.is_halted("NVDA"));
    CHECK(us_brk.is_halt_coverage_ok());
    tr->stop();

    // Direct order-independent verification: live seq 11 resume beats slower seq-10 snapshot!
    class EventEmitTransport : public IShioajiTransport {
    public:
        SidecarRpc::EventHandler h;
        tl::expected<FeedJson, std::string> start() override { return FeedJson::object(); }
        void stop() override {}
        RpcResult call(const std::string& m, FeedJson, int) override {
            if (m == "session.open") {
                return FeedJson{{"session_id", "s-ev"}, {"login_id", 1}, {"lease_epoch", 1}, {"simulation", true},
                                {"us_account", FeedJson{{"account_id", "H001"}, {"signed", true}}},
                                {"us_halts", FeedJson::array()}, {"halt_coverage_ok", true}, {"halt_snapshot_gen", 1}};
            }
            if (m == "session.ca_expiry") return FeedJson{{"expire_at", nullptr}};
            return FeedJson::object();
        }
        void add_event_handler(const std::string&, SidecarRpc::EventHandler fn) override { h = std::move(fn); }
        void add_restart_handler(const std::string&, std::function<void(int)>) override {}
        void remove_handlers(const std::string&) override { h = {}; }
        bool ready() const override { return true; }
        int generation() const override { return 1; }
        SidecarTier tier() const noexcept override { return SidecarTier::Sim; }
        ShioajiTransportKind kind() const noexcept override { return ShioajiTransportKind::Http; }
        std::string last_error() const override { return {}; }
    };
    auto etr = std::make_shared<EventEmitTransport>();
    ShioajiUSBroker us2(ShioajiDeps{etr, md_us, board, clk, cal, pool}, creds);
    REQUIRE(us2.connect().connected);
    etr->h("evt.halt", FeedJson{{"session_id", "s-ev"}, {"region", "US"}, {"scope", "Symbol"}, {"exchange", "NASDAQ"},
                                {"code", "NVDA"}, {"is_halted", false}, {"seq", 11}});
    etr->h("evt.halt", FeedJson{{"session_id", "s-ev"}, {"region", "US"}, {"scope", "snapshot"}, {"snapshot_gen", 2},
                                {"watermark_seq", 10}, {"halt_coverage_ok", true},
                                {"halts", FeedJson::array({{{"scope", "Symbol"}, {"exchange", "NASDAQ"}, {"code", "NVDA"},
                                                            {"is_halted", true}, {"seq", 10}}})}});
    CHECK_FALSE(us2.is_halted("NVDA"));  // seq 11 resume survived slower seq-10 snapshot!

    // 4. P2-07: capture_report_watermark + acknowledge_order_sync_clean_wm ONLY acks verified batch wm (1, 10),
    //    preserving newer unverified inner-sync wm (1, 12) for the next full sync!
    class WmTransport : public IShioajiTransport {
    public:
        int sync_calls{0};
        std::vector<std::pair<std::int64_t, std::int64_t>> acked;
        tl::expected<FeedJson, std::string> start() override { return FeedJson::object(); }
        void stop() override {}
        RpcResult call(const std::string& m, FeedJson p, int) override {
            if (m == "session.open") {
                return FeedJson{{"session_id", "s-wm"}, {"login_id", 1}, {"lease_epoch", 1}, {"simulation", true},
                                {"us_account", FeedJson{{"account_id", "H001"}, {"signed", true}}},
                                {"us_halts", FeedJson::array()}, {"halt_coverage_ok", true}, {"halt_snapshot_gen", 1}};
            }
            if (m == "session.ca_expiry") return FeedJson{{"expire_at", nullptr}};
            if (m == "order.sync") {
                const int n = ++sync_calls;
                return FeedJson{{"trades", FeedJson::array()},
                                {"report_watermark", FeedJson{{"sse_gen", 1}, {"watermark", n == 1 ? 10 : 12}}}};
            }
            if (m == "report.ack_recovery") {
                acked.emplace_back(p.at("sse_gen").get<std::int64_t>(), p.at("watermark").get<std::int64_t>());
                return FeedJson{{"ok", true}};
            }
            return FeedJson::object();
        }
        void add_event_handler(const std::string&, SidecarRpc::EventHandler) override {}
        void add_restart_handler(const std::string&, std::function<void(int)>) override {}
        void remove_handlers(const std::string&) override {}
        bool ready() const override { return true; }
        int generation() const override { return 1; }
        SidecarTier tier() const noexcept override { return SidecarTier::Sim; }
        ShioajiTransportKind kind() const noexcept override { return ShioajiTransportKind::Http; }
        std::string last_error() const override { return {}; }
    };
    auto wtr = std::make_shared<WmTransport>();
    ShioajiUSBroker us_wm(ShioajiDeps{wtr, md_us, board, clk, cal, pool}, creds);
    REQUIRE(us_wm.connect().connected);
    (void)us_wm.sync_open_orders({"O-1"}, true);  // outer sync -> wm (1, 10)
    const auto wm_outer = us_wm.capture_report_watermark();
    REQUIRE(wm_outer.has_value());
    CHECK(wm_outer->second == 10U);
    (void)us_wm.sync_open_orders({"O-1"}, true);  // inner retry_stuck_cancels sync -> overwrites pending wm to (1, 12)
    us_wm.acknowledge_order_sync_clean_wm(us_wm.session_generation(), wm_outer);
    REQUIRE(wtr->acked.size() == 1U);
    CHECK(wtr->acked[0].second == 10);  // acked ONLY verified (1, 10), NOT unverified (1, 12)!
    const auto wm_rem = us_wm.capture_report_watermark();
    REQUIRE(wm_rem.has_value());
    CHECK(wm_rem->second == 12U);       // (1, 12) STILL preserved for next full sync!
}

TEST_CASE("R7-7: 2026-12-15 22:32 CST incident - run_read cancels on timeout & DashboardCache coalescing") {
    // 1. run_read cancels unstarted strand lambda on timeout -> 0 zombie executions when strand unblocks!
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
    asio::io_context io;
    auto guard = asio::make_work_guard(io);
    std::vector<std::thread> tpool;
    for (int i = 0; i < 2; ++i) tpool.emplace_back([&io] { io.run(); });
    engine::EngineDeps ed;
    ed.account = BrokerType::ShioajiLive;
    ed.ledger = e.ledger.get();
    ed.broker = e.broker;
    ed.clock = &e.clock;
    ed.calendar = &e.cal;
    ed.settings = [s = e.settings] { return s; };
    {
        engine::AccountActor actor(io.get_executor(), ed);
        std::atomic<bool> release_blocker{false};
        std::atomic<bool> blocker_entered{false};
        std::atomic<int> zombie_runs{0};
        actor.post_async([&](engine::EngineContext&, engine::OrderGateway&) {
            blocker_entered.store(true, std::memory_order_release);
            while (!release_blocker.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        });
        while (!blocker_entered.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        bool timed_out = false;
        try {
            (void)api::run_read(actor, BrokerType::ShioajiLive,
                                [&](engine::EngineContext&, engine::OrderGateway&) -> api::Json {
                                    zombie_runs.fetch_add(1);
                                    return api::Json{{"ok", true}};
                                },
                                40);
        } catch (const api::HttpError& err) {
            timed_out = (err.status() == 503);
        }
        CHECK(timed_out);
        release_blocker.store(true, std::memory_order_release);
        // Drain strand synchronously
        const auto live_ok = api::run_read(actor, BrokerType::ShioajiLive,
                                           [](engine::EngineContext&, engine::OrderGateway&) -> api::Json {
                                               return api::Json{{"drained", true}};
                                           },
                                           2'000);
        CHECK(live_ok.at("drained").get<bool>());
        CHECK(zombie_runs.load() == 0);  // timed-out read was cancelled BEFORE executing!
        actor.quiesce();
    }
    guard.reset();
    io.stop();
    for (auto& t : tpool) t.join();

    // 2. DashboardCache single-flight coalescing + get_any_stale across version bumps during order burst
    api::DashboardCache cache(2'000);
    cache.put(BrokerType::ShioajiLive, 5, 10'000, api::Json{{"version_tag", 5}});
    CHECK_FALSE(cache.get_stale(BrokerType::ShioajiLive, 6, 15'000).has_value());
    const auto any_stale = cache.get_any_stale(BrokerType::ShioajiLive, 15'000, 300'000);
    REQUIRE(any_stale.has_value());
    CHECK(any_stale->at("version_tag").get<int>() == 5);
    auto [f1, lead1] = cache.join_or_start_render(BrokerType::ShioajiLive);
    auto [f2, lead2] = cache.join_or_start_render(BrokerType::ShioajiLive);
    CHECK(lead1);
    CHECK_FALSE(lead2);
    CHECK(f1 == f2);
    cache.finish_render(
        BrokerType::ShioajiLive, f1,
        api::DashboardCache::RenderResult{true, std::make_shared<const api::Json>(api::Json{{"ok", 1}}), 200, {}, 0, {}});
    REQUIRE(f2->fut.get().body != nullptr);
    CHECK(f2->fut.get().body->at("ok").get<int>() == 1);
}

}  // TEST_SUITE
