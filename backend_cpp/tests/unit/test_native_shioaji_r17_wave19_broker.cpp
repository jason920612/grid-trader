// Round 17, Wave R19. Scripted TW/US transport only. No broker or exchange connection.
#include "native_broker_fixture.hpp"
#include "engine/working_evidence.hpp"

using namespace gt;
using namespace gt::broker;
using namespace native_broker_fixture;
using core::Shares;
using m4a::money;
using m4a::px;
using m4a::ratio;

namespace {
BrokerTradeStatus parse(const FeedJson& status, bool tw = false, std::optional<core::Px> limit = px("105"),
                        const FeedJson& wire = {}) {
    BrokerTradeStatus row;
    row.order_qty = Shares::of(tw ? 3000 : 10);
    parse_trade_deals_and_status(wire, status, limit, tw ? 1000 : 1, !tw, wire_str(field(status, "status")), row);
    return row;
}

FeedJson poll(bool tw, const std::string& avg, bool complete, bool cancelled = false) {
    auto raw = trade(tw, "P", cancelled ? "Cancelled" : "PartFilled", 1, cancelled ? (tw ? 2 : 9) : 0);
    raw["status"]["avg_price"] = avg;
    if (complete) raw["status"]["deals"][0]["price"] = avg;
    else raw["status"]["deals"] = FeedJson::array();
    return normalize_trade_wire(raw, {}, !tw);
}

FeedJson undated(bool tw, const std::string& state) {
    auto raw = trade(tw, "REUSED", state);
    raw["order"].erase("trade_date");
    raw["status"].erase("order_datetime");
    raw["status"].erase("canonical_trade_date");
    return normalize_trade_wire(raw, {}, !tw);
}
}  // namespace

