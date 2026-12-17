// Wave R30 Track 3A — direct wire evidence and exchange-time ordering at the broker boundary.
#include <doctest/doctest.h>

#include "native_broker_fixture.hpp"

namespace wave30 {
using namespace gt;
using broker::FeedJson;
using m4a::px;

TEST_CASE("R28-S1-P1-01 native TW IOC/FOK needs positive evidence of zero fills") {
    using namespace broker::native;
    const auto acct = native_broker_fixture::snapshot("")->s_acct;
    for (const std::string tif : {"IOC", "FOK"}) {
        CAPTURE(tif);
        auto row = native_test::tw_trade_json("R30", "Cancelled", 10, 0, 0);
        row["order"]["time_in_force"] = tif;
        auto& status = row["status"];
        status["order_quantity"] = 0;
        const auto check = [&](bool verified) {
            CAPTURE(status.dump());
            const auto result = verify_tw_cancel_evidence(core::Ratio::from_units(10), {}, {}, row, acct, "R30", true);
            CHECK(result == (verified ? CancelVerifyOutcome::ConfirmedCancelled : CancelVerifyOutcome::Unconfirmed));
            auto wire = normalize_trade_wire(row, {}, false);
            enforce_cancel_evidence_on_wire(wire, row, false, acct, nullptr, true);
            const auto& nested = wire.at("trade").at("status");
            CHECK(wire.value("unverified_cancel", false) == !verified);
            CHECK(nested.value("unverified_cancel", false) == !verified);
            CHECK(nested.at("status") == wire.at("status"));
            if (verified) {
                CHECK(wire.at("status") == status.at("status"));
            } else {
                CHECK(wire.at("status") == "Unknown");
                CHECK(nested.at("raw_status") == status.at("status"));
            }
        };
        for (bool null_qty : {false, true}) for (bool null_deals : {false, true}) {
            status.erase("deal_quantity");
            status.erase("deals");
            if (null_qty) status["deal_quantity"] = nullptr;
            if (null_deals) status["deals"] = nullptr;
            check(false);
            status["deal_quantity"] = 0;
            check(true);
            status.erase("deal_quantity");
            status["deals"] = FeedJson::array();
            check(true);
        }
        status["deal_quantity"] = nullptr;
        status["status"] = "Canceled";
        check(true);
        status["status"] = "Expired";
        check(false);
        status["status"] = "Cancelled";
        status["deals"] = FeedJson::array({{{"seq", "one"}, {"quantity", 1}, {"price", "100"}}});
        check(false);
        status["deals"] = FeedJson::array();
        status["cancel_quantity"] = 1;
        check(false);
        status["cancel_quantity"] = 0;
        status.erase("order_quantity");
        check(false);
    }
}

struct Transport final : broker::IShioajiTransport {
    broker::SidecarRpc::EventHandler emit;
    FeedJson row;
    int polls{0};
    bool bands{true};
    bool suspended{false};

    tl::expected<FeedJson, std::string> start() override { return FeedJson::object(); }
    void stop() override {}
    bool ready() const override { return true; }
    int generation() const override { return 1; }
    broker::SidecarTier tier() const noexcept override { return broker::SidecarTier::Sim; }
    broker::ShioajiTransportKind kind() const noexcept override { return broker::ShioajiTransportKind::Python; }
    std::string last_error() const override { return {}; }
    void add_event_handler(const std::string&, broker::SidecarRpc::EventHandler h) override { emit = std::move(h); }
    void add_restart_handler(const std::string&, std::function<void(int)>) override {}
    void remove_handlers(const std::string&) override { emit = {}; }
    broker::RpcResult call(const std::string& method, FeedJson, int) override {
        if (method == "session.open") return native_broker_fixture::opened();
        if (method == "contract.get") {
            FeedJson contract{{"code", "2330"}, {"exchange", "TSE"}, {"update_date", "2026-12-15"},
                              {"reference", "100"}, {"trading_suspended", suspended}};
            if (bands) {
                contract["limit_down"] = "90";
                contract["limit_up"] = "110";
            }
            return FeedJson{{"contract", contract}};
        }
        if (method == "quote.snapshots") {
            ++polls;
            return FeedJson{{"snapshots", row.is_null() ? FeedJson::array() : FeedJson::array({row})}};
        }
        return FeedJson{{"trades", FeedJson::array()}};
    }
};

struct Quotes {
    native_broker_fixture::Fixture f;
    std::shared_ptr<Transport> io = std::make_shared<Transport>();
    const bool tw;
    const std::string sym;
    int quotes{0};
    int trades{0};
    std::unique_ptr<broker::ShioajiBrokerBase> api;

