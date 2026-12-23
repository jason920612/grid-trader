// Wave R31 Track 3A — exercise the broker boundary with native-format events and a manual clock.
#include <doctest/doctest.h>

#include "native_broker_fixture.hpp"

#include <atomic>
#include <chrono>
#include <future>
#include <thread>
#include <type_traits>

namespace wave31 {
using namespace gt;
using broker::FeedJson;
using m4a::px;

struct Transport final : broker::IShioajiTransport {
    broker::SidecarRpc::EventHandler emit;
    FeedJson row;
    FeedJson placed;
    bool suspended{false};
    int polls{0};
    int contracts{0};

    tl::expected<FeedJson, std::string> start() override { return FeedJson::object(); }
    void stop() override {}
    bool ready() const override { return true; }
    int generation() const override { return 1; }
    broker::SidecarTier tier() const noexcept override { return broker::SidecarTier::Sim; }
    broker::ShioajiTransportKind kind() const noexcept override { return broker::ShioajiTransportKind::Http; }
    std::string last_error() const override { return {}; }
    void add_event_handler(const std::string&, broker::SidecarRpc::EventHandler h) override { emit = std::move(h); }
    void add_restart_handler(const std::string&, std::function<void(int)>) override {}
    void remove_handlers(const std::string&) override { emit = {}; }

