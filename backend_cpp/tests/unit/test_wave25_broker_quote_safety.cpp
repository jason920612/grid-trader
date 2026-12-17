// Wave R25, Track 3A. Scripted RPCs, real adapters and temporary account ledgers.
#include "native_broker_fixture.hpp"
#include "m4c_api_support.hpp"
#include "api/manual_bot_order.hpp"
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"
#include "engine/resting_sync.hpp"
#include "notify/telegram_notifier.hpp"

namespace wave25_broker {
using namespace gt;
using broker::FeedJson;
using core::Action;
using core::BrokerType;
using core::Shares;
using engine::Json;
using m4a::money;
using m4a::px;
using native_broker_fixture::Fixture;
using native_broker_fixture::opened;

FeedJson execution(bool tw, const char* price, const std::string& state = "PartFilled") {
    const int filled = state == "Filled" ? 10 : 4;
    auto raw = native_broker_fixture::trade(tw, "R25", state, filled, state == "Cancelled" ? 6 : 0);
    raw["order"]["quantity"] = raw["status"]["order_quantity"] = 10;
    raw["status"]["avg_price"] = raw["status"]["deals"][0]["price"] = price;
    return broker::native::normalize_trade_wire(raw, {}, !tw);
}

struct CancelRig {
    Fixture f;
    FeedJson rows = FeedJson::array();
    int sends = 0;
    FeedJson request;
    std::unique_ptr<broker::ShioajiBrokerBase> adapter;
    broker::IBroker::CancelTargetHint hint;

