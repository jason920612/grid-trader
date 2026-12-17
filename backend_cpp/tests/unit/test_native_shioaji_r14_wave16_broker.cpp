// Round 14/15, Waves R16/R17 Pass 1. Scripted broker replies and loopback HTTP only.
// F18 DealsView normalization lives in broker_sidecar/sidecar.py and is covered by test_sidecar_m0.py.
#include "native_broker_fixture.hpp"
#include "market/status_map.hpp"

using namespace gt;
using namespace gt::broker;
using namespace gt::broker::native;
using namespace native_broker_fixture;
using core::Shares;
using m4a::px;

namespace {
struct Probe final : ShioajiBrokerBase {
    explicit Probe(Fixture& h) : ShioajiBrokerBase(h.deps(), h.simulated, core::Market::US) {}
    ~Probe() override { stop_async_sync(); }
    core::BrokerType broker_type() const noexcept override { return core::BrokerType::ShioajiSim; }
    BrokerConnectionStatus get_status() override {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        BrokerConnectionStatus result;
        result.connected = connected_;
        result.degraded = degraded_;
        return result;
    }
    feeds::Quote get_quote(const std::string&) override { return {}; }
    feeds::KbarsResult get_kbars_with_source(const std::string&, int, bool, bool, const std::string&) override { return {}; }
    BrokerOrderResult place_order(const BrokerOrderRequest&) override { return {}; }
    std::string account_kind() const override { return "us"; }
    std::string label() const override { return "fixture"; }
    void on_connected(const FeedJson&) override { broker_account_id_ = "mock"; }
    std::optional<BrokerTradeStatus> parse_trade(const FeedJson&) override { return std::nullopt; }
    RpcResult expire() {
        reconnect_attempts_ = 6;
        next_reconnect_mono_ = deps_.clock.now_mono_ms() + 300'000;
        return rpc_guarded("order.place", session_params(), 1000);
    }
};
}  // namespace

