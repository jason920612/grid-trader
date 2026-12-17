// Wave R26, Track 3A — Sidecar, Broker Cancel, Quote Safety & Timestamp Integrity tests.
#include <doctest/doctest.h>
#include "native_broker_fixture.hpp"
#include "engine/bot_rules.hpp"
#include "engine/position_protections.hpp"

#include <chrono>
#include <future>

namespace wave26_broker {
using namespace gt;
using broker::FeedJson;
using broker::OrderLookupReason;
using broker::TradeStatus;
using core::BrokerType;
using core::Shares;
using m4a::px;
using native_broker_fixture::Fixture;
using native_broker_fixture::opened;

FeedJson raw_order(bool tw, const char* average, bool cancelled = false) {
    auto row = native_broker_fixture::trade(tw, "R26", cancelled ? "Cancelled" : "PartFilled", 3, cancelled ? 7 : 0);
    row["order"]["quantity"] = row["status"]["order_quantity"] = 10;
    if (tw) row["order"]["order_lot"] = "IntradayOdd";
    row["status"]["avg_price"] = average;
    row["status"]["deals"] = FeedJson::array({
        {{"seq", "A"}, {"quantity", 2}, {"price", "99"}, {"ts", 1'797'343'200}},
        {{"seq", "B"}, {"quantity", 1}, {"price", "102"}, {"ts", 1'797'343'201}}});
    return row;
}

FeedJson order(bool tw, const char* average, bool cancelled = false) {
    return broker::native::normalize_trade_wire(raw_order(tw, average, cancelled), {}, !tw);
}

struct CancelRig {
    Fixture f;
    FeedJson current;
    FeedJson reply;
    FeedJson request;
    int sends = 0;
    broker::IBroker::CancelTargetHint hint;
    std::unique_ptr<broker::ShioajiBrokerBase> b;

    explicit CancelRig(bool tw) : current(order(tw, "101")), reply(order(tw, "100", true)),
        hint{tw ? "2330" : "AAPL", "Buy", 10, "2026-12-15", {}} {
        reply["cancel_dispatched"] = true;
        reply["cancel_verified"] = true;
        f.tr->handler = [this, tw](const std::string& method, const FeedJson& p) -> broker::RpcResult {
            if (method == "session.open") return opened();
            if (method == "order.cancel") {
                ++sends;
                request = p;
                current = order(tw, "100", true);
                return reply;
            }
            return FeedJson{{"trades", FeedJson::array({current})}};
        };
        b = f.make(tw);
        REQUIRE(b->connect().connected);
    }
};

void check_clean_dispatch(const broker::BrokerCancelOutcome& result) {
    CHECK(result.dispatch == broker::CancelDispatchState::Dispatched);
    CHECK(result.ok);
    CHECK(result.price_conflict);
    CHECK_FALSE(result.evidence_conflict);
    CHECK(result.observed_deal_qty == Shares::of(3));
    REQUIRE(result.observed_trade);
    CHECK_FALSE(result.observed_trade->deal_conflict);
    CHECK_FALSE(result.observed_trade->deal_data_anomaly);
    CHECK_FALSE(result.observed_trade->cancel_evidence_conflict);
    CHECK_FALSE(result.observed_trade->unverified_cancel);
}

TEST_SUITE("wave26.broker_quote_safety") {
TEST_CASE("R24-P0-01 the 101 versus 100 discrepancy locks price but leaves seven shares cancellable") {
    for (bool tw : {false, true}) for (bool sidecar : {false, true}) {
        CAPTURE(tw);
        CAPTURE(sidecar);
        CancelRig h(tw);
        if (sidecar) {
            auto& status = h.current["trade"]["status"];
            status["raw_status"] = "PartFilled";
            status["price_conflict"] = true;
            status["status"] = "Unknown";
            h.current["price_conflict"] = true;
            h.current["status"] = "Unknown";
        }
        const auto found = h.b->lookup_order_status_with_hint("R26", h.hint);
        REQUIRE(found.reason == OrderLookupReason::Found);
        REQUIRE(found.trade);
        const auto& row = *found.trade;
        CHECK(row.status == TradeStatus::Unknown);
        CHECK(row.price_conflict);
        CHECK_FALSE(row.deal_conflict);
        CHECK_FALSE(row.deal_data_anomaly);
        CHECK_FALSE(row.unverified_cancel);
        CHECK_FALSE(row.no_open_remainder);
        CHECK_FALSE(row.price_corroborated);
        CHECK_FALSE(row.avg_fill_price);
        CHECK_FALSE(row.exact_cum_value);
        CHECK_FALSE(row.raw_avg_fill_price);
        CHECK(row.filled_qty == Shares::of(3));
        CHECK(row.priced_filled_qty == m4a::ratio("3"));

        broker::IBroker& api = *h.b;
        const auto blocked = api.cancel_order_checked("R26", h.hint);
        CHECK(blocked.price_conflict);
        CHECK_FALSE(blocked.evidence_conflict);
        CHECK_FALSE(blocked.sent_or_unknown());
        CHECK(h.sends == 0);
        // The Python SDK freezes its pre-mutation Trade alongside the clean reply.
        h.reply["cancel_evidence"] = h.current;
        check_clean_dispatch(api.cancel_order_checked("R26", h.hint, true));
        REQUIRE(h.sends == 1);
        CHECK(h.request.at("order_id") == "R26");
        CHECK(h.request.at("symbol") == h.hint.symbol);
        CHECK(h.request.at("quantity") == 10);
        CHECK(h.request.at("order_date") == h.hint.order_date);
        // One more independent clean poll can restore normal fill accounting.
        const auto clean = api.lookup_order_status_with_hint("R26", h.hint);
        REQUIRE(clean.trade);
        CHECK(clean.trade->status == TradeStatus::Cancelled);
        CHECK_FALSE(clean.trade->price_conflict);
        CHECK(clean.trade->exact_avg_fill_price == m4a::ratio("100"));
        CHECK(clean.trade->price_corroborated);
    }
}

TEST_CASE("R25-P2-01 a clean or sparse acknowledgement cannot turn a preflight revision into corrupt deals") {
    for (bool sparse : {false, true}) {
        CancelRig h(false);
        h.current = order(false, "100");
        h.current["trade"]["status"]["avg_price"] = "99";
        h.current["trade"]["status"]["deals"] = FeedJson::array({{{"seq", "A"}, {"quantity", 3}, {"price", "99"}}});
        h.current["trade"]["status"]["deal_max_price"] = "99";
        h.current["deal_max_price"] = "99";
        REQUIRE_FALSE(h.b->sync_open_orders({"R26"}, true).at("R26").price_conflict);
        h.current = order(false, "100");
        if (sparse) h.reply = {{"cancel_dispatched", true}, {"order_id", "R26"}};
        check_clean_dispatch(h.b->cancel_order_checked("R26", h.hint, true));
        CHECK(h.sends == 1);
    }
}

TEST_CASE("R24-P0-01 a price waiver cannot override corrupted math, identity or a closed remainder") {
    for (const std::string mode : {"symbol", "action", "quantity", "day", "identity_conflict", "cancel_evidence_conflict",
                                   "deal_conflict", "unverified_cancel", "bad_math", "overfill", "closed", "duplicate",
                                   "missing_account", "missing_broker", "foreign_account", "foreign_broker"}) {
        CAPTURE(mode);
        CancelRig h(false);
        auto& status = h.current["trade"]["status"];
        if (mode == "symbol") h.hint.symbol = "NVDA";
        else if (mode == "action") h.hint.action = "Sell";
        else if (mode == "quantity") h.hint.quantity = 11;
        else if (mode == "day") h.hint.order_date = "2026-12-14";
        else if (mode == "missing_account") h.current["trade"]["order"].erase("account");
        else if (mode == "missing_broker") h.current["trade"]["order"]["account"].erase("broker_id");
        else if (mode == "foreign_account") h.current["trade"]["order"]["account"]["account_id"] = "other";
        else if (mode == "foreign_broker") h.current["trade"]["order"]["account"]["broker_id"] = "other";
        else if (mode == "bad_math") status["deals"][0]["quantity"] = "NaN";
        else if (mode == "overfill") status["cancel_quantity"] = 8;
        else if (mode == "closed") h.current = order(false, "101", true);
        else if (mode == "duplicate") status["deals"].push_back({{"seq", "A"}, {"quantity", 2}, {"price", "100"}});
        else {
            status["price_conflict"] = true;
            status[mode] = true;
        }
        const auto result = h.b->cancel_order_checked("R26", h.hint, true);
        CHECK_FALSE(result.sent_or_unknown());
        CHECK(h.sends == 0);
    }
}

TEST_CASE("R24-P0-01 an unrelated account cannot hide an owned order with the same ID") {
    for (bool foreign_first : {false, true}) {
        CancelRig h(false);
        auto foreign = h.current;
        foreign["trade"]["order"]["account"]["account_id"] = "other";
        h.f.tr->handler = [&h, foreign, foreign_first](const std::string& method, const FeedJson&) -> broker::RpcResult {
            if (method == "session.close") return FeedJson{{"ok", true}};
            if (method == "order.cancel") {
                ++h.sends;
                h.current = h.reply;
                return h.reply;
            }
            auto rows = foreign_first ? FeedJson::array({foreign, h.current}) : FeedJson::array({h.current, foreign});
            return FeedJson{{"trades", rows}};
        };
        check_clean_dispatch(h.b->cancel_order_checked("R26", h.hint, true));
        CHECK(h.sends == 1);
    }
}

TEST_CASE("R25-P2-01 post-send wire contradictions still veto the cancellation") {
    for (const std::string mode : {"deal_conflict", "identity_conflict", "cancel_evidence_conflict",
                                   "quantity_regression", "account", "symbol", "new_price", "wire_price"}) {
        CAPTURE(mode);
        CancelRig h(false);
        const bool new_price = mode == "new_price" || mode == "wire_price";
        if (new_price) {
            h.current = order(false, "100");
            REQUIRE(h.b->sync_open_orders({"R26"}, true).contains("R26"));
            if (mode == "new_price") h.reply["trade"]["status"]["avg_price"] = "103";
            else h.reply = {{"cancel_dispatched", true}, {"price_conflict", true}};
        } else if (mode == "quantity_regression") h.reply = {{"cancel_dispatched", true}, {"deal_quantity", 2}};
        else if (mode == "account") h.reply["trade"]["order"]["account"]["account_id"] = "other";
        else if (mode == "symbol") h.reply["trade"]["contract"]["code"] = "OTHER";
        else h.reply["trade"]["status"][mode] = true;
        const auto result = h.b->cancel_order_checked("R26", h.hint, !new_price);
        CHECK(h.sends == 1);
        CHECK(result.dispatch == broker::CancelDispatchState::Dispatched);
        CHECK_FALSE(result.ok);
        CHECK(result.evidence_conflict);
        CHECK(result.price_conflict);
        REQUIRE(result.observed_trade);
        CHECK(result.observed_trade->cancel_evidence_conflict);
        CHECK(result.observed_trade->unverified_cancel);
        CHECK(result.observed_deal_qty == Shares::of(3));
    }
}

TEST_CASE("R24-P1-23 duplicate sequence cannot move across another fill, missing times may be backfilled") {
    for (bool tw : {false, true}) for (bool missing_first : {false, true}) {
        CAPTURE(tw);
        CAPTURE(missing_first);
        CancelRig h(tw);
        h.current = order(tw, "100");
        auto& deals = h.current["trade"]["status"]["deals"];
        if (missing_first) deals[0].erase("ts");
        deals.push_back({{"seqno", "A"}, {"quantity", 2}, {"price", "99"}, {"ts", 1'797'343'200'000LL}});
        const auto clean = h.b->lookup_order_status_with_hint("R26", h.hint);
        REQUIRE(clean.reason == OrderLookupReason::Found);
        REQUIRE(clean.trade);
        REQUIRE(clean.trade->deals.size() == 2);
        CHECK(clean.trade->deals.front().seq == "A");
        CHECK(clean.trade->deals.front().ts_utc_ms == 1'797'343'200'000LL);
        CHECK(clean.trade->filled_qty == Shares::of(3));
        deals.push_back({{"seq", "A"}, {"quantity", 2}, {"price", "99"}, {"ts", 1'797'343'202}});
        const auto bad = h.b->lookup_order_status_with_hint("R26", h.hint);
        REQUIRE(bad.reason == OrderLookupReason::IdentityConflict);
        REQUIRE(bad.trade);
        CHECK(bad.trade->deal_conflict);
        CHECK(bad.trade->deal_data_anomaly);
        CHECK_FALSE(bad.trade->price_conflict);
        CHECK(bad.trade->deals.empty());
        CHECK_FALSE(bad.trade->exact_cum_value);
        CHECK(bad.trade->filled_qty == Shares::of(3));
        CHECK_FALSE(h.b->cancel_order_checked("R26", h.hint, true).sent_or_unknown());
        CHECK(h.sends == 0);
        deals.erase(deals.end() - 1);
        const auto restored = h.b->lookup_order_status_with_hint("R26", h.hint);
        REQUIRE(restored.trade);
        CHECK_FALSE(restored.trade->deal_conflict);
        CHECK_FALSE(restored.trade->deal_data_anomaly);
        CHECK(restored.trade->deals.size() == 2);
    }
}

TEST_CASE("R25-P2-01 the native transport verifies a clean POST after re-reading the disputed preflight") {
    Fixture f;
    std::atomic<int> posts{0};
    native_test::MockShioajiV181Server server;
    server.set_handler([&](const native_test::RecordedRequest& req) -> native_test::MockResponse {
        if (req.path == "/api/v1/order/cancel_order") {
            ++posts;
            return {200, raw_order(false, "100", true).dump()};
        }
        const auto row = posts.load() ? raw_order(false, "100", true) : raw_order(false, "101");
        return {200, FeedJson::array({row}).dump()};
    });
    const auto session = native_broker_fixture::snapshot(server.base_url());
    broker::native::RequestFence fence{session, f.clock.now_mono_ms() + 10'000, nullptr, nullptr, nullptr};
    broker::native::NativeSessionState state;
    state.active_snap = session;
    broker::native::ProtocolTiming timing;
    for (auto& delay : timing.us_cancel_delays_ms) delay = 0;
    f.tr->handler = [&](const std::string& method, const FeedJson& p) -> broker::RpcResult {
        if (method == "session.open") return opened();
        if (method == "order.cancel") {
            auto result = broker::native::handle_order_cancel(state, fence, f.clock, p, timing, false, {});
            REQUIRE(result.has_value());
            CHECK(result->at("cancel_verified") == true);
            CHECK_FALSE(result->contains("cancel_evidence_conflict"));
            return result;
        }
        const auto row = posts.load() ? order(false, "100", true) : order(false, "101");
        return FeedJson{{"trades", FeedJson::array({row})}};
    };
    auto b = f.make(false);
    REQUIRE(b->connect().connected);
    check_clean_dispatch(b->cancel_order_checked("R26", {"AAPL", "Buy", 10, "2026-12-15", {}}, true));
    CHECK(posts.load() == 1);
}

struct Quotes {
    Fixture f;
    FeedJson snapshot;
    std::string symbol;
    bool tw;
    std::shared_ptr<broker::ShioajiBrokerBase> b;
    explicit Quotes(bool taiwan = false) : symbol(taiwan ? "2330" : "AAPL"), tw(taiwan) {
        if (tw) f.clock.set_utc_ms(m4a::tpe("2026-12-15", 10));
        f.tr->handler = [this](const std::string& method, const FeedJson&) -> broker::RpcResult {
            if (method == "session.open") return opened();
            if (method == "contract.get")
                return FeedJson{{"contract", {{"code", symbol}, {"exchange", "TSE"}, {"reference", "100"},
                             {"update_date", "2026-12-15"}, {"limit_down", "90"}, {"limit_up", "110"}}}};
            if (method == "quote.snapshots") return FeedJson{{"snapshots", FeedJson::array({snapshot})}};
            return FeedJson{{"trades", FeedJson::array()}};
        };
        b = f.make(tw);
        REQUIRE(b->connect().connected);
    }

    void set(const char* price, std::int64_t ts, const char* reference = nullptr) {
        snapshot = {{"code", symbol}, {"session", "Regular"}, {"open", "100"}, {"close", price},
                    {"ts", tw ? ts * 1'000'000 : ts}, {"tradable_status", 1}, {"volume", 2}};
        if (reference) snapshot["reference"] = reference;
    }
};

TEST_CASE("R24-P1-07 a cold US snapshot without a prior close is ineligible until a newer print") {
    for (const char* price : {"90", "100"}) for (const std::int64_t age : {0, 75'000}) {
        CAPTURE(price);
        CAPTURE(age);
        Quotes h;
        const auto now = h.f.clock.now_utc_ms();
        h.set(price, now - age);
        h.b->prefetch_quotes({h.symbol});
        CHECK_FALSE(h.b->get_cached_quote_with_age(h.symbol).first);
        {
            const auto vs = h.b->verify_live_snapshot_quote(h.symbol);
            CHECK((!vs || (vs->display_only && !vs->rth_session_ready)));
        }
        const auto cold = h.b->get_quote(h.symbol);
        CHECK_FALSE(cold.rth_session_ready);
        CHECK_FALSE(cold.prev_close.is_positive());
        CHECK_FALSE(cold.halt_status_verified);
        CHECK_FALSE(h.b->quote_liveness(h.symbol)->symbol_session_today);
        m4a::Env e(BrokerType::ShioajiSim, now, false);
        e.mock->liveness_override = broker::QuoteLiveness{true, 0, true, {}};
        CHECK_FALSE(engine::quote_exit_tradable(*e.ctx, cold, e.ctx->session()));
        CHECK_FALSE(engine::us_exit_trigger_ok(*e.ctx, cold, e.ctx->session()));
        h.set(price, now - age - 5'000);
        {
            const auto vs = h.b->verify_live_snapshot_quote(h.symbol);
            CHECK((!vs || (vs->display_only && !vs->rth_session_ready)));
        }
        h.set(price, now - age);
        CHECK_FALSE(h.b->get_quote(h.symbol).rth_session_ready);
        h.f.clock.advance_ms(1);
        h.set(price, now - age + 1);
        const auto good = h.b->get_quote(h.symbol);
        REQUIRE(good.rth_session_ready);
        CHECK_FALSE(good.prev_close.is_positive());
        CHECK(good.is_stale == (age > 60'000));
        CHECK(good.price == px(price));
        CHECK(engine::us_exit_trigger_ok(*e.ctx, good, e.ctx->session()));
        CHECK(h.b->quote_liveness(h.symbol)->symbol_session_today);
    }
}

TEST_CASE("R24-P1-07 a real reference is usable immediately and a rejected print never seeds the cache") {
    Quotes h;
    const auto now = h.f.clock.now_utc_ms();
    h.set("90", now, "100");
    {
        const auto vs = h.b->verify_live_snapshot_quote(h.symbol);
        CHECK((!vs || (vs->display_only && !vs->rth_session_ready)));
    }
    CHECK_FALSE(h.b->get_cached_quote_with_age(h.symbol).first);
    h.set("99", now + 1, "100");
    const auto good = h.b->get_quote(h.symbol);
    CHECK(good.rth_session_ready);
    CHECK(good.prev_close == px("100"));
    CHECK(good.price == px("99"));
    CHECK(h.b->quote_liveness(h.symbol)->stream_alive);
}

struct ColdStream final : broker::IShioajiTransport {
    broker::SidecarRpc::EventHandler push;
    FeedJson snapshot;
    std::promise<void> requested, release;
    std::atomic<int> queries{0};
    tl::expected<FeedJson, std::string> start() override { return FeedJson::object(); }
    void stop() override {}
    broker::RpcResult call(const std::string& method, FeedJson p, int) override {
        if (method == "session.open") return opened();
        if (method == "quote.snapshots" && ++queries == 1 && p.at("region") == "US" &&
            p.at("codes") == FeedJson::array({"AAPL"})) {
            requested.set_value();
            if (release.get_future().wait_for(std::chrono::seconds(3)) == std::future_status::ready)
                return FeedJson{{"snapshots", FeedJson::array({snapshot})}};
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
    void tick(const char* price, std::int64_t ts) {
        push("evt.tick", FeedJson{{"code", "AAPL"}, {"region", "US"}, {"simtrade", false},
             {"tick", {{"open", "100"}, {"close", price}, {"session", "Regular"},
                       {"datetime", core::format_iso_utc(ts)}, {"volume", 10}, {"tradable_status", 1}}}});
    }
};

TEST_CASE("R24-P1-07 cold streams may use an independent reference but never the snapshot close or a late response") {
    using namespace std::chrono_literals;
    for (const std::string mode : {"reference", "newer", "missing", "wrong_symbol", "stale", "halted", "divergent"}) {
        CAPTURE(mode);
        Fixture f;
        const auto now = f.clock.now_utc_ms();
        auto tr = std::make_shared<ColdStream>();
        tr->snapshot = {{"code", "AAPL"}, {"session", "Regular"}, {"ts", now}, {"tradable_status", 1},
                        {"open", "100"}, {"close", "99"}, {"reference", "100"}};
        if (mode == "missing") tr->snapshot.erase("reference");
        if (mode == "wrong_symbol") tr->snapshot["code"] = "NVDA";
        if (mode == "stale") tr->snapshot["ts"] = now - 61'000;
        if (mode == "halted") tr->snapshot["tradable_status"] = 2;
        if (mode == "divergent") tr->snapshot["reference"] = "150";
        auto deps = f.deps();
        deps.sidecar = tr;
        std::atomic<int> delivered{0};
        deps.on_live_quote = [&](auto, const auto&) { ++delivered; };
        broker::ShioajiUSBroker b(deps, f.simulated);
        REQUIRE(b.connect().connected);
        tr->tick("99", now);
        REQUIRE(tr->requested.get_future().wait_for(2s) == std::future_status::ready);
        tr->tick("99", now);
        tr->tick("99", now - 5000);
        CHECK_FALSE(b.get_cached_quote_with_age("AAPL").first);
        CHECK(delivered.load() == 0);
        if (mode == "newer") tr->tick("98", now + 1);
        tr->release.set_value();
        if (mode == "reference") {
            REQUIRE(m3test::wait_for([&] { return delivered.load() > 0; }));
        } else if (mode != "newer") {
            CHECK_FALSE(m3test::wait_for([&] { return delivered.load() > 0; }, 100));
            CHECK_FALSE(b.get_cached_quote_with_age("AAPL").first);
            tr->tick("98", now + 1);
        }
        const auto q = b.get_cached_quote_with_age("AAPL").first;
        REQUIRE(q);
        CHECK(q->rth_session_ready);
        CHECK(q->price == px(mode == "reference" ? "99" : "98"));
        CHECK(q->prev_close.is_positive() == (mode == "reference"));
        CHECK(q->ts_utc_ms == (mode == "reference" ? now : now + 1));
        CHECK(delivered.load() == 1);
        CHECK(tr->queries.load() == 1);
    }
}

TEST_CASE("R24-P2-05 an older or equal timestamp cannot corroborate or extend a flagged move") {
    for (const char* price : {"90", "110"}) {
        std::map<std::string, broker::SpikeCandidate> candidates;
        const auto pass = [&](std::int64_t mono, std::int64_t source) {
            return broker::spike_price_passes(candidates, "X", px(price), px("100"), mono, source);
        };
        CHECK_FALSE(pass(0, 20'000));
        CHECK_FALSE(pass(10'000, 15'000));
        CHECK_FALSE(pass(13'000, 20'000));
        CHECK(candidates.at("X").mono_ms == 0);
        CHECK(candidates.at("X").ts_utc_ms == 20'000);
        CHECK(pass(15'000, 20'001));
        CHECK(candidates.empty());
    }
}

TEST_CASE("R24-P1-08 a healthy stream and a fresh cache cannot renew a 15 minute old US source") {
    for (const std::int64_t age : {900'000, 900'001}) {
        CAPTURE(age);
        Quotes h;
        const auto now = h.f.clock.now_utc_ms();
        h.set("100", now, "100");
        h.snapshot["code"] = "MSFT";
        REQUIRE(h.b->get_quote("MSFT").rth_session_ready);
        h.set("99", now - age, "100");
        const auto q = h.b->get_quote(h.symbol);
        REQUIRE(q.is_stale);
        const auto liveness = h.b->quote_liveness(h.symbol);
        REQUIRE(liveness);
        CHECK(liveness->stream_alive);
        CHECK(liveness->symbol_session_today == (age == 900'000));
        m4a::Env e(BrokerType::ShioajiSim, now, false);
        e.broker = h.b;
        e.rebuild();
        const auto s = e.ctx->session();
        CHECK(engine::quote_exit_tradable(*e.ctx, q, s) == (age == 900'000));
        CHECK(engine::us_exit_trigger_ok(*e.ctx, q, s) == (age == 900'000));
        h.f.clock.advance_ms(1);
        e.clock.advance_ms(1);
        const auto [cached, local_age] = h.b->get_cached_quote_with_age(h.symbol);
        REQUIRE(cached);
        CHECK(local_age == 1);
        CHECK_FALSE(h.b->quote_liveness(h.symbol)->symbol_session_today);
        CHECK_FALSE(engine::quote_exit_tradable(*e.ctx, *cached, s));
        CHECK_FALSE(engine::us_exit_trigger_ok(*e.ctx, *cached, s));
    }
}

TEST_CASE("R24-P1-08 stale TW snapshots outside the band cannot displace the prior print") {
    for (auto price : {"85", "111"}) {
        Quotes h(true);
        const auto now = h.f.clock.now_utc_ms();
        h.set("100", now);
        REQUIRE(h.b->get_quote(h.symbol).rth_session_ready);
        h.f.clock.advance_ms(16'000);
        h.set(price, now - 901'000);
        h.snapshot["open"] = "0";
        h.snapshot["sell_price"] = "90";
        CHECK_FALSE(h.b->verify_live_snapshot_quote(h.symbol));
        h.b->prefetch_quotes({h.symbol});
        const auto q = h.b->get_quote(h.symbol);
        CHECK(q.display_only);
        CHECK_FALSE(q.rth_session_ready);
        CHECK(q.price == px("100"));
        const auto prior = h.b->get_cached_quote_with_age(h.symbol).first;
        REQUIRE(prior);
        CHECK(prior->ts_utc_ms == now);
        CHECK(prior->price == px("100"));
    }
}

TEST_CASE("R24-P1-08 every live exit and thin-market gate checks the print itself before liveness") {
    for (bool tw : {false, true}) {
        CAPTURE(tw);
        const auto now = tw ? m4a::tpe("2026-12-15", 10) : m4a::ny("2026-12-15", 10);
        m4a::Env e(tw ? BrokerType::ShioajiTwSim : BrokerType::ShioajiSim, now, false);
        e.mock->liveness_override = broker::QuoteLiveness{true, 0, true, {}};
        e.mock->limits = {px("90"), px("110")};
        const auto session = e.ctx->session();
        REQUIRE(session.is_rth);
        auto q = m4b::live_quote(tw ? "2330" : "AAPL", "90", e.ctx->market(), true, now);
        for (bool stale : {false, true}) {
            q.is_stale = stale;
            for (auto ts : {std::int64_t{0}, now - 900'001, now + 60'001}) {
                q.ts_utc_ms = ts;
                CHECK_FALSE(engine::quote_tradable(*e.ctx, q, true));
                CHECK_FALSE(engine::quote_exit_tradable(*e.ctx, q, session));
                if (tw) {
                    q.rth_session_ready = false;
                    CHECK_FALSE(engine::quote_exit_tradable(*e.ctx, q, session));
                    q.rth_session_ready = true;
                } else {
                    CHECK_FALSE(engine::us_rth_trigger_ok(*e.ctx, q, session));
                    CHECK_FALSE(engine::us_exit_trigger_ok(*e.ctx, q, session));
                    CHECK_FALSE(engine::us_thin_rth_tradable(*e.ctx, q, session));
                    CHECK_FALSE(engine::us_buy_trigger_ok(*e.ctx, q, session));
                }
            }
        }
        q.ts_utc_ms = now - 900'000;
        CHECK(engine::quote_exit_tradable(*e.ctx, q, session));
        if (tw) {
            q.rth_session_ready = false;
            for (const char* value : {"85", "90", "100", "110", "115"}) {
                q.price = px(value);
                q.tw_limit_down_locked = false;
                q.tw_limit_up_locked = false;
                CHECK_FALSE(engine::quote_exit_tradable(*e.ctx, q, session));
                q.tw_limit_down_locked = (q.price == px("90"));
                q.tw_limit_up_locked = (q.price == px("110"));
                const bool locked = q.tw_limit_down_locked || q.tw_limit_up_locked;
                CHECK(engine::quote_exit_tradable(*e.ctx, q, session) == locked);
            }
        } else {
            CHECK_FALSE(engine::us_rth_trigger_ok(*e.ctx, q, session));
            CHECK(engine::us_exit_trigger_ok(*e.ctx, q, session));
            CHECK(engine::us_thin_rth_tradable(*e.ctx, q, session));
        }
    }
}

TEST_CASE("R24-P1-08 manual position stops wait for a fresh print and resume automatically") {
    for (bool tw : {false, true}) {
        CAPTURE(tw);
        const auto now = tw ? m4a::tpe("2026-12-15", 10) : m4a::ny("2026-12-15", 10);
        m4a::Env e(tw ? BrokerType::ShioajiTwLive : BrokerType::ShioajiLive, now, false);
        const std::string sym = tw ? "2330" : "AAPL";
        e.mock->liveness_override = broker::QuoteLiveness{true, 0, true, {}};
        if (tw) e.mock->limits = {px("90"), px("110")};
        m4b::set_quote(e, sym, "100");
        storage::ManualPosition pos;
        pos.symbol = sym;
        pos.shares = Shares::of(tw ? 1000 : 10);
        pos.avg_cost = px("100");
        pos.total_cost_basis = core::notional(pos.avg_cost, pos.shares);
        e.ledger->save_manual_position(pos, e.ctx->now_iso());
        const engine::Json rule{{"kind", "stop_loss"}, {"label", "SL"}, {"trigger_price", 95}, {"qty_mode", "percent"},
                                {"qty_pct", 100}, {"exec_type", "market"}, {"slippage_pct", 1}};
        (void)engine::save_position_protection_plan(*e.ctx, sym, {{"rules", engine::Json::array({rule})}});
        auto& q = e.mock->full_quotes.at(sym);
        q.ts_utc_ms = now - 900'001;
        q.price = px("90");
        for (bool stale : {false, true}) {
            q.is_stale = stale;
            q.rth_session_ready = !(tw && stale);
            (void)engine::evaluate_position_protections(*e.ctx, *e.gw, sym);
            CHECK(e.mock->place_calls == 0);
            CHECK(engine::get_position_protection(*e.ctx, sym)->rules.at(0).status == engine::ProtectionStatus::Active);
        }
        q.is_stale = false;
        q.rth_session_ready = true;
        q.ts_utc_ms = now;
        (void)engine::evaluate_position_protections(*e.ctx, *e.gw, sym);
        CHECK(e.mock->place_calls == 1);
    }
}
}  // TEST_SUITE
}  // namespace wave26_broker