    broker::RpcResult call(const std::string& method, FeedJson params, int) override {
        if (method == "session.open") return native_broker_fixture::opened();
        if (method == "contract.get") {
            ++contracts;
            return FeedJson{{"contract", {{"code", params.at("code")}, {"exchange", "TSE"},
                                          {"update_date", "2026-12-15"}, {"reference", "100"},
                                          {"limit_down", "90"}, {"limit_up", "110"}, {"trading_suspended", suspended}}}};
        }
        if (method == "quote.snapshots") {
            ++polls;
            return FeedJson{{"snapshots", row.is_null() ? FeedJson::array() : FeedJson::array({row})}};
        }
        if (method == "order.place") {
            placed = params;
            auto trade = native_test::us_trade_json("D12-F3", "Submitted", "10", "0", "0");
            trade["order"]["action"] = "Sell";
            trade["status"].erase("order_ts");
            return FeedJson{{"order_id", "D12-F3"}, {"status", "Submitted"}, {"trade", trade}};
        }
        return FeedJson{{"trades", FeedJson::array()}};
    }
};

template <class Broker>
struct Quotes {
    static constexpr bool tw = std::is_same_v<Broker, broker::ShioajiTWBroker>;
    const std::string sym = tw ? "2330" : "AAPL";
    core::ManualClock clock{tw ? m4a::tpe("2026-12-15", 10) : m4a::ny("2026-12-15", 10), 100'000};
    m3test::MockHttp http;
    market::QuoteBoard board;
    market::TwseCalendarRegistry cal;
    feeds::MarketDataProvider md{feeds::MdpOptions{tw ? core::Market::TW : core::Market::US}, http, clock, cal};
    broker::SessionPool pool;
    std::shared_ptr<Transport> io = std::make_shared<Transport>();
    std::vector<feeds::Quote> pushed;
    Broker api{broker::ShioajiDeps{io, md, board, clock, cal, pool,
                                  [this](core::BrokerType, const feeds::Quote& q) { pushed.push_back(q); }},
               broker::ShioajiCredentials{"mock", "mock", "", "", "", true}};

    Quotes() { REQUIRE(api.connect().connected); }
    std::int64_t now() const { return clock.now_utc_ms(); }
    feeds::Quote poll() { return api.get_quote(sym); }

    void snapshot(std::int64_t ts, const char* price = "100", bool halt = false) {
        io->row = {{"code", sym}, {"ts", tw ? ts * 1'000'000 : ts}, {"close", price}, {"open", "100"},
                   {"reference", "100"}, {"exchange", tw ? "TSE" : "NASDAQ"}};
        if constexpr (tw) io->row["suspend"] = halt;
        else io->row["tradable_status"] = halt ? 2 : 1;
    }

    void tw_tick(std::int64_t ts, bool halt) {
        io->emit("evt.tick", {{"session_id", "fixture"}, {"region", "TW"}, {"code", sym}, {"simtrade", false},
                              {"tick", {{"datetime", core::format_iso_utc(ts)}, {"volume", 10}, {"open", "100"},
                                        {"close", "101"}, {"suspend", halt}}}});
    }

    feeds::Quote yahoo(const std::string& code, std::int64_t ts) {
        io->row = nullptr;
        feeds::Quote q;
        q.symbol = code;
        q.price = px("94");
        q.ts_utc_ms = ts;
        q.source = feeds::QuoteSource::Yahoo;
        q.rth_session_ready = true;
        md.put_live_quote(q);
        const auto result = api.get_quote(code + ".TW");
        REQUIRE(result.source == feeds::QuoteSource::Yahoo);
        REQUIRE(result.ts_utc_ms == ts);
        return result;
    }

    void halt_snapshot(int generation, int watermark, const FeedJson& rows) {
        io->emit("evt.halt", {{"session_id", "fixture"}, {"login_id", 1}, {"region", "US"}, {"scope", "snapshot"},
                              {"snapshot_gen", generation}, {"publish_seq", generation}, {"watermark_seq", watermark},
                              {"halt_coverage_ok", true}, {"halts", rows}});
    }
};

using Tw = Quotes<broker::ShioajiTWBroker>;
using Us = Quotes<broker::ShioajiUSBroker>;

FeedJson live_us_book(std::int64_t ts) {
    return {{"session_id", "fixture"}, {"login_id", 1}, {"region", "US"}, {"code", "AAPL"}, {"simtrade", false},
            {"bidask", {{"exchange_datetime", core::format_iso_utc(ts)}, {"session", "Regular"}, {"tradable_status", 1},
                        {"bid_price", FeedJson::array({"99.99"})}, {"ask_price", FeedJson::array({"100.01"})}}}};
}

TEST_CASE("D12-F3 US coverage resync requires current symbol and login evidence for a thin sell") {
    for (const std::string mode : {"book", "boundary", "other", "dead", "expired", "missing", "halt", "delayed", "sim",
                                   "extended", "old_login", "unknown_login", "old_book", "delayed_book", "crossed",
                                   "other_code", "book_halt", "sim_book", "future_book", "wrong_session", "book_no_status"}) {
        CAPTURE(mode);
        Us h;
        h.io->emit("evt.halt", {{"region", "US"}, {"scope", "coverage"}, {"halt_coverage_ok", false}});
        REQUIRE_FALSE(h.api.is_halt_coverage_ok());
        const auto age = mode == "expired" ? 900'001 : (mode == "book" ? 61'000 : 900'000);
        h.snapshot(h.now() - age, "100", mode == "halt");
        if (mode == "missing") h.io->row.erase("tradable_status");
        if (mode == "delayed") h.io->row["freshness"] = {{"is_realtime", false}};
        if (mode == "sim") h.io->row["simtrade"] = true;
        if (mode == "extended") h.io->row["session"] = "AfterHours";
        auto book = live_us_book(h.now() - (mode == "boundary" ? 60'000 : 0));
        if (mode == "other") book["code"] = "MSFT";
        if (mode == "other_code") book["bidask"]["code"] = "MSFT";
        if (mode == "old_login") book["login_id"] = 2;
        if (mode == "unknown_login") book.erase("login_id");
        if (mode == "wrong_session") book["session_id"] = "other";
        if (mode == "old_book") book = live_us_book(h.now() - 60'001);
        if (mode == "future_book") book = live_us_book(h.now() + 1'000);
        if (mode == "delayed_book") book["bidask"]["stale"] = true;
        if (mode == "sim_book") book["simtrade"] = true;
        if (mode == "crossed") book["bidask"]["bid_price"] = FeedJson::array({"102"});
        if (mode == "book_halt") book["bidask"]["tradable_status"] = 2;
        if (mode == "book_no_status") book["bidask"].erase("tradable_status");
        if (mode != "dead") h.io->emit("evt.bidask", book);
        const bool allowed = mode == "book" || mode == "boundary";
        if (mode == "other_code" || mode == "sim_book" || mode == "book_halt" || mode == "wrong_session" ||
            mode == "old_login" || mode == "future_book") {
            CHECK_FALSE(h.api.get_best_bid_ask(h.sym));
            CHECK_FALSE(h.api.quote_liveness(h.sym)->stream_age_ms.has_value());
        }
        if (allowed || mode == "book_no_status") CHECK(h.api.get_best_bid_ask(h.sym).has_value());
        const auto q = h.api.verify_live_snapshot_quote(h.sym);
        REQUIRE(q);
        CHECK(q->is_stale);
        CHECK(q->halt_status_verified == allowed);
        auto req = native_broker_fixture::request(false);
        CHECK(h.api.place_order(req).status == broker::OrderOutcome::Rejected);
        CHECK(h.io->placed.is_null());
        req.action = core::Action::Sell;
        const auto result = h.api.place_order(req);
        if (allowed) {
            REQUIRE_FALSE(h.io->placed.is_null());
            CHECK(h.io->placed.at("halt_snapshot_verified") == true);
            CHECK(result.status == broker::OrderOutcome::Submitted);
        } else {
            CHECK(h.io->placed.is_null());
            CHECK(result.status == broker::OrderOutcome::Rejected);
        }
    }
}

TEST_CASE("D12-F3 expired or previous-login book cannot certify a thin print during resync") {
    Us h;
    h.snapshot(h.now() - 120'000);
    h.io->emit("evt.bidask", live_us_book(h.now()));
    const auto before = h.api.verify_live_snapshot_quote(h.sym);
    REQUIRE(before);
    REQUIRE(before->halt_status_verified);
    h.clock.advance_ms(60'001);
    const auto aged = h.api.verify_live_snapshot_quote(h.sym);
    REQUIRE(aged);
    CHECK_FALSE(aged->halt_status_verified);
    const auto old = live_us_book(h.now());
    h.io->emit("evt.bidask", old);
    REQUIRE(h.api.get_best_bid_ask(h.sym));
    auto relogin = native_broker_fixture::opened(2);
    relogin["kind"] = "relogin";
    relogin["halt_coverage_ok"] = false;
    h.io->emit("evt.session", relogin);
    h.io->emit("evt.bidask", old);
    CHECK_FALSE(h.api.get_best_bid_ask(h.sym));
    CHECK_FALSE(h.api.quote_liveness(h.sym)->stream_age_ms.has_value());
    const auto after = h.api.verify_live_snapshot_quote(h.sym);
    CHECK_FALSE((after && after->halt_status_verified));
}

TEST_CASE("R29-S1-P1-04 TW pre-open limit substitution requires a one-sided book") {
    Tw h;
    const auto check = [&](const char* sell, const char* buy, const char* expected, bool down, bool up) {
        h.clock.advance_ms(16'000);
        h.snapshot(h.now());
        h.io->row["open"] = "0";
        if (sell) h.io->row["sell_price"] = sell;
        if (buy) h.io->row["buy_price"] = buy;
        CAPTURE(h.io->row.dump());
        const auto q = h.poll();
        REQUIRE(q.ts_utc_ms == h.now());
        CHECK(q.price == px(expected));
        CHECK(q.tw_limit_down_locked == down);
        CHECK(q.tw_limit_up_locked == up);
        CHECK_FALSE(q.rth_session_ready);
    };
    check("90", "110", "100", false, false);
    check("90", "89", "100", false, false);
    check("111", "110", "100", false, false);
    check("90", "0", "90", true, false);
    check("0", "110", "110", false, true);
    check("90", nullptr, "90", true, false);
    check(nullptr, "110", "110", false, true);
}

TEST_CASE("Chief-R29-NEW-P1-01 TW verified resume fences Yahoo through the resume timestamp for that code only") {
    Tw h;
    const auto halt = h.now();
    h.snapshot(halt, "100", true);
    const auto stopped = h.api.verify_live_snapshot_quote(h.sym);
    REQUIRE(stopped);
    REQUIRE(stopped->is_halted);
    h.snapshot(halt);
    const auto tied = h.api.verify_live_snapshot_quote(h.sym);
    REQUIRE(tied);
    CHECK(tied->is_halted);
    h.clock.advance_ms(3'000);
    const auto resume = h.now();
    h.snapshot(resume);
    const auto live = h.api.verify_live_snapshot_quote(h.sym);
    REQUIRE(live);
    CHECK_FALSE(live->is_halted);
    CHECK(live->rth_session_ready);
    // A subsequent normal observation must not advance the resume floor.
    h.clock.advance_ms(1'000);
    h.snapshot(h.now());
    REQUIRE(h.api.verify_live_snapshot_quote(h.sym));
    REQUIRE_FALSE(h.api.get_cached_quote_with_age(h.sym).first);
    for (const auto ts : {halt - 1, resume - 1, resume, resume + 1}) {
        CAPTURE(ts);
        const auto q = h.yahoo(h.sym, ts);
        CHECK_FALSE(q.is_halted);
        CHECK(q.is_stale == (ts <= resume));
        CHECK(q.rth_session_ready == (ts > resume));
        const auto cached = h.api.get_cached_quote_with_age(h.sym).first;
        REQUIRE(cached);
        CHECK(cached->is_stale == q.is_stale);
        CHECK(cached->rth_session_ready == q.rth_session_ready);
        CHECK_FALSE(h.md.cached_raw_quote_no_override(h.sym).is_stale);
    }
    const auto other = h.yahoo("2317", halt);
    CHECK_FALSE(other.is_stale);
    CHECK(other.rth_session_ready);
}

TEST_CASE("Chief-R30-NEW-P3-01 TW halted tick is never session-ready on push, cache or fallback") {
    Tw h;
    h.tw_tick(h.now(), true);
    REQUIRE(h.pushed.size() == 1);
    CHECK(h.pushed.back().is_halted);
    CHECK_FALSE(h.pushed.back().rth_session_ready);
    CHECK_FALSE(h.poll().rth_session_ready);
    h.clock.advance_ms(1'000);
    const auto resume = h.now();
    h.tw_tick(resume, false);
    REQUIRE(h.pushed.size() == 2);
    CHECK_FALSE(h.pushed.back().is_halted);
    CHECK(h.pushed.back().rth_session_ready);
    CHECK(h.poll().rth_session_ready);
    h.clock.advance_ms(16'000);
    const auto late = h.yahoo(h.sym, resume - 1);
    CHECK_FALSE(late.is_halted);
    CHECK(late.is_stale);
    CHECK_FALSE(late.rth_session_ready);
    CHECK(h.yahoo(h.sym, resume + 1).rth_session_ready);
}

TEST_CASE("Chief-R29-NEW-P1-01 yesterday's TW halt does not turn today's first normal tick into a resume") {
    Tw h;
    h.tw_tick(h.now(), true);
    REQUIRE(h.poll().is_halted);
    h.clock.advance_ms(86'400'000);
    const auto first = h.now();
    h.tw_tick(first, false);
    REQUIRE(h.poll().rth_session_ready);
    h.clock.advance_ms(16'000);
    const auto q = h.yahoo(h.sym, first - 1);
    CHECK_FALSE(q.is_halted);
    CHECK_FALSE(q.is_stale);
    CHECK(q.rth_session_ready);
}

TEST_CASE("Chief-R30-NEW-P2-01 TW older poll returns the retained tick with current suspension and source age") {
    for (const bool suspended : {false, true}) for (const int elapsed : {16'000, 900'000, 900'001}) {
        CAPTURE(suspended);
        CAPTURE(elapsed);
        Tw h;
        const auto t = h.now();
        h.tw_tick(t, false);
        REQUIRE(h.poll().rth_session_ready);
        REQUIRE(h.io->contracts == 0);
        h.clock.advance_ms(elapsed);
        h.io->suspended = suspended;
        h.snapshot(t - 1, "98");
        const auto q = h.poll();
        REQUIRE(h.io->contracts == 1);
        REQUIRE(h.io->polls == 1);
        CHECK(q.origin == feeds::QuoteOrigin::StreamTick);
        CHECK(q.price == px("101"));
        CHECK(q.ts_utc_ms == t);
        CHECK(q.is_halted == suspended);
        CHECK(q.is_stale == (elapsed > 900'000));
        CHECK(q.rth_session_ready == (!suspended && elapsed <= 900'000));
        const auto [cached, age] = h.api.get_cached_quote_with_age(h.sym);
        REQUIRE(cached);
        CHECK(age == elapsed);
        CHECK(cached->is_halted == suspended);
        CHECK(cached->rth_session_ready == q.rth_session_ready);
    }
}

TEST_CASE("Chief-R30-NEW-P2-01 TW cache TTL cannot extend the exchange timestamp") {
    Tw h;
    h.tw_tick(h.now() - 900'000, false);
    REQUIRE(h.poll().rth_session_ready);
    h.clock.advance_ms(1);
    const auto aged = h.poll();
    CHECK(aged.is_stale);
    CHECK_FALSE(aged.rth_session_ready);
    CHECK(h.io->polls == 0);
}

TEST_CASE("R30-S1-NEW-P1-04 US eight-hour future snapshot never suppresses the next valid poll") {
    Us h;
    const auto t = h.now();
    h.snapshot(t + 8 * 60 * 60 * 1'000, "105");
    h.io->row["buy_price"] = "104";
    h.io->row["sell_price"] = "105";
    const auto bad = h.poll();
    CHECK(bad.is_stale);
    CHECK_FALSE(bad.rth_session_ready);
    CHECK_FALSE(h.api.get_cached_quote_with_age(h.sym).first);
    CHECK_FALSE(h.api.snapshot_book_hint(h.sym));
    CHECK_FALSE(h.md.cached_raw_quote_with_age(h.sym));
    h.clock.advance_ms(16'000);
    h.snapshot(h.now(), "101");
    const auto good = h.poll();
    CHECK(h.io->polls == 2);
    CHECK(good.price == px("101"));
    CHECK(good.ts_utc_ms == t + 16'000);
    CHECK_FALSE(good.is_stale);
    CHECK(good.rth_session_ready);
    const auto [cached, age] = h.api.get_cached_quote_with_age(h.sym);
    REQUIRE(cached);
    CHECK(cached->ts_utc_ms == good.ts_utc_ms);
    CHECK(age == 0);
    CHECK(h.md.cached_raw_quote_no_override(h.sym).price == good.price);
}

TEST_CASE("R30-S1-NEW-P1-04 US future prefetch cannot overwrite a good quote, book or poll age") {
    Us h;
    const auto t = h.now();
    h.snapshot(t);
    h.io->row["buy_price"] = "99";
    h.io->row["sell_price"] = "100";
    REQUIRE(h.poll().rth_session_ready);
    REQUIRE(h.api.snapshot_book_hint(h.sym));
    h.clock.advance_ms(16'000);
    h.snapshot(h.now() + 60'001, "91", true);
    h.io->row["buy_price"] = "90";
    h.io->row["sell_price"] = "91";
    h.api.prefetch_quotes({h.sym});
    REQUIRE(h.io->polls == 2);
    CHECK_FALSE(h.api.is_halted(h.sym));
    const auto [cached, age] = h.api.get_cached_quote_with_age(h.sym);
    REQUIRE(cached);
    CHECK(cached->price == px("100"));
    CHECK(cached->ts_utc_ms == t);
    CHECK(age == 16'000);
    CHECK(h.md.cached_raw_quote_no_override(h.sym).ts_utc_ms == t);
    const auto book = h.api.snapshot_book_hint(h.sym);
    REQUIRE(book);
    REQUIRE_FALSE(book->bids.empty());
    CHECK(book->bids.front().price == px("99"));
    h.snapshot(h.now(), "102");
    CHECK(h.poll().price == px("102"));
    CHECK(h.io->polls == 3);
}

TEST_CASE("R30-S1-NEW-P1-04 US wall clock correction retires an invalid cache floor even inside the TTL") {
    Us h;
    const auto t = h.now();
    h.clock.set_utc_ms(t + 120'000);
    h.snapshot(h.now(), "103");
    REQUIRE(h.poll().rth_session_ready);
    h.clock.set_utc_ms(t);
    h.snapshot(t, "101");
    const auto replacement = h.poll();
    CHECK(h.io->polls == 2);
    CHECK(replacement.ts_utc_ms == t);
    CHECK(replacement.price == px("101"));
    CHECK(replacement.rth_session_ready);
    h.clock.advance_ms(16'000);
    h.snapshot(t - 1, "99");
    const auto retained = h.poll();
    CHECK(retained.ts_utc_ms == t);
    CHECK(retained.price == replacement.price);
}

TEST_CASE("R30-S1-NEW-P1-05 native reconnect resumes only explicitly listed quote halts") {
    Us h;
    const auto t = h.now();
    h.snapshot(t, "100", true);
    REQUIRE(h.poll().is_halted);
    for (const std::string code : {"MSFT", "TSLA"}) {
        h.io->row["code"] = code;
        const auto verified = h.api.verify_live_snapshot_quote(code);
        REQUIRE(verified);
        REQUIRE(h.api.is_halted(code));
    }
    h.io->emit("evt.halt", {{"region", "US"}, {"scope", "symbol"}, {"code", h.sym}, {"is_halted", true}, {"seq", 1}});
    h.clock.advance_ms(5'000);
    h.halt_snapshot(2, 3, FeedJson::array({
        {{"scope", "symbol"}, {"code", "AAPL"}, {"is_halted", true}, {"seq", 1}},
        {{"scope", "symbol"}, {"code", "aapl"}, {"is_halted", false}, {"seq", 2}},
        {{"scope", "symbol"}, {"code", "MSFT"}, {"is_halted", false}, {"seq", 3}}}));
    CHECK(h.api.is_halt_coverage_ok());
    CHECK_FALSE(h.api.is_halted("AAPL"));
    CHECK_FALSE(h.api.is_halted("MSFT"));
    CHECK(h.api.is_halted("TSLA"));
    const auto prior = h.poll();
    CHECK_FALSE(prior.is_halted);
    CHECK(prior.is_stale);
    CHECK_FALSE(prior.rth_session_ready);
    REQUIRE_FALSE(h.pushed.empty());
    CHECK_FALSE(h.pushed.back().is_halted);
    CHECK_FALSE(h.pushed.back().rth_session_ready);
    CHECK(h.pushed.back().is_stale);
    h.snapshot(h.now() - 1, "101");
    CHECK_FALSE(h.api.verify_live_snapshot_quote(h.sym));
    h.snapshot(h.now(), "101");
    h.io->row.erase("tradable_status");
    const auto fresh = h.api.verify_live_snapshot_quote(h.sym);
    REQUIRE(fresh);
    CHECK(fresh->rth_session_ready);
    CHECK_FALSE(fresh->is_halted);
}

TEST_CASE("R30-S1-NEW-P1-05 malformed or replayed native snapshots cannot release a newer quote halt") {
    Us h;
    h.snapshot(h.now(), "100", true);
    REQUIRE(h.poll().is_halted);
    const FeedJson resume{{"scope", "symbol"}, {"code", h.sym}, {"is_halted", false}, {"seq", 5}};
    h.halt_snapshot(2, 5, FeedJson::array({resume, {{"scope", "symbol"}}}));
    CHECK_FALSE(h.api.is_halt_coverage_ok());
    CHECK(h.api.is_halted(h.sym));
    h.halt_snapshot(3, 5, FeedJson::array({resume}));
    REQUIRE_FALSE(h.api.is_halted(h.sym));
    h.clock.advance_ms(16'000);
    h.snapshot(h.now(), "101", true);
    REQUIRE(h.poll().is_halted);
    h.halt_snapshot(4, 5, FeedJson::array({resume}));
    CHECK(h.api.is_halted(h.sym));
    h.halt_snapshot(5, 6, FeedJson::array({{{"scope", "symbol"}, {"code", h.sym}, {"is_halted", "false"}, {"seq", 6}}}));
    h.halt_snapshot(6, 6, FeedJson::array());
    CHECK(h.api.is_halted(h.sym));
    CHECK(h.poll().is_halted);
}

TEST_CASE("R30-S1-NEW-P1-05 a newer live symbol halt wins over an in-flight reconnect snapshot") {
    Us h;
    h.snapshot(h.now(), "100", true);
    REQUIRE(h.poll().is_halted);
    h.io->emit("evt.halt", {{"region", "US"}, {"scope", "symbol"}, {"code", h.sym}, {"is_halted", true}, {"seq", 8}});
    h.halt_snapshot(2, 7, FeedJson::array({{{"scope", "symbol"}, {"code", h.sym}, {"is_halted", false}, {"seq", 7}}}));
    CHECK(h.api.is_halted(h.sym));
    // Dropping the event-book entry alone cannot clear the independent quote halt.
    h.halt_snapshot(3, 8, FeedJson::array());
    CHECK(h.api.is_halted(h.sym));
    h.halt_snapshot(4, 9, FeedJson::array({{{"scope", "symbol"}, {"code", h.sym}, {"is_halted", false}, {"seq", 9}}}));
    CHECK_FALSE(h.api.is_halted(h.sym));
    CHECK_FALSE(h.poll().rth_session_ready);
}

namespace {
struct AsyncRefreshTransport final : broker::IShioajiTransport {
    std::function<broker::RpcResult(const std::string&, const FeedJson&)> on_call;
    std::atomic<int> opens{0};
    std::atomic<int> fetch_calls{0};
    std::atomic<int> get_calls{0};
    std::atomic<int> info_calls{0};
    std::atomic<int> place_calls{0};

    tl::expected<FeedJson, std::string> start() override { return FeedJson::object(); }
    void stop() override {}
    bool ready() const override { return true; }
    int generation() const override { return 1; }
    broker::SidecarTier tier() const noexcept override { return broker::SidecarTier::Live; }
    broker::ShioajiTransportKind kind() const noexcept override { return broker::ShioajiTransportKind::Python; }
    std::string last_error() const override { return {}; }
    void add_event_handler(const std::string&, broker::SidecarRpc::EventHandler) override {}
    void add_restart_handler(const std::string&, std::function<void(int)>) override {}
    void remove_handlers(const std::string&) override {}

    broker::RpcResult call(const std::string& method, FeedJson params, int) override {
        if (method == "session.open") {
            const int n = ++opens;
            return FeedJson{{"session_id", "sid-tw-async"}, {"login_id", n}, {"lease_epoch", n}, {"simulation", false},
                            {"stock_account", {{"broker_id", "9A95"}, {"account_id", "1234567"}, {"signed", true}}},
                            {"us_account", nullptr}};
        }
        if (method == "session.close") return FeedJson{{"ok", true}};
        if (method == "session.ca_expiry") return FeedJson{{"expires_at", nullptr}};
        if (method == "contract.fetch") ++fetch_calls;
        if (method == "contract.get") ++get_calls;
        if (method == "contract.info") ++info_calls;
        if (method == "order.place") ++place_calls;
        if (on_call) return on_call(method, params);
        return FeedJson::object();
    }
    broker::RpcResult call_guarded(const std::string& m, FeedJson p, int t,
                                   std::shared_ptr<const std::atomic<bool>>) override {
        return call(m, std::move(p), t);
    }
};

broker::ShioajiCredentials live_tw_creds() {
    return broker::ShioajiCredentials{"k-tw", "s-tw", "/tmp/ca.pfx", "pw", "A123456789", false};
}
}  // namespace

TEST_CASE("TW daily 08:00 contract.fetch runs off-strand without blocking callers and fails closed until done") {
    core::ManualClock clock(m4a::tpe("2026-12-21", 7, 55), 100'000);
    m3test::MockHttp http;
    market::QuoteBoard board;
    market::TwseCalendarRegistry cal;
    feeds::MarketDataProvider md(feeds::MdpOptions{core::Market::TW, 60'000, false, false}, http, clock, cal);
    broker::SessionPool pool;
    auto tr = std::make_shared<AsyncRefreshTransport>();

    std::promise<void> fetch_entered;
    auto entered_f = fetch_entered.get_future();
    std::promise<void> release_fetch;
    auto release_f = release_fetch.get_future().share();
    std::atomic<bool> entered_once{false};

    tr->on_call = [&](const std::string& method, const FeedJson& p) -> broker::RpcResult {
        if (method == "contract.fetch") {
            if (!entered_once.exchange(true)) fetch_entered.set_value();
            release_f.wait();
            return FeedJson{{"ok", true}};
        }
        if (method == "contract.get") {
            return FeedJson{{"contract", {{"code", p.at("code")}, {"exchange", "TSE"}, {"update_date", "2026-12-21"},
                                          {"reference", "90.00"}, {"limit_down", "81.00"}, {"limit_up", "99.00"},
                                          {"trading_suspended", false}}}};
        }
        if (method == "contract.info") {
            return FeedJson{{"stock_info", {{"code", p.at("code")}, {"update_date", "2026-12-21"},
                                            {"disposition_level", 0}, {"prepay_ratio", 0}}}};
        }
        return FeedJson::object();
    };

    broker::ShioajiTWBroker tw(broker::ShioajiDeps{tr, md, board, clock, cal, pool}, live_tw_creds());
    REQUIRE(tw.connect().connected);

    // Cross into 08:00:05 CST: first contract/disposition call triggers async contract.fetch and returns immediately.
    clock.set_utc_ms(m4a::tpe("2026-12-21", 8, 0) + 5'000);
    clock.advance_ms(305'000);
    const auto disp_busy = tw.get_disposition_info("0050");
    REQUIRE(disp_busy.has_value());
    CHECK(disp_busy->status_unknown);  // Live fails closed without piling onto query lane
    REQUIRE(entered_f.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    CHECK(tr->info_calls.load() == 0);

    CHECK_FALSE(tw.get_reference_price("0050").has_value());
    CHECK_THROWS_AS(tw.get_price_limits("0050"), std::runtime_error);
    broker::BrokerOrderRequest req;
    req.symbol = core::Symbol("0050");
    req.action = core::Action::Buy;
    req.quantity = core::Shares::of(100);
    req.order_type = core::OrderType::Lmt;
    req.tif = broker::TifType::Rod;
    req.limit_price = core::OrderPx::snap(px("90.00"), px("0.05"), core::Round::HalfEven).value();
    const auto placed = tw.place_order(req);
    CHECK(placed.status == broker::OrderOutcome::Rejected);
    CHECK(placed.error_code == broker::BrokerErrorCode::BrokerUnhealthy);  // transient, never permanent "找不到合約"
    CHECK(tr->fetch_calls.load() == 1);  // single-flight across all callers
    CHECK(tr->get_calls.load() == 0);
    CHECK(tr->place_calls.load() == 0);

    // Release background fetch -> next cycle immediately reads today's contract & locks refetch_done_day_.
    release_fetch.set_value();
    std::optional<core::Px> ref;
    for (int i = 0; i < 200 && !ref.has_value(); ++i) {
        ref = tw.get_reference_price("0050");
        if (!ref) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(ref.has_value());
    CHECK(*ref == px("90.00"));
    const auto lim = tw.get_price_limits("0050");
    CHECK(lim.first == px("81.00"));
    CHECK(lim.second == px("99.00"));
    CHECK_FALSE(tw.get_disposition_info("0050").has_value());
    CHECK(tr->info_calls.load() == 1);

    // 4 minutes later: refetch_done_day_ already locked on today's update_date -> zero repeated contract.fetch!
    clock.set_utc_ms(m4a::tpe("2026-12-21", 8, 4) + 5'000);
    clock.advance_ms(240'000);
    CHECK_FALSE(tw.get_disposition_info("0050").has_value());
    CHECK(tw.get_reference_price("0050") == px("90.00"));
    CHECK(tr->fetch_calls.load() == 1);
}

TEST_CASE("TW async contract.fetch failure backs off from completion, isolates reconnect gen, and joins on teardown") {
    // 1) Failure backoff counts from RPC completion (prevents 0ms retry loop after slow timeout).
    {
        core::ManualClock clock(m4a::tpe("2026-12-21", 7, 55), 100'000);
        m3test::MockHttp http;
        market::QuoteBoard board;
        market::TwseCalendarRegistry cal;
        feeds::MarketDataProvider md(feeds::MdpOptions{core::Market::TW, 60'000, false, false}, http, clock, cal);
        broker::SessionPool pool;
        auto tr = std::make_shared<AsyncRefreshTransport>();

        std::promise<void> retry_started;
        auto retry_started_f = retry_started.get_future();
        std::atomic<int> attempt{0};

        tr->on_call = [&](const std::string& method, const FeedJson&) -> broker::RpcResult {
            if (method == "contract.fetch") {
                const int n = ++attempt;
                if (n == 1) {
                    clock.advance_ms(45'000);  // slow 45s timeout (> 30s backoff from start!)
                    return tl::unexpected(broker::RpcError{-32000, "timeout", FeedJson(), true, false, "contract.fetch"});
                }
                if (n == 2) retry_started.set_value();
                return FeedJson{{"ok", true}};
            }
            return FeedJson::object();
        };
        broker::ShioajiTWBroker tw(broker::ShioajiDeps{tr, md, board, clock, cal, pool}, live_tw_creds());
        REQUIRE(tw.connect().connected);
        clock.set_utc_ms(m4a::tpe("2026-12-21", 8, 0) + 5'000);
        clock.advance_ms(305'000);
        (void)tw.get_reference_price("0050");
        // Wait until first failed worker clears inflight (contract.get would run once inflight clears).
        for (int i = 0; i < 200 && tr->get_calls.load() == 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            if (attempt.load() >= 1) (void)tw.get_reference_price("0050");
        }
        CHECK(tr->fetch_calls.load() == 1);
        clock.advance_ms(1'000);  // only 1s since completion -> must NOT re-trigger contract.fetch
        (void)tw.get_reference_price("0050");
        CHECK(tr->fetch_calls.load() == 1);
        clock.advance_ms(30'000);  // 31s since completion -> retry launches cleanly
        (void)tw.get_reference_price("0050");
        REQUIRE(retry_started_f.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
        CHECK(tr->fetch_calls.load() == 2);
    }

    // 2) Reconnect generation isolation + destructor clean join while worker is still running.
    {
        core::ManualClock clock(m4a::tpe("2026-12-21", 7, 55), 100'000);
        m3test::MockHttp http;
        market::QuoteBoard board;
        market::TwseCalendarRegistry cal;
        feeds::MarketDataProvider md(feeds::MdpOptions{core::Market::TW, 60'000, false, false}, http, clock, cal);
        broker::SessionPool pool;
        auto tr = std::make_shared<AsyncRefreshTransport>();

        std::promise<void> old_entered;
        auto old_entered_f = old_entered.get_future();
        std::promise<void> old_release;
        auto old_release_f = old_release.get_future().share();
        std::atomic<bool> old_done{false};

        tr->on_call = [&](const std::string& method, const FeedJson& p) -> broker::RpcResult {
            if (method == "contract.fetch") {
                old_entered.set_value();
                old_release_f.wait();
                old_done.store(true);
                return FeedJson{{"ok", true}};
            }
            if (method == "contract.get") {
                return FeedJson{{"contract", {{"code", p.at("code")}, {"exchange", "TSE"}, {"update_date", "2026-12-21"},
                                              {"reference", "90.00"}, {"limit_down", "81.00"}, {"limit_up", "99.00"},
                                              {"trading_suspended", false}}}};
            }
            return FeedJson::object();
        };

        std::thread releaser;
        {
            broker::ShioajiTWBroker tw(broker::ShioajiDeps{tr, md, board, clock, cal, pool}, live_tw_creds());
            REQUIRE(tw.connect().connected);
            clock.set_utc_ms(m4a::tpe("2026-12-21", 8, 0) + 5'000);
            clock.advance_ms(305'000);
            CHECK_FALSE(tw.get_reference_price("0050").has_value());
            REQUIRE(old_entered_f.wait_for(std::chrono::seconds(2)) == std::future_status::ready);

            // Reconnect bumps gen_: new session is NOT gated by old worker and immediately serves fresh contracts!
            tw.disconnect();
            REQUIRE(tw.connect().connected);
            CHECK(tw.get_reference_price("0050") == px("90.00"));
            CHECK(tr->get_calls.load() == 1);

            // Release old worker shortly after destructor begins -> destructor must join cleanly with zero UB.
            releaser = std::thread([&] {
                std::this_thread::sleep_for(std::chrono::milliseconds(25));
                old_release.set_value();
            });
        }
        releaser.join();
        CHECK(old_done.load());
    }

    // 3) Post-08:00 connect with stale update_date retries contract.fetch asynchronously after 3m window.
    {
        core::ManualClock clock(m4a::tpe("2026-12-21", 8, 1), 100'000);
        m3test::MockHttp http;
        market::QuoteBoard board;
        market::TwseCalendarRegistry cal;
        feeds::MarketDataProvider md(feeds::MdpOptions{core::Market::TW, 60'000, false, false}, http, clock, cal);
        broker::SessionPool pool;
        auto tr = std::make_shared<AsyncRefreshTransport>();
        std::atomic<bool> updated{false};
        tr->on_call = [&](const std::string& method, const FeedJson& p) -> broker::RpcResult {
            if (method == "contract.fetch") {
                updated.store(true);
                return FeedJson{{"ok", true}};
            }
            if (method == "contract.get") {
                return FeedJson{{"contract", {{"code", p.at("code")}, {"exchange", "TSE"},
                                              {"update_date", updated.load() ? "2026-12-21" : "2026-12-18"},
                                              {"reference", "90.00"}, {"limit_down", "81.00"}, {"limit_up", "99.00"},
                                              {"trading_suspended", false}}}};
            }
            return FeedJson::object();
        };
        broker::ShioajiTWBroker tw(broker::ShioajiDeps{tr, md, board, clock, cal, pool}, live_tw_creds());
        REQUIRE(tw.connect().connected);
        CHECK_FALSE(tw.get_reference_price("0050").has_value());  // stale 2026-12-18 rejected fail-closed
        CHECK(tr->fetch_calls.load() == 0);                       // throttled (< 3m since 08:01 session.open)
        clock.advance_ms(181'000);                                // 08:04:01 CST -> > 3m post-08 retry window
        (void)tw.get_reference_price("0050");                     // stale contract.get triggers async retry
        std::optional<core::Px> ref;
        for (int i = 0; i < 200 && !ref.has_value(); ++i) {
            ref = tw.get_reference_price("0050");
            if (!ref) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        REQUIRE(ref.has_value());
        CHECK(*ref == px("90.00"));
        CHECK(tr->fetch_calls.load() == 1);
    }
}

}  // namespace wave31