TEST_SUITE("native_shioaji.r17.wave19.broker") {
TEST_CASE("H01 an unpriced execution cannot borrow an earlier average, including when cumulative volume catches up") {
    for (const bool tw : {true, false}) {
        for (const int cumulative : {0, 1, 2}) {
            for (const bool missing : {false, true}) {
                CAPTURE(tw);
                CAPTURE(cumulative);
                CAPTURE(missing);
                FeedJson detail{{"status", "PartFilled"}, {"deal_quantity", cumulative}, {"avg_price", "90"},
                    {"deals", FeedJson::array({{{"seq", "A"}, {"quantity", 1}, {"price", "90"}},
                                               {{"seqno", "B"}, {"quantity", 1}}})}};
                if (!missing) detail["deals"][1]["price"] = 0;
                const auto row = parse(detail, tw);
                CHECK(row.filled_qty == Shares::of(tw ? 2000 : 2));
                CHECK(row.priced_filled_qty == ratio(tw ? "1000" : "1"));
                CHECK(row.unpriced_deals_present);
                CHECK(row.deal_min_price == ratio("90"));
                CHECK(row.deal_max_price == ratio("90"));
                CHECK(row.price_is_tentative);
                CHECK(row.avg_price_is_fallback);
                CHECK(row.avg_fill_price == px("105"));
                CHECK_FALSE(row.exact_avg_fill_price);
                CHECK_FALSE(row.raw_avg_fill_price);
                CHECK_FALSE(row.exact_cum_value);
                CHECK_FALSE(row.exact_cum_gross);
                CHECK_FALSE(row.deal_conflict);
                CHECK_FALSE(row.unverified_cancel);
                CHECK(row.deals.empty());

                const auto no_limit = parse(detail, tw, std::nullopt);
                CHECK(no_limit.filled_qty == row.filled_qty);
                CHECK(no_limit.status == TradeStatus::Unknown);
                CHECK(no_limit.price_is_tentative);
                CHECK_FALSE(no_limit.avg_fill_price);
                CHECK_FALSE(no_limit.exact_avg_fill_price);
                CHECK_FALSE(no_limit.unverified_cancel);

                // A later price for the same sequence fills the hole without adding shares.
                detail["deals"].push_back({{"seq", "B"}, {"quantity", 1}, {"price", "100"}});
                if (cumulative == 2) detail["avg_price"] = "95";
                const auto fixed = parse(detail, tw);
                CHECK(fixed.filled_qty == row.filled_qty);
                CHECK(fixed.priced_filled_qty == ratio(tw ? "2000" : "2"));
                CHECK_FALSE(fixed.unpriced_deals_present);
                CHECK_FALSE(fixed.price_is_tentative);
                CHECK(fixed.exact_avg_fill_price == ratio("95"));
                CHECK(fixed.exact_cum_value == money(tw ? "190000" : "190"));
                CHECK(fixed.deals.size() == 2);
            }
        }
    }
}

TEST_CASE("H01 fractional and summary-only evidence veto stale prices in both wire locations") {
    FeedJson status{{"status", "PartFilled"}, {"deal_quantity", "0.5"}, {"avg_price", "90"},
                    {"deals", FeedJson::array({{{"seq", "A"}, {"quantity", "0.5"}, {"price", "90"}},
                                               {{"seq", "B"}, {"quantity", "0.25"}, {"price", nullptr}}})}};
    const auto row = parse(status);
    CHECK(row.exact_filled_qty == ratio("0.75"));
    CHECK(row.priced_filled_qty == ratio("0.5"));
    CHECK(row.unpriced_deals_present);
    CHECK_FALSE(row.exact_avg_fill_price);
    status.erase("deals");
    status["deal_quantity"] = 2;
    const FeedJson summary{{"unpriced_deals_present", true}, {"priced_filled_qty", "1"},
                           {"deal_min_price", "90"}, {"deal_max_price", "90"}};
    const auto top = parse(status, true, px("105"), summary);
    CHECK(top.priced_filled_qty == ratio("1000"));
    CHECK(top.deal_min_price == ratio("90"));
    CHECK_FALSE(top.exact_avg_fill_price);
    status.update(summary);
    status["status"] = "Cancelled";
    status["cancel_quantity"] = 1;
    const auto terminal = parse(status, true);
    CHECK(terminal.status == TradeStatus::Unknown);
    CHECK(terminal.unverified_cancel);
    CHECK_FALSE(terminal.exact_avg_fill_price);

    const auto malformed = parse(FeedJson{{"status", "Submitted"}, {"deal_quantity", 2}, {"avg_price", "90"},
                                         {"deals", FeedJson::array({{{"seqno", "B"}}})}});
    CHECK(malformed.unpriced_deals_present);
    CHECK(malformed.deal_data_anomaly);
    CHECK_FALSE(malformed.exact_avg_fill_price);
    CHECK_FALSE(malformed.unverified_cancel);
}

TEST_CASE("H01 a cancel reply exposing a price gap invalidates a same-quantity aggregate in either order") {
    for (const bool tw : {true, false}) {
        for (const bool aggregate_first : {true, false}) {
            Fixture h;
            auto raw = trade(tw, "GAP", "PartFilled", 2);
            raw["status"]["avg_price"] = "90";
            raw["status"]["deals"] = FeedJson::array();
            const auto aggregate = normalize_trade_wire(raw, {}, !tw);
            raw["status"]["deals"] = FeedJson::array({{{"seq", "A"}, {"quantity", 1}, {"price", 90}},
                                                       {{"seq", "B"}, {"quantity", 1}}});
            const auto gap = normalize_trade_wire(raw, {}, !tw);
            h.tr->handler = [&](const std::string& method, const FeedJson&) -> RpcResult {
                if (method == "session.open") return opened();
                if (method == "order.cancel") return aggregate_first ? gap : aggregate;
                return FeedJson{{"trades", FeedJson::array({aggregate_first ? aggregate : gap})}};
            };
            auto broker = h.make(tw);
            REQUIRE(broker->connect().connected);
            const auto result = broker->cancel_order_checked("GAP", {});
            REQUIRE(result.observed_trade);
            CHECK(result.observed_exact_qty == ratio(tw ? "2000" : "2"));
            CHECK(result.observed_trade->unpriced_deals_present);
            CHECK_FALSE(result.observed_exact_avg_price);
            CHECK_FALSE(result.observed_avg_price);
            CHECK_FALSE(result.observed_trade->exact_avg_fill_price);
        }
    }
}

TEST_CASE("H02 first transition blocks cancel, next corroborating poll clears it and allows dispatch") {
    for (const bool tw : {true, false}) {
        for (const bool complete : {false, true}) {
            CAPTURE(tw);
            CAPTURE(complete);
            Fixture h;
            int cancels = 0;
            auto wire = poll(tw, "100", complete);
            h.tr->handler = [&](const std::string& method, const FeedJson&) -> RpcResult {
                if (method == "session.open") return opened();
                if (method == "order.cancel") {
                    ++cancels;
                    wire = poll(tw, "99", true, true);
                    wire["cancel_dispatched"] = true;
                    return wire;
                }
                return FeedJson{{"trades", FeedJson::array({wire})}};
            };
            auto broker = h.make(tw);
            REQUIRE(broker->connect().connected);
            const auto first = broker->sync_open_orders({"P"}, true).at("P");
            CHECK(first.raw_avg_fill_price == ratio("100"));
            CHECK_FALSE(first.price_corroborated);
            wire = poll(tw, "99", complete);
            const auto blocked = broker->cancel_order_checked("P", {});
            CHECK(blocked.dispatch == CancelDispatchState::Unsent);
            CHECK(blocked.price_conflict);
            CHECK(cancels == 0);
            REQUIRE(blocked.observed_trade);
            CHECK(blocked.observed_trade->raw_avg_fill_price == ratio("99"));
            CHECK_FALSE(blocked.observed_trade->price_corroborated);
            CHECK_FALSE(blocked.observed_trade->unverified_cancel);
            CHECK_FALSE(blocked.observed_trade->cancel_evidence_conflict);
            const auto coherent = broker->sync_open_orders({"P"}, false).at("P");
            CHECK(coherent.status == TradeStatus::PartiallyFilled);
            CHECK(coherent.exact_avg_fill_price == ratio("99"));
            CHECK(coherent.price_corroborated);
            CHECK_FALSE(coherent.price_conflict);
            CHECK_FALSE(coherent.deal_conflict);
            CHECK_FALSE(coherent.unverified_cancel);
            CHECK(engine::is_affirmatively_working_trade(coherent));
            const auto again = broker->sync_open_orders({"P"}, true).at("P");
            CHECK(again.price_corroborated);
            CHECK_FALSE(again.price_conflict);
            const auto ok = broker->cancel_order_checked("P", {});
            CHECK(ok.dispatch == CancelDispatchState::Dispatched);
            CHECK(cancels == 1);
            CHECK_FALSE(ok.price_conflict);
            CHECK(ok.ok);
        }
    }
}

TEST_CASE("H02 flip-flops and incomplete reports cannot corroborate a disputed same-day price") {
    Fixture h;
    auto wire = poll(false, "100", false);
    h.tr->handler = [&](const std::string& method, const FeedJson&) -> RpcResult {
        if (method == "session.open") return opened();
        return FeedJson{{"trades", FeedJson::array({wire})}};
    };
    auto broker = h.make(false);
    REQUIRE(broker->connect().connected);
    const auto sync = [&] { return broker->sync_open_orders({"P"}, true).at("P"); };
    CHECK_FALSE(sync().price_conflict);
    for (const auto* avg : {"99", "100", "99"}) {
        wire = poll(false, avg, false);
        const auto changed = sync();
        CHECK(changed.status == TradeStatus::Unknown);
        CHECK(changed.price_conflict);
        CHECK(changed.raw_avg_fill_price == ratio(avg));
        CHECK_FALSE(changed.price_corroborated);
        CHECK_FALSE(changed.unverified_cancel);
    }
    wire["trade"]["status"]["deals"] = FeedJson::array({{{"seq", "A"}, {"quantity", 1}, {"price", 0}}});
    const auto unpriced = sync();
    CHECK(unpriced.price_conflict);
    CHECK_FALSE(unpriced.price_corroborated);
    CHECK_FALSE(unpriced.raw_avg_fill_price);
    wire = poll(false, "99", false);
    CHECK(sync().price_conflict);
    wire = poll(false, "99", true);
    const auto restored = sync();
    CHECK(restored.price_corroborated);
    CHECK_FALSE(restored.price_conflict);
    CHECK(restored.exact_cum_value == money("99"));
    wire["trade"]["status"]["avg_price"] = "101";
    const auto contradictory = sync();
    CHECK(contradictory.price_conflict);
    CHECK_FALSE(contradictory.price_corroborated);
    CHECK_FALSE(contradictory.raw_avg_fill_price);
}

TEST_CASE("M01 unordered executions preserve both extremes and exact aggregate, including sub-tick differences") {
    for (const bool precise : {true, false}) {
        const auto* low = precise ? "99.99999999" : "99";
        const auto* high = precise ? "100.00000001" : "101";
        auto raw = trade(false, "M01", "Filled", 10);
        raw["order"]["action"] = "Sell";
        raw["order"]["price"] = "100";
        raw["status"]["avg_price"] = "100";
        raw["status"]["deals"] = FeedJson::array({{{"quantity", 5}, {"price", high}, {"ts", 1733272862}},
                                                  {{"quantity", 5}, {"price", low}}});
        auto wire = normalize_trade_wire(raw, {}, true);
        CHECK(wire.at("deal_min_price") == low);
        CHECK(wire.at("deal_max_price") == high);
        const auto& detail = wire.at("trade").at("status");
        const auto row = parse(detail, false, px("100"), wire);
        CHECK(row.deals.empty());
        CHECK_FALSE(row.deal_conflict);
        CHECK(row.exact_avg_fill_price == ratio("100"));
        CHECK(row.exact_cum_value == money("1000"));
        CHECK(row.priced_filled_qty == ratio("10"));
        REQUIRE(row.deal_min_price == ratio(low));
        REQUIRE(row.deal_max_price == ratio(high));
        CHECK(*row.deal_min_price < ratio("100"));
        CHECK(*row.deal_max_price > ratio("100"));
        wire["deal_min_price"] = "100";
        const auto inconsistent = parse(detail, false, px("100"), wire);
        CHECK(inconsistent.deal_data_anomaly);
        CHECK_FALSE(inconsistent.exact_avg_fill_price);
        CHECK_FALSE(inconsistent.unverified_cancel);
    }
}

TEST_CASE("M04 sim can reuse an undated rejected id after restart before first sync, retaining other guards") {
    for (const bool tw : {true, false}) {
        for (const std::string mode : {"restart", "reconnect", "same_session", "uncertain", "working", "dated"}) {
            CAPTURE(tw);
            CAPTURE(mode);
            Fixture h;
            auto reply = mode == "dated" ? normalize_trade_wire(trade(tw, "REUSED", "Rejected"), {}, !tw)
                                          : undated(tw, mode == "working" ? "Submitted" : "Rejected");
            if (mode == "uncertain") reply["trade"]["status"]["malformed_deals"] = true;
            h.tr->handler = [&](const std::string& method, const FeedJson&) -> RpcResult {
                if (method == "session.open") return opened();
                if (method == "order.place") return reply;
                return FeedJson{{"trades", FeedJson::array({reply})}};
            };
            auto broker = h.make(tw);
            REQUIRE(broker->connect().connected);
            const auto before = h.tr->syncs.load();
            const auto placed = broker->place_order(request(tw));
            REQUIRE(placed.broker_order_id == "REUSED");
            REQUIRE(placed.status == (mode == "working" ? OrderOutcome::Submitted :
                                      mode == "uncertain" ? OrderOutcome::Unknown : OrderOutcome::Rejected));
            REQUIRE(h.tr->syncs.load() == before);
            reply = mode == "dated" ? normalize_trade_wire(trade(tw, "REUSED"), {}, !tw) : undated(tw, "Submitted");
            reply["trade"]["order"]["action"] = "Sell";
            const auto generation = broker->session_generation();
            if (mode == "reconnect") {
                broker->disconnect();
                REQUIRE(broker->connect().connected);
            } else if (mode != "same_session") {
                ++h.tr->process;
                broker->on_sidecar_restarted();
                REQUIRE(m3test::wait_for([&] { return broker->resync_count() == 1; }));
            }
            if (mode != "same_session") CHECK(broker->session_generation() > generation);
            const auto current = broker->get_order_status("REUSED");
            REQUIRE(current);
            const bool reused = mode == "restart" || mode == "reconnect";
            CHECK(current->identity_conflict == !reused);
            CHECK(current->status == (reused ? TradeStatus::Submitted : TradeStatus::Unknown));
            if (reused) {
                auto req = request(tw);
                req.action = core::Action::Sell;
                CHECK(broker->place_order(req).status == OrderOutcome::Submitted);
            }
        }
    }
}

TEST_CASE("M05 a working deal anomaly blocks booking until a fresh poll, independently of cancel ambiguity") {
    for (const bool tw : {true, false}) {
        Fixture h;
        auto raw = trade(tw, "BAD");
        raw["status"]["deals"] = FeedJson::array({{{"quantity", "bad"}, {"price", "99"}}});
        auto wire = normalize_trade_wire(raw, {}, !tw);
        enforce_cancel_evidence_on_wire(wire, raw, !tw, {}, nullptr, true);
        CHECK(wire.at("deal_data_anomaly") == true);
        CHECK_FALSE(wire.contains("unverified_cancel"));
        h.tr->handler = [&](const std::string& method, const FeedJson&) -> RpcResult {
            if (method == "session.open") return opened();
            return FeedJson{{"trades", FeedJson::array({wire})}};
        };
        auto broker = h.make(tw);
        REQUIRE(broker->connect().connected);
        const auto bad = broker->sync_open_orders({"BAD"}, true).at("BAD");
        CHECK(bad.status == TradeStatus::Unknown);
        CHECK(bad.deal_data_anomaly);
        CHECK(bad.deal_conflict);
        CHECK(bad.unproven_working);
        CHECK_FALSE(bad.unverified_cancel);
        CHECK_FALSE(engine::is_affirmatively_working_trade(bad));
        wire = normalize_trade_wire(trade(tw, "BAD"), {}, !tw);
        const auto healthy = broker->sync_open_orders({"BAD"}, false).at("BAD");
        CHECK(healthy.status == TradeStatus::Submitted);
        CHECK_FALSE(healthy.deal_data_anomaly);
        CHECK_FALSE(healthy.deal_conflict);
        CHECK_FALSE(healthy.unverified_cancel);
        CHECK(engine::is_affirmatively_working_trade(healthy));
        for (const auto* token : {"PendingCancel", "Cancelled", "Expired", "CancelUnknown"}) {
            raw["status"]["status"] = token;
            wire = normalize_trade_wire(raw, {}, !tw);
            const auto mixed = broker->sync_open_orders({"BAD"}, true).at("BAD");
            CHECK(mixed.deal_data_anomaly);
            CHECK(mixed.unverified_cancel);
            CHECK(mixed.status == TradeStatus::Unknown);
        }
    }
}
}  // TEST_SUITE
