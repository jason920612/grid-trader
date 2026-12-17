// Round 18, Wave R20. Exercise the TW/US adapters with scripted Python transport replies.
#include "native_broker_fixture.hpp"
#include "broker/native/native_order_reply.hpp"

using namespace gt;
using namespace gt::broker;
using namespace native_broker_fixture;
using core::Shares;
using m4a::money;
using m4a::px;
using m4a::ratio;

namespace {
FeedJson execution(bool tw, const std::string& state, int filled, const std::string& price, bool complete = true) {
    auto raw = trade(tw, "R20", state, filled, state == "Cancelled" ? 10 - filled : 0);
    raw["status"]["avg_price"] = price;
    if (complete) raw["status"]["deals"][0]["price"] = price;
    else raw["status"]["deals"] = FeedJson::array();
    return raw;
}

FeedJson part(bool tw, const std::string& price, bool complete, bool cancelled = false) {
    auto raw = execution(tw, cancelled ? "Cancelled" : "PartFilled", 4, price, complete);
    raw["order"]["quantity"] = raw["status"]["order_quantity"] = 10;
    return normalize_trade_wire(raw, {}, !tw);
}

void check_price(const BrokerTradeStatus& row, bool disputed, bool corroborated) {
    CHECK(row.price_conflict == disputed);
    CHECK(row.price_corroborated == corroborated);
    CHECK_FALSE(row.deal_conflict);
    CHECK_FALSE(row.deal_data_anomaly);
    CHECK_FALSE(row.cancel_evidence_conflict);
    CHECK_FALSE(row.unverified_cancel);
    CHECK_FALSE(row.identity_conflict);
    CHECK(row.raw_avg_fill_price == ratio("99"));
    CHECK(row.exact_avg_fill_price == ratio("99"));
    CHECK(row.avg_fill_price == px("99"));
}

// A push is a request to sync. Keep the actual session handler and exercise the same path as evt.trades.
struct PushTransport final : IShioajiTransport {
    FeedJson wire;
    SidecarRpc::EventHandler event;
    int polls{0};
    tl::expected<FeedJson, std::string> start() override { return FeedJson::object(); }
    void stop() override {}
    RpcResult call(const std::string& method, FeedJson, int) override {
        if (method == "session.open") return opened();
        if (method == "order.sync") ++polls;
        return FeedJson{{"trades", FeedJson::array({wire})}};
    }
    void add_event_handler(const std::string&, SidecarRpc::EventHandler handler) override { event = std::move(handler); }
    void add_restart_handler(const std::string&, std::function<void(int)>) override {}
    void remove_handlers(const std::string&) override { event = {}; }
    bool ready() const override { return true; }
    int generation() const override { return 1; }
    SidecarTier tier() const noexcept override { return SidecarTier::Sim; }
    ShioajiTransportKind kind() const noexcept override { return ShioajiTransportKind::Python; }
    std::string last_error() const override { return {}; }
};
}  // namespace

