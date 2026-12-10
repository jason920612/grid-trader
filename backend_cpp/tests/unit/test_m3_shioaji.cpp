// M3 ShioajiTWBroker / ShioajiUSBroker against the REAL fake_sidecar.py child process (sim tier):
//   TW: S account, v2 StockInfo disposition, Common + IntradayOdd tick / bidask streams into the QuoteBoard (odd-lot
//   prints never move the common price, simtrade rejected), shares <-> lots on the wire, fills / partial fills,
//   Inactive -> unknown (inactive_pending), place timeout -> OrderOutcome::Unknown and never re-sent,
//   ValidationError -> unknown, maintenance block, reserve_stock ok / status=False, simulation -> balance / yd unknown,
//   sidecar crash -> watchdog restart -> session re-opened + FULL order.sync.
//   US: H account, whole shares, BUY MKT refused, H-account filter of list_trades, cancel with the second check,
//   fractional positions; TW + US share one sidecar session (SessionPool refcount 2).
#include "doctest_include.hpp"

#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"
#include "m3_env.hpp"
#include "m3_mock_http.hpp"

using namespace gt;
using namespace gt::broker;

namespace {

core::Px px(const char* s) { return core::parse_px(s).value(); }

FeedJson obj(std::initializer_list<std::pair<const char*, FeedJson>> kv) {
    FeedJson j = FeedJson::object();
    for (const auto& [k, v] : kv) j[k] = v;
    return j;
}

BrokerOrderRequest order(const char* sym, core::Action a, std::int64_t qty, const char* limit,
                         core::OrderType ot = core::OrderType::Lmt, TifType tif = TifType::Day) {
    BrokerOrderRequest r;
    r.symbol = core::Symbol(sym);
    r.action = a;
    r.quantity = core::Shares::of(qty);
    r.order_type = ot;
    r.tif = tif;
    if (limit != nullptr) r.limit_price = core::OrderPx::snap(px(limit), px("0.01"), core::Round::HalfEven).value();
    return r;
}

struct Env {
    m3test::MockHttp http;
    core::SystemClock clock;
    market::TwseCalendarRegistry cal;
    market::QuoteBoard board;
    SessionPool pool;
    feeds::MarketDataProvider md_tw{feeds::MdpOptions{core::Market::TW, 60'000, true, false}, http, clock, cal};
    feeds::MarketDataProvider md_us{feeds::MdpOptions{core::Market::US, 60'000, true, false}, http, clock, cal};
    std::shared_ptr<SidecarSupervisor> sup = std::make_shared<SidecarSupervisor>(m3test::sim_supervisor(400), clock);
    ShioajiCredentials creds{"FAKE-KEY", "FAKE-SECRET", "", "", "", true};
    std::int64_t place_calls() {
        return sup->call("fake.state", FeedJson::object())->at("place_calls").get<std::int64_t>();
    }
    void configure(FeedJson cfg) { REQUIRE(sup->call("fake.configure", std::move(cfg)).has_value()); }
    void inject(FeedJson f) { REQUIRE(sup->call("fake.inject", std::move(f)).has_value()); }
};

std::optional<BrokerTradeStatus> wait_status(IBroker& b, const std::string& id, TradeStatus want) {
    std::optional<BrokerTradeStatus> st;
    m3test::wait_for([&] {
        st = b.get_order_status(id);
        return st && st->status == want;
    });
    return st;
}

}  // namespace

TEST_SUITE("m3.shioaji") {
    TEST_CASE("TW broker end to end against the fake sidecar") {
        Env e;
        const auto hello = e.sup->start();
        REQUIRE_MESSAGE(hello.has_value(), (hello ? std::string() : hello.error()));
        ShioajiTWBroker tw(ShioajiDeps{e.sup, e.md_tw, e.board, e.clock, e.cal, e.pool}, e.creds);
        const auto st = tw.connect();
        REQUIRE_MESSAGE(st.connected, st.message);
        CHECK(st.account_id == "S-****0001");
        CHECK(tw.broker_type() == core::BrokerType::ShioajiTwSim);
        CHECK(tw.applies_sinopac_maintenance_silence());
        CHECK(tw.get_status().ca_expire_at == std::optional<std::string>("2027-12-31"));
        // ---- v2 StockInfo disposition
        e.configure(obj({{"disposition", obj({{"2317", obj({{"disposition_level", 2}, {"disposition_prepay_ratio", "1"}})}})}}));
        const auto d = tw.get_disposition_info("2317.TW");
        REQUIRE(d.has_value());
        CHECK(d->level == 2);
        CHECK(d->needs_prepay(core::Shares::of(1)));
        CHECK_FALSE(tw.get_disposition_info("2330").has_value());
        // ---- streams: Common and IntradayOdd boards are separate; simtrade rejected
        CHECK(tw.sync_subscriptions({"2330"}, {}, {"2317"}) == 2);
        CHECK(tw.subscribed_odd() == std::set<std::string>{"2317"});
        CHECK(tw.get_status().subscribed_count == 4);
        const std::string sid = tw.session_id();
        e.inject(obj({{"fault", "push_tick"}, {"session_id", sid}, {"code", "0050"}, {"close", "199.85"}}));
        e.inject(obj({{"fault", "push_tick"}, {"session_id", sid}, {"code", "0050"}, {"close", "210.5"}, {"intraday_odd", true}}));
        REQUIRE(m3test::wait_for([&] {
            const auto c = e.board.snapshot(core::Symbol("0050"), core::OrderLot::Common);
            const auto o = e.board.snapshot(core::Symbol("0050"), core::OrderLot::IntradayOdd);
            return c && o && c->has_trade && o->has_trade;
        }));
        CHECK(e.board.snapshot(core::Symbol("0050"), core::OrderLot::Common)->last == px("199.85"));
        CHECK(e.board.snapshot(core::Symbol("0050"), core::OrderLot::IntradayOdd)->last == px("210.5"));
        CHECK(tw.get_quote("0050").price == px("199.85"));  // the odd-lot print never moved the common quote
        CHECK(tw.get_odd_lot_quote("0050")->last == px("210.5"));
        const auto rejected_before = e.board.rejected_simtrade();
        e.inject(obj({{"fault", "push_tick"}, {"session_id", sid}, {"code", "0050"}, {"close", "250"}, {"simtrade", true}}));
        REQUIRE(m3test::wait_for([&] { return e.board.rejected_simtrade() > rejected_before; }));
        CHECK(e.board.snapshot(core::Symbol("0050"), core::OrderLot::Common)->last == px("199.85"));
        e.inject(obj({{"fault", "push_bidask"}, {"session_id", sid}, {"code", "2317"}, {"intraday_odd", true}}));
        REQUIRE(m3test::wait_for([&] { const auto q = tw.get_odd_lot_quote("2317"); return q && q->bid1.has_value(); }));
        CHECK(tw.get_odd_lot_quote("2317")->bid1 == px("211"));
        CHECK(tw.quote_liveness("2330")->stream_alive);
        // ---- orders: shares on the interface, lots on the wire
        auto r = tw.place_order(order("2330", core::Action::Buy, 2000, "2255"));
        REQUIRE_MESSAGE(r.status == OrderOutcome::Submitted, r.message);
        CHECK(r.message.find("整股") != std::string::npos);
        auto s = wait_status(tw, r.broker_order_id, TradeStatus::Filled);
        REQUIRE(s.has_value());
        CHECK(s->order_qty == core::Shares::of(2000));
        CHECK(s->filled_qty == core::Shares::of(2000));
        CHECK(s->avg_fill_price == px("2255"));
        bool lots_on_wire = false;
        const auto synced = e.sup->call("order.sync", obj({{"session_id", sid}}));  // keep the result alive
        REQUIRE(synced.has_value());
        for (const auto& t : synced->at("trades")) {
            if (t["order_id"] == r.broker_order_id) lots_on_wire = t["trade"]["order"]["quantity"] == 2 && t["trade"]["order"]["order_lot"] == "Common";
        }
        CHECK(lots_on_wire);
        r = tw.place_order(order("2330", core::Action::Buy, 37, "2255"));
        REQUIRE(r.status == OrderOutcome::Submitted);
        s = wait_status(tw, r.broker_order_id, TradeStatus::Filled);
        REQUIRE(s.has_value());
        CHECK(s->order_qty == core::Shares::of(37));
        CHECK(tw.place_order(order("2330", core::Action::Buy, 1500, "2255")).message.find("請分兩筆送出") != std::string::npos);
        CHECK(tw.place_order(order("2330", core::Action::Buy, 10, nullptr, core::OrderType::Mkt)).status == OrderOutcome::Rejected);
        CHECK(tw.place_order(order("2330", core::Action::Buy, 1000, "2255", core::OrderType::Lmt, TifType::Atc)).status == OrderOutcome::Rejected);
        // partial fill, then cancel the rest (second verification sees the cancel)
        e.configure(obj({{"order_mode", "partial_stay"}, {"partial_fills", FeedJson::array({1})}}));
        r = tw.place_order(order("2330", core::Action::Buy, 3000, "2255"));
        s = wait_status(tw, r.broker_order_id, TradeStatus::PartiallyFilled);
        REQUIRE(s.has_value());
        CHECK(s->filled_qty == core::Shares::of(1000));
        const auto cancelled = tw.cancel_order(r.broker_order_id);
        CHECK(cancelled.first);
        CHECK(cancelled.second == "永豐台股已確認撤銷委託單 " + r.broker_order_id);
        // Inactive -> submitted placement, unknown / inactive_pending status (never cancelled)
        e.configure(obj({{"order_mode", "inactive"}}));
        r = tw.place_order(order("2330", core::Action::Sell, 1000, "2300"));
        CHECK(r.status == OrderOutcome::Submitted);
        s = tw.get_order_status(r.broker_order_id);
        REQUIRE(s.has_value());
        CHECK(s->status == TradeStatus::Unknown);
        CHECK(s->status_detail == "inactive_pending");
        // timeout -> Unknown, exactly one request reached the sidecar, nothing re-sent
        e.configure(obj({{"order_mode", "timeout"}}));
        const auto calls = e.place_calls();
        r = tw.place_order(order("2330", core::Action::Buy, 1000, "2255"));
        CHECK(r.status == OrderOutcome::Unknown);
        CHECK(r.message.find("可能已送達") != std::string::npos);
        CHECK(r.notional.is_positive());
        std::this_thread::sleep_for(std::chrono::milliseconds(1'000));
        CHECK(e.place_calls() == calls + 1);
        e.configure(obj({{"order_mode", "sdk_validation_error"}}));
        CHECK(tw.place_order(order("2330", core::Action::Buy, 1000, "2255")).status == OrderOutcome::Unknown);
        // reserve_stock success and ReserveOrderResp(status=false)
        CHECK(tw.reserve_stock("2317", core::Shares::of(1000)).first);
        e.configure(obj({{"reserve_mode", "fail"}}));
        CHECK(tw.reserve_stock("2317", core::Shares::of(1000)) == std::make_pair(false, std::string("處置股預收券遭拒：預收券數量不足 (fake)")));
        // simulation: balance unknown, yd unknown
        e.configure(obj({{"balance_status", "Unfetch"}}));
        CHECK_FALSE(tw.get_account_balance().has_value());
        const auto pos = tw.list_positions();
        REQUIRE(pos.has_value());
        REQUIRE(pos->size() == 1U);
        CHECK((*pos)[0].quantity == core::Shares::of(2000));
        CHECK_FALSE((*pos)[0].yd_quantity.has_value());
        // maintenance: rejected with the code, then blocked locally (no request) for 60 s
        e.configure(obj({{"order_mode", "sdk_maintenance"}}));
        r = tw.place_order(order("2330", core::Action::Buy, 1000, "2255"));
        CHECK(r.error_code == BrokerErrorCode::SystemMaintenance);
        const auto before_block = e.place_calls();
        CHECK(tw.place_order(order("2330", core::Action::Buy, 1000, "2255")).message == "永豐系統維護中（未送達交易所，稍後自動重試）");
        CHECK(e.place_calls() == before_block);
        // crash: watchdog restart -> session re-opened -> FULL order.sync
        e.configure(obj({{"order_mode", "fill"}}));
        e.sup->kill_process_for_test();
        REQUIRE(m3test::wait_for([&] { return tw.resync_count() >= 1; }, 30'000));
        CHECK(tw.get_status().connected);
        CHECK(e.sup->restarts() == 1);
        r = tw.place_order(order("2330", core::Action::Buy, 1000, "2255"));
        CHECK(r.status == OrderOutcome::Submitted);
    }

    TEST_CASE("US broker (複委託) shares the session; H filter, whole shares, cancel second check") {
        Env e;
        REQUIRE(e.sup->start().has_value());
        ShioajiTWBroker tw(ShioajiDeps{e.sup, e.md_tw, e.board, e.clock, e.cal, e.pool}, e.creds);
        ShioajiUSBroker us(ShioajiDeps{e.sup, e.md_us, e.board, e.clock, e.cal, e.pool}, e.creds);
        REQUIRE(tw.connect().connected);
        const auto st = us.connect();
        REQUIRE_MESSAGE(st.connected, st.message);
        CHECK(st.account_id == "H-****0001");
        CHECK(us.broker_type() == core::BrokerType::ShioajiSim);
        CHECK(e.pool.refcount(us.session_id()) == 2);
        CHECK(us.session_id() == tw.session_id());
        CHECK(us.place_order(order("AAPL", core::Action::Buy, 3, nullptr, core::OrderType::Mkt)).message ==
              "永豐美股複委託不支援買進市價單（MKT 僅限賣出），請改用限價單 LMT");
        CHECK(us.place_order(order("AAPL", core::Action::Buy, 0, "190")).status == OrderOutcome::Rejected);
        auto r = us.place_order(order("AAPL", core::Action::Buy, 3, "190.5"));
        REQUIRE_MESSAGE(r.status == OrderOutcome::Submitted, r.message);
        CHECK(r.message == "已送出永豐複委託 BUY 3 股 AAPL @ $190.50 (LMT/DAY)");
        CHECK(r.fee == core::parse_money("0.46").value());  // 571.5 * 0.08 %
        const auto s = wait_status(us, r.broker_order_id, TradeStatus::Filled);
        REQUIRE(s.has_value());
        CHECK(s->filled_qty == core::Shares::of(3));
        const auto tw_order = tw.place_order(order("2330", core::Action::Buy, 1000, "2255"));
        e.configure(obj({{"foreign_trade", true}}));
        const auto trades = us.list_all_trades();
        for (const auto& t : trades) {
            CHECK(t.broker_order_id != "foreign1");                // another H account
            CHECK(t.broker_order_id != tw_order.broker_order_id);  // the TW stock account
        }
        CHECK(std::any_of(trades.begin(), trades.end(), [&](const BrokerTradeStatus& t) { return t.broker_order_id == r.broker_order_id; }));
        e.configure(obj({{"order_mode", "no_fill"}}));
        r = us.place_order(order("AAPL", core::Action::Sell, 2, "200"));
        REQUIRE(wait_status(us, r.broker_order_id, TradeStatus::Submitted).has_value());
        const auto c = us.cancel_order(r.broker_order_id);
        CHECK(c.first);
        CHECK(c.second == "永豐已確認撤銷委託單 " + r.broker_order_id);
        const auto again = us.get_order_status(r.broker_order_id);
        REQUIRE(again.has_value());
        CHECK(to_string(again->status) == "cancelled");
        const auto twice = us.sync_open_orders({r.broker_order_id}, true);
        REQUIRE(twice.size() == 1U);  // P2-17: never a vacuous `if (!empty) CHECK`
        CHECK(to_string(twice.begin()->second.status) == "cancelled");
        CHECK(us.cancel_order(r.broker_order_id).second == "永豐委託 " + r.broker_order_id + " 已處於撤單／拒單終態");
        const auto pos = us.list_positions();
        REQUIRE(pos.has_value());
        REQUIRE(pos->size() == 1U);
        CHECK((*pos)[0].quantity == core::Shares::of(10));
        CHECK((*pos)[0].fractional_quantity == core::parse_ratio("0.5").value());
        CHECK_FALSE((*pos)[0].yd_quantity.has_value());
        CHECK_FALSE(us.get_account_balance().has_value());  // simulation
        us.disconnect();
        CHECK(e.pool.refcount(tw.session_id()) == 1);  // the TW broker keeps the shared login
        CHECK(tw.get_status().connected);
    }
}