TEST_SUITE("native_shioaji_r14_wave16_broker") {
TEST_CASE("F02 F09 cancel POST fill survives regressed and expired polls through the checked broker outcome") {
    for (const std::string mode : {"regression", "expired", "confirmed", "sparse", "aggregate", "unsequenced"}) {
        CAPTURE(mode);
        Fixture h;
        std::atomic<int> posts{0}, polls{0};
        native_test::MockShioajiV181Server srv;
        srv.set_handler([&](const native_test::RecordedRequest& r) -> native_test::MockResponse {
            if (r.path == "/api/v1/order/cancel_order") {
                ++posts;
                auto post = trade(false, "C", "PartFilled", 3);
                post["status"]["deal_quantity"] = 0;  // details lead the cumulative field
                if (mode == "unsequenced") post["status"]["deals"][0].erase("seq");
                if (mode == "aggregate") {
                    post["status"]["deals"] = FeedJson::array();
                    post["status"]["deal_quantity"] = 3;
                    post["status"]["avg_price"] = 180;
                }
                if (mode == "sparse") return {200, post.at("status").dump()};
                return {200, post.dump()};
            }
            if (r.path != "/api/v1/order/trades") return {200, "{}"};
            if (!posts.load()) return {200, FeedJson::array({trade(false, "C")}).dump()};
            ++polls;
            if (mode == "expired") return {401, R"({"message":"Token is expired"})"};
            auto row = trade(false, "C", "Cancelled", mode == "confirmed" ? 3 : 0, mode == "confirmed" ? 7 : 10);
            row["status"]["deals"] = FeedJson::array();
            return {200, FeedJson::array({row}).dump()};
        });
        const auto snap = snapshot(srv.base_url());
        RequestFence fence{snap, h.clock.now_mono_ms() + 10'000, nullptr, nullptr, nullptr};
        NativeSessionState st;
        st.active_snap = snap;
        ProtocolTiming timing;
        for (auto& delay : timing.us_cancel_delays_ms) delay = 0;
        std::optional<RpcResult> cancel;
        h.tr->handler = [&](const std::string& method, const FeedJson& p) -> RpcResult {
            if (method == "session.open") return opened();
            if (method == "order.cancel") {
                cancel = handle_order_cancel(st, fence, h.clock, p, timing, false, {});
                return *cancel;
            }
            const auto row = !posts.load() ? trade(false, "C") : mode == "confirmed" ?
                trade(false, "C", "Cancelled", 3, 7) : trade(false, "C", "Cancelled", 0, 10);
            return FeedJson{{"trades", FeedJson::array({normalize_trade_wire(row, {}, true)})}};
        };
        auto broker = h.make(false);
        REQUIRE(broker->connect().connected);
        const auto out = broker->cancel_order_checked("C", {"AAPL", "Buy", 10, "2026-12-15", {}});
        REQUIRE(posts.load() == 1);
        REQUIRE(cancel.has_value());
        CHECK(out.dispatch == CancelDispatchState::Dispatched);
        CHECK(out.ok == (mode == "confirmed"));
        CHECK(out.observed_deal_qty == Shares::of(3));
        CHECK(out.observed_avg_price == px("180"));
        REQUIRE(out.observed_trade.has_value());
        CHECK(out.observed_trade->deals.size() == (mode == "aggregate" ? 0U : 1U));
        if (mode == "expired") {
            REQUIRE_FALSE(cancel->has_value());
            CHECK(cancel->error().data.at("session_invalid") == true);
            CHECK(cancel->error().outcome_unknown());
            CHECK(polls.load() == 1);
            CHECK_FALSE(broker->is_healthy());
        } else {
            REQUIRE(cancel->has_value());
            CHECK(cancel->value().at("cancel_verified") == (mode == "confirmed"));
            CHECK(out.evidence_conflict == (mode != "confirmed"));
            if (mode != "confirmed") {
                CHECK(cancel->value().at("cancel_evidence_conflict") == true);
                CHECK(cancel->value().at("unverified_cancel") == true);
                CHECK(out.observed_trade->cancel_evidence_conflict);
            }
        }
    }
}
TEST_CASE("F02 wire and fresh lookup keep the larger observation in shares without losing the conflict") {
    for (const bool tw : {false, true}) {
        for (const bool regressed : {false, true}) {
            CAPTURE(tw);
            CAPTURE(regressed);
            Fixture h;
            bool sent = false;
            h.tr->handler = [&](const std::string& method, const FeedJson&) -> RpcResult {
                if (method == "session.open") return opened();
                if (method == "order.cancel") {
                    sent = true;
                    auto w = normalize_trade_wire(trade(tw, "OBS", "PartFilled", 1), {}, !tw);
                    w["cancel_verified"] = false;
                    w["unverified_cancel"] = true;
                    return w;
                }
                const int d = regressed ? 0 : 2;
                const auto row = sent ? trade(tw, "OBS", "Cancelled", d, (tw ? 3 : 10) - d) : trade(tw, "OBS");
                return FeedJson{{"trades", FeedJson::array({normalize_trade_wire(row, {}, !tw)})}};
            };
            auto broker = h.make(tw);
            REQUIRE(broker->connect().connected);
            const auto out = broker->cancel_order_checked("OBS", {});
            CHECK(out.evidence_conflict == regressed);
            CHECK(out.ok != regressed);
            CHECK(out.observed_deal_qty == Shares::of((tw ? 1000 : 1) * (regressed ? 1 : 2)));
            CHECK(out.observed_avg_price == px("180"));
        }
    }
}

TEST_CASE("F03 F06 both markets validate every economic acknowledgement before attaching a trade or releasing funds") {
    for (const bool tw : {true, false}) {
        Fixture h;
        FeedJson reply;
        h.tr->handler = [&](const std::string& m, const FeedJson&) -> RpcResult {
            if (m == "session.open") return opened();
            if (m == "order.place") return reply;
            return FeedJson{{"trades", FeedJson::array()}};
        };
        auto broker = h.make(tw);
        REQUIRE(broker->connect().connected);
        const auto req = request(tw);
        const auto quarantined = [&]() {
            const auto r = broker->place_order(req);
            CHECK(r.status == OrderOutcome::Unknown);
            CHECK_FALSE(r.initial_trade.has_value());
            CHECK(r.notional.is_positive());
        };
        const auto uncertain_snapshot = [&]() {
            const auto r = broker->place_order(req);
            CHECK(r.status == OrderOutcome::Unknown);
            REQUIRE(r.initial_trade);
            CHECK(r.initial_trade->status == TradeStatus::Unknown);
            CHECK(r.initial_trade->unproven_working);
            CHECK(r.notional.is_positive());
        };
        const int n = tw ? 3 : 10;
        for (const std::string state : {"Submitted", "Filled", "PartiallyFilled", "has_fill", "Cancelled", "unverified"}) {
            CAPTURE(tw);
            CAPTURE(state);
            const int fill = state == "Filled" ? n : state == "Submitted" ? 0 : 1;
            const auto token = state == "has_fill" ? "Submitted" : state == "unverified" ? "Unknown" : state;
            auto good = normalize_trade_wire(trade(tw, state, token, fill, state == "Cancelled" ? n - 1 : 0), {}, !tw);
            if (state == "unverified") good["unverified_cancel"] = true;
            reply = good;
            REQUIRE(broker->place_order(req).initial_trade.has_value());
            for (const char* field_name : {"account_type", "broker_id", "account_id"}) {
                CAPTURE(field_name);
                reply = good;
                reply["trade"]["order"]["account"][field_name] = "different";
                quarantined();
                reply["trade"]["order"]["account"].erase(field_name);
                quarantined();
            }
            reply = good;
            reply["trade"]["order"]["account"] = 123;
            quarantined();
            for (const char* key : {"action", "quantity", "id"}) {
                reply = good;
                reply["trade"]["order"].erase(key);
                quarantined();
            }
            reply = good;
            reply["trade"]["contract"]["code"] = "MISMATCH";
            quarantined();
            if (state != "Submitted") {
                reply = good;
                reply["trade"]["order"].erase("trade_date");
                reply["trade"]["status"].erase("canonical_trade_date");
                uncertain_snapshot();
            }
        }
        for (const std::string state : {"Failed", "Rejected"}) {
            auto good = normalize_trade_wire(trade(tw, state, state), {}, !tw);
            reply = good;
            CHECK(broker->place_order(req).status == OrderOutcome::Rejected);
            for (const auto* key : {"order", "contract", "status"}) {
                reply = good;
                reply["trade"][key] = 123;
                quarantined();
            }
            for (const char* key : {"deals", "deal_quantity", "order_quantity", "cancel_quantity", "invalid_numeric_fields"}) {
                reply = good;
                reply["trade"]["status"][key] = 123;
                uncertain_snapshot();
                reply["trade"]["status"][key] = "NaN";
                uncertain_snapshot();
            }
            reply = good;
            reply["trade"]["order"]["action"] = "Sell";
            quarantined();
            reply = good;
            reply["trade"]["order"]["price"] = "Inf";
            uncertain_snapshot();
        }
    }
}

TEST_CASE("F09 the first dispatched auth failure bypasses old backoff and runs full order recovery") {
    for (const auto& [code, body] : std::vector<std::pair<int, std::string>>{
             {401, "{}"}, {403, "{}"}, {500, "SessionNotEstablished"}, {503, R"({"error_code":"NotConnected"})"}}) {
        CAPTURE(code);
        Fixture h;
        NativeHttpResponse resp;
        resp.http_status = code;
        resp.body = body;
        resp.dispatched = resp.transport_ok = true;
        resp.instance_id = "same";
        resp.instance_header_count = 1;
        const auto error = map_native_http_error("order.place", true, resp, "same");
        CHECK(error.data.at("session_invalid") == true);
        CHECK(error.data.at("status_code") == code);
        CHECK(error.exc_type() == "AuthError");
        CHECK(error.outcome_unknown());
        CHECK(map_native_http_error("order.cancel", true, resp, "changed").outcome_unknown());
        std::atomic<int> opens{0};
        std::atomic<bool> fenced{false}, ran{false};
        h.tr->handler = [&](const std::string& m, const FeedJson& p) -> RpcResult {
            if (m == "session.open") {
                fenced = field(p, "force") == true && field(p, "expect_login_id") == 1;
                return opened(++opens);
            }
            if (m == "order.place") return tl::unexpected(error);
            return FeedJson{{"trades", FeedJson::array()}};
        };
        Probe broker(h);
        REQUIRE(broker.connect().connected);
        broker.set_sync_trigger([&] {
            const auto generation = broker.session_generation();
            (void)broker.sync_open_orders_multi({"X"}, true);
            ran = true;
            broker.complete_strand_resync(generation);
        });
        REQUIRE_FALSE(broker.expire().has_value());
        CHECK_FALSE(broker.is_healthy());
        (void)broker.ensure_connected_nonblocking();
        REQUIRE(m3test::wait_for([&] { return broker.resync_count() == 1; }));
        CHECK(broker.is_healthy());
        CHECK(opens.load() == 2);
        CHECK(fenced.load());
        CHECK(ran.load());
        CHECK(h.tr->syncs.load() >= 2);
    }
}

TEST_CASE("F06 native raw rejection must have a matching, intact echo before normalization") {
    Fixture h;
    std::atomic<int> mode{0};
    native_test::MockShioajiV181Server srv;
    srv.set_handler([&](const native_test::RecordedRequest& r) -> native_test::MockResponse {
        if (r.path.starts_with("/api/v1/data/contracts/"))
            return {200, trade(false, "X").at("contract").dump()};
        if (r.path != "/api/v1/order/place_order") return {404, "{}"};
        auto row = trade(false, "", "Failed");
        if (mode == 1) row["order"] = 123;
        if (mode == 2) row["status"]["deal_quantity"] = "NaN";
        if (mode == 3) row["contract"] = 123;
        if (mode == 4) row["order"]["quantity"] = 11;
        if (mode == 5) row["status"]["deals"] = 123;
        if (mode == 6) row["status"]["invalid_numeric_fields"] = true;
        if (mode == 7) return {200, R"({"error_code":"SessionNotEstablished"})"};
        return {200, row.dump()};
    });
    const auto snap = snapshot(srv.base_url());
    RequestFence fence{snap, h.clock.now_mono_ms() + 10'000, nullptr, nullptr, nullptr};
    NativeSessionState st;
    st.active_snap = snap;
    st.halt_coverage_ok = true;
    const FeedJson params{{"account", "us"}, {"code", "AAPL"}, {"action", "Buy"}, {"quantity", 10},
                          {"price", "180.25"}, {"price_type", "LMT"}, {"time_in_force", "DAY"}};
    for (int i = 0; i < 8; ++i) {
        CAPTURE(i);
        mode = i;
        const auto outcome = handle_order_place(st, fence, h.clock, params, {});
        if (i == 0) {
            REQUIRE(outcome.has_value());
            CHECK(immediate_place_rejection(*outcome).has_value());
        } else {
            REQUIRE_FALSE(outcome.has_value());
            CHECK(outcome.error().outcome_unknown());
            if (i == 7) CHECK(outcome.error().data.at("session_invalid") == true);
        }
    }
}

TEST_CASE("F09 failed automatic logins back off 30 then 60 seconds on the manual clock") {
    Fixture h;
    int opens = 0;
    h.tr->handler = [&](const std::string& m, const FeedJson&) -> RpcResult {
        if (m == "session.open" && ++opens == 1) return opened();
        if (m != "session.open" && m != "order.place") return FeedJson::object();
        return tl::unexpected(make_unsent_error(m, -32011, "SessionNotEstablished", "AuthError", 401));
    };
    Probe broker(h);
    REQUIRE(broker.connect().connected);
    REQUIRE_FALSE(broker.expire().has_value());
    CHECK_FALSE(broker.ensure_connected());
    CHECK(opens == 2);
    for (int delay : {30'000, 60'000}) {
        const auto before = opens;
        h.clock.advance_ms(delay - 1);
        CHECK_FALSE(broker.ensure_connected());
        CHECK(opens == before);
        h.clock.advance_ms(1);
        CHECK_FALSE(broker.ensure_connected());
        CHECK(opens == before + 1);
    }
}

TEST_CASE("F10 the new sidecar process is shared without automatic force and honors explicit manual login") {
    for (const bool manual : {false, true}) {
        Fixture h;
        std::atomic<int> opens{0}, forces{0}, stale_cas{0};
        h.tr->handler = [&](const std::string& m, const FeedJson& p) -> RpcResult {
            if (m == "session.open") {
                ++opens;
                if (field(p, "force") == true) ++forces;
                if (p.contains("expect_login_id")) ++stale_cas;
                return opened(h.tr->generation() == 1 ? 7 : 1);
            }
            if (m == "account.positions") return tl::unexpected(make_unsent_error(m, -32011, "expired", "AuthError", 401));
            return FeedJson{{"trades", FeedJson::array()}};
        };
        auto tw = h.make(true);
        auto us = h.make(false);
        REQUIRE(tw->connect().connected);
        REQUIRE(us->connect().connected);
        CHECK_FALSE(tw->list_positions().has_value());
        CHECK_FALSE(us->list_positions().has_value());
        if (manual) us->request_relogin();
        ++h.tr->process;
        tw->on_sidecar_restarted();
        REQUIRE(m3test::wait_for([&] { return tw->resync_count() == 1; }));
        CHECK(forces.load() == 0);
        us->on_sidecar_restarted();
        REQUIRE(m3test::wait_for([&] { return us->resync_count() == 1; }));
        CHECK(opens.load() == 4);
        CHECK(forces.load() == (manual ? 1 : 0));
        CHECK(stale_cas.load() == 0);
        CHECK(tw->is_healthy());
        CHECK(us->is_healthy());
    }
}
TEST_CASE("F11 all order states enforce conservation and corrupt or stale place cannot teach TW lot units") {
    for (bool tw : {true, false}) {
        Fixture h;
        FeedJson rows = FeedJson::array();
        auto incoming = normalize_trade_wire(trade(tw, "bad", "Submitted", 0, tw ? 4 : 11), {}, !tw);
        auto broker = h.make(tw);
        bool replace_login = false;
        h.tr->handler = [&](const std::string& m, const FeedJson&) -> RpcResult {
            if (m == "session.open") return opened(replace_login ? 2 : 1);
            if (m == "order.place") {
                if (replace_login) (void)broker->connect();
                return incoming;
            }
            return FeedJson{{"trades", rows}};
        };
        REQUIRE(broker->connect().connected);
        auto bad = broker->place_order(request(tw));
        CHECK(bad.status == OrderOutcome::Unknown);
        REQUIRE(bad.initial_trade);
        CHECK(bad.initial_trade->deal_conflict);
        CHECK(bad.initial_trade->status == TradeStatus::Unknown);
        for (const std::string state : {"Submitted", "PartiallyFilled", "Cancelled", "Filled"}) {
            const auto qty = tw ? 3 : 10;
            auto over = normalize_trade_wire(trade(tw, "over", state, 1, qty), {}, !tw);
            auto corrupt = normalize_trade_wire(trade(tw, "corrupt", state), {}, !tw);
            corrupt["trade"]["status"]["malformed_deals"] = true;
            rows = FeedJson::array({incoming, over, corrupt});
            const auto batch = broker->sync_open_orders_multi({"bad", "over", "corrupt"}, true);
            for (const auto* id : {"bad", "over", "corrupt"}) {
                const auto& row = batch.at(id).at(0);
                CHECK(row.deal_conflict);
                CHECK(row.status == TradeStatus::Unknown);
            }
        }
        if (!tw) continue;
        incoming = normalize_trade_wire(trade(true, "stale"), {}, false);
        const auto gen = broker->session_generation();
        replace_login = true;
        const auto stale = broker->place_order(request(true));
        REQUIRE(broker->session_generation() > gen);
        CHECK(stale.status == OrderOutcome::Unknown);
        CHECK_FALSE(stale.initial_trade.has_value());
        rows = FeedJson::array();
        for (const auto* id : {"stale", "bad", "over", "corrupt"}) {
            auto missing = trade(true, id);
            missing["order"].erase("order_lot");
            rows.push_back(normalize_trade_wire(missing, {}, false));
        }
        const auto batch = broker->sync_open_orders_multi({"stale", "bad", "over", "corrupt"}, true);
        for (const auto* id : {"stale", "bad", "over", "corrupt"}) CHECK(batch.at(id).at(0).identity_conflict);
    }
}

TEST_CASE("F19 the 4097th validated TW entry evicts the oldest FIFO batch, not the newest entry") {
    Fixture h;
    FeedJson rows = FeedJson::array();
    const auto make = [](int i, bool unit) {
        auto raw = trade(true, "T" + std::to_string(i));
        if (!unit) raw["order"].erase("order_lot");
        return normalize_trade_wire(raw, {}, false);
    };
    h.tr->handler = [&](const std::string& m, const FeedJson&) -> RpcResult {
        if (m == "session.open") return opened();
        return FeedJson{{"trades", rows}};
    };
    auto broker = h.make(true);
    REQUIRE(broker->connect().connected);
    for (int i = 1; i <= 4096; ++i) rows.push_back(make(i, true));
    REQUIRE(broker->sync_open_orders_multi({"T1"}, true).at("T1").at(0).order_qty == Shares::of(3000));
    rows = FeedJson::array({make(1, false), make(4096, false)});
    const auto before = broker->sync_open_orders_multi({"T1", "T4096"}, true);
    REQUIRE(before.at("T1").at(0).order_qty == Shares::of(3000));
    REQUIRE(before.at("T4096").at(0).order_qty == Shares::of(3000));
    rows = FeedJson::array({make(4097, true)});
    REQUIRE(broker->sync_open_orders_multi({"T4097"}, true).at("T4097").at(0).order_qty == Shares::of(3000));
    rows = FeedJson::array({make(1, false), make(512, false), make(513, false), make(4096, false), make(4097, false)});
    const auto after = broker->sync_open_orders_multi({"T1", "T512", "T513", "T4096", "T4097"}, true);
    for (const auto* id : {"T1", "T512"}) CHECK(after.at(id).at(0).identity_conflict);
    for (const auto* id : {"T513", "T4096", "T4097"}) CHECK(after.at(id).at(0).order_qty == Shares::of(3000));
}

TEST_CASE("F16 only a successful empty positions response verifies no inventory") {
    for (bool tw : {true, false}) {
        Fixture h;
        FeedJson positions = FeedJson::array();
        bool failed = false;
        h.tr->handler = [&](const std::string& m, const FeedJson&) -> RpcResult {
            if (m == "session.open") return opened();
            if (failed) return tl::unexpected(make_unsent_error(m, -32000, "offline"));
            return FeedJson{{"positions", positions}};
        };
        auto broker = h.make(tw);
        REQUIRE(broker->connect().connected);
        auto empty = broker->list_positions();
        REQUIRE(empty.has_value());
        CHECK(empty->empty());
        positions = nullptr;
        CHECK_FALSE(broker->list_positions().has_value());
        positions = FeedJson::array({{{"code", "X"}, {"quantity", "NaN"}}});
        CHECK_FALSE(broker->list_positions().has_value());
        failed = true;
        CHECK_FALSE(broker->list_positions().has_value());
    }
}
TEST_CASE("R17 H07 only affirmative zero-fill reports prove a working TW or US order") {
    CHECK(trade_status_of(core::OrderStatus::PendingSubmit) == TradeStatus::Unknown);
    for (bool tw : {true, false}) {
        Fixture h;
        FeedJson reply;
        h.tr->handler = [&](const std::string& m, const FeedJson&) -> RpcResult {
            if (m == "session.open") return opened();
            if (m == "order.place") return reply;
            return FeedJson{{"trades", FeedJson::array({reply})}};
        };
        auto broker = h.make(tw);
        REQUIRE(broker->connect().connected);
        for (const std::string token : {"Submitted", "PreSubmitted", "OrderStatus.Submitted", "Working", "OPEN"}) {
            CAPTURE(token);
            CHECK(market::map_shioaji_status(token, {}, Shares::of(10)) == core::OrderStatus::Submitted);
            reply = normalize_trade_wire(trade(tw, "W", token), {}, !tw);
            if (!tw) {  // A placeholder average on a zero-fill report is not execution evidence.
                reply["avg_price"] = "180";
                reply["trade"]["status"]["avg_price"] = "180.25";
            }
            auto row = broker->get_order_status("W");
            REQUIRE(row);
            CHECK(row->status == TradeStatus::Submitted);
            CHECK_FALSE(row->unproven_working);
            CHECK(row->status_detail.empty());
            if (token == "Submitted" || token == "PreSubmitted") {
                const auto placed = broker->place_order(request(tw));
                REQUIRE(placed.initial_trade);
                CHECK(placed.initial_trade->status == TradeStatus::Submitted);
            }
        }
        for (const std::string token : {"PendingSubmit", "pendingsubmit", "Status.Pending_Submit", "Inactive",
                                        "NotSubmitted", "Unrecognized", "Other.Submitted", "RejectPending"}) {
            CAPTURE(token);
            CHECK(market::map_shioaji_status(token, {}, Shares::of(10)) == core::OrderStatus::Unknown);
            for (int variant : {0, 1, 2}) {
                reply = normalize_trade_wire(trade(tw, "U", variant == 2 ? "Submitted" : token), {}, !tw);
                if (variant == 1) reply["status"] = "Submitted";
                if (variant == 2) reply["trade"]["status"]["raw_status"] = token;
                reply["trade"]["status"]["msg"] = "broker note";
                auto row = broker->get_order_status("U");
                REQUIRE(row);
                CHECK(row->status == TradeStatus::Unknown);
                CHECK(row->unproven_working);
                CHECK(row->message.find(token) != std::string::npos);
                CHECK(row->message.find("broker note") != std::string::npos);
                if (market::is_pending_submit_status(token)) CHECK(row->status_detail == kPendingSubmit);
                if (token == "Inactive") CHECK(row->status_detail == kInactivePending);
                const auto placed = broker->place_order(request(tw));
                REQUIRE(placed.initial_trade);
                CHECK(placed.initial_trade->status == TradeStatus::Unknown);
                CHECK(placed.initial_trade->unproven_working);
            }
        }
        CHECK(broker->is_healthy());
    }
}

TEST_CASE("R17 H02 cancel keeps the maximum exact US quantity across sparse, detailed and regressed replies") {
    for (const std::string qty : {"0.5", "1.5", "1.50000001"}) {
        for (const std::string source : {"deals", "aggregate", "sparse", "before", "error"}) {
            CAPTURE(qty);
            CAPTURE(source);
            Fixture h;
            bool sent = false;
            h.tr->handler = [&](const std::string& m, const FeedJson&) -> RpcResult {
                if (m == "session.open") return opened();
                if (m == "order.cancel") {
                    sent = true;
                    auto raw = trade(false, "F", "PartFilled");
                    if (source == "deals") {
                        raw["status"].erase("avg_price");
                        raw["status"]["deals"] = FeedJson::array({{{"seq", "F1"}, {"quantity", qty}, {"price", 99}}});
                    } else {
                        raw["status"]["deal_quantity"] = qty;
                        raw["status"]["avg_price"] = "99";
                    }
                    auto w = normalize_trade_wire(raw, {}, true);
                    if (source == "sparse") return raw.at("status");
                    if (source == "before") {
                        auto ack = normalize_trade_wire(trade(false, "F"), {}, true);
                        ack["cancel_evidence"] = w;
                        return ack;
                    }
                    if (source == "error") {
                        RpcError err;
                        err.data = FeedJson{{"cancel_dispatched", true}, {"outcome_unknown", true}, {"cancel_evidence", w}};
                        return tl::unexpected(err);
                    }
                    return w;
                }
                auto raw = sent ? trade(false, "F", "Cancelled", 0, 10) : trade(false, "F");
                return FeedJson{{"trades", FeedJson::array({normalize_trade_wire(raw, {}, true)})}};
            };
            auto broker = h.make(false);
            REQUIRE(broker->connect().connected);
            const auto out = broker->cancel_order_checked("F", {});
            REQUIRE(out.observed_trade);
            CHECK(out.observed_exact_qty == core::parse_ratio(qty).value());
            CHECK(out.observed_exact_qty == out.observed_trade->exact_filled_qty);
            CHECK(out.observed_deal_qty == Shares::of(qty == "0.5" ? 0 : 1));
            CHECK(out.has_fractional_observed);
            CHECK(out.observed_avg_price == px("99"));
            CHECK_FALSE(out.ok);
            CHECK(out.evidence_conflict == (source != "error"));
            CHECK_FALSE(out.price_conflict);
        }
    }
}

TEST_CASE("R17 H03 equal quantities with differing official prices are quarantined in either order") {
    for (const std::string mode : {"avg", "reverse", "deals", "mixed", "sparse", "precise", "same", "fallback",
                                   "timeout", "same_average"}) {
        CAPTURE(mode);
        Fixture h;
        bool sent = false;
        const auto wire = [&](bool post) {
            auto raw = trade(false, "P", "Filled", 10);
            auto& st = raw["status"];
            st.erase("avg_price");
            const auto price = mode == "precise" ? (post ? "99.00000001" : "99.00000002")
                             : (post != (mode == "reverse") || mode == "same") ? "100" : "99";
            if (mode == "same_average") {
                st["deals"] = FeedJson::array({{{"seq", "A"}, {"quantity", 5}, {"price", post ? 99 : 100}},
                                               {{"seq", "B"}, {"quantity", 5}, {"price", post ? 101 : 100}}});
            } else if (mode == "deals" || (mode == "mixed" && !post)) st["deals"][0]["price"] = price;
            else {
                st["deals"] = FeedJson::array();
                if (mode != "fallback" || !post) st["avg_price"] = price;
            }
            if (mode == "sparse" && post) return FeedJson(st);
            return normalize_trade_wire(raw, {}, true);
        };
        h.tr->handler = [&](const std::string& m, const FeedJson&) -> RpcResult {
            if (m == "session.open") return opened();
            if (m == "order.cancel" && mode == "timeout") {
                auto after = wire(true);
                after["cancel_evidence"] = wire(false);
                RpcError err;
                err.data = FeedJson{{"outcome_unknown", true}, {"cancel_evidence", after}};
                return tl::unexpected(err);
            }
            if (m == "order.cancel") { sent = true; return wire(true); }
            const auto row = sent ? wire(false) : normalize_trade_wire(trade(false, "P"), {}, true);
            return FeedJson{{"trades", FeedJson::array({row})}};
        };
        auto broker = h.make(false);
        REQUIRE(broker->connect().connected);
        const auto out = broker->cancel_order_checked("P", {});
        REQUIRE(out.observed_trade);
        CHECK(out.observed_exact_qty == core::Ratio::from_units(10));
        CHECK_FALSE(out.has_fractional_observed);
        const bool conflict = mode != "same" && mode != "fallback";
        CHECK(out.price_conflict == conflict);
        CHECK(out.evidence_conflict == conflict);
        CHECK(out.observed_trade->price_conflict == conflict);
        if (conflict) {
            CHECK_FALSE(out.ok);
            CHECK(out.observed_trade->status == TradeStatus::Unknown);
            CHECK(out.observed_trade->cancel_evidence_conflict);
            CHECK(out.observed_trade->deal_conflict);
        }
    }
}

TEST_CASE("R17 H03 consecutive syncs compare prices only for the same dated order") {
    for (bool tw : {false, true}) {
        Fixture h;
        auto raw = trade(tw, "P", "PartFilled", 1);
        raw["status"].erase("avg_price");
        h.tr->handler = [&](const std::string& m, const FeedJson&) -> RpcResult {
            if (m == "session.open") return opened();
            CHECK(m != "order.cancel");
            return FeedJson{{"trades", FeedJson::array({normalize_trade_wire(raw, {}, !tw)})}};
        };
        auto broker = h.make(tw);
        REQUIRE(broker->connect().connected);
        auto sync = [&] { return broker->sync_open_orders({"P"}, true).at("P"); };
        CHECK_FALSE(sync().price_conflict);
        raw["status"]["deals"][0]["price"] = 99;
        // The cancel preflight itself polls. Its first observation of 99 must block dispatch.
        const auto out = broker->cancel_order_checked("P", {});
        CHECK(out.dispatch == CancelDispatchState::Unsent);
        CHECK(out.price_conflict);
        CHECK_FALSE(out.evidence_conflict);
        REQUIRE(out.observed_trade);
        CHECK_FALSE(out.observed_trade->deal_conflict);
        CHECK(out.observed_trade->status == TradeStatus::Unknown);
        CHECK(out.observed_trade->raw_avg_fill_price == core::Ratio::from_units(99));
        const auto confirmed = sync();
        CHECK(confirmed.price_corroborated);
        CHECK_FALSE(confirmed.price_conflict);
        CHECK(confirmed.exact_avg_fill_price == core::Ratio::from_units(99));
        raw["order"]["trade_date"] = "20261216";
        raw["status"]["deals"][0]["price"] = 100;
        CHECK_FALSE(sync().price_conflict);
    }
}

TEST_CASE("R17 H03 a complete execution average must agree with the SDK at its reported precision") {
    auto raw = trade(false, "P", "Filled", 10);
    raw["status"]["avg_price"] = "180.250000";  // The executions actually total 10 @ 180.
    BrokerTradeStatus conflict;
    conflict.order_qty = Shares::of(10);
    parse_trade_deals_and_status({}, raw.at("status"), {}, 1, true, "Filled", conflict);
    CHECK(conflict.price_conflict);
    CHECK(conflict.deal_conflict);
    CHECK(conflict.status == TradeStatus::Unknown);
    for (const std::string avg : {"99", "100.333333"}) {
        BrokerTradeStatus st;
        st.order_qty = Shares::of(10);
        const FeedJson detail{{"deal_quantity", 3}, {"avg_price", avg}, {"deals", FeedJson::array({
            {{"seq", "A"}, {"quantity", 2}, {"price", 100}}, {{"seq", "B"}, {"quantity", 1}, {"price", 101}}})}};
        parse_trade_deals_and_status({}, detail, {}, 1, true, "PartFilled", st);
        CHECK(st.price_conflict == (avg == "99"));
        CHECK(st.deal_conflict == st.price_conflict);
        CHECK(st.status == (st.price_conflict ? TradeStatus::Unknown : TradeStatus::PartiallyFilled));
    }
}
TEST_CASE("R17 H02 H03 native POST and internal poll preserve a fractional fill and flag a price change") {
    for (const std::string mode : {"same", "changed", "stale_then_changed"}) {
        CAPTURE(mode);
        const bool conflict = mode != "same";
        Fixture h;
        std::atomic<int> posts{0}, polls{0};
        native_test::MockShioajiV181Server srv;
        const auto partial = [&](bool post) {
            auto raw = trade(false, "N", post ? "PartFilled" : "Cancelled");
            raw["status"]["deal_quantity"] = "0.5";
            raw["status"]["avg_price"] = post && conflict ? 100 : 99;
            if (!post) raw["status"]["cancel_quantity"] = "9.5";
            return raw;
        };
        srv.set_handler([&](const native_test::RecordedRequest& r) -> native_test::MockResponse {
            if (r.path == "/api/v1/order/cancel_order") {
                ++posts;
                return {200, partial(true).dump()};
            }
            auto raw = posts.load() ? partial(false) : trade(false, "N");
            if (posts.load() && mode == "stale_then_changed" && ++polls == 1) {
                raw = partial(true);
                raw["status"]["deal_quantity"] = "0.25";
            }
            return {200, FeedJson::array({raw}).dump()};
        });
        const auto snap = snapshot(srv.base_url());
        RequestFence fence{snap, h.clock.now_mono_ms() + 10'000, nullptr, nullptr, nullptr};
        NativeSessionState state;
        state.active_snap = snap;
        ProtocolTiming timing;
        for (auto& delay : timing.us_cancel_delays_ms) delay = 0;
        h.tr->handler = [&](const std::string& method, const FeedJson& p) -> RpcResult {
            if (method == "session.open") return opened();
            if (method == "order.cancel") {
                auto result = handle_order_cancel(state, fence, h.clock, p, timing, false, {});
                REQUIRE(result.has_value());
                CHECK(result->at("cancel_verified") == !conflict);
                CHECK((field(*result, "price_conflict") == true) == conflict);
                return result;
            }
            const auto raw = posts.load() ? partial(false) : trade(false, "N");
            return FeedJson{{"trades", FeedJson::array({normalize_trade_wire(raw, {}, true)})}};
        };
        auto broker = h.make(false);
        REQUIRE(broker->connect().connected);
        const auto out = broker->cancel_order_checked("N", {});
        CHECK(posts.load() == 1);
        CHECK(out.ok == !conflict);
        CHECK(out.observed_exact_qty == core::parse_ratio("0.5").value());
        CHECK(out.has_fractional_observed);
        CHECK(out.evidence_conflict == conflict);
        CHECK(out.price_conflict == conflict);
    }
}
}  // TEST_SUITE
