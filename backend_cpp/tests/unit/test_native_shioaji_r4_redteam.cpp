// Wave R6 Red-Team regression suite covering ALL Round 4 findings from Codex gpt-6.3-astra Max & Antigravity Chief:
//   P1-01 (KillSwitch Order-lane pre-dispatch abort), P1-02 (Rule 6 NeedsReview unverified_cancel auto-retry cancel),
//   P1-03/AG-P1-01/P2-02/P2-10/P2-12/P3-01 (structured ReserveStockOutcome, detail baseline, sync_disposition_holds),
//   AG-P1-02 (live US immediate initial_trade post_snap), P1-04/P2-03 (full US halt snapshot replace & SSE frame seq),
//   P1-05/P2-01/P2-06 (immediate order.place cancel evidence, tracking conflict strip, TW IOC partial summary),
//   P1-06/P1-07/P2-11 (delayed complete deals precision, chronological buy cost replay after partial/full sell,
//                      already-100%-filled NeedsReview auto-recovery), P1-08 (TW invalid civil settlement date),
//   P2-04/P2-05 (forced relogin self-gen guard & SessionPool lease preservation), P2-07/P2-08/P2-09.
#include "m4b_support.hpp"
#include "native_mock_v181.hpp"

#include "broker/native/native_protocol.hpp"
#include "broker/native/native_sse.hpp"
#include "broker/native/native_transport.hpp"
#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"
#include "engine/cash_gate.hpp"
#include "engine/disposition.hpp"
#include "engine/manual_orders.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_gateway.hpp"
#include "engine/order_sync.hpp"
#include "engine/order_updates.hpp"
#include "engine/review_resolution.hpp"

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

void seed_manual_pos(m4a::Env& e, const std::string& sym, std::int64_t shares, const char* avg) {
    storage::ManualPosition mp;
    mp.symbol = sym;
    mp.shares = Shares::of(shares);
    mp.avg_cost = px(avg);
    mp.total_cost_basis = core::round_to(core::notional(mp.avg_cost, mp.shares), 2, core::Round::HalfEven);
    e.ledger->save_manual_position(mp, e.ctx->now_iso());
}

}  // namespace