TEST_SUITE("native_shioaji.r18.wave20.broker") {
TEST_CASE("R19-01 a missing batch preserves only price evidence, a restart needs a fresh second observation") {
    for (const bool tw : {false, true}) {
        for (const std::string mode : {"omitted", "restart", "cold", "two_omissions"}) {
            CAPTURE(tw);
            CAPTURE(mode);
            Fixture h;
            int cancels = 0;
            auto rows = FeedJson::array({part(tw, "100", true)});
            h.tr->handler = [&](const std::string& method, const FeedJson&) -> RpcResult {
                if (method == "session.open") return opened();
                if (method == "order.cancel") {
                    ++cancels;
                    auto reply = part(tw, "99", true, true);
                    rows = FeedJson::array({reply});
                    reply["cancel_dispatched"] = true;
                    reply["cancel_verified"] = true;
                    return reply;
                }
                return FeedJson{{"trades", rows}};
            };
            auto broker = h.make(tw);
            REQUIRE(broker->connect().connected);
            if (mode != "cold") {
                const auto first = broker->sync_open_orders({"R20"}, true).at("R20");
                REQUIRE(first.raw_avg_fill_price == ratio("100"));
                rows = FeedJson::array();
                if (mode == "omitted") {
                    const auto absent = broker->cancel_order_checked("R20", {});
                    CHECK_FALSE(absent.sent_or_unknown());
                    CHECK_FALSE(absent.observed_trade);
                    CHECK_FALSE(absent.evidence_conflict);
                    CHECK(cancels == 0);
                } else CHECK(broker->list_all_trades().empty());
                if (mode == "two_omissions") CHECK(broker->sync_open_orders({"R20"}, true).empty());
                if (mode == "restart") {
                    broker->disconnect();
                    REQUIRE(broker->connect().connected);
                }
            }
            const IBroker::CancelTargetHint hint{tw ? "2330" : "AAPL", "Buy", tw ? 10000 : 10, "2026-12-15", {}};
            rows = FeedJson::array({part(tw, "99", mode != "restart")});
            const int before = h.tr->syncs.load();
            const auto held = broker->cancel_order_checked("R20", hint);
            REQUIRE(cancels == 0);
            CHECK(h.tr->syncs.load() == before + 1);
            CHECK_FALSE(held.ok);
            CHECK_FALSE(held.sent_or_unknown());
            CHECK(held.dispatch == CancelDispatchState::Unsent);
            CHECK_FALSE(held.evidence_conflict);
            const bool changed = mode == "omitted";
            CHECK(held.price_conflict == changed);
            CHECK(held.observed_deal_qty == Shares::of(tw ? 4000 : 4));
            CHECK(held.observed_exact_qty == ratio(tw ? "4000" : "4"));
            CHECK(held.observed_exact_avg_price == ratio("99"));
            REQUIRE(held.observed_trade);
            const auto& first99 = *held.observed_trade;
            CHECK(first99.filled_qty == held.observed_deal_qty);
            CHECK(first99.status == (changed ? TradeStatus::Unknown : TradeStatus::PartiallyFilled));
            CHECK(first99.unproven_working == changed);
            check_price(first99, changed, false);

            const auto second = broker->sync_open_orders({"R20"}, false).at("R20");
            CHECK(h.tr->syncs.load() == before + 2);
            CHECK(cancels == 0);
            CHECK(second.status == TradeStatus::PartiallyFilled);
            CHECK(second.filled_qty == first99.filled_qty);
            check_price(second, false, true);
            const auto done = broker->cancel_order_checked("R20", hint);
            CHECK(cancels == 1);
            CHECK(done.ok);
            CHECK(done.dispatch == CancelDispatchState::Dispatched);
            CHECK_FALSE(done.price_conflict);
            CHECK_FALSE(done.evidence_conflict);
            REQUIRE(done.observed_trade);
            CHECK(done.observed_trade->status == TradeStatus::Cancelled);
            check_price(*done.observed_trade, false, true);
        }
    }
}

TEST_CASE("R19-01 cold Filled preflight carries its price and is never a cancel attempt") {
    Fixture h;
    int cancels = 0;
    const auto wire = normalize_trade_wire(execution(false, "Filled", 10, "99"), {}, true);
    h.tr->handler = [&](const std::string& method, const FeedJson&) -> RpcResult {
        if (method == "session.open") return opened();
        if (method == "order.cancel") ++cancels;
        return FeedJson{{"trades", FeedJson::array({wire})}};
    };
    auto broker = h.make(false);
    REQUIRE(broker->connect().connected);
    for (const bool corroborated : {false, true}) {
        const auto out = broker->cancel_order_checked("R20", {"AAPL", "Buy", 10, "2026-12-15", {}});
        CHECK(cancels == 0);
        CHECK_FALSE(out.ok);
        CHECK_FALSE(out.sent_or_unknown());
        CHECK_FALSE(out.evidence_conflict);
        CHECK_FALSE(out.price_conflict);
        REQUIRE(out.observed_trade);
        CHECK(out.observed_trade->status == TradeStatus::Filled);
        CHECK(out.observed_trade->filled_qty == Shares::of(10));
        check_price(*out.observed_trade, false, corroborated);
    }
}

TEST_CASE("R19-01 a bare ID still needs two independent matching partial fills before a cold cancel") {
    for (const std::string mode : {"stable", "revised", "different_day", "missing"}) {
        CAPTURE(mode);
        Fixture h;
        int polls = 0, cancels = 0;
        h.tr->handler = [&](const std::string& method, const FeedJson&) -> RpcResult {
            if (method == "session.open") return opened();
            if (method == "order.cancel") {
                CHECK(polls == 2);
                ++cancels;
                return part(false, "99", true, true);
            }
            if (method == "order.sync") ++polls;
            if (polls == 2 && mode == "missing") return FeedJson{{"trades", FeedJson::array()}};
            auto wire = part(false, polls == 1 && mode == "revised" ? "100" : "99", true, cancels > 0);
            if (polls == 2 && mode == "different_day") {
                auto next = trade(false, "R20");
                next["order"]["trade_date"] = "20261216";
                wire = normalize_trade_wire(next, {}, true);
            }
            return FeedJson{{"trades", FeedJson::array({wire})}};
        };
        auto broker = h.make(false);
        REQUIRE(broker->connect().connected);
        const auto result = broker->cancel_order_checked("R20", {});
        CHECK(cancels == (mode == "stable" ? 1 : 0));
        CHECK(result.ok == (mode == "stable"));
        CHECK(result.price_conflict == (mode == "revised"));
        CHECK_FALSE(result.evidence_conflict);
        REQUIRE(result.observed_trade);
        check_price(*result.observed_trade, mode == "revised", mode == "stable");
    }
}

TEST_CASE("R19-01 a transport refusal with a fresh price is not a dispatched cancel conflict") {
    for (const std::string mode : {"error", "changed", "same"}) {
        CAPTURE(mode);
        Fixture h;
        auto wire = part(false, mode == "same" ? "99" : "100", true);
        int calls = 0;
        h.tr->handler = [&](const std::string& method, const FeedJson&) -> RpcResult {
            if (method == "session.open") return opened();
            if (method == "order.cancel") {
                ++calls;
                wire = part(false, "99", true);
                if (mode == "error") {
                    RpcError err;
                    err.data = FeedJson{{"cancel_dispatched", false}, {"outcome_unknown", false}, {"cancel_evidence", wire}};
                    return tl::unexpected(err);
                }
                auto reply = wire;
                reply["cancel_dispatched"] = false;
                reply["cancel_verified"] = false;
                return reply;
            }
            return FeedJson{{"trades", FeedJson::array({wire})}};
        };
        auto broker = h.make(false);
        REQUIRE(broker->connect().connected);
        REQUIRE(broker->sync_open_orders({"R20"}, true).contains("R20"));
        const auto out = broker->cancel_order_checked("R20", {});
        CHECK(calls == 1);
        CHECK_FALSE(out.sent_or_unknown());
        CHECK_FALSE(out.ok);
        CHECK_FALSE(out.evidence_conflict);
        CHECK(out.price_conflict == (mode != "same"));
        CHECK(out.observed_exact_avg_price == ratio("99"));
        REQUIRE(out.observed_trade);
        check_price(*out.observed_trade, mode != "same", mode == "same");
    }
}

TEST_CASE("R19-02 duplicate executions cannot raise the sync or checked cancel floor, even for US fractions") {
    for (const std::string market : {"US", "US_fraction", "TW_lot", "TW_odd"}) {
        for (const std::string mode : {"explicit", "missing", "sidecar", "mixed", "broken_sequence"}) {
            CAPTURE(market);
            CAPTURE(mode);
            const bool tw = market.starts_with("TW");
            const bool fraction = market == "US_fraction";
            const bool missing = mode == "missing";
            const auto* qty = fraction ? "4.5" : "4";
            const auto whole = Shares::of(market == "TW_lot" ? 4000 : 4);
            const auto exact = ratio(market == "TW_lot" ? "4000" : qty);
            auto raw = execution(tw, "PartFilled", 4, "100");
            if (market == "TW_odd") raw["order"]["order_lot"] = "IntradayOdd";
            raw["order"]["quantity"] = raw["status"]["order_quantity"] = 10;
            auto& detail = raw["status"];
            detail["deal_quantity"] = qty;
            const FeedJson deal{{"quantity", qty}, {"price", "100"}};
            detail["deals"] = FeedJson::array({deal});
            const auto clean = normalize_trade_wire(raw, {}, !tw);
            if (missing) detail.erase("deal_quantity");
            detail["deals"].push_back(deal);
            if (mode == "mixed" || mode == "broken_sequence") detail["deals"][0]["seq"] = "A";
            if (mode == "broken_sequence") {
                detail["deals"][1]["seq"] = "B";
                detail["deals"].push_back({{"seq", "B"}, {"quantity", 1}, {"price", 100}});
            }
            auto wire = normalize_trade_wire(raw, {}, !tw);
            if (mode == "sidecar") {
                wire["cancel_dispatched"] = false;
                wire["cancel_verified"] = false;
                wire["status"] = "Unknown";
                wire["deal_data_anomaly"] = true;
                wire["deal_conflict"] = true;
                auto& status = wire["trade"]["status"];
                status["raw_status"] = "PartFilled";
                status["status"] = "Unknown";
                status["deal_data_anomaly"] = true;
                status["deal_conflict"] = true;
                status["malformed_deals"] = true;
            }
            Fixture h;
            int cancels = 0;
            h.tr->handler = [&](const std::string& method, const FeedJson&) -> RpcResult {
                if (method == "session.open") return opened();
                if (method == "order.cancel") {
                    ++cancels;
                    wire = clean;
                    wire["status"] = "Cancelled";
                    wire["cancel_quantity"] = fraction ? "5.5" : "6";
                    wire["trade"]["status"]["status"] = "Cancelled";
                    wire["trade"]["status"]["cancel_quantity"] = fraction ? "5.5" : "6";
                    return wire;
                }
                return FeedJson{{"trades", FeedJson::array({wire})}};
            };
            auto broker = h.make(tw);
            REQUIRE(broker->connect().connected);
            const auto bad = broker->sync_open_orders({"R20"}, true).at("R20");
            CHECK(bad.deal_data_anomaly);
            CHECK(bad.deal_conflict);
            CHECK(bad.unproven_working);
            CHECK(bad.status == TradeStatus::Unknown);
            CHECK_FALSE(bad.unverified_cancel);
            CHECK_FALSE(bad.cancel_evidence_conflict);
            CHECK(bad.filled_qty == (missing ? Shares{} : whole));
            CHECK(bad.has_fractional_fill == (fraction && !missing));
            if (fraction && !missing) CHECK(bad.exact_filled_qty == exact);
            else CHECK_FALSE(bad.exact_filled_qty);
            CHECK(bad.deals_qty == Shares{});
            CHECK(bad.priced_filled_qty == core::Ratio{});
            CHECK(bad.deals.empty());
            CHECK_FALSE(bad.exact_cum_gross);
            CHECK_FALSE(bad.exact_cum_value);
            CHECK_FALSE(bad.exact_avg_fill_price);
            CHECK_FALSE(bad.raw_avg_fill_price);
            CHECK_FALSE(broker->cancel_order_checked("R20", {}).sent_or_unknown());
            CHECK(cancels == 0);

            wire = clean;
            const auto good = broker->sync_open_orders({"R20"}, false).at("R20");
            CHECK(good.status == TradeStatus::PartiallyFilled);
            CHECK_FALSE(good.deal_conflict);
            CHECK_FALSE(good.deal_data_anomaly);
            CHECK_FALSE(good.price_corroborated);
            CHECK_FALSE(good.unproven_working);
            CHECK(good.filled_qty == whole);
            CHECK(good.priced_filled_qty == exact);
            CHECK(good.raw_avg_fill_price == ratio("100"));
            const auto done = broker->cancel_order_checked("R20", {});
            CHECK(cancels == 1);
            CHECK(done.ok);
            CHECK_FALSE(done.evidence_conflict);
            CHECK(done.observed_exact_qty == exact);
            CHECK(done.observed_deal_qty == whole);
            CHECK(done.has_fractional_observed == fraction);
            REQUIRE(done.observed_trade);
            CHECK(done.observed_trade->status == TradeStatus::Cancelled);
        }
    }
}

TEST_CASE("R19-02 a conflicting native cancel POST cannot re-sum anonymous rows without its counter") {
    const auto acct = snapshot("")->h_acct;
    TrackedTrade known;
    known.code = "AAPL";
    known.action = "BUY";
    known.order_qty = ratio("10");
    for (const auto* qty : {"4", "4.5"}) {
        for (const bool same_time : {true, false}) {
            auto raw = trade(false, "R20", "PartFilled");
            raw["status"]["deal_quantity"] = qty;
            raw["status"]["deals"] = FeedJson::array({
                {{"quantity", qty}, {"price", 100}, {"ts", 1733272862}},
                {{"quantity", qty}, {"price", 100}, {"ts", same_time ? 1733272862 : 1733272863}}});
            core::Ratio filled, cancelled;
            CancelPrices prices;
            CHECK_FALSE(seed_cancel_evidence(raw, known, acct, "R20", true, filled, cancelled, prices));
            CHECK(filled == ratio(qty));
            CHECK(cancelled == core::Ratio{});
            CHECK_FALSE(prices.previous);
        }
    }
}

TEST_CASE("P1-01 first 99 on a 4/10 cancel preflight blocks only price, second 99 permits one dispatch") {
    for (const bool tw : {false, true}) {
        for (const bool complete : {false, true}) {
            CAPTURE(tw);
            CAPTURE(complete);
            Fixture h;
            int cancels = 0;
            auto wire = part(tw, "100", complete);
            h.tr->handler = [&](const std::string& method, const FeedJson&) -> RpcResult {
                if (method == "session.open") return opened();
                if (method == "order.cancel") {
                    ++cancels;
                    wire = part(tw, "99", true, true);
                    auto reply = wire;
                    reply["cancel_dispatched"] = true;
                    reply["cancel_verified"] = true;
                    return reply;
                }
                return FeedJson{{"trades", FeedJson::array({wire})}};
            };
            auto broker = h.make(tw);
            REQUIRE(broker->connect().connected);
            const auto first = broker->sync_open_orders({"R20"}, true).at("R20");
            REQUIRE(first.raw_avg_fill_price == ratio("100"));
            CHECK(first.filled_qty == Shares::of(tw ? 4000 : 4));
            IBroker::CancelTargetHint hint;
            hint.symbol = first.symbol;
            hint.action = "Buy";
            hint.quantity = first.order_qty.count();
            hint.order_date = first.trade_date_ymd;

            wire = part(tw, "99", complete);
            const auto blocked = broker->cancel_order_checked("R20", hint);
            CHECK(cancels == 0);
            CHECK_FALSE(blocked.ok);
            CHECK(blocked.dispatch == CancelDispatchState::Unsent);
            CHECK_FALSE(blocked.sent_or_unknown());
            CHECK(blocked.price_conflict);
            CHECK_FALSE(blocked.evidence_conflict);
            CHECK(blocked.observed_deal_qty == first.filled_qty);
            CHECK(blocked.observed_exact_qty == ratio(tw ? "4000" : "4"));
            CHECK(blocked.observed_exact_avg_price == ratio("99"));
            REQUIRE(blocked.observed_trade);
            CHECK(blocked.observed_trade->status == TradeStatus::Unknown);
            CHECK(blocked.observed_trade->unproven_working);
            check_price(*blocked.observed_trade, true, false);

            const auto before = h.tr->syncs.load();
            const auto confirmed = broker->sync_open_orders({"R20"}, false).at("R20");
            CHECK(h.tr->syncs.load() == before + 1);
            check_price(confirmed, false, true);
            CHECK(confirmed.status == TradeStatus::PartiallyFilled);
            CHECK_FALSE(confirmed.unproven_working);
            const auto done = broker->cancel_order_checked("R20", hint);
            CHECK(cancels == 1);
            CHECK(done.dispatch == CancelDispatchState::Dispatched);
            CHECK(done.ok);
            CHECK_FALSE(done.price_conflict);
            CHECK_FALSE(done.evidence_conflict);
            REQUIRE(done.observed_trade);
            CHECK(done.observed_trade->status == TradeStatus::Cancelled);
            check_price(*done.observed_trade, false, true);
        }
    }
}

TEST_CASE("P1-01 conflicting executions, earlier cancel ambiguity and changes during dispatch remain quarantined") {
    for (const std::string mode : {"duplicate", "cancel_evidence", "after_dispatch"}) {
        CAPTURE(mode);
        Fixture h;
        int cancels = 0;
        auto wire = part(false, "100", true);
        h.tr->handler = [&](const std::string& method, const FeedJson&) -> RpcResult {
            if (method == "session.open") return opened();
            if (method == "order.cancel") {
                ++cancels;
                wire = part(false, "99", true, true);
                return wire;
            }
            return FeedJson{{"trades", FeedJson::array({wire})}};
        };
        auto broker = h.make(false);
        REQUIRE(broker->connect().connected);
        REQUIRE(broker->sync_open_orders({"R20"}, true).at("R20").raw_avg_fill_price == ratio("100"));
        if (mode == "duplicate")
            wire["trade"]["status"]["deals"].push_back({{"seq", "A"}, {"quantity", 4}, {"price", 99}});
        if (mode == "cancel_evidence") {
            wire = part(false, "99", true);
            wire["cancel_evidence_conflict"] = true;
        }
        const auto result = broker->cancel_order_checked("R20", {});
        CHECK_FALSE(result.ok);
        CHECK(result.price_conflict);
        CHECK(result.evidence_conflict);
        CHECK(cancels == (mode == "after_dispatch" ? 1 : 0));
        CHECK(result.dispatch == (cancels ? CancelDispatchState::Dispatched : CancelDispatchState::Unsent));
        REQUIRE(result.observed_trade);
        CHECK(result.observed_trade->status == TradeStatus::Unknown);
        CHECK_FALSE(result.observed_trade->price_corroborated);
        if (mode == "duplicate") {
            CHECK(result.observed_trade->deal_conflict);
            CHECK(result.observed_trade->deal_data_anomaly);
            CHECK_FALSE(result.observed_trade->raw_avg_fill_price);
        } else {
            CHECK(result.observed_trade->unverified_cancel);
            CHECK(result.observed_trade->cancel_evidence_conflict);
        }
    }
}

TEST_CASE("P1-02 watched Filled revisions bypass the short cache, including a synchronous first fill") {
    for (const bool tw : {true, false}) {
        for (const bool placed : {true, false}) {
            CAPTURE(tw);
            CAPTURE(placed);
            Fixture h;
            const int n = tw ? 3 : 10;
            auto wire = normalize_trade_wire(execution(tw, "Filled", n, "100"), {}, !tw);
            h.tr->handler = [&](const std::string& method, const FeedJson&) -> RpcResult {
                if (method == "session.open") return opened();
                if (method == "order.place") return wire;
                return FeedJson{{"trades", FeedJson::array({wire})}};
            };
            auto broker = h.make(tw);
            REQUIRE(broker->connect().connected);
            if (placed) {
                const auto result = broker->place_order(request(tw));
                REQUIRE(result.initial_trade);
                CHECK(result.initial_trade->status == TradeStatus::Filled);
                CHECK(result.initial_trade->raw_avg_fill_price == ratio("100"));
            } else {
                const auto first = broker->sync_open_orders({"R20"}, true).at("R20");
                CHECK(first.status == TradeStatus::Filled);
                CHECK(first.exact_cum_gross == money(tw ? "300000" : "1000"));
            }
            const auto before = h.tr->syncs.load();
            wire = normalize_trade_wire(execution(tw, "Filled", n, "99"), {}, !tw);
            const auto changed = broker->sync_open_orders_multi({"R20"}, false).at("R20").at(0);
            CHECK(changed.status == TradeStatus::Unknown);
            check_price(changed, true, false);
            CHECK(changed.exact_cum_gross == money(tw ? "297000" : "990"));
            REQUIRE(changed.deals.size() == 1);
            CHECK(changed.deals.front().exact_price == ratio("99"));
            const auto final = broker->sync_open_orders({"R20"}, false).at("R20");
            CHECK(h.tr->syncs.load() == before + 2);
            CHECK(final.status == TradeStatus::Filled);
            check_price(final, false, true);
            CHECK(final.filled_qty == request(tw).quantity);
            CHECK(final.exact_cum_gross == changed.exact_cum_gross);
            CHECK(final.exact_cum_value == changed.exact_cum_value);
            REQUIRE(final.deals.size() == 1);
            CHECK(final.deals.front().exact_price == ratio("99"));
        }
    }
}

TEST_CASE("P1-02 a push requests a validated sync even for a terminal ID and unchanged average") {
    Fixture h;
    auto tr = std::make_shared<PushTransport>();
    auto deps = h.deps();
    deps.sidecar = tr;
    std::atomic<int> triggers{0};
    ShioajiUSBroker broker(deps, h.simulated);
    REQUIRE(broker.connect().connected);
    broker.set_sync_trigger([&] { ++triggers; });
    auto raw = execution(false, "Filled", 10, "99");
    tr->wire = normalize_trade_wire(raw, {}, true);
    const auto first = broker.sync_open_orders({"R20"}, true).at("R20");
    REQUIRE(first.status == TradeStatus::Filled);
    raw["status"]["deals"] = FeedJson::array({{{"seq", "A"}, {"quantity", 5}, {"price", 98}},
                                               {{"seq", "B"}, {"quantity", 5}, {"price", 100}}});
    tr->wire = normalize_trade_wire(raw, {}, true);
    REQUIRE(tr->event);
    tr->event("evt.trades", FeedJson{{"session_id", "fixture"}, {"event", {{"quantity", 5}}}});
    REQUIRE(m3test::wait_for([&] { return triggers.load() == 1; }));
    const auto changed = broker.sync_open_orders({"R20"}, false).at("R20");
    check_price(changed, true, false);
    CHECK(changed.exact_cum_gross == first.exact_cum_gross);
    REQUIRE(changed.deals.size() == 2);
    CHECK(changed.deal_min_price == ratio("98"));
    CHECK(changed.deal_max_price == ratio("100"));
    const auto confirmed = broker.sync_open_orders({"R20"}, false).at("R20");
    CHECK(confirmed.status == TradeStatus::Filled);
    check_price(confirmed, false, true);
    CHECK(tr->polls == 3);
}

TEST_CASE("P1-02 prior-day cache entries do not absorb a new same-ID fill or corroborate its price") {
    Fixture h;
    auto old = execution(false, "Filled", 10, "98");
    old["order"]["trade_date"] = "20261214";
    auto rows = FeedJson::array({normalize_trade_wire(old, {}, true)});
    auto placed = normalize_trade_wire(execution(false, "Filled", 10, "100"), {}, true);
    h.tr->handler = [&](const std::string& method, const FeedJson&) -> RpcResult {
        if (method == "session.open") return opened();
        if (method == "order.place") return placed;
        return FeedJson{{"trades", rows}};
    };
    auto broker = h.make(false);
    REQUIRE(broker->connect().connected);
    REQUIRE(broker->sync_open_orders({"R20"}, true).at("R20").trade_date_ymd == "2026-12-14");
    const auto polls = h.tr->syncs.load();
    CHECK(broker->sync_open_orders({"R20"}, false).at("R20").raw_avg_fill_price == ratio("98"));
    CHECK(h.tr->syncs.load() == polls);
    REQUIRE(broker->place_order(request(false)).initial_trade);
    rows.push_back(normalize_trade_wire(execution(false, "Filled", 10, "99"), {}, true));
    const auto both = broker->sync_open_orders_multi({"R20"}, false).at("R20");
    REQUIRE(both.size() == 2);
    CHECK_FALSE(both[0].price_conflict);
    CHECK(both[0].raw_avg_fill_price == ratio("98"));
    check_price(both[1], true, false);
    IBroker::CancelTargetHint hint;
    hint.order_date = "2026-12-15";
    const auto found = broker->lookup_order_status_with_hint("R20", hint);
    REQUIRE(found.reason == OrderLookupReason::Found);
    REQUIRE(found.trade);
    CHECK(found.trade->status == TradeStatus::Filled);
    check_price(*found.trade, false, true);
}

TEST_CASE("P1-02 a cent correction survives equal rounded averages, values and execution extrema") {
    Fixture h;
    auto raw = execution(true, "Filled", 4, "99.00000125");
    raw["order"]["quantity"] = raw["status"]["order_quantity"] = 4;
    raw["status"]["deals"] = FeedJson::array({{{"quantity", 2}, {"price", "99"}},
                                               {{"quantity", 1}, {"price", "99.00000001"}},
                                               {{"quantity", 1}, {"price", "99.00000499"}}});
    h.tr->handler = [&](const std::string& method, const FeedJson&) -> RpcResult {
        if (method == "session.open") return opened();
        return FeedJson{{"trades", FeedJson::array({normalize_trade_wire(raw, {}, false)})}};
    };
    auto broker = h.make(true);
    REQUIRE(broker->connect().connected);
    const auto first = broker->sync_open_orders({"R20"}, true).at("R20");
    REQUIRE(first.exact_cum_gross == money("396000"));
    raw["status"]["deals"][1]["price"] = "99.00000002";
    const auto changed = broker->sync_open_orders({"R20"}, false).at("R20");
    CHECK(changed.exact_cum_gross == money("396000.01"));
    CHECK(changed.exact_cum_value == first.exact_cum_value);
    CHECK(changed.exact_avg_fill_price == first.exact_avg_fill_price);
    CHECK(changed.deal_min_price == first.deal_min_price);
    CHECK(changed.deal_max_price == first.deal_max_price);
    CHECK(changed.price_conflict);
    CHECK_FALSE(changed.deal_conflict);
    CHECK_FALSE(changed.price_corroborated);
    const auto confirmed = broker->sync_open_orders({"R20"}, false).at("R20");
    CHECK(confirmed.status == TradeStatus::Filled);
    CHECK(confirmed.price_corroborated);
    CHECK(confirmed.exact_cum_gross == changed.exact_cum_gross);
}

TEST_CASE("P1-03 a priced lot and an unpriced lot survive pending, unknown and contradictory place replies") {
    for (const bool tw : {true, false}) {
        for (const std::string state : {"PendingSubmit", "pending_submit", "no_id", "Unknown", "Submitted", "no_limit",
                                        "Rejected", "sidecar_rejected"}) {
            CAPTURE(tw);
            CAPTURE(state);
            Fixture h;
            const bool marked = state == "sidecar_rejected";
            const auto token = marked ? "Unknown" : state == "no_limit" ? "PartFilled" :
                               state == "no_id" ? "PendingSubmit" : state;
            const std::string id = state == "no_id" ? "" : "INIT";
            // The second sequence can precede the cumulative field. Its missing price vetoes the old average.
            auto raw = trade(tw, id, token, state == "PendingSubmit" ? 1 : 2);
            raw["order"]["custom_field"] = "R20";
            if (state == "no_limit") raw["order"]["price"] = 0;
            auto& detail = raw["status"];
            detail["avg_price"] = "90";
            detail["deals"] = FeedJson::array({{{"seq", "A"}, {"quantity", 1}, {"price", "90"}},
                                                {{"seq", "B"}, {"quantity", 1}, {"price", nullptr}}});
            auto wire = normalize_trade_wire(raw, {}, !tw);
            if (state == "PendingSubmit") wire["status"] = "Submitted";
            if (marked || state == "pending_submit") {
                wire["unpriced_deals_present"] = true;
                auto& status = wire["trade"]["status"];
                status["raw_avg_price"] = "90";
                status.erase("avg_price");
                status["unpriced_deals_present"] = true;
            }
            if (state == "pending_submit") {
                wire["priced_filled_qty"] = "1";
                wire["trade"]["status"]["priced_filled_qty"] = "1";
            }
            if (marked) {
                wire["deal_data_anomaly"] = true;
                wire["deal_conflict"] = true;
                auto& status = wire["trade"]["status"];
                status["raw_status"] = "Rejected";
                status["deal_data_anomaly"] = true;
                status["deal_conflict"] = true;
            }
            h.tr->handler = [&](const std::string& method, const FeedJson&) -> RpcResult {
                if (method == "session.open") return opened();
                if (method == "order.place") return wire;
                return FeedJson{{"trades", FeedJson::array()}};
            };
            auto broker = h.make(tw);
            REQUIRE(broker->connect().connected);
            const auto req = request(tw);
            const auto result = broker->place_order(req);
            CHECK(result.status == (state == "Submitted" ? OrderOutcome::Submitted : OrderOutcome::Unknown));
            CHECK(result.notional.is_positive());
            CHECK(result.broker_order_id == id);
            REQUIRE(result.initial_trade);
            const auto& row = *result.initial_trade;
            CHECK(row.broker_order_id == result.broker_order_id);
            CHECK(row.symbol == (tw ? "2330" : "AAPL"));
            CHECK(row.custom_field == "R20");
            CHECK(row.trade_date_ymd == "2026-12-15");
            CHECK(row.order_type == storage::OrderKind::Lmt);
            CHECK(row.tif == req.tif);
            CHECK(row.has_action);
            CHECK(row.action == req.action);
            CHECK(row.order_qty == req.quantity);
            CHECK_FALSE(row.identity_conflict);
            CHECK(row.unpriced_deals_present);
            CHECK(row.filled_qty == Shares::of(tw ? 2000 : 2));
            CHECK(row.priced_filled_qty == ratio(tw ? "1000" : "1"));
            CHECK(row.deals_qty == Shares::of(tw ? 1000 : 1));
            CHECK(row.deal_min_price == ratio("90"));
            CHECK(row.deal_max_price == ratio("90"));
            CHECK(row.price_is_tentative);
            CHECK_FALSE(row.exact_avg_fill_price);
            CHECK_FALSE(row.raw_avg_fill_price);
            CHECK_FALSE(row.exact_cum_gross);
            CHECK_FALSE(row.exact_cum_value);
            CHECK(row.deals.empty());
            if (token == "PendingSubmit" || token == "pending_submit") CHECK(row.status_detail == kPendingSubmit);
            if (state == "no_limit") CHECK_FALSE(row.avg_fill_price);
            if (marked) CHECK(row.deal_data_anomaly);
            if (result.status == OrderOutcome::Unknown) {
                CHECK(row.status == TradeStatus::Unknown);
                CHECK(row.unproven_working);
            }
            CHECK(h.tr->syncs.load() == 0);
        }
    }
}

TEST_CASE("P1-03 a zero-fill snapshot survives submission and immediate rejection without proving working status") {
    for (const bool tw : {true, false}) {
        Fixture h;
        FeedJson wire;
        h.tr->handler = [&](const std::string& method, const FeedJson&) -> RpcResult {
            if (method == "session.open") return opened();
            if (method == "order.place") return wire;
            return FeedJson{{"trades", FeedJson::array()}};
        };
        auto broker = h.make(tw);
        REQUIRE(broker->connect().connected);
        wire = normalize_trade_wire(trade(tw, "PENDING", "PendingSubmit"), {}, !tw);
        wire["status"] = "Submitted";
        const auto pending = broker->place_order(request(tw));
        CHECK(pending.status == OrderOutcome::Submitted);
        REQUIRE(pending.initial_trade);
        CHECK(pending.initial_trade->status == TradeStatus::Unknown);
        CHECK(pending.initial_trade->status_detail == kPendingSubmit);
        CHECK(pending.initial_trade->unproven_working);
        for (const std::string id : {"REJECT", ""}) {
            wire = normalize_trade_wire(trade(tw, id, "Rejected"), {}, !tw);
            const auto refused = broker->place_order(request(tw));
            CHECK(refused.status == OrderOutcome::Rejected);
            REQUIRE(refused.initial_trade);
            CHECK(refused.initial_trade->broker_order_id == id);
            CHECK(refused.initial_trade->status == TradeStatus::Rejected);
            CHECK(refused.initial_trade->filled_qty == Shares{});
            CHECK(refused.initial_trade->order_qty == request(tw).quantity);
        }
        wire = normalize_trade_wire(trade(tw, "OTHER", "PendingSubmit", 1), {}, !tw);
        wire["trade"]["order"]["action"] = "Sell";
        const auto unrelated = broker->place_order(request(tw));
        CHECK(unrelated.status == OrderOutcome::Unknown);
        CHECK_FALSE(unrelated.initial_trade);
    }
}

TEST_CASE("D11 sidecar restart reports restarting status instead of contradictory connected message") {
    for (const bool tw : {true, false}) {
        Fixture h;
        h.tr->handler = [&](const std::string&, const FeedJson&) -> RpcResult { return opened(); };
        auto broker = h.make(tw);
        REQUIRE(broker->connect().connected);
        h.tr->is_ready = false;
        const auto st = broker->get_status();
        CHECK_FALSE(st.connected);
        CHECK(st.degraded);
        CHECK_FALSE(st.shioaji_installed);
        CHECK(st.message.find("重啟") != std::string::npos);
        CHECK(st.message.find("已連線至") == std::string::npos);
        h.tr->is_ready = true;
        CHECK(broker->get_status().connected);
    }
}
}  // TEST_SUITE