    explicit CancelRig(bool tw) : hint{tw ? "2330" : "AAPL", "Buy", tw ? 10000 : 10, "2026-12-15", {}} {
        f.tr->handler = [this, tw](const std::string& method, const FeedJson& params) -> broker::RpcResult {
            if (method == "session.open") return opened();
            if (method == "order.cancel") {
                ++sends;
                request = params;
                auto reply = execution(tw, "99", "Cancelled");
                rows = FeedJson::array({reply});
                reply["cancel_dispatched"] = true;
                reply["cancel_verified"] = true;
                return reply;
            }
            return FeedJson{{"trades", rows}};
        };
        adapter = f.make(tw);
        REQUIRE(adapter->connect().connected);
    }
};

TEST_SUITE("wave25.broker_quote_safety") {
TEST_CASE("R23-P1-01 force cancels the identified open remainder despite a cold or changed price") {
    for (bool tw : {false, true}) for (bool conflict : {false, true}) for (bool force : {false, true}) {
        CAPTURE(tw);
        CAPTURE(conflict);
        CAPTURE(force);
        CancelRig h(tw);
        broker::IBroker& b = *h.adapter;
        if (conflict) {
            h.rows = FeedJson::array({execution(tw, "100")});
            REQUIRE(b.sync_open_orders({"R25"}, true).at("R25").raw_avg_fill_price == m4a::ratio("100"));
        }
        h.rows = FeedJson::array({execution(tw, "99")});
        auto out = force ? b.cancel_order_checked("R25", h.hint, true) : b.cancel_order_checked("R25", h.hint);
        CHECK(out.price_conflict == conflict);
        CHECK(out.observed_deal_qty == Shares::of(tw ? 4000 : 4));
        if (!force) {
            CHECK_FALSE(out.sent_or_unknown());
            CHECK(h.sends == 0);
            REQUIRE(out.observed_trade);
            CHECK_FALSE(out.observed_trade->price_corroborated);
            out = h.adapter->cancel_order_checked("R25", h.hint);
            CHECK(out.ok);
        }
        REQUIRE(h.sends == 1);
        CHECK(out.dispatch == broker::CancelDispatchState::Dispatched);
        CHECK(h.request.at("order_id") == "R25");
        CHECK(h.request.at("symbol") == h.hint.symbol);
        CHECK(h.request.at("quantity") == h.hint.quantity);
        CHECK(h.request.at("order_date") == h.hint.order_date);
        if (force && conflict) CHECK(out.price_conflict);
    }
}

TEST_CASE("R23-P1-01 force cannot waive identity, terminal or conflicting cancellation evidence") {
    for (const std::string mode : {"identity_conflict", "hint", "unverified_cancel", "cancel_evidence_conflict",
                                   "Cancelled", "Rejected", "Filled", "fully_accounted", "duplicate"}) {
        CAPTURE(mode);
        CancelRig h(false);
        h.rows = FeedJson::array({execution(false, "100")});
        REQUIRE(h.adapter->sync_open_orders({"R25"}, true).contains("R25"));
        const bool terminal = mode == "Cancelled" || mode == "Filled" || mode == "Rejected";
        auto row = execution(false, "99", terminal ? mode : "PartFilled");
        if (mode == "hint") h.hint.action = "Sell";
        else if (mode == "fully_accounted") row["trade"]["status"]["cancel_quantity"] = 6;
        else if (!terminal && mode != "duplicate") row[mode] = true;
        h.rows = FeedJson::array({row});
        if (mode == "duplicate") h.rows.push_back(row);
        const auto out = h.adapter->cancel_order_checked("R25", h.hint, true);
        CHECK_FALSE(out.sent_or_unknown());
        CHECK(h.sends == 0);
    }
}

TEST_CASE("R23-P1-01 paper cancellation remains immediate with either flag") {
    m4a::Env e(BrokerType::Paper, m4a::ny("2026-12-15", 10), true);
    auto& paper = static_cast<broker::PaperBroker&>(*e.broker);
    for (bool force : {false, true}) {
        const std::string id = force ? "PPR-FORCE" : "PPR-NORMAL";
        paper.restore_resting_order(id, native_broker_fixture::request(false));
        REQUIRE(paper.resting_count() == 1);
        const auto out = force ? paper.cancel_order_checked(id, {}, true) : paper.cancel_order_checked(id, {});
        CHECK(out.ok);
        CHECK(out.dispatch == broker::CancelDispatchState::Dispatched);
        CHECK(paper.resting_count() == 0);
    }
}

TEST_CASE("R23-P1-02 nonzero TW rows require a civil date or valid settlement offset") {
    const auto parse = [](const FeedJson& row) {
        return broker::parse_tw_balance(FeedJson{{"acc_balance", "200000"}}, FeedJson::array({row}),
                                        m4a::tpe("2026-12-15", 9)).value();
    };
    for (const auto& bad : FeedJson::array({FeedJson{{"amount", -100}}, FeedJson{{"amount", 100}, {"date", ""}},
                                             FeedJson{{"amount", 100}, {"date", "   "}, {"T", -1}},
                                             FeedJson{{"amount", -100}, {"date", "2026/02/30"}, {"T", 6}},
                                             FeedJson{{"amount", -100}, {"date", nullptr}, {"T", "2.5"}}})) {
        CAPTURE(bad);
        const auto b = parse(bad);
        CHECK_FALSE(b.settlement_verified);
        CHECK(b.settlement_payload_malformed);
        CHECK(b.settlement_error.find("日期") != std::string::npos);
        CHECK(b.total_cash == money("200000"));
        CHECK(b.available_cash == money("200000"));
        CHECK(b.has_unkeyed_tw_settlement());
    }
    for (int t = 0; t <= 5; ++t) {
        const auto b = parse({{"amount", -100}, {"date", "0000-00-00"}, {"T", t}});
        CHECK(b.settlement_verified);
        CHECK_FALSE(b.has_unkeyed_tw_settlement());
        CHECK(b.pending_payable == money("100"));
    }
    CHECK(parse({{"amount", 100}, {"date", "2026/12/17"}, {"T", 9}}).settlement_verified);
    CHECK(parse({{"amount", 0}}).settlement_verified);
}

TEST_CASE("R23-P1-02 an undated broker amount cannot be added to the same dated local fill") {
    for (const auto action : {Action::Buy, Action::Sell}) {
        m4a::Env e(BrokerType::ShioajiTwLive, m4a::tpe("2026-12-15", 11), false);
        e.settings.auto_sync_broker_cash = true;
        e.mock->live_balance_check = true;
        e.set_cash(money("130000"));
        auto order = m4a::draft("0050", action, 1000, "100");
        order.id = "ord-R25";
        order.broker_type = e.settings.broker_type;
        order.broker_order_id = "broker-R25";
        order.filled_quantity = order.quantity;
        order.status = core::OrderStatus::Filled;
        order.submitted_et_date = order.effective_et_date = "2026-12-15";
        order.created_at = "2026-12-15T01:30:00Z";
        order.updated_at = order.created_at;
        order.fee_usd = money("142");
        order.notional_usd = money("100000");
        e.ledger->save_order(order);
        storage::OrderFill fill;
        fill.id = "fill-R25";
        fill.order_id = order.id;
        fill.broker_order_id = order.broker_order_id;
        fill.symbol = order.symbol;
        fill.action = std::string(core::to_string(action));
        fill.delta_qty = fill.cum_filled_qty = Shares::of(1000);
        fill.fill_price = px("100");
        fill.fee_usd = order.fee_usd;
        fill.notional_usd = order.notional_usd;
        fill.created_at = order.created_at;
        e.ledger->record_order_fill(fill);
        const auto amount = action == Action::Buy ? -100142 : 99858;
        const auto local = engine::tw_combined_payable(*e.ctx, {}, {});
        REQUIRE(local.net_for_reconcile == core::Money::from_units(amount));
        auto b = broker::parse_tw_balance(FeedJson{{"acc_balance", 200000}},
            FeedJson::array({{{"date", "2026-12-16"}, {"amount", -500}}, {{"amount", amount}}}), e.ctx->now_ms()).value();
        REQUIRE_FALSE(b.settlement_verified);
        for (bool falsely_verified : {false, true}) {
            CAPTURE(falsely_verified);
            if (falsely_verified) {
                b.settlement_verified = true;
                b.settlement_error.clear();
                b.settlement_payload_malformed = false;
            }
            e.mock->balance = b;
            CHECK_THROWS_AS(engine::tw_combined_payable(*e.ctx, b, b.pending_payable), engine::EngineError);
            const auto report = engine::build_cash_report(*e.ctx, e.settings, 0, 0);
            CHECK(report.status == "unverified");
            CHECK_FALSE(e.ctx->balance().verified);
            CHECK_THROWS_AS(engine::apply_verified_balance_sync(*e.ctx, b, std::nullopt, true, true, true), engine::EngineError);
            CHECK(engine::compute_safe_withdrawable(*e.ctx, true).at("safe_withdrawable_usd") == 0);
            CHECK(e.ctx->pools().broker_cash_usd == money("130000"));
        }
        b.settlement_rows.back().t_day = 2;
        const auto net = engine::tw_combined_payable(*e.ctx, b, b.pending_payable);
        CHECK(net.has_reconcile_net);
        CHECK(net.net_for_reconcile == core::Money::from_units(amount - 500));
    }
}
struct QuoteTransport final : broker::IShioajiTransport {
    broker::SidecarRpc::EventHandler push;
    FeedJson snap;
    FeedJson contract;
    int polls = 0;
    tl::expected<FeedJson, std::string> start() override { return FeedJson::object(); }
    void stop() override {}
    broker::RpcResult call(const std::string& method, FeedJson, int) override {
        if (method == "session.open") return opened();
        if (method == "contract.get") return FeedJson{{"contract", contract}};
        if (method == "quote.snapshots") {
            ++polls;
            return FeedJson{{"snapshots", FeedJson::array({snap})}};
        }
        return FeedJson{{"trades", FeedJson::array()}};
    }
    void add_event_handler(const std::string&, broker::SidecarRpc::EventHandler h) override { push = std::move(h); }
    void add_restart_handler(const std::string&, std::function<void(int)>) override {}
    void remove_handlers(const std::string&) override { push = {}; }
    bool ready() const override { return true; }
    int generation() const override { return 1; }
    broker::SidecarTier tier() const noexcept override { return broker::SidecarTier::Sim; }
    broker::ShioajiTransportKind kind() const noexcept override { return broker::ShioajiTransportKind::Python; }
    std::string last_error() const override { return {}; }
};

struct Quotes {
    Fixture f;
    std::shared_ptr<QuoteTransport> tr = std::make_shared<QuoteTransport>();
    std::shared_ptr<broker::IBroker> adapter;
    std::string sym;
    bool tw;
    std::int64_t first_ts;
    explicit Quotes(std::string symbol) : sym(std::move(symbol)), tw(sym != "AAPL") {
        if (tw) f.clock.set_utc_ms(m4a::tpe("2026-12-15", 10));
        first_ts = f.clock.now_utc_ms();
        auto deps = f.deps();
        deps.sidecar = tr;
        const bool band = sym == "2330";
        tr->contract = {{"code", sym}, {"exchange", "TSE"}, {"reference", "100"}, {"update_date", "2026-12-15"},
                        {"limit_down", band ? "90" : "0"}, {"limit_up", band ? "110" : "0"}};
        if (tw) adapter = std::make_shared<broker::ShioajiTWBroker>(deps, f.simulated);
        else adapter = std::make_shared<broker::ShioajiUSBroker>(deps, f.simulated);
        REQUIRE(adapter->connect().connected);
        set_snapshot("100", first_ts);
        const auto first = adapter->get_quote(sym);
        REQUIRE(first.rth_session_ready);
        REQUIRE(first.price == px("100"));
        REQUIRE(first.ts_utc_ms == first_ts);
        f.clock.advance_ms(16'000);  // expire the poll cache while retaining the healthy print
    }
    void set_snapshot(const char* price, std::int64_t ts) {
        tr->snap = {{"code", sym}, {"ts", tw ? ts * 1'000'000 : ts}, {"open", "100"}, {"reference", "100"},
                    {"close", price}, {"session", "Regular"}, {"tradable_status", 1}, {"volume", 20}};
    }
    void tick(const char* price, std::int64_t ts) {
        tr->push("evt.tick", FeedJson{{"code", sym}, {"region", tw ? "TW" : "US"}, {"simtrade", false},
                    {"tick", {{"open", "100"}, {"close", price}, {"volume", 20}, {"session", "Regular"},
                              {"datetime", core::format_iso_utc(ts)}}}});
    }
    void book(const char* bid, const char* ask, std::int64_t ts) {
        tr->push("evt.bidask", FeedJson{{"code", sym}, {"region", tw ? "TW" : "US"}, {"simtrade", false},
                    {"bidask", {{"session", "Regular"}, {"datetime", core::format_iso_utc(ts)},
                                {"bid_price", FeedJson::array({bid})}, {"ask_price", FeedJson::array({ask})},
                                {"bid_volume", FeedJson::array({20})}, {"ask_volume", FeedJson::array({20})}}}});
    }
    void unchanged() {
        const auto prior = adapter->get_cached_quote_with_age(sym).first;
        REQUIRE(prior);
        CHECK(prior->ts_utc_ms == first_ts);
        CHECK(prior->price == px("100"));
        CHECK(prior->rth_session_ready);
        CHECK(f.md.cached_raw_quote_no_override(sym).price == px("100"));
    }
};

TEST_CASE("R23-P1-05/07 duplicate snapshots, independent verification and ticks cannot confirm one another at the same timestamp") {
    for (const std::string sym : {"AAPL", "00646", "00679B"}) {
        CAPTURE(sym);
        Quotes h(sym);
        const auto ts = h.f.clock.now_utc_ms();
        h.set_snapshot("120", ts);
        h.tr->snap["buy_price"] = "119.99";
        h.tr->snap["sell_price"] = "120.01";
        h.adapter->prefetch_quotes({sym});
        REQUIRE(h.tr->polls == 2);
        h.unchanged();
        h.f.clock.advance_ms(1000);
        CHECK_FALSE(h.adapter->verify_live_snapshot_quote(sym));
        CHECK_FALSE(h.adapter->snapshot_book_hint(sym));
        CHECK_FALSE(h.adapter->get_best_bid_ask(sym));
        CHECK_FALSE(h.adapter->get_quote(sym).rth_session_ready);
        h.tick("120", ts);
        h.tick("121", ts);
        h.unchanged();
        h.tick("121", ts + 1000);
        const auto next = h.adapter->get_cached_quote_with_age(sym).first;
        REQUIRE(next);
        CHECK(next->price == px("121"));
        CHECK(next->ts_utc_ms == ts + 1000);
        CHECK(next->origin == feeds::QuoteOrigin::StreamTick);
    }
}

TEST_CASE("R23-P1-05 repeated polling cannot renew the window or count an untimed candidate") {
    std::map<std::string, broker::SpikeCandidate> pending;
    const auto pass = [&](std::int64_t now, std::int64_t ts) {
        return broker::spike_price_passes(pending, "X", px("88"), px("100"), now, ts);
    };
    CHECK_FALSE(pass(0, 0));
    CHECK(pending.empty());
    CHECK_FALSE(pass(1, 100));
    CHECK_FALSE(pass(10'000, 0));
    CHECK_FALSE(pass(15'001, 100));
    CHECK(pending.at("X").mono_ms == 1);
    CHECK_FALSE(pass(15'002, 101));
    CHECK(pass(30'002, 102));
    CHECK(pending.empty());
}

TEST_CASE("R23-P1-05 a fresh independent BBO inside the two percent collar can corroborate a repeated snapshot") {
    for (const std::string sym : {"AAPL", "00646"}) {
        CAPTURE(sym);
        Quotes h(sym);
        const auto ts = h.f.clock.now_utc_ms();
        h.set_snapshot("90", ts);
        CHECK_FALSE(h.adapter->verify_live_snapshot_quote(sym));
        h.book("89.90", "90.10", ts - 61'000);
        CHECK_FALSE(h.adapter->verify_live_snapshot_quote(sym));
        h.book("91", "89", ts);
        CHECK_FALSE(h.adapter->verify_live_snapshot_quote(sym));
        h.book("50", "150", ts);
        CHECK_FALSE(h.adapter->verify_live_snapshot_quote(sym));
        h.book("93", "94", ts);
        CHECK_FALSE(h.adapter->verify_live_snapshot_quote(sym));
        h.unchanged();
        h.book("89.90", "90.10", ts);
        const auto confirmed = h.adapter->verify_live_snapshot_quote(sym);
        REQUIRE(confirmed);
        CHECK(confirmed->price == px("90"));
        CHECK(confirmed->rth_session_ready);
    }
}

TEST_CASE("R23-P1-06 a thin US RTH print still needs independent price evidence even for exits") {
    for (const std::int64_t age : {61'000, 900'000}) {
        CAPTURE(age);
        Quotes h("AAPL");
        // Advance clock past `age` so the thin print is strictly newer than Quotes' seeded `first_ts` (R26-S1-P1-07)
        // while keeping `now - ts == age` (61s / 900s stale thin RTH print) and stream liveness healthy via another symbol.
        h.f.clock.advance_ms(age + 1'000);
        const auto now_ms = h.f.clock.now_utc_ms();
        h.tr->push("evt.tick", FeedJson{{"code", "MSFT"}, {"region", "US"}, {"simtrade", false},
                    {"tick", {{"open", "200"}, {"close", "200"}, {"reference", "200"}, {"volume", 20}, {"session", "Regular"},
                              {"datetime", core::format_iso_utc(now_ms)}}}});
        const auto ts = now_ms - age;
        m4a::Env e(BrokerType::ShioajiSim, h.f.clock.now_utc_ms(), false);
        e.broker = h.adapter;
        e.rebuild();
        const auto session = e.ctx->session();
        REQUIRE(session.is_rth);
        h.set_snapshot("90", ts);
        for (int i = 0; i < 2; ++i) {
            const auto suspect = h.adapter->get_quote(h.sym);
            CHECK(suspect.is_stale);
            CHECK_FALSE(suspect.rth_session_ready);
            CHECK_FALSE(engine::us_exit_trigger_ok(*e.ctx, suspect, session));
            CHECK_FALSE(engine::quote_exit_tradable(*e.ctx, suspect, session));
            h.unchanged();
        }
        CHECK_FALSE(h.adapter->verify_live_snapshot_quote(h.sym));
        h.set_snapshot("99", ts + 1);
        const auto good = h.adapter->get_quote(h.sym);
        REQUIRE(good.rth_session_ready);
        REQUIRE(good.is_stale);
        CHECK(good.price == px("99"));
        CHECK(h.adapter->get_cached_quote_with_age(h.sym).first.value().price == good.price);
        CHECK(engine::us_exit_trigger_ok(*e.ctx, good, session));
        CHECK(engine::quote_exit_tradable(*e.ctx, good, session));
        CHECK(engine::us_thin_rth_tradable(*e.ctx, good, session));
        CHECK_FALSE(engine::us_rth_trigger_ok(*e.ctx, good, session));
    }
}

TEST_CASE("R23-P1-07 TW daily limits reject impossible snapshots before publication even with confirming depth") {
    for (const char* bad : {"120", "80"}) {
        CAPTURE(bad);
        Quotes h("2330");
        const auto ts = h.f.clock.now_utc_ms();
        h.book(bad, bad, ts);
        h.set_snapshot(bad, ts);
        CHECK_FALSE(h.adapter->verify_live_snapshot_quote(h.sym));
        const auto rejected = h.adapter->get_quote(h.sym);
        CHECK_FALSE(rejected.rth_session_ready);
        CHECK(rejected.price == px("100"));
        h.unchanged();
        h.f.clock.advance_ms(1000);
        h.set_snapshot(bad, ts + 1000);
        h.adapter->prefetch_quotes({h.sym});
        h.unchanged();
        h.tick(bad, ts + 1000);
        h.unchanged();
        for (const char* limit : {"90", "110"}) {
            h.set_snapshot(limit, ts + 1000);
            const auto edge = h.adapter->verify_live_snapshot_quote(h.sym);
            REQUIRE(edge);
            CHECK(edge->price == px(limit));
            CHECK(edge->rth_session_ready);
        }
    }
}
TEST_CASE("R23-P1-15 unknown legs prefer the last review event or the latest ledger row over any success") {
    m4a::Env e(BrokerType::Paper, m4a::ny("2026-12-15", 10), true);
    auto draft = m4a::draft("AAPL", Action::Buy, 10, "100");
    draft.id = "ord-R25";
    draft.broker_order_id = "R25";
    draft.broker_type = BrokerType::Paper;
    draft.created_at = e.ctx->now_iso();
    draft.updated_at = draft.created_at;
    draft.status = core::OrderStatus::Submitted;
    engine::LegRun run;
    run.unknown = true;
    run.kind = engine::SubmitKind::Unknown;
    run.event = "order_submitted";
    run.message = "入帳結果待確認";
    run.orders.push_back(draft);
    const Json stale = {{"order", engine::order_json(draft)}, {"_notified", true}};
    run.events.push_back(engine::make_event("order_submitted", stale));
    run.events.push_back(engine::make_event("order_filled", stale));
    draft.status = core::OrderStatus::NeedsReview;
    draft.note = "最新核對紀錄";
    e.ledger->save_order(draft);
    const auto fallback = api::raw_leg_event(*e.ctx, run);
    CHECK(fallback.at("event") == "order_unknown");
    CHECK(fallback.at("unknown") == true);
    CHECK(fallback.at("order").at("status") == "needs_review");
    CHECK(fallback.at("order").at("note") == draft.note);
    CHECK(fallback.at("message") == run.message);
    CHECK(api::manual_bot_notification_due(fallback));
    run.events.push_back(engine::make_event("order_unknown", {{"reason", "first"}}));
    run.events.push_back(engine::make_event("order_needs_review",
        {{"order", engine::order_json(draft)}, {"reason", "latest"}, {"_notified", true}}));
    run.events.push_back(engine::make_event("order_submitted", stale));
    const auto review = api::raw_leg_event(*e.ctx, run);
    CHECK(review.at("event") == "order_needs_review");
    CHECK(review.at("reason") == "latest");
    CHECK(review.at("unknown") == true);
    CHECK_FALSE(api::manual_bot_notification_due(review));
    run.events.push_back(engine::make_event("order_filled", {{"unknown", true}, {"reason", "unsettled"}}));
    const auto flagged = api::raw_leg_event(*e.ctx, run);
    CHECK(flagged.at("event") == "order_unknown");
    CHECK(flagged.at("reason") == "unsettled");
    run.events.clear();
    CHECK(api::raw_leg_event(*e.ctx, run).at("order").at("note") == draft.note);
}

TEST_CASE("R23-P1-15/P2-05 the last authoritative event for this order owns the notification decision") {
    m4a::Env e(BrokerType::Paper, m4a::ny("2026-12-15", 10), true);
    engine::LegRun run;
    run.kind = engine::SubmitKind::Submitted;
    run.orders.push_back(m4a::draft("AAPL", Action::Buy, 10, "100"));
    run.orders.back().id = "ord-R25";
    const Json order = {{"id", "ord-R25"}};
    run.events.push_back({"order_submitted", {{"order", order}}});
    const auto ack = api::raw_leg_event(*e.ctx, run);
    CHECK(ack.at("event") == "order_submitted");
    CHECK_FALSE(ack.contains("_notified"));
    CHECK(api::manual_bot_notification_due(ack));
    CHECK_FALSE(api::manual_bot_notification_due(ack, true));
    for (const std::string type : {"order_partial_filled", "order_filled", "order_cancelled", "order_rejected"}) {
        CAPTURE(type);
        run.events.push_back(engine::make_event(type, {{"order", order}, {"_notified", true}, {"reason", type}}));
        run.events.push_back(engine::make_event("order_filled", {{"order", {{"id", "unrelated"}}}}));
        run.events.push_back(engine::make_event("bot_paused", {{"order", order}}));
        const auto result = api::raw_leg_event(*e.ctx, run);
        CHECK(result.at("event") == type);
        CHECK(result.at("reason") == type);
        CHECK(result.at("order") == order);
        CHECK_FALSE(api::manual_bot_notification_due(result));
    }
}

void install_mock(m4capi::Rig& rig, const std::shared_ptr<m4a::MockBroker>& mock) {
    mock->clock = &rig.srv->context().clock;
    (void)rig.srv->manager().actor(BrokerType::Paper).post_sync([mock](engine::EngineContext& e, engine::OrderGateway&) {
        e.replace_broker(mock);
        return 0;
    });
}

TEST_CASE("R23-P1-15/P2-05 manual HTTP results send one notification across gateway, route and replay") {
    auto http = std::make_shared<m3test::MockHttp>();
    http->on("sendMessage", 200, R"({"ok":true})");
    notify::NotifierOptions opts;
    opts.dedupe_window = opts.min_send_interval = std::chrono::milliseconds(0);
    notify::TelegramNotifier notifier(http, [] { return notify::TelegramCredentials{"mock", "mock"}; }, opts);
    m4capi::Rig rig;
    const auto bot = rig.post("/api/bots", {{"symbol", "SMH"}, {"budget_usd", 5000}}, "paper", m4capi::idem("r25-create-stock"));
    REQUIRE_MESSAGE(bot.status == 200, bot.raw.body);
    const auto path = "/api/bots/" + bot.json.at("id").get<std::string>() + "/manual-order";
    const auto mock = std::make_shared<m4a::MockBroker>(BrokerType::Paper);
    mock->quotes["SMH"] = px("100");
    std::string expected = "order_submitted";
    int status = 200;
    SUBCASE("ordinary submission") {
        mock->results.push_back(m4a::result(broker::OrderOutcome::Submitted, "R25-ACK"));
    }
    SUBCASE("synchronous fill after submission") {
        auto result = m4a::filled_result("R25-FILL", "SMH", Action::Buy, Shares::of(1), px("100"), rig.srv->context().now_ms());
        result.status = broker::OrderOutcome::Submitted;
        mock->results.push_back(result);
        expected = "order_filled";
    }
    SUBCASE("rejection already notified by the gateway") {
        mock->results.push_back(m4a::result(broker::OrderOutcome::Rejected, "R25-REJ", "委託遭拒"));
        expected = "order_rejected";
        status = 400;
    }
    SUBCASE("ambiguous placement") {
        mock->results.push_back(m4a::result(broker::OrderOutcome::Unknown, "R25-UNKNOWN", "待核對"));
        expected = "order_unknown";
        status = 400;
    }
    install_mock(rig, mock);
    rig.srv->context().notifier = &notifier;
    const auto manual = [&] {
        return rig.post(path, {{"action", "BUY"}, {"quantity", 1}}, "paper", m4capi::idem("r25-manual-stock"));
    };
    const auto reply = manual();
    REQUIRE_MESSAGE(reply.status == status, reply.raw.body);
    if (status == 200) {
        CHECK(reply.json.at("event") == expected);
        CHECK(reply.json.at("account_id") == "paper");
        CHECK_FALSE(reply.json.at("account_label").get<std::string>().empty());
        CHECK(reply.json.at("_notified") == true);
        CHECK(reply.json.at("order").at("status") == (expected == "order_filled" ? "filled" : "submitted"));
    } else if (expected == "order_unknown") {
        CHECK(reply.header("x-order-outcome") == "unknown");
        CHECK(reply.detail().find("不明") != std::string::npos);
    }
    REQUIRE(notifier.wait_idle(std::chrono::seconds(3)));
    CHECK(http->count("sendMessage") == 1);
    const auto replay = manual();
    CHECK(replay.status == status);
    CHECK(mock->place_calls == 1);
    CHECK(notifier.stats().enqueued == 1);
    CHECK(notifier.stats().deduped == 0);
}

TEST_CASE("R23-P1-14 a manual ETF unknown outcome returns the entire basket on HTTP 400 and replay") {
    m4capi::Rig rig;
    const Json constituents = Json::array({{{"symbol", "AAPL"}, {"name_zh", "蘋果"}, {"target_weight_pct", 50}},
                                           {{"symbol", "MSFT"}, {"name_zh", "微軟"}, {"target_weight_pct", 50}}});
    const auto etf = rig.post("/api/custom-etfs", {{"ticker", "WAVEETF"}, {"name", "Wave ETF"}, {"constituents", constituents}},
                              "paper", m4capi::idem("r25-create-etf"));
    REQUIRE_MESSAGE(etf.status == 200, etf.raw.body);
    const auto bot = rig.post("/api/bots", {{"custom_etf_id", etf.json.at("id")}, {"budget_usd", 400000}},
                              "paper", m4capi::idem("r25-create-etf-bot"));
    REQUIRE_MESSAGE(bot.status == 200, bot.raw.body);
    const auto mock = std::make_shared<m4a::MockBroker>(BrokerType::Paper);
    mock->quotes["AAPL"] = px("100");
    mock->quotes["MSFT"] = px("200");
    mock->results.push_back(m4a::result(broker::OrderOutcome::Unknown, "R25-ETF", "待核對"));
    install_mock(rig, mock);
    const auto path = "/api/bots/" + bot.json.at("id").get<std::string>() + "/manual-order";
    for (int i = 0; i < 2; ++i) {
        const auto reply = rig.post(path, {{"action", "BUY"}, {"budget_usd", 5000}}, "paper", m4capi::idem("r25-manual-etf"));
        INFO(reply.raw.body);
        REQUIRE(reply.status == 400);
        CHECK(reply.header("x-order-outcome") == "unknown");
        REQUIRE(reply.json.value("etf_basket", false));
        CHECK(reply.json.at("unknown") == true);
        CHECK(reply.json.at("unknown_count") == 1);
        CHECK(reply.json.at("bot_id") == bot.json.at("id"));
        CHECK(reply.json.at("legs").at(0).at("status") == "needs_review");
        CHECK(reply.detail().find("不明") != std::string::npos);
        CHECK(mock->place_calls == 1);
    }
}
}  // TEST_SUITE
}  // namespace wave25_broker
