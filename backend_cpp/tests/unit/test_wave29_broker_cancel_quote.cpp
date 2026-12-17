// Wave R29, Track 3A — cancellation evidence, exchange time and US halt boundaries.
#include <doctest/doctest.h>

#include "native_broker_fixture.hpp"

namespace wave29 {
using namespace gt;
using broker::FeedJson;
using core::Ratio;
using m4a::px;

TEST_CASE("R28-S1-P1-01 TW auto-cancellation proves only a zero-fill IOC/FOK with explicit zero remaining") {
    using namespace broker::native;
    const auto acct = native_broker_fixture::snapshot("")->s_acct;
    const auto check = [&](const FeedJson& row, bool confirmed) {
        const auto verdict = verify_tw_cancel_evidence(Ratio::from_units(10), {}, {}, row, acct, "R29", true);
        CHECK(verdict == (confirmed ? CancelVerifyOutcome::ConfirmedCancelled : CancelVerifyOutcome::Unconfirmed));
        auto wire = normalize_trade_wire(row, {}, false);
        enforce_cancel_evidence_on_wire(wire, row, false, acct, nullptr, true);
        const auto& status = wire.at("trade").at("status");
        CHECK(wire.at("deal_quantity") == row.at("status").at("deal_quantity"));
        CHECK(status.at("status") == wire.at("status"));
        CHECK(wire.value("unverified_cancel", false) == !confirmed);
        CHECK(status.value("unverified_cancel", false) == !confirmed);
        if (confirmed) {
            CHECK(wire.at("status") == "Cancelled");
        } else {
            CHECK(wire.at("status") == "Unknown");
            CHECK(status.at("raw_status") == row.at("status").at("status"));
        }
    };
    for (const std::string tif : {"IOC", "FOK"}) {
        CAPTURE(tif);
        auto row = native_test::tw_trade_json("R29", "Cancelled", 10, 3, 0);
        row["order"]["time_in_force"] = tif;
        auto& s = row["status"];
        s["order_quantity"] = 0;
        s.erase("cancel_quantity");
        check(row, false);
        s["cancel_quantity"] = 0;
        check(row, false);
        s["cancel_quantity"] = 7;
        check(row, true);
        s.erase("cancel_quantity");
        s["deal_quantity"] = 0;
        s["deals"] = FeedJson::array({{{"seq", "one"}, {"quantity", 3}, {"price", "100"}}});
        check(row, false);
        s["deals"] = FeedJson::array();
        check(row, true);
        s["cancel_quantity"] = 0;
        s["order_quantity"] = "0.00";
        check(row, true);
        s["status"] = "Expired";
        check(row, false);
        s["status"] = "Cancelled";
        s.erase("order_quantity");
        check(row, false);
        s["order_quantity"] = nullptr;
        check(row, false);
        s["order_quantity"] = 1;
        check(row, false);
        s["order_quantity"] = 0;
        row["order"]["time_in_force"] = "ROD";
        check(row, false);
    }
}

struct QuoteTransport final : broker::IShioajiTransport {
    broker::SidecarRpc::EventHandler push;
    FeedJson snapshot;
    int polls{0};
    tl::expected<FeedJson, std::string> start() override { return FeedJson::object(); }
    void stop() override {}
    bool ready() const override { return true; }
    int generation() const override { return 1; }
    broker::SidecarTier tier() const noexcept override { return broker::SidecarTier::Sim; }
    broker::ShioajiTransportKind kind() const noexcept override { return broker::ShioajiTransportKind::Python; }
    std::string last_error() const override { return {}; }
    void add_event_handler(const std::string&, broker::SidecarRpc::EventHandler h) override { push = std::move(h); }
    void add_restart_handler(const std::string&, std::function<void(int)>) override {}
    void remove_handlers(const std::string&) override { push = {}; }
    broker::RpcResult call(const std::string& method, FeedJson, int) override {
        if (method == "session.open") return native_broker_fixture::opened();
        if (method == "contract.get") return FeedJson{{"contract", {
            {"code", "2330"}, {"exchange", "TSE"}, {"update_date", "2026-12-15"}, {"reference", "100"},
            {"limit_down", "90"}, {"limit_up", "110"}}}};
        if (method == "quote.snapshots") {
            ++polls;
            return FeedJson{{"snapshots", FeedJson::array({snapshot})}};
        }
        return FeedJson{{"trades", FeedJson::array()}};
    }
};

struct Quotes {
    native_broker_fixture::Fixture f;
    std::shared_ptr<QuoteTransport> io = std::make_shared<QuoteTransport>();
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
    std::optional<feeds::Quote> cached() const { return api->get_cached_quote_with_age(sym).first; }
    std::optional<market::QuoteSnapshot> board() const {
        return f.board.snapshot(core::Symbol(sym), core::OrderLot::Common);
    }
    void snapshot(const char* price, std::int64_t ts, const std::string& exchange = {}) {
        io->snapshot = {{"code", sym}, {"open", "100"}, {"close", price}, {"reference", "100"},
                        {"tradable_status", 1}, {"ts", tw ? ts * 1'000'000 : ts}};
        if (!exchange.empty()) io->snapshot["exchange"] = exchange;
    }
    void stream(const std::string& type, FeedJson row, std::int64_t ts, const std::string& exchange) {
        if (ts > 0) {
            row["datetime"] = core::format_iso_utc(tw ? ts : now());
            if (!tw) row["exchange_datetime"] = core::format_iso_utc(ts);
        }
        if (!exchange.empty()) row["exchange"] = exchange;
        io->push("evt." + type, {{"region", tw ? "TW" : "US"}, {"code", sym}, {"simtrade", false}, {type, row}});
    }
    void tick(const char* price, std::int64_t ts, const std::string& exchange = {}) {
        stream("tick", {{"open", "100"}, {"reference", "100"}, {"close", price}, {"volume", 10}}, ts, exchange);
    }
    void book(const char* price, std::int64_t ts, const std::string& exchange = {}) {
        const auto prices = FeedJson::array({price});
        const auto sizes = FeedJson::array({10});
        stream("bidask", {{"session", ""}, {"bid_price", prices}, {"ask_price", prices},
                           {"bid_volume", sizes}, {"ask_volume", sizes}}, ts, exchange);
    }
    void halt(bool full, bool halted) {
        const int seq = halted ? 2 : 3;
        FeedJson row{{"region", "US"}, {"scope", "exchange"}, {"exchange", "NASDAQ"},
                     {"is_halted", halted}, {"seq", seq}};
        if (full) {
            io->push("evt.halt", {{"region", "US"}, {"scope", "snapshot"}, {"publish_seq", seq},
                {"snapshot_gen", seq}, {"watermark_seq", seq},
                {"halts", halted ? FeedJson::array({row}) : FeedJson::array()}});
        } else {
            io->push("evt.halt", row);
        }
    }
};

TEST_CASE("R26-S1-P1-03 blank US book and absent tick session follow exchange time across NY daylight saving") {
    for (const char* date : {"2026-07-15", "2026-12-15"}) {
        CAPTURE(date);
        const auto open = m4a::ny(date, 9, 30);
        const auto close = m4a::ny(date, 16);
        for (const auto ts : {open - 1'000, open, close - 1'000, close, std::int64_t{0}}) {
            CAPTURE(ts);
            Quotes h;
            h.f.clock.set_utc_ms((ts < close - 1'000 ? open : close) + 1'000);
            const bool regular = ts >= open && ts < close;
            h.book("100", ts);
            CHECK(h.api->get_best_bid_ask(h.sym).has_value() == regular);
            h.tick("100", ts);
            const auto q = h.cached();
            REQUIRE(q);
            CHECK(q->rth_session_ready == regular);
            CHECK(q->ts_utc_ms == ts);
            const auto board = h.board();
            CHECK(static_cast<bool>(board && board->has_trade) == regular);
            const auto liveness = h.api->quote_liveness(h.sym);
            REQUIRE(liveness);
            CHECK(liveness->symbol_session_today == regular);
            CHECK(liveness->stream_age_ms.has_value() == regular);
        }
    }
}

TEST_CASE("R26-S1-P1-03 a premarket BBO cannot confirm the first outlier after the open") {
    Quotes h;
    const auto open = m4a::ny("2026-12-15", 9, 30);
    h.f.clock.set_utc_ms(open + 1'000);
    h.book("90", open - 1'000);
    h.tick("90", open);
    CHECK_FALSE(h.cached());
    CHECK(h.quotes == 0);
    h.book("90", open);
    h.tick("90", open);
    REQUIRE(h.cached());
    CHECK(h.cached()->rth_session_ready);
}

TEST_CASE("R26-S1-P1-07 two late polls cannot retire a fresh print or leave a spike candidate") {
    for (bool batch : {false, true}) {
        CAPTURE(batch);
        Quotes h;
        const auto t = h.now();
        h.snapshot("100", t);
        REQUIRE(h.api->get_quote(h.sym).rth_session_ready);
        h.f.clock.advance_ms(16'000);
        const auto late = [&](const char* price, std::int64_t ts) {
            h.snapshot(price, ts);
            h.io->snapshot["buy_price"] = "89";
            h.io->snapshot["sell_price"] = "90";
            const auto calls = h.io->polls;
            if (batch) h.api->prefetch_quotes({h.sym});
            else {
                const auto result = h.api->get_quote(h.sym);
                CHECK(result.price == px("100"));
                CHECK(result.ts_utc_ms == t);
                CHECK(result.rth_session_ready);
                CHECK_FALSE(result.display_only);
                CHECK_FALSE(result.is_stale);
            }
            CHECK(h.io->polls == calls + 1);
            const auto [prior, age] = h.api->get_cached_quote_with_age(h.sym);
            REQUIRE(prior);
            CHECK(prior->price == px("100"));
            CHECK(prior->ts_utc_ms == t);
            CHECK(prior->rth_session_ready);
            CHECK_FALSE(prior->display_only);
            CHECK_FALSE(prior->is_stale);
            CHECK(age == 16'000);
            CHECK_FALSE(h.api->snapshot_book_hint(h.sym));
            CHECK(h.f.md.cached_raw_quote_no_override(h.sym).price == px("100"));
        };
        late("90", t - 70'000);
        late("89", t - 65'000);
        h.snapshot("89", h.now());
        CHECK_FALSE(h.api->get_quote(h.sym).rth_session_ready);
        CHECK(h.cached()->price == px("100"));
        h.f.clock.advance_ms(1);
        h.snapshot("88", h.now());
        CHECK(h.api->get_quote(h.sym).price == px("88"));
        REQUIRE(h.cached());
        CHECK(h.cached()->price == px("88"));
    }
}

TEST_CASE("R26-S1-P1-07 verification cannot corroborate an old price or import its book") {
    for (bool tw : {false, true}) {
        CAPTURE(tw);
        Quotes h(tw);
        h.snapshot("100", h.now());
        REQUIRE(h.api->get_quote(h.sym).rth_session_ready);
        h.snapshot("90", h.now() - 5'000);
        h.io->snapshot["buy_price"] = "89";
        h.io->snapshot["sell_price"] = "90";
        CHECK_FALSE(h.api->verify_live_snapshot_quote(h.sym));
        CHECK_FALSE(h.api->snapshot_book_hint(h.sym));
        CHECK_FALSE(h.api->get_best_bid_ask(h.sym));
        if (!tw) {
            h.f.clock.advance_ms(1);
            h.tick("89", h.now());
            CHECK(h.quotes == 0);
        }
        REQUIRE(h.cached());
        CHECK(h.cached()->price == px("100"));
    }
}

TEST_CASE("R26-S1-P1-07 a thin print with no newer cache still needs independent price evidence") {
    for (const auto age : {61'000, 900'000}) {
        CAPTURE(age);
        Quotes h;
        const auto ts = h.now() - age;
        h.snapshot("90", ts);
        const auto suspect = h.api->get_quote(h.sym);
        CHECK(suspect.is_stale);
        CHECK_FALSE(suspect.rth_session_ready);
        CHECK_FALSE(h.api->verify_live_snapshot_quote(h.sym));
        CHECK_FALSE(h.cached());
        h.snapshot("99", ts + 1);
        const auto supported = h.api->get_quote(h.sym);
        CHECK(supported.is_stale);
        CHECK(supported.rth_session_ready);
        CHECK(supported.price == px("99"));
        REQUIRE(h.cached());
        CHECK(h.cached()->ts_utc_ms == ts + 1);
    }
}

TEST_CASE("R28-S1-P1-02 a snapshot orders the first TW or US stream update before board and callbacks") {
    for (bool tw : {false, true}) {
        CAPTURE(tw);
        Quotes h(tw);
        const auto t = h.now();
        h.snapshot("100", t);
        REQUIRE(h.api->get_quote(h.sym).rth_session_ready);
        h.f.clock.advance_ms(1'000);
        h.tick("94", t - 5'000);
        const auto [q, age] = h.api->get_cached_quote_with_age(h.sym);
        REQUIRE(q);
        CHECK(q->ts_utc_ms == t);
        CHECK(q->price == px("100"));
        CHECK(q->origin == feeds::QuoteOrigin::Snapshot);
        CHECK(age == 1'000);
        CHECK(h.quotes == 0);
        CHECK(h.trades == 0);
        const auto before = h.board();
        CHECK_FALSE(static_cast<bool>(before && before->has_trade));
        // An equal source instant is allowed. Subsequent older ticks are still discarded.
        h.tick("101", t);
        h.tick("94", t - 1);
        CHECK(h.quotes == 1);
        CHECK(h.trades == 1);
        const auto board = h.board();
        REQUIRE(board);
        CHECK(board->has_trade);
        CHECK(board->last == px("101"));
        CHECK(board->trade_ts_ms == t);
        CHECK(h.cached()->price == px("101"));
    }
}

TEST_CASE("R28-S1-P1-02 an old outlier cannot seed the spike filter before the first live tick") {
    Quotes h;
    h.snapshot("100", h.now());
    REQUIRE(h.api->get_quote(h.sym).rth_session_ready);
    h.tick("90", h.now() - 5'000);
    h.tick("89", h.now());
    CHECK(h.quotes == 0);
    CHECK(h.trades == 0);
    h.f.clock.advance_ms(1);
    h.tick("88", h.now());
    CHECK(h.quotes == 1);
    CHECK(h.cached()->price == px("88"));
}

TEST_CASE("R27-S1-P1-03 exchange-only halt changes clear cold candidates and books without a cached print") {
    for (bool full : {false, true}) for (const std::string venue : {"nasdaq", ""}) {
        CAPTURE(full);
        CAPTURE(venue);
        Quotes h;
        h.tick("90", h.now(), venue);
        REQUIRE_FALSE(h.cached());
        h.book("89", h.now(), venue);
        REQUIRE(h.api->get_best_bid_ask(h.sym));
        h.halt(full, true);
        CHECK_FALSE(h.api->get_best_bid_ask(h.sym));
        h.f.clock.advance_ms(100);
        h.halt(full, false);
        CHECK_FALSE(h.api->get_best_bid_ask(h.sym));
        h.snapshot("89", h.now(), venue);
        CHECK_FALSE(h.api->get_quote(h.sym).rth_session_ready);
        CHECK_FALSE(h.cached());
        h.f.clock.advance_ms(1);
        h.snapshot("88", h.now(), venue);
        const auto q = h.api->get_quote(h.sym);
        CHECK(q.price == px("88"));
        CHECK(q.rth_session_ready);
    }
}

TEST_CASE("R27-S1-P1-03 an exchange resume fences delayed ticks, BBOs and polls for previously unseen symbols") {
    for (bool full : {false, true}) for (const std::string venue : {"NASDAQ", ""}) {
        CAPTURE(full);
        CAPTURE(venue);
        Quotes h;
        h.halt(full, true);
        h.f.clock.advance_ms(100);
        const auto during = h.now();
        h.f.clock.advance_ms(1'000);
        h.halt(full, false);
        h.book("100", during, venue);
        h.tick("100", during, venue);
        CHECK_FALSE(h.api->get_best_bid_ask(h.sym));
        CHECK_FALSE(h.cached());
        CHECK(h.quotes == 0);
        CHECK(h.trades == 0);
        h.snapshot("100", during, venue);
        CHECK_FALSE(h.api->verify_live_snapshot_quote(h.sym));
        CHECK_FALSE(h.api->get_quote(h.sym).rth_session_ready);
        CHECK_FALSE(h.cached());
        h.book("100", h.now(), venue);
        CHECK(h.api->get_best_bid_ask(h.sym));
        h.tick("100", h.now(), venue);
        REQUIRE(h.cached());
        CHECK(h.cached()->rth_session_ready);
    }
}

TEST_CASE("R27-S1-P1-03 a NASDAQ halt preserves independent NYSE evidence through the resume") {
    for (bool full : {false, true}) {
        CAPTURE(full);
        Quotes h;
        h.tick("90", h.now(), "NYSE");
        REQUIRE_FALSE(h.cached());
        h.book("100", h.now(), "NYSE");
        h.halt(full, true);
        CHECK(h.api->get_best_bid_ask(h.sym));
        h.f.clock.advance_ms(100);
        const auto during = h.now();
        h.f.clock.advance_ms(100);
        h.halt(full, false);
        CHECK(h.api->get_best_bid_ask(h.sym));
        h.tick("89", during);
        REQUIRE(h.cached());
        CHECK(h.cached()->price == px("89"));
        CHECK(h.cached()->rth_session_ready);
    }
}
}  // namespace wave29