    explicit Quotes(bool taiwan = false) : tw(taiwan), sym(tw ? "2330" : "AAPL") {
        auto deps = f.deps();
        deps.sidecar = io;
        deps.on_live_quote = [this](core::BrokerType, const feeds::Quote&) { ++quotes; };
        deps.on_live_trade = [this](core::BrokerType, const broker::LiveTradeEvent&) { ++trades; };
        if (tw) {
            f.clock.set_utc_ms(m4a::tpe("2026-12-15", 10));
            api = std::make_unique<broker::ShioajiTWBroker>(deps, f.simulated);
        } else {
            api = std::make_unique<broker::ShioajiUSBroker>(deps, f.simulated);
        }
        REQUIRE(api->connect().connected);
    }

    std::int64_t now() const { return f.clock.now_utc_ms(); }
    feeds::Quote poll() const { return api->get_quote(sym); }
    std::optional<feeds::Quote> verify() const { return api->verify_live_snapshot_quote(sym); }
    std::optional<feeds::Quote> cached() const { return api->get_cached_quote_with_age(sym).first; }
    bool us_halted() const { return static_cast<broker::ShioajiUSBroker&>(*api).is_halted(sym); }

    FeedJson print(const char* price, std::optional<bool> halt) const {
        FeedJson row{{"open", "100"}, {"close", price}, {"reference", "100"}, {"volume", 10},
                     {"exchange", tw ? "TSE" : "NASDAQ"}};
        if (halt) {
            if (tw) row["suspend"] = *halt;
            else row["tradable_status"] = *halt ? 2 : 1;
        }
        return row;
    }
    void snapshot(std::int64_t ts, const char* price = "100", std::optional<bool> halt = false) {
        io->row = print(price, halt);
        io->row["code"] = sym;
        io->row["ts"] = tw ? ts * 1'000'000 : ts;
    }
    void tick(std::int64_t ts, const char* price, std::optional<bool> halt = false, bool odd = false) {
        auto row = print(price, halt);
        row["datetime"] = core::format_iso_utc(tw ? ts : now());
        if (!tw) row["exchange_datetime"] = core::format_iso_utc(ts);
        io->emit("evt.tick", {{"region", tw ? "TW" : "US"}, {"code", sym}, {"simtrade", false},
                              {"intraday_odd", odd}, {"tick", row}});
    }
    void book(std::int64_t ts) {
        const auto prices = FeedJson::array({"90"});
        io->emit("evt.bidask", {{"region", "US"}, {"code", sym}, {"simtrade", false},
                  {"bidask", {{"datetime", core::format_iso_utc(ts)}, {"exchange", "NASDAQ"},
                              {"bid_price", prices}, {"ask_price", prices}}}});
    }
    void event(const std::string& scope, const std::string& venue, bool halt, int seq) {
        io->emit("evt.halt", {{"region", "US"}, {"scope", scope}, {"exchange", venue},
                             {"code", scope == "symbol" ? sym : ""}, {"is_halted", halt}, {"seq", seq}});
    }
    feeds::Quote yahoo(std::int64_t age_ms = 0) {
        io->row = nullptr;
        feeds::Quote q;
        q.symbol = sym;
        q.price = px("104");
        q.ts_utc_ms = now() - age_ms;
        q.source = feeds::QuoteSource::Yahoo;
        q.rth_session_ready = true;
        f.md.put_live_quote(q);
        auto fb = poll();
        REQUIRE(fb.source == feeds::QuoteSource::Yahoo);
        CHECK(fb.price == q.price);
        CHECK_FALSE(f.md.cached_raw_quote_no_override(sym).is_halted);
        return fb;
    }
};

TEST_CASE("Chief-R29-NEW-P1-01 older polls never age, displace or corroborate a US halted snapshot") {
    for (int status : {2, 3}) {
        CAPTURE(status);
        Quotes h;
        const auto t = h.now();
        h.snapshot(t);
        h.io->row["tradable_status"] = status;
        const auto first = h.poll();
        REQUIRE(first.is_halted);
        REQUIRE_FALSE(first.rth_session_ready);
        CHECK(h.us_halted());
        h.f.clock.advance_ms(16'000);
        for (int offset : {10'000, 5'000}) {
            CAPTURE(offset);
            h.snapshot(t - offset, "90");
            h.io->row["buy_price"] = "89";
            h.io->row["sell_price"] = "90";
            const auto calls = h.io->polls;
            h.api->prefetch_quotes({h.sym});
            const auto returned = h.poll();
            CHECK_FALSE(h.verify());
            CHECK(h.io->polls == calls + 3);
            CHECK(returned.is_halted);
            CHECK_FALSE(returned.rth_session_ready);
            CHECK(returned.price == first.price);
            CHECK(returned.ts_utc_ms == t);
            const auto [cached, age] = h.api->get_cached_quote_with_age(h.sym);
            REQUIRE(cached);
            CHECK(age == 16'000);
            CHECK(cached->is_halted);
            CHECK(cached->ts_utc_ms == t);
            CHECK(cached->price == first.price);
            CHECK_FALSE(h.api->snapshot_book_hint(h.sym));
            CHECK_FALSE(h.api->get_best_bid_ask(h.sym));
            CHECK(h.f.md.cached_raw_quote_no_override(h.sym).ts_utc_ms == t);
        }
        // The late outliers must not supply the first of the two required price observations.
        h.snapshot(h.now(), "89");
        const auto suspect = h.poll();
        CHECK_FALSE(suspect.is_halted);
        CHECK_FALSE(suspect.rth_session_ready);
        CHECK(suspect.display_only);
        REQUIRE(h.cached());
        CHECK(h.cached()->ts_utc_ms == t);
        h.f.clock.advance_ms(1);
        h.snapshot(h.now(), "88");
        const auto confirmed = h.poll();
        CHECK(confirmed.rth_session_ready);
        CHECK(confirmed.price == px("88"));
    }
}

TEST_CASE("R26-S1-P1-07 unpublished older US snapshots cannot replace a non-RTH cache entry") {
    Quotes h;
    const auto t = h.now();
    h.snapshot(t);
    h.io->row["open"] = "0";
    const auto first = h.poll();
    REQUIRE_FALSE(first.rth_session_ready);
    REQUIRE_FALSE(first.is_halted);
    h.f.clock.advance_ms(16'000);
    h.snapshot(t - 1, "101");
    const auto result = h.poll();
    CHECK(result.ts_utc_ms == t);
    CHECK(result.price == first.price);
    CHECK_FALSE(result.rth_session_ready);
    const auto [cached, age] = h.api->get_cached_quote_with_age(h.sym);
    REQUIRE(cached);
    CHECK(cached->ts_utc_ms == t);
    CHECK(cached->price == first.price);
    CHECK(age == 16'000);
}

TEST_CASE("R28-S1-P1-02 a halted snapshot orders both markets before tick callbacks and board writes") {
    for (bool tw : {false, true}) {
        CAPTURE(tw);
        Quotes h(tw);
        const auto t = h.now();
        h.snapshot(t, "100", true);
        REQUIRE(h.poll().is_halted);
        h.f.clock.advance_ms(1'000);
        h.tick(t - 5'000, "95");
        CHECK(h.trades == 0);
        CHECK(h.quotes == 0);
        const auto board = h.f.board.snapshot(core::Symbol(h.sym), core::OrderLot::Common);
        CHECK_FALSE(static_cast<bool>(board && board->has_trade));
        const auto [cached, age] = h.api->get_cached_quote_with_age(h.sym);
        REQUIRE(cached);
        CHECK(cached->is_halted);
        CHECK(cached->ts_utc_ms == t);
        CHECK(cached->price == px("100"));
        CHECK(age == 1'000);
        h.snapshot(t - 5'000, "95");
        CHECK_FALSE(h.verify());
        h.snapshot(t);
        const auto equal = h.verify();
        REQUIRE(equal);
        CHECK(equal->is_halted);
        h.tick(t, "100");
        REQUIRE(h.cached());
        CHECK(h.cached()->is_halted);
        h.tick(h.now(), "101");
        REQUIRE(h.cached());
        CHECK_FALSE(h.cached()->is_halted);
        CHECK(h.cached()->rth_session_ready);
        CHECK(h.cached()->price == px("101"));
    }
}

TEST_CASE("R30 quote halts persist through missing status and Yahoo fallback until an explicit newer snapshot") {
    for (bool tw : {false, true}) for (bool via_tick : {false, true}) {
        CAPTURE(tw);
        CAPTURE(via_tick);
        Quotes h(tw);
        h.snapshot(h.now(), "100", !via_tick);
        CHECK(h.poll().is_halted == !via_tick);
        if (via_tick) {
            h.f.clock.advance_ms(100);
            h.tick(h.now(), "101", true);
        }
        REQUIRE(h.cached());
        CHECK(h.cached()->is_halted);
        if (!tw) CHECK(h.us_halted());
        h.f.clock.advance_ms(16'000);
        const auto fallback = h.yahoo();
        CHECK(fallback.is_halted);
        CHECK_FALSE(fallback.rth_session_ready);
        CHECK_FALSE(fallback.halt_status_verified);
        h.snapshot(h.now(), "102", std::nullopt);
        CHECK(h.poll().is_halted);
        h.f.clock.advance_ms(16'000);
        h.snapshot(h.now(), "102", std::nullopt);
        h.io->row[tw ? "suspend" : "tradable_status"] = nullptr;
        CHECK(h.poll().is_halted);
        h.f.clock.advance_ms(16'000);
        h.snapshot(h.now(), "103");
        const auto resumed = h.poll();
        CHECK_FALSE(resumed.is_halted);
        CHECK(resumed.rth_session_ready);
        CHECK(resumed.ts_utc_ms == h.now());
        CHECK(resumed.price == px("103"));
        if (!tw) CHECK_FALSE(h.us_halted());
        h.f.clock.advance_ms(16'000);
        CHECK_FALSE(h.yahoo().is_halted);
    }
}

TEST_CASE("R30 verified halts and explicit resumes fence delayed prints without a published cache") {
    for (bool tw : {false, true}) {
        CAPTURE(tw);
        Quotes h(tw);
        const auto t = h.now();
        h.snapshot(t, "100", true);
        const auto halted = h.verify();
        REQUIRE(halted);
        CHECK(halted->is_halted);
        h.tick(t - 5'000, "100");
        CHECK_FALSE(h.cached());
        CHECK(h.quotes == 0);
        h.f.clock.advance_ms(10'000);
        h.snapshot(h.now(), "101");
        const auto live = h.verify();
        REQUIRE(live);
        CHECK_FALSE(live->is_halted);
        CHECK(live->rth_session_ready);
        h.snapshot(t + 1'000, "90", true);
        CHECK_FALSE(h.verify());
        h.tick(t + 2'000, "90", true);
        h.tick(t + 3'000, "100");
        CHECK(h.trades == 0);
        CHECK_FALSE(h.cached());
        if (!tw) {
            h.book(t + 4'000);
            CHECK_FALSE(h.api->get_best_bid_ask(h.sym));
            CHECK_FALSE(h.us_halted());
            const auto before_resume = h.yahoo(1'000);
            CHECK_FALSE(before_resume.rth_session_ready);
            CHECK(before_resume.is_stale);
            CHECK(before_resume.display_only);
        }
        h.tick(h.now() + 1, "102");
        REQUIRE(h.cached());
        CHECK(h.cached()->price == px("102"));
        CHECK_FALSE(h.cached()->is_halted);
    }
}

TEST_CASE("R30 US quote halts survive unrelated venues and only resume on the matching event") {
    for (const std::string scope : {"symbol", "exchange"}) {
        CAPTURE(scope);
        Quotes h;
        h.snapshot(h.now(), "100", true);
        REQUIRE(h.poll().is_halted);
        h.f.clock.advance_ms(100);
        h.event("exchange", "NYSE", false, 1);
        CHECK(h.us_halted());
        CHECK(h.poll().is_halted);
        const auto during = h.now();
        h.f.clock.advance_ms(100);
        h.event(scope, "NASDAQ", false, 2);
        CHECK_FALSE(h.us_halted());
        const auto resumed = h.poll();
        CHECK_FALSE(resumed.is_halted);
        CHECK_FALSE(resumed.rth_session_ready);
        CHECK(resumed.is_stale);
        h.book(during);
        h.tick(during, "100");
        h.snapshot(during, "100");
        CHECK_FALSE(h.verify());
        CHECK_FALSE(h.api->get_best_bid_ask(h.sym));
        CHECK_FALSE(h.poll().rth_session_ready);
        h.tick(h.now(), "101", std::nullopt);
        CHECK(h.poll().rth_session_ready);
        h.f.clock.advance_ms(1);
        h.tick(h.now(), "101", true);
        h.event(scope, "NASDAQ", false, 1);
        h.event(scope, "NASDAQ", false, 2);
        CHECK(h.us_halted());
        CHECK(h.poll().is_halted);
        h.event("exchange", "NASDAQ", true, 3);
        h.f.clock.advance_ms(1);
        h.snapshot(h.now(), "100");
        const auto still_halted = h.verify();
        REQUIRE(still_halted);
        CHECK(still_halted->is_halted);
        CHECK(h.us_halted());
    }
}

TEST_CASE("R30 US status-only recovery cannot use a book or a candidate from before the resume") {
    Quotes h;
    const auto t = h.now();
    h.tick(t, "90");
    CHECK_FALSE(h.cached());
    h.book(t);
    REQUIRE(h.api->get_best_bid_ask(h.sym));
    h.f.clock.advance_ms(100);
    h.snapshot(h.now(), "100", true);
    REQUIRE(h.poll().is_halted);
    CHECK_FALSE(h.api->get_best_bid_ask(h.sym));
    h.f.clock.advance_ms(100);
    h.tick(h.now(), "89");
    CHECK_FALSE(h.us_halted());
    CHECK_FALSE(h.poll().rth_session_ready);
    h.book(t + 150);
    h.tick(t + 150, "100");
    CHECK_FALSE(h.api->get_best_bid_ask(h.sym));
    CHECK_FALSE(h.poll().rth_session_ready);
    h.tick(h.now() + 1, "88");
    CHECK(h.poll().price == px("88"));
    CHECK(h.poll().rth_session_ready);
}

TEST_CASE("R30 a timed halt without a price still blocks Yahoo and does not publish a broker price") {
    for (bool tw : {false, true}) {
        CAPTURE(tw);
        Quotes h(tw);
        REQUIRE_FALSE(h.yahoo().is_halted);
        h.snapshot(h.now(), "100", true);
        h.io->row.erase("close");
        const auto q = h.poll();
        CHECK(q.source == feeds::QuoteSource::Yahoo);
        CHECK(q.is_halted);
        CHECK_FALSE(q.rth_session_ready);
        CHECK_FALSE(h.verify());
        REQUIRE(h.cached());
        CHECK(h.cached()->is_halted);
        h.snapshot(h.now() + 1);
        CHECK_FALSE(h.poll().is_halted);
    }
}

TEST_CASE("R30 US status ticks change trading state without fabricating a trade") {
    Quotes h;
    const auto send = [&](std::int64_t ts, int status, bool simulated) {
        h.io->emit("evt.tick", {{"region", "US"}, {"code", h.sym}, {"simtrade", simulated},
            {"tick", {{"exchange_datetime", core::format_iso_utc(ts)}, {"updates_last", false}, {"tradable_status", status}}}});
    };
    const auto t = h.now();
    send(t, 3, false);
    REQUIRE(h.us_halted());
    send(t - 1, 1, false);
    send(t, 1, false);
    send(t + 1, 1, true);
    CHECK(h.us_halted());
    send(t + 2, 1, false);
    CHECK_FALSE(h.us_halted());
    send(t + 1, 2, false);
    CHECK_FALSE(h.us_halted());
    CHECK(h.quotes == 0);
    CHECK(h.trades == 0);
    CHECK_FALSE(h.cached());
}

TEST_CASE("R30 a first-tick reference RPC can report a halt even without a reference price") {
    Quotes h;
    const auto t = h.now();
    h.snapshot(t, "100", true);
    h.io->row.erase("reference");
    h.io->emit("evt.tick", {{"region", "US"}, {"code", h.sym}, {"simtrade", false},
        {"tick", {{"datetime", core::format_iso_utc(t - 1)}, {"volume", 10}, {"open", "100"}, {"close", "90"}}}});
    REQUIRE(m3test::wait_for([&] { return h.us_halted(); }));
    CHECK_FALSE(h.cached());
    h.tick(t + 1, "89");
    CHECK_FALSE(h.us_halted());
    CHECK_FALSE(h.cached());
    h.tick(t + 2, "88");
    REQUIRE(h.cached());
    CHECK(h.cached()->rth_session_ready);
}

TEST_CASE("R30 a US resumed snapshot cannot borrow the last pre-halt reference") {
    Quotes h;
    h.snapshot(h.now());
    REQUIRE(h.poll().rth_session_ready);
    h.f.clock.advance_ms(1);
    h.tick(h.now(), "100", true);
    REQUIRE(h.us_halted());
    h.f.clock.advance_ms(16'000);
    h.snapshot(h.now(), "101");
    h.io->row.erase("reference");
    const auto cold = h.poll();
    CHECK_FALSE(cold.is_halted);
    CHECK_FALSE(cold.rth_session_ready);
    CHECK_FALSE(cold.prev_close.is_positive());
    h.f.clock.advance_ms(1);
    h.snapshot(h.now(), "102");
    CHECK(h.poll().rth_session_ready);
}

TEST_CASE("R30 TW snapshot resume cannot lift a contract suspension") {
    Quotes h(true);
    h.io->suspended = true;
    h.snapshot(h.now(), "100", true);
    REQUIRE(h.poll().is_halted);
    h.f.clock.advance_ms(16'000);
    h.snapshot(h.now());
    CHECK(h.poll().is_halted);
    h.f.clock.advance_ms(16'000);
    CHECK(h.yahoo().is_halted);
}

TEST_CASE("R30 TW no-band halt suppresses delayed snapshot corroboration") {
    Quotes h(true);
    h.io->bands = false;
    const auto t = h.now();
    h.snapshot(t, "100", true);
    REQUIRE(h.poll().is_halted);
    h.f.clock.advance_ms(16'000);
    h.snapshot(t - 5'000, "90");
    CHECK(h.poll().ts_utc_ms == t);
    CHECK_FALSE(h.verify());
    h.snapshot(h.now(), "89");
    CHECK_FALSE(h.poll().rth_session_ready);
    h.f.clock.advance_ms(1);
    h.snapshot(h.now(), "88");
    CHECK(h.poll().price == px("88"));
}

TEST_CASE("R29-S1-P1-04 TW limit flags require the correct side of the book before the open") {
    Quotes h(true);
    const auto check = [&](const char* close, const char* sell, const char* buy, bool opened,
                           const char* expected, bool down, bool up) {
        CAPTURE(close);
        CAPTURE(sell);
        CAPTURE(buy);
        CAPTURE(opened);
        h.f.clock.advance_ms(16'000);
        h.snapshot(h.now(), close);
        if (!opened) h.io->row["open"] = "0";
        if (sell) h.io->row["sell_price"] = sell;
        if (buy) h.io->row["buy_price"] = buy;
        const auto q = h.poll();
        CHECK(q.price == px(expected));
        CHECK(q.tw_limit_down_locked == down);
        CHECK(q.tw_limit_up_locked == up);
        CHECK(q.rth_session_ready == opened);
        REQUIRE(h.cached());
        CHECK(h.cached()->tw_limit_down_locked == down);
        CHECK(h.cached()->tw_limit_up_locked == up);
    };
    check("100", "90", "0", false, "90", true, false);
    check("100", "0", "110", false, "110", false, true);
    check("100", "90", "110", false, "100", false, false);
    check("90", "0", "0", false, "90", false, false);
    check("110", nullptr, nullptr, false, "110", false, false);
    check("100", "110", "90", false, "100", false, false);
    check("100", "90", "110", true, "100", false, false);
}

TEST_CASE("R29-S1-P2-03 TW odd lots order their own prints independently of the round-lot snapshot") {
    Quotes h(true);
    const auto t = h.now();
    h.tick(t - 10'000, "96", false, true);
    const auto first = h.api->get_odd_lot_quote(h.sym);
    REQUIRE(first);
    CHECK(first->last == px("96"));
    h.snapshot(t);
    REQUIRE(h.poll().price == px("100"));
    h.tick(t - 1'000, "98", false, true);
    h.tick(t - 2'000, "97", false, true);
    const auto odd = h.api->get_odd_lot_quote(h.sym);
    REQUIRE(odd);
    CHECK(odd->last == px("98"));
    CHECK(odd->trade_age_ms == 1'000);
    const auto board = h.f.board.snapshot(core::Symbol(h.sym), core::OrderLot::IntradayOdd);
    REQUIRE(board);
    CHECK(board->last == px("98"));
    CHECK(board->trade_ts_ms == t - 1'000);
    CHECK(h.trades == 2);
    CHECK(h.quotes == 0);
    REQUIRE(h.cached());
    CHECK(h.cached()->origin == feeds::QuoteOrigin::Snapshot);
    CHECK(h.cached()->price == px("100"));
    CHECK(h.cached()->ts_utc_ms == t);
}

}  // namespace wave30
