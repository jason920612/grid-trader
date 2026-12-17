// Round 16, Wave R18. Exercise the same Python transport boundary used by production.
#include "native_broker_fixture.hpp"
#include "engine/tentative_price.hpp"
#include "engine/working_evidence.hpp"
#include "market/status_map.hpp"

using namespace gt;
using namespace gt::broker;
using namespace native_broker_fixture;
using core::Shares;
using m4a::px;
using m4a::ratio;

namespace {
FeedJson aggregate(bool tw, std::string id, std::string state, std::string qty, std::string avg) {
    auto raw = trade(tw, id, state);
    raw["order"]["price"] = "100.0000";
    raw["status"]["deal_quantity"] = qty;
    raw["status"]["avg_price"] = avg;
    return normalize_trade_wire(raw, {}, !tw);
}
}  // namespace

TEST_SUITE("native_shioaji.r16.wave18.broker") {
TEST_CASE("P1-01 TW and US execution evidence survives display rounding with empty, partial and complete deals") {
    for (const bool tw : {true, false}) {
        Fixture h;
        FeedJson reply;
        h.tr->handler = [&](const std::string& method, const FeedJson&) -> RpcResult {
            if (method == "session.open") return opened();
            return FeedJson{{"trades", FeedJson::array({reply})}};
        };
        auto broker = h.make(tw);
        REQUIRE(broker->connect().connected);
        for (const bool buy : {true, false}) {
            const std::string price = buy ? "100.00001" : "99.99999";
            const std::string id = buy ? "BUY" : "SELL";
            for (int n : {0, 1, 2}) {
                CAPTURE(tw);
                CAPTURE(price);
                CAPTURE(n);
                reply = aggregate(tw, id, "PartFilled", "2", price);
                reply["trade"]["order"]["action"] = buy ? "Buy" : "Sell";
                for (int i = 0; i < n; ++i)
                    reply["trade"]["status"]["deals"].push_back({{"seq", std::to_string(i)}, {"quantity", 1}, {"price", price}});
                const auto row = broker->get_order_status(id);
                REQUIRE(row);
                CHECK(row->status == TradeStatus::PartiallyFilled);
                CHECK(row->filled_qty == Shares::of(tw ? 2000 : 2));
                REQUIRE(row->avg_fill_price == px("100"));
                CHECK(row->exact_avg_fill_price == ratio(price.c_str()));
                const auto order = m4a::draft(row->symbol, row->action, row->order_qty.count(), "100.0000");
                CHECK_FALSE(engine::within_limit(order, *row->avg_fill_price, row->filled_qty,
                                                 row->exact_cum_value, row->exact_cum_gross, row->exact_avg_fill_price));
                CHECK(row->exact_cum_gross.has_value() == (n == 2));
                CHECK_FALSE(row->avg_price_is_fallback);
                CHECK_FALSE(row->unproven_working);
                CHECK(engine::is_affirmatively_working_trade(*row));
            }
        }
    }
}

TEST_CASE("P1-01 TW equal quantities retain sub-tick conflicts through sync and checked cancellation") {
    for (const bool cancel : {false, true}) {
        Fixture h;
        auto reply = aggregate(true, "TW", "PartFilled", "1", cancel ? "100.00004" : "100.0000");
        auto changed = aggregate(true, "TW", "PartFilled", "1", cancel ? "100.0000" : "100.00004");
        h.tr->handler = [&](const std::string& method, const FeedJson&) -> RpcResult {
            if (method == "session.open") return opened();
            if (method == "order.cancel") return changed;
            return FeedJson{{"trades", FeedJson::array({reply})}};
        };
        auto broker = h.make(true);
        REQUIRE(broker->connect().connected);
        if (cancel) {
            const auto out = broker->cancel_order_checked("TW", {});
            CHECK_FALSE(out.ok);
            REQUIRE(out.observed_trade);
            CHECK(out.observed_trade->status == TradeStatus::Unknown);
            CHECK(out.observed_trade->price_conflict);
            CHECK(out.observed_exact_qty == ratio("1000"));
            CHECK(out.observed_exact_avg_price == ratio("100.00004"));
            CHECK(out.observed_exact_avg_price == out.observed_trade->exact_avg_fill_price);
            CHECK(out.evidence_conflict);
            CHECK(out.price_conflict);
        } else {
            const auto first = broker->get_order_status("TW");
            REQUIRE(first);
            REQUIRE(first->status == TradeStatus::PartiallyFilled);
            reply = changed;
            const auto row = broker->get_order_status("TW");
            REQUIRE(row);
            CHECK(row->status == TradeStatus::Unknown);
            CHECK(row->price_conflict);
            CHECK(row->exact_avg_fill_price == ratio("100.00004"));
        }
    }
}

TEST_CASE("P1-05 partial status needs an execution, including when hidden behind a normalized status") {
    for (const bool tw : {true, false}) {
        Fixture h;
        FeedJson reply;
        h.tr->handler = [&](const std::string& method, const FeedJson&) -> RpcResult {
            if (method == "session.open") return opened();
            if (method == "order.place") return reply;
            return FeedJson{{"trades", FeedJson::array({reply})}};
        };
        auto broker = h.make(tw);
        REQUIRE(broker->connect().connected);
        for (const std::string partial : {"PartFilled", "PartiallyFilled", "OrderStatus.Part_Filled"}) {
            CAPTURE(partial);
            CHECK(market::map_shioaji_status(partial, {}, Shares::of(10)) == core::OrderStatus::Unknown);
            CHECK(market::map_shioaji_status(partial, Shares::of(1), Shares::of(10)) == core::OrderStatus::PartiallyFilled);
            for (int mode : {0, 1, 2, 3, 4}) {
                CAPTURE(mode);
                reply = aggregate(tw, "P", mode < 2 ? partial : "Submitted", "0", "100");
                if (mode == 1) reply["status"] = "Submitted";
                if (mode == 2) reply["trade"]["status"]["raw_status"] = partial;
                if (mode == 3) reply["raw_status"] = partial;
                if (mode == 4) {
                    reply["status"] = reply["trade"]["status"]["status"] = "Unknown";
                    reply["trade"]["status"]["raw_status"] = partial;
                    reply["unproven_working"] = true;
                }
                const auto placed = broker->place_order(request(tw));
                CHECK(placed.status == OrderOutcome::Unknown);
                REQUIRE(placed.initial_trade);
                CHECK(placed.initial_trade->status == TradeStatus::Unknown);
                CHECK(placed.initial_trade->status_detail == kPartialWithoutFill);
                CHECK(placed.initial_trade->unproven_working);
                const auto bad = broker->sync_open_orders({"P"}, true).at("P");
                CHECK(bad.status == TradeStatus::Unknown);
                CHECK(bad.unproven_working);
                CHECK(bad.status_detail == kPartialWithoutFill);
                CHECK_FALSE(bad.deal_conflict);
                CHECK_FALSE(bad.unverified_cancel);
                CHECK_FALSE(engine::is_affirmatively_working_trade(bad));
                CHECK_FALSE(bad.exact_avg_fill_price);

                // An identified execution can precede the cumulative field. The next poll must bypass the stale cache.
                reply = aggregate(tw, "P", partial, "0", "100");
                reply["trade"]["status"]["deals"] = FeedJson::array({{{"seq", "A"}, {"quantity", 1}, {"price", "100"}}});
                const auto good = broker->sync_open_orders({"P"}, false).at("P");
                CHECK(good.status == TradeStatus::PartiallyFilled);
                CHECK(good.filled_qty == Shares::of(tw ? 1000 : 1));
                CHECK(engine::is_affirmatively_working_trade(good));
                CHECK_FALSE(good.deal_conflict);
            }
        }
    }
}

TEST_CASE("P1-05 H02 an exact US half share is preserved and cannot authorize EOD rollover") {
    for (bool from_deals : {false, true}) {
        const auto qty = from_deals ? "0" : "0.5";
        FeedJson status{{"deal_quantity", qty}, {"avg_price", "100.00000001"}};
        if (from_deals) status["deals"] = FeedJson::array({{{"seq", "A"}, {"quantity", "0.5"}, {"price", "100.00000001"}}});
        BrokerTradeStatus row;
        row.order_qty = Shares::of(10);
        parse_trade_deals_and_status({}, status, {}, 1, true, "PartFilled", row);
        CHECK(row.status == TradeStatus::PartiallyFilled);
        CHECK(row.filled_qty == Shares{});
        CHECK(row.has_fractional_fill);
        CHECK(row.exact_filled_qty == ratio("0.5"));
        CHECK(row.exact_avg_fill_price == ratio("100.00000001"));
        CHECK_FALSE(row.unproven_working);
        CHECK_FALSE(row.deal_conflict);
        CHECK_FALSE(engine::is_affirmatively_working_trade(row));
    }
}

TEST_CASE("P2-01 place and later reports check every supplied term against the submitted order") {
    for (const bool tw : {false, true}) {
        Fixture h;
        FeedJson reply;
        h.tr->handler = [&](const std::string& method, const FeedJson&) -> RpcResult {
            if (method == "session.open") return opened();
            if (method == "order.place") return reply;
            return FeedJson{{"trades", FeedJson::array({reply})}};
        };
        auto broker = h.make(tw);
        REQUIRE(broker->connect().connected);
        auto req = request(tw);
        req.tif = tw ? TifType::Day : TifType::Rod;
        for (const std::string id : {"undated", "quantity", "symbol", "action"}) {
            CAPTURE(tw);
            CAPTURE(id);
            const auto original = normalize_trade_wire(trade(tw, id), {}, !tw);
            reply = original;
            if (id == "undated") {
                reply["trade"]["order"].erase("trade_date");
                reply["trade"]["status"].erase("canonical_trade_date");
            }
            if (id == "quantity") reply["trade"]["order"]["quantity"] = 2;
            if (id == "symbol") reply["trade"]["contract"]["code"] = tw ? "2317" : "MSFT";
            if (id == "action") reply["trade"]["order"]["action"] = "Sell";
            const auto dispatch = broker->place_order(req);
            CHECK(dispatch.status == (id == "undated" ? OrderOutcome::Submitted : OrderOutcome::Unknown));
            REQUIRE(dispatch.initial_trade.has_value() == (id == "undated"));
            if (dispatch.initial_trade) CHECK(dispatch.initial_trade->trade_date_ymd.empty());
            reply = original;
            reply["trade"]["order"]["time_in_force"] = tw ? "FOK" : "ATC";
            const auto wrong_tif = broker->get_order_status(id);
            REQUIRE(wrong_tif);
            CHECK(wrong_tif->status == TradeStatus::Unknown);
            CHECK(wrong_tif->identity_conflict);
            reply = original;
            CHECK(broker->sync_open_orders({id}, false).at(id).status == TradeStatus::Submitted);
        }
        for (const std::string key : {"price_type", "time_in_force", "order_type", "tif"}) {
            CAPTURE(tw);
            CAPTURE(key);
            for (const std::string state : {"Submitted", "PartFilled", "Rejected", "no_id"}) {
                CAPTURE(state);
                const auto id = state == "no_id" ? std::string{} : key + state;
                const auto original = normalize_trade_wire(trade(tw, id, state == "no_id" ? "Failed" : state,
                                                                  state == "PartFilled" ? 1 : 0), {}, !tw);
                reply = original;
                reply["trade"]["order"][key] = key == "price_type" || key == "order_type" ? "MKT" : (tw ? "IOC" : "ATC");
                const auto bad = broker->place_order(req);
                CHECK(bad.status == OrderOutcome::Unknown);
                CHECK(bad.notional.is_positive());
                CHECK_FALSE(bad.initial_trade);
                if (id.empty()) continue;
                CHECK(bad.broker_order_id == id);
                const auto repeated = broker->get_order_status(id);
                REQUIRE(repeated);
                CHECK(repeated->identity_conflict);
                CHECK(repeated->status == TradeStatus::Unknown);
                reply = original;
                const auto clean = broker->sync_open_orders({id}, false).at(id);
                CHECK_FALSE(clean.identity_conflict);
                CHECK(clean.status != TradeStatus::Unknown);
            }
        }
        reply = normalize_trade_wire(trade(tw, "clean"), {}, !tw);
        auto& order = reply["trade"]["order"];
        order["price_type"] = " lMt ";
        order["time_in_force"] = tw ? "day" : "rod";
        order["order_type"] = tw ? "OrderType.ROD" : "day";
        order["action"] = "b";
        reply["trade"]["contract"]["code"] = tw ? "2330.tw" : "aapl";
        const auto placed = broker->place_order(req);
        REQUIRE(placed.initial_trade);
        CHECK(placed.initial_trade->order_type == storage::OrderKind::Lmt);
        CHECK(placed.initial_trade->tif == (tw ? TifType::Rod : TifType::Day));
        order.erase("price_type");
        order.erase("time_in_force");
        order.erase("order_type");
        CHECK(broker->place_order(req).status == OrderOutcome::Submitted);
        order["order_type"] = "MKT";
        const auto switched = broker->get_order_status("clean");
        REQUIRE(switched);
        CHECK(switched->identity_conflict);
        order["trade_date"] = "20261216";
        reply["trade"]["status"].erase("canonical_trade_date");
        const auto next_day = broker->get_order_status("clean");
        REQUIRE(next_day);
        CHECK_FALSE(next_day->identity_conflict);

        if (tw) {
            req.tif = TifType::Ioc;
            req.order_type = core::OrderType::Mkt;
            req.limit_price.reset();
        } else {
            req.order_type = core::OrderType::Atc;
        }
        reply = normalize_trade_wire(trade(tw, "aliases"), {}, !tw);
        auto& legacy = reply["trade"]["order"];
        legacy.erase("time_in_force");
        legacy["order_type"] = tw ? "ioc" : "atc";
        legacy["price_type"] = tw ? "mkt" : "lmt";
        const auto accepted = broker->place_order(req);
        REQUIRE(accepted.initial_trade);
        CHECK(accepted.initial_trade->tif == (tw ? TifType::Ioc : TifType::Atc));
        CHECK(accepted.initial_trade->order_type == (tw ? storage::OrderKind::Mkt : storage::OrderKind::Lmt));
    }
}
}  // TEST_SUITE