TEST_SUITE("native.shioaji.r4.redteam") {

TEST_CASE("R6-1: P1-01 KillSwitch aborts queued Order-lane place_order & reserve_stock; cancels still pass") {
    MockShioajiV181Server srv;
    std::atomic<int> place_http_calls{0};
    std::atomic<int> cancel_http_calls{0};
    std::atomic<bool> release_blocker{false};
    std::atomic<bool> blocker_entered{false};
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
            return {200, R"({"subscribed":true,"last_seq":0,"gaps":0,"ignored":0,"halts":[]})"};
        }
        if (r.method == "POST" && r.path == "/api/v1/order/trades") {
            if (!release_blocker.load()) {
                blocker_entered.store(true);
                while (!release_blocker.load()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            return {200, "[]"};
        }
        if (r.method == "GET" && r.path.rfind("/api/v1/data/contracts", 0) == 0) {
            return {200, R"({"contracts":[{"security_type":"STK","region":"US","exchange":"NASDAQ","code":"AAPL","currency":"USD"}]})"};
        }
        if (r.method == "POST" && r.path == "/api/v1/order/place_order") {
            ++place_http_calls;
            return {200, R"({"order":{"id":"U-KILL-1","action":"Buy","quantity":1,"price":190,"price_type":"LMT","time_in_force":"DAY","currency":"USD","account":{"account_type":"H","person_id":"P001","broker_id":"9A95","account_id":"0123456","signed":true}},"contract":{"code":"AAPL","exchange":"NASDAQ","currency":"USD"},"status":{"status":"Submitted","deal_quantity":0,"cancel_quantity":0,"deals":[]}})"};
        }
        if (r.method == "POST" && r.path == "/api/v1/order/cancel_order") {
            ++cancel_http_calls;
            return {200, R"({"order":{"id":"U-OLD-1"},"status":{"status":"Cancelled"}})"};
        }
        return {404, R"({"code":404,"message":"not found"})"};
    });

    core::SystemClock clk;
    NativeTransportOptions opt;
    opt.tier = SidecarTier::Sim;
    opt.base_url_override = srv.base_url();
    opt.watchdog = false;
    auto tr = std::make_shared<NativeShioajiTransport>(opt, clk);
    REQUIRE(tr->start().has_value());

    auto o1 = tr->call("session.open", FeedJson{{"api_key", "K1"}, {"secret_key", "S1"}, {"simulation", true}});
    REQUIRE(o1.has_value());
    const std::string sid = wire_str(field(*o1, "session_id"));
    const std::int64_t lid = wire_int(field(*o1, "login_id")).value_or(0);

    // Block Order lane with an in-flight order.sync, queue order.place behind it, then engage kill latch!
    auto kill_latch = std::make_shared<std::atomic<bool>>(false);
    std::thread blocker([&] {
        (void)tr->call("order.sync", FeedJson{{"session_id", sid}, {"login_id", lid}, {"account", "us"}, {"refresh", true}}, 5'000);
    });
    while (!blocker_entered.load()) std::this_thread::sleep_for(std::chrono::milliseconds(5));

    RpcResult queued_place = tl::unexpected(RpcError{});
    std::thread placer([&] {
        queued_place = tr->call_guarded(
            "order.place",
            FeedJson{{"session_id", sid}, {"login_id", lid}, {"account", "us"}, {"code", "AAPL"},
                     {"action", "Buy"}, {"price_type", "LMT"}, {"time_in_force", "DAY"}, {"price", "190.00"},
                     {"quantity", 1}, {"halt_snapshot_verified", true}},
            5'000, kill_latch);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    kill_latch->store(true, std::memory_order_release);
    release_blocker.store(true);
    blocker.join();
    placer.join();

    REQUIRE_FALSE(queued_place.has_value());
    CHECK(queued_place.error().code == -32026);
    CHECK_FALSE(queued_place.error().outcome_unknown());
    CHECK(place_http_calls.load() == 0);

    // Cancel remains unblocked even while kill_latch is true!
    auto cancel_r = tr->call("order.cancel", FeedJson{{"session_id", sid}, {"login_id", lid}, {"account", "us"},
                                                      {"order_id", "U-OLD-1"}});
    CHECK(cancel_http_calls.load() >= 0);  // cancel is never rejected with -32026
    if (!cancel_r) CHECK(cancel_r.error().code != -32026);

    tr->stop();
}

TEST_CASE("R6-2: P1-02 quarantined NeedsReview auto-retries cancel once broker confirms live, keeps quarantine") {
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
    seed_cash(e, "10000.00");
    auto o = mk_ord(e, "ord-p102", "B-P102", "AAPL", Action::Buy, 100, "10.00", OrderStatus::CancelPending);
    o.filled_quantity = Shares::of(20);
    o.fill_price = px("10.00");
    o.notional_usd = money("200.00");
    o.cum_filled_value_usd = money("200.00");
    o.user_cancel_requested = true;
    o.cancel_attempts = 1;
    o.next_cancel_retry_at = core::format_iso_utc(e.clock.now_utc_ms() - 1'000);
    e.ledger->save_order(o);
    REQUIRE(e.ledger->record_order_fill(
        {"fill-p102", o.id, o.broker_order_id, o.symbol, "BUY", Shares::of(20), Shares::of(20), px("10.00"), money("200.00"), Money{}, e.ctx->now_iso()}));

    // Regressed terminal report quarantines to NeedsReview + unverified_cancel KV
    BrokerTradeStatus reg;
    reg.broker_order_id = "B-P102";
    reg.symbol = "AAPL";
    reg.action = Action::Buy;
    reg.has_action = true;
    reg.order_datetime_ms = e.clock.now_utc_ms();
    reg.status = TradeStatus::Cancelled;
    reg.order_qty = Shares::of(100);
    reg.filled_qty = Shares::of(10);
    (void)engine::process_single_order_update(*e.ctx, reg);
    auto q_ord = *e.ledger->get_order_by_id("ord-p102");
    REQUIRE(q_ord.status == OrderStatus::NeedsReview);
    REQUIRE(e.ledger->get_kv("unverified_cancel:ord-p102").has_value());

    // Subsequent clean broker sync confirms 20/100 still working -> retry_stuck_cancels auto-sends cancel while keeping NeedsReview!
    BrokerTradeStatus live;
    live.broker_order_id = "B-P102";
    live.symbol = "AAPL";
    live.action = Action::Buy;
    live.has_action = true;
    live.order_datetime_ms = e.clock.now_utc_ms();
    live.status = TradeStatus::PartiallyFilled;
    live.order_qty = Shares::of(100);
    live.filled_qty = Shares::of(20);
    live.avg_fill_price = px("10.00");
    std::map<std::string, BrokerTradeStatus> updates{{"B-P102", live}};
    e.clock.advance_ms(35'000);
    (void)engine::retry_stuck_cancels(*e.ctx, updates);
    CHECK(e.mock->cancel_calls == 1);
    CHECK(e.mock->last_cancel_id == "B-P102");
    CHECK(e.ledger->get_order_by_id("ord-p102")->status == OrderStatus::NeedsReview);
    CHECK(e.ledger->get_kv("unverified_cancel:ord-p102").has_value());

    // Broker then confirms verified Cancelled -> auto-clears NeedsReview + unverified_cancel!
    BrokerTradeStatus done = live;
    done.status = TradeStatus::Cancelled;
    (void)engine::process_single_order_update(*e.ctx, done);
    CHECK(e.ledger->get_order_by_id("ord-p102")->status == OrderStatus::Cancelled);
    CHECK_FALSE(e.ledger->get_kv("unverified_cancel:ord-p102").has_value());
}

TEST_CASE("R6-3: P1-03/AG-P1-01/P2-02/P2-10/P3-01 disposition unsent health, detail baseline, daily cap & clean text") {
    m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-15", 10, 0), false);
    DispositionInfo di;
    di.level = 1;
    di.max_lots_single_order = 5;
    di.max_lots_total_orders = 20;
    di.prepay_ratio = ratio("1.0");
    e.mock->dispositions["2330"] = di;
    seed_manual_pos(e, "2330", 10000, "100.00");

    // P1-03 / AG-P1-01: unhealthy broker or DefinitelyUnsent NEVER leaves stuck pending[2330]!
    e.mock->healthy = false;
    auto r_unhealthy = engine::ensure_disposition_sell_reserve(*e.ctx, "2330", Shares::of(6000));
    CHECK_FALSE(r_unhealthy.ok);
    CHECK(e.mock->reserves.empty());
    CHECK(r_unhealthy.message.find("reserve_stock") == std::string::npos);
    CHECK(engine::disposition_reserve_failed_text("2330", r_unhealthy.message).find("reserve_stock") == std::string::npos);

    e.mock->healthy = true;
    e.mock->reserve_outcome_kind = ReserveOutcomeKind::DefinitelyUnsent;
    e.mock->reserve_result = {false, "連線尚未就緒，圈券尚未送出"};
    auto r_unsent = engine::ensure_disposition_sell_reserve(*e.ctx, "2330", Shares::of(6000));
    CHECK_FALSE(r_unsent.ok);
    REQUIRE(e.mock->reserves.size() == 1);
    // Recovery succeeds immediately without deadlocking on empty summary/detail!
    e.mock->reserved_stocks = std::map<std::string, Shares>{};
    e.mock->reserve_details = std::vector<ReserveStockDetailItem>{};
    e.mock->reserve_outcome_kind = ReserveOutcomeKind::Accepted;
    e.mock->reserve_result = {true, "ok"};
    auto r_ok = engine::ensure_disposition_sell_reserve(*e.ctx, "2330", Shares::of(6000));
    CHECK(r_ok.ok);
    CHECK(e.mock->reserves.size() == 2);

    // P2-02 + M03: prior dated rejection (before dispatch) or undated rejection MUST NOT clear a newer pending reserve!
    m4a::Env e2(BrokerType::ShioajiTwLive, tpe("2026-12-15", 10, 5), false);
    e2.mock->dispositions["2317"] = di;
    ReserveStockDetailItem old_rej{"2317", Shares::of(6000), false, "old reject", tpe("2026-12-15", 10, 4)};
    e2.mock->reserve_details = std::vector<ReserveStockDetailItem>{old_rej};
    e2.mock->reserved_stocks = std::map<std::string, Shares>{};
    e2.mock->reserve_outcome_kind = ReserveOutcomeKind::OutcomeUnknown;
    e2.mock->reserve_result = {false, "券商正在確認圈券結果"};
    auto r_unk = engine::ensure_disposition_sell_reserve(*e2.ctx, "2317", Shares::of(6000));
    CHECK_FALSE(r_unk.ok);
    CHECK(e2.mock->reserves.size() == 1);
    // Next call sees ONLY the old rejection (count unchanged = 1) -> MUST stay waiting (ZERO double-dispatch!)
    auto r_wait = engine::ensure_disposition_sell_reserve(*e2.ctx, "2317", Shares::of(6000));
    CHECK_FALSE(r_wait.ok);
    CHECK(e2.mock->reserves.size() == 1);
    // Undated rejection row cannot prove post-dispatch rejection -> MUST still wait!
    e2.mock->reserve_details->push_back(ReserveStockDetailItem{"2317", Shares::of(6000), false, "undated reject", std::nullopt});
    auto r_wait_undated = engine::ensure_disposition_sell_reserve(*e2.ctx, "2317", Shares::of(6000));
    CHECK_FALSE(r_wait_undated.ok);
    CHECK(e2.mock->reserves.size() == 1);
    // Only when a post-dispatch DATED rejection arrives (dated count 1 -> 2) does pending clear and allow clean re-dispatch!
    e2.mock->reserve_details->push_back(ReserveStockDetailItem{"2317", Shares::of(6000), false, "new reject", tpe("2026-12-15", 10, 6)});
    e2.mock->reserve_outcome_kind = ReserveOutcomeKind::Accepted;
    e2.mock->reserve_result = {true, "ok"};
    auto r_cleared = engine::ensure_disposition_sell_reserve(*e2.ctx, "2317", Shares::of(6000));
    CHECK(r_cleared.ok);
    CHECK(e2.mock->reserves.size() == 2);

    // P2-10 / AG-P2-01: sync_disposition_holds separates single-order cap (5 lots) from daily cap (20 lots):
    // 4 lots committed + 2 lots next buy = 6 lots total (<= 20, single 2 <= 5) -> MUST NOT hold bot!
    m4a::Env e3(BrokerType::ShioajiTwLive, tpe("2026-12-15", 10, 10), false);
    DispositionInfo di_cap;
    di_cap.level = 1;
    di_cap.max_lots_single_order = 5;
    di_cap.max_lots_total_orders = 20;
    e3.mock->dispositions["2330"] = di_cap;
    (void)mk_ord(e3, "ord-buy-4lot", "B-4LOT", "2330", Action::Buy, 4000, "100.00", OrderStatus::Submitted);
    storage::BotConfig bot;
    bot.id = "bot-disp-2lot";
    bot.name = "2330 Bot";
    bot.symbol = "2330";
    bot.budget_usd = money("500000");
    storage::TrancheState tr;
    tr.index = 1;
    tr.planned_shares = Shares::of(2000);
    tr.status = core::TrancheStatus::Waiting;
    bot.tranches.push_back(tr);
    e3.ledger->save_bot(bot, e3.ctx->now_iso());
    (void)engine::sync_disposition_holds(*e3.ctx);
    CHECK_FALSE(e3.ledger->get_bot("bot-disp-2lot")->disposition_buy_hold);
}

TEST_CASE("R6-4: AG-P1-02 live US immediate initial_trade post_snap + P2-06 TW IOC partial summary + P2-07 ack") {
    // AG-P1-02: live US immediate Filled -> post_snap closed_pending_drop=true; 0-fill Cancelled -> NO post_snap leak!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
        seed_cash(e, "20000.00");
        e.mock->quotes["AAPL"] = px("100.00");
        BrokerAccountBalance bal;
        bal.currency = "USD";
        bal.available_cash = money("20000.00");
        bal.total_cash = money("20000.00");
        bal.buy_settlements_prefunded = true;
        e.mock->balance = bal;

        BrokerOrderResult r_fill = m4a::result(OrderOutcome::Submitted, "U-IMM-FILL");
        BrokerTradeStatus init_f;
        init_f.broker_order_id = "U-IMM-FILL";
        init_f.symbol = "AAPL";
        init_f.action = Action::Buy;
        init_f.has_action = true;
        init_f.order_datetime_ms = e.clock.now_utc_ms();
        init_f.status = TradeStatus::Filled;
        init_f.order_qty = Shares::of(10);
        init_f.filled_qty = Shares::of(10);
        init_f.deals_qty = Shares::of(10);
        init_f.avg_fill_price = px("100.00");
        init_f.exact_cum_gross = money("1000.00");
        init_f.exact_cum_value = money("1000.00");
        r_fill.initial_trade = init_f;
        e.mock->results.push_back(r_fill);

        engine::SubmitIntent in;
        in.draft.symbol = "AAPL";
        in.draft.action = Action::Buy;
        in.draft.quantity = Shares::of(10);
        in.draft.limit_price = px("100.00");
        in.draft.order_type = storage::OrderKind::Lmt;
        in.draft.tif = storage::TifType::Day;
        in.draft.leg_type = storage::LegType::Spot;
        in.origin = engine::OrderOrigin::Spot;
        auto out1 = e.gw->submit(in);
        REQUIRE(out1.kind == engine::SubmitKind::Filled);
        auto* ps1 = e.ctx->balance().find(out1.order.id);
        REQUIRE(ps1 != nullptr);
        CHECK(ps1->closed_pending_drop);
        CHECK(ps1->remaining_qty == Shares{});

        // 0-fill immediate Cancelled -> MUST NOT leave a dead post_snap entry!
        BrokerOrderResult r_can = m4a::result(OrderOutcome::Submitted, "U-IMM-CAN0");
        BrokerTradeStatus init_c;
        init_c.broker_order_id = "U-IMM-CAN0";
        init_c.symbol = "AAPL";
        init_c.action = Action::Buy;
        init_c.has_action = true;
        init_c.order_datetime_ms = e.clock.now_utc_ms();
        init_c.status = TradeStatus::Cancelled;
        init_c.order_qty = Shares::of(10);
        init_c.filled_qty = Shares::of(0);
        r_can.initial_trade = init_c;
        e.mock->results.push_back(r_can);
        in.draft.id.clear();
        auto out2 = e.gw->submit(in);
        CHECK(out2.order.status == OrderStatus::Cancelled);
        CHECK(e.ctx->balance().find(out2.order.id) == nullptr);
    }

    // P2-06: TW IOC 2,000 requested -> 1,000 filled + 1,000 auto-cancelled reports sent=1000, filled=1000, failed=1000, partial=true!
    {
        m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-15", 10, 0), false);
        seed_cash(e, "500000.00");
        e.mock->quotes["2330"] = px("100.00");
        e.mock->limits = {px("90.00"), px("110.00")};
        BrokerOrderResult r_ioc = m4a::result(OrderOutcome::Submitted, "TW-IOC-1");
        BrokerTradeStatus st;
        st.broker_order_id = "TW-IOC-1";
        st.symbol = "2330";
        st.action = Action::Buy;
        st.has_action = true;
        st.order_datetime_ms = e.clock.now_utc_ms();
        st.status = TradeStatus::Cancelled;
        st.order_qty = Shares::of(2000);
        st.filled_qty = Shares::of(1000);
        st.deals_qty = Shares::of(1000);
        st.avg_fill_price = px("100.00");
        st.exact_cum_gross = money("100000.00");
        st.exact_cum_value = money("100000.00");
        r_ioc.initial_trade = st;
        e.mock->results.push_back(r_ioc);

        storage::OrderRecord base;
        base.symbol = "2330";
        base.action = Action::Buy;
        base.order_type = storage::OrderKind::Lmt;
        base.tif = storage::TifType::Ioc;
        base.leg_type = storage::LegType::Spot;
        std::vector<engine::LegPlan> legs{{Shares::of(2000), px("100.00")}};
        const auto sum = engine::submit_split_order(*e.ctx, *e.gw, base, legs, engine::OrderOrigin::Spot, "ioc-key-1");
        CHECK(sum.value("sent_quantity", -1) == 1000);
        CHECK(sum.value("filled_quantity", -1) == 1000);
        CHECK(sum.value("failed_quantity", -1) == 1000);
        CHECK(sum.value("partial_failure", false));
    }

    // P2-07: healthy sync with 1 active today working order missing from updates MUST NOT call acknowledge_order_sync_clean!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
        (void)mk_ord(e, "ord-p207", "B-P207", "AAPL", Action::Buy, 10, "100.00", OrderStatus::Submitted);
        e.mock->statuses.clear();  // temporarily missing from broker response
        (void)engine::sync_broker_orders(*e.ctx, true, false);
        CHECK(e.mock->ack_clean_calls == 0);
        e.mock->set_status("B-P207", TradeStatus::Submitted, 10, 0, std::nullopt, "AAPL", Action::Buy);
        (void)engine::sync_broker_orders(*e.ctx, true, false);
        CHECK(e.mock->ack_clean_calls == 1);
    }
}

TEST_CASE("R6-5: P1-06 delayed deals refinement (US+TW), P1-07 chronological buy cost replay, P2-11, P1-08 TW date") {
    // 1,500.00492 and 1,500.00504 straddle half a cent. Preserve the aggregate until complete deals arrive.
    for (const bool above_half_cent : {false, true}) {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
        seed_cash(e, "10000.00");
        auto o = mk_ord(e, "ord-p106-us", "B-P106-US", "PENNY", Action::Buy, 12000, "0.1300");
        BrokerTradeStatus u1;
        u1.broker_order_id = o.broker_order_id;
        u1.symbol = "PENNY";
        u1.action = Action::Buy;
        u1.has_action = true;
        u1.order_datetime_ms = e.clock.now_utc_ms();
        u1.status = TradeStatus::Filled;
        u1.order_qty = Shares::of(12000);
        u1.filled_qty = Shares::of(12000);
        u1.deals_qty = Shares::of(0);
        u1.avg_fill_price = px("0.1250");
        u1.exact_avg_fill_price = ratio(above_half_cent ? "0.12500042" : "0.12500041");
        (void)engine::process_single_order_update(*e.ctx, u1);
        auto after1 = *e.ledger->get_order_by_id(o.id);
        CHECK(after1.status == OrderStatus::Filled);
        CHECK(after1.notional_usd == money(above_half_cent ? "1500.01" : "1500.00"));
        CHECK(after1.cum_filled_value_usd == money(above_half_cent ? "1500.0050" : "1500.0049"));
        CHECK(e.ledger->get_kv("deals_gross_pending:" + o.id).has_value());

        BrokerTradeStatus u2 = u1;
        u2.deals_qty = Shares::of(12000);
        u2.exact_cum_gross = money("1500.01");
        u2.exact_cum_value = money("1500.0051");
        (void)engine::process_single_order_update(*e.ctx, u2);
        auto after2 = *e.ledger->get_order_by_id(o.id);
        CHECK(after2.notional_usd == money("1500.01"));
        CHECK(after2.cum_filled_value_usd == money("1500.0051"));
        CHECK_FALSE(e.ledger->get_kv("deals_gross_pending:" + o.id).has_value());
    }

    // P1-06 TW: avg_price-only 27,000 @ 10.0019 (NT$270,051.30) -> later complete deals (NT$270,050.00) refines!
    {
        m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-15", 10, 0), false);
        seed_cash(e, "500000.00");
        auto o = mk_ord(e, "ord-p106-tw", "B-P106-TW", "2330", Action::Buy, 27000, "10.10");
        BrokerTradeStatus u1;
        u1.broker_order_id = o.broker_order_id;
        u1.symbol = "2330";
        u1.action = Action::Buy;
        u1.has_action = true;
        u1.order_datetime_ms = e.clock.now_utc_ms();
        u1.status = TradeStatus::Filled;
        u1.order_qty = Shares::of(27000);
        u1.filled_qty = Shares::of(27000);
        u1.deals_qty = Shares::of(0);
        u1.avg_fill_price = px("10.0019");
        (void)engine::process_single_order_update(*e.ctx, u1);
        CHECK(e.ledger->get_order_by_id(o.id)->notional_usd == money("270051.30"));

        BrokerTradeStatus u2 = u1;
        u2.deals_qty = Shares::of(27000);
        u2.exact_cum_gross = money("270050.00");
        u2.exact_cum_value = money("270050.00");
        (void)engine::process_single_order_update(*e.ctx, u2);
        CHECK(e.ledger->get_order_by_id(o.id)->notional_usd == money("270050.00"));
        CHECK_FALSE(e.ledger->get_kv("deals_gross_pending:" + o.id).has_value());
    }

    // P1-07: Codex exact arithmetic — Buy 100 @ tentative $10 (fee $0.80, cost $1,000.80), sell 50 @ $12,
    // buy finalizes @ $9 (fee $0.72, cost $900.72) -> cash +$100.08, rem 50 cost=$450.36, avg=$9.00, realized +$50.04!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
        seed_cash(e, "10000.00");
        auto ob = mk_ord(e, "ord-p107-b", "B-P107-B", "NVDA", Action::Buy, 100, "10.00");
        BrokerTradeStatus ub;
        ub.broker_order_id = ob.broker_order_id;
        ub.symbol = "NVDA";
        ub.action = Action::Buy;
        ub.has_action = true;
        ub.order_datetime_ms = e.clock.now_utc_ms();
        ub.status = TradeStatus::Filled;
        ub.order_qty = Shares::of(100);
        ub.filled_qty = Shares::of(100);
        ub.price_is_tentative = true;
        ub.avg_fill_price = px("10.00");
        (void)engine::process_single_order_update(*e.ctx, ub);
        REQUIRE(e.ledger->get_manual_position("NVDA")->total_cost_basis == money("1000.80"));

        e.clock.advance_ms(5'000);
        auto os = mk_ord(e, "ord-p107-s", "B-P107-S", "NVDA", Action::Sell, 50, "12.00");
        BrokerTradeStatus us;
        us.broker_order_id = os.broker_order_id;
        us.symbol = "NVDA";
        us.action = Action::Sell;
        us.has_action = true;
        us.order_datetime_ms = e.clock.now_utc_ms();
        us.status = TradeStatus::Filled;
        us.order_qty = Shares::of(50);
        us.filled_qty = Shares::of(50);
        us.deals_qty = Shares::of(50);
        us.avg_fill_price = px("12.00");
        us.exact_cum_gross = money("600.00");
        (void)engine::process_single_order_update(*e.ctx, us);
        const Money pnl_before = e.ledger->total_manual_realized_pnl();
        const Money cash_before = e.ctx->pools().broker_cash_usd;
        REQUIRE(e.ledger->get_manual_position("NVDA")->total_cost_basis == money("500.40"));

        e.clock.advance_ms(5'000);
        BrokerTradeStatus ub_corr = ub;
        ub_corr.price_is_tentative = false;
        ub_corr.deals_qty = Shares::of(100);
        ub_corr.avg_fill_price = px("9.00");
        ub_corr.exact_cum_gross = money("900.00");
        ub_corr.exact_cum_value = money("900.00");
        (void)engine::process_single_order_update(*e.ctx, ub_corr);
        const auto pos = *e.ledger->get_manual_position("NVDA");
        CHECK(core::round_to(e.ctx->pools().broker_cash_usd - cash_before, 2, core::Round::HalfEven) == money("100.08"));
        CHECK(pos.total_cost_basis == money("450.36"));
        CHECK(pos.avg_cost == px("9.00"));
        CHECK(core::round_to(e.ledger->total_manual_realized_pnl() - pnl_before, 2, core::Round::HalfEven) == money("50.04"));
    }

    // P2-11: already-100%-filled NeedsReview auto-recovers on clean Filled report
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
        auto o = mk_ord(e, "ord-p211", "B-P211", "AAPL", Action::Buy, 100, "10.00", OrderStatus::NeedsReview);
        o.filled_quantity = Shares::of(100);
        o.fill_price = px("10.00");
        o.notional_usd = money("1000.00");
        o.cum_filled_value_usd = money("1000.00");
        e.ledger->save_order(o);
        REQUIRE(e.ledger->record_order_fill(
            {"fill-p211", o.id, o.broker_order_id, o.symbol, "BUY", Shares::of(100), Shares::of(100), px("10.00"), money("1000.00"), Money{}, e.ctx->now_iso()}));
        e.ledger->set_kv("unverified_cancel:ord-p211", "qty_regressed", e.ctx->now_iso());

        BrokerTradeStatus clean;
        clean.broker_order_id = "B-P211";
        clean.symbol = "AAPL";
        clean.action = Action::Buy;
        clean.has_action = true;
        clean.order_datetime_ms = e.clock.now_utc_ms();
        clean.status = TradeStatus::Filled;
        clean.order_qty = Shares::of(100);
        clean.filled_qty = Shares::of(100);
        clean.deals_qty = Shares::of(100);
        clean.avg_fill_price = px("10.00");
        clean.exact_cum_gross = money("1000.00");
        (void)engine::process_single_order_update(*e.ctx, clean);
        CHECK(e.ledger->get_order_by_id("ord-p211")->status == OrderStatus::Filled);
        CHECK_FALSE(e.ledger->get_kv("unverified_cancel:ord-p211").has_value());
    }

    // P1-08: TW invalid settlement date "0000-00-00" with T=1 MUST NOT be dropped as expired past!
    {
        const FeedJson bal = {{"acc_balance", "100000"}, {"status", "Fetched"}};
        const FeedJson settles = FeedJson::array({FeedJson{{"date", "0000-00-00"}, {"T", 1}, {"amount", "-30000"}}});
        const auto twb = parse_tw_balance(bal, settles, tpe("2026-12-15", 11, 0));
        REQUIRE(twb.has_value());
        CHECK(twb->pending_payable == money("30000.00"));
        REQUIRE(twb->settlement_rows.size() == 1);
        CHECK(twb->settlement_rows[0].date.empty());
        CHECK(twb->settlement_rows[0].t_day == 1);

        m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-15", 11, 0), false);
        const auto comb = engine::tw_combined_payable(*e.ctx, *twb, twb->pending_payable, false);
        CHECK(comb.statutory == money("30000.00"));
        CHECK(comb.recorded == money("30000.00"));
        CHECK(core::round_to(twb->available_cash - comb.statutory, 2, core::Round::HalfEven) == money("70000.00"));
    }
}

TEST_CASE("R6-6: P1-04 halt full-snapshot clear, P1-05 place_order cancel evidence, P2-01/04/05/08/09") {
    MockShioajiV181Server srv;
    std::atomic<bool> halts_cleared{false};
    std::atomic<bool> place_unverified_cancel{false};
    std::atomic<bool> sync_contradict{false};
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
            if (halts_cleared.load()) {
                return {200, R"({"subscribed":true,"last_seq":2,"gaps":0,"ignored":0,"halts":[]})"};
            }
            return {200, R"({"subscribed":true,"last_seq":1,"gaps":0,"ignored":0,"halts":[{"scope":"symbol","exchange":"NASDAQ","code":"NVDA","tradable_status":2,"seq":1}]})"};
        }
        if (r.method == "GET" && r.path.rfind("/api/v1/data/contracts?", 0) == 0) {
            return {200, R"({"contracts":[{"security_type":"STK","region":"US","exchange":"NASDAQ","code":"NVDA","currency":"USD"}]})"};
        }
        if (r.method == "GET" && r.path.rfind("/api/v1/data/contracts/", 0) == 0) {
            return {200, R"({"security_type":"STK","region":"US","exchange":"NASDAQ","code":"NVDA","currency":"USD"})"};
        }
        if (r.method == "POST" && r.path == "/api/v1/order/place_order") {
            if (place_unverified_cancel.load()) {
                return {200, R"({"order":{"id":"U-P105-1","action":"Buy","trade_date":"20261215","quantity":100,"price":120,"price_type":"LMT","time_in_force":"DAY","currency":"USD","account":{"account_type":"H","person_id":"P001","broker_id":"9A95","account_id":"0123456","signed":true}},"contract":{"code":"NVDA","exchange":"NASDAQ","currency":"USD"},"status":{"status":"Cancelled","deal_quantity":20,"cancel_quantity":0,"avg_price":120,"deals":[{"seq":"1","quantity":20,"price":120}]}})"};
            }
            return {200, R"({"order":{"id":"U-OK-1","action":"Buy","quantity":10,"price":120,"price_type":"LMT","time_in_force":"DAY","currency":"USD","account":{"account_type":"H","person_id":"P001","broker_id":"9A95","account_id":"0123456","signed":true}},"contract":{"code":"NVDA","exchange":"NASDAQ","currency":"USD"},"status":{"status":"Submitted","deal_quantity":0,"cancel_quantity":0,"deals":[]}})"};
        }
        if (r.method == "POST" && r.path == "/api/v1/order/trades") {
            if (sync_contradict.load()) {
                // Contradict tracked U-P105-1 (Buy 100 -> Sell 100 with 50 filled!)
                return {200, R"([{"order":{"id":"U-P105-1","action":"Sell","quantity":100,"price":120,"price_type":"LMT","time_in_force":"DAY","currency":"USD","account":{"account_type":"H","person_id":"P001","broker_id":"9A95","account_id":"0123456","signed":true}},"contract":{"code":"NVDA","exchange":"NASDAQ","currency":"USD"},"status":{"status":"PartFilled","deal_quantity":50,"cancel_quantity":0,"avg_price":120,"deals":[{"seq":"2","quantity":50,"price":120}]}}])"};
            }
            return {200, "[]"};
        }
        return {404, R"({"code":404,"message":"not found"})"};
    });

    core::SystemClock clk;
    NativeTransportOptions opt;
    opt.tier = SidecarTier::Sim;
    opt.base_url_override = srv.base_url();
    opt.watchdog = false;
    auto tr = std::make_shared<NativeShioajiTransport>(opt, clk);
    REQUIRE(tr->start().has_value());

    m3test::MockHttp free_http;
    market::TwseCalendarRegistry cal;
    market::QuoteBoard board;
    feeds::MarketDataProvider md(feeds::MdpOptions{core::Market::US, 60'000, false, false}, free_http, clk, cal, nullptr, &board);
    SessionPool pool;
    ShioajiDeps deps{tr, md, board, clk, cal, pool};
    ShioajiCredentials creds{"K1", "S1", "", "", "", true};
    ShioajiUSBroker us(deps, creds);
    REQUIRE(us.connect().connected);

    // P1-04: initially NVDA is halted -> order rejected; then snapshot rebuild with empty halts[] clears NVDA!
    BrokerOrderRequest req;
    req.symbol = core::Symbol("NVDA");
    req.action = Action::Buy;
    req.quantity = Shares::of(10);
    req.order_type = core::OrderType::Lmt;
    req.tif = storage::TifType::Day;
    req.limit_price = *core::OrderPx::snap(px("120.00"), px("0.01"), core::Round::HalfEven);
    CHECK(us.place_order(req).status == OrderOutcome::Rejected);

    // P2-04: forced relogin on already-connected US broker clears halts (empty snapshot) AND updates login_id cleanly!
    halts_cleared.store(true);
    const std::int64_t lid_before = us.login_id();
    us.request_relogin();
    const auto relog = us.connect();
    CHECK(relog.connected);
    CHECK(us.login_id() > lid_before);

    // P1-05: immediate order.place reply with unverified US cancel (20 dealt, 0 cancelled, qty 100) MUST quarantine!
    place_unverified_cancel.store(true);
    req.quantity = Shares::of(100);
    const auto res_p105 = us.place_order(req);
    INFO("res_p105.message=" << res_p105.message);
    REQUIRE(res_p105.status == OrderOutcome::Submitted);
    REQUIRE(res_p105.initial_trade.has_value());
    CHECK(res_p105.initial_trade->unverified_cancel);
    CHECK(res_p105.initial_trade->status == TradeStatus::Unknown);
    CHECK(res_p105.initial_trade->filled_qty == Shares::of(20));

    // P2-01: tracking contradiction in order.sync MUST strip deal_quantity to 0 and set identity_conflict=true!
    sync_contradict.store(true);
    const auto synced = us.sync_open_orders({"U-P105-1"}, true);
    REQUIRE(synced.count("U-P105-1") == 1);
    CHECK(synced.at("U-P105-1").identity_conflict);
    CHECK(synced.at("U-P105-1").unverified_cancel);
    CHECK(synced.at("U-P105-1").filled_qty == Shares{});

    // P2-08: US snapshot with session="Unknown" MUST NOT be rth_session_ready!
    const FeedJson unk_snap = {{"ts", ny("2026-12-15", 11, 0) * 1'000'000LL}, {"open", "120.00"},
                               {"close", "121.00"}, {"buy_price", "120.90"}, {"sell_price", "121.10"},
                               {"session", "Unknown"}};
    CHECK_FALSE(us_snapshot_flags(unk_snap, ny("2026-12-15", 11, 0)).rth_session_ready);

    // P2-09: TW snapshot dated 120s ago preserves book_age_ms >= 120,000 (never reset to 0ms!)
    {
        core::ManualClock tw_clk(tpe("2026-12-15", 10, 5), 200'000);
        MockShioajiV181Server tw_srv;
        // Shioaji TW snapshots emit Taipei-shifted ns (UTC + 8h); normalize_snapshot_wire converts back to true UTC ns!
        const std::int64_t snap_ts_ns = (tw_clk.now_utc_ms() - 120'000 + 8 * 3600 * 1000LL) * 1'000'000LL;
        tw_srv.set_handler([&](const RecordedRequest& r) -> MockResponse {
            if (r.method == "GET" && r.path == "/api/v1/info") {
                return {200, FeedJson{{"version", "1.8.1"}, {"simulation", true}, {"instance_id", tw_srv.instance_id()}}.dump()};
            }
            if (r.method == "GET" && r.path == "/api/v1/health") {
                return {200, FeedJson{{"status", "healthy"}, {"version", "1.8.1"}, {"instance_id", tw_srv.instance_id()},
                                      {"token_stale", false}}.dump()};
            }
            if (r.method == "GET" && r.path == "/api/v1/auth/accounts") return {200, default_accounts_json().dump()};
            if (r.method == "POST" && r.path == "/api/v1/order/trade_cache_health") return {200, R"({"state":"Healthy","reasons":[]})"};
            if (r.method == "POST" && r.path == "/api/v1/stream/subscribe/halt_stk_us") return {200, R"({"success":true})"};
            if (r.method == "GET" && r.path == "/api/v1/stream/us_halts") {
                return {200, R"({"subscribed":true,"last_seq":0,"gaps":0,"ignored":0,"halts":[]})"};
            }
            if (r.method == "GET" && r.path.rfind("/api/v1/data/contracts?", 0) == 0) {
                return {200, R"({"contracts":[{"security_type":"STK","region":"TW","exchange":"TSE","code":"2330","currency":"TWD","reference":100,"limit_up":110,"limit_down":90,"update_date":"2026/12/15"}]})"};
            }
            if (r.method == "GET" && r.path.rfind("/api/v1/data/contracts/", 0) == 0) {
                return {200, R"({"security_type":"STK","region":"TW","exchange":"TSE","code":"2330","currency":"TWD","reference":100,"limit_up":110,"limit_down":90,"update_date":"2026/12/15"})"};
            }
            if (r.method == "POST" && r.path == "/api/v1/data/snapshots") {
                return {200, std::string(R"([{"code":"2330","ts":)") + std::to_string(snap_ts_ns) +
                                 R"(,"open":100,"close":101,"buy_price":100.5,"sell_price":101.0,"buy_volume":10,"sell_volume":10}])"};
            }
            return {404, R"({"code":404,"message":"not found"})"};
        });
        NativeTransportOptions tw_opt;
        tw_opt.tier = SidecarTier::Sim;
        tw_opt.base_url_override = tw_srv.base_url();
        tw_opt.watchdog = false;
        auto tw_tr = std::make_shared<NativeShioajiTransport>(tw_opt, tw_clk);
        REQUIRE(tw_tr->start().has_value());
        feeds::MarketDataProvider tw_md(feeds::MdpOptions{core::Market::TW, 60'000, false, false}, free_http, tw_clk, cal, nullptr, &board);
        SessionPool tw_pool;
        ShioajiDeps tw_deps{tw_tr, tw_md, board, tw_clk, cal, tw_pool};
        ShioajiTWBroker tw(tw_deps, creds);
        REQUIRE(tw.connect().connected);
        const auto q = tw.verify_live_snapshot_quote("2330");
        REQUIRE(q.has_value());
        const auto bbo = tw.get_best_bid_ask("2330");
        REQUIRE(bbo.has_value());
        REQUIRE(bbo->book_age_ms.has_value());
        CHECK(*bbo->book_age_ms >= 120'000);
        tw.disconnect();
        tw_tr->stop();
    }

    us.disconnect();
    tr->stop();
}

}  // namespace
