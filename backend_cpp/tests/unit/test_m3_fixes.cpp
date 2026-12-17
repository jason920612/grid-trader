// M3 red-team fix regressions, in-process part (no sidecar process):
//   P1-2 line-cap negotiation + reply-id recovery, P1-4 restart-delay policy, P1-5 null settlements, P1-6 QuoteBoard
//   ordering + snapshot-is-not-a-trade gating, P1-8 ATC normalization (paper), P2-6 live hello allow-list,
//   P2-12 HTTPS-only client + 4 MiB default cap, P2-14 NaN buying_power + non-reserving stream budget,
//   P2-15 single-rounding US fee, fill-after-cancel race, nothing stored before a throwing call.
#include "doctest_include.hpp"

#include "broker/paper_broker.hpp"
#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"
#include "broker/sidecar_supervisor.hpp"
#include "core/civil_time.hpp"
#include "m3_mock_http.hpp"

using namespace gt;
using namespace gt::broker;

namespace {

core::Px px(const char* s) { return core::parse_px(s).value(); }
core::Money money(const char* s) { return core::parse_money(s).value(); }
FeedJson parse(const char* s) { return feeds::parse_feed_json(s); }
std::int64_t ny(const char* d, int h) { return core::from_new_york({core::parse_iso_date(d).value(), {h, 0, 0, 0}}); }
std::int64_t tpe(const char* d, int h) { return core::from_taipei({core::parse_iso_date(d).value(), {h, 0, 0, 0}}); }

BrokerOrderRequest req(const char* sym, core::Action a, std::int64_t qty, const char* limit, core::OrderType ot,
                       TifType tif) {
    BrokerOrderRequest r;
    r.symbol = core::Symbol(sym);
    r.action = a;
    r.quantity = core::Shares::of(qty);
    r.order_type = ot;
    r.tif = tif;
    if (limit != nullptr) r.limit_price = core::OrderPx::snap(px(limit), px("0.01"), core::Round::HalfEven).value();
    return r;
}

struct PaperEnv {
    m3test::MockHttp http;
    core::ManualClock clock;
    market::TwseCalendarRegistry cal;
    feeds::MarketDataProvider md;
    PaperBroker broker;
    PaperEnv(core::Market m, std::int64_t utc_ms)
        : clock(utc_ms, 1'000'000), md(feeds::MdpOptions{m, 60'000, true, true}, http, clock, cal),
          broker(PaperOptions{m, core::Ratio::from_raw(80'000), {}}, md, clock, cal) {}
};

feeds::Quote quote(const char* sym, const char* price, std::int64_t ts) {
    feeds::Quote q;
    q.symbol = sym;
    q.price = px(price);
    q.ts_utc_ms = ts;
    q.rth_session_ready = true;
    q.source = feeds::QuoteSource::ShioajiTw;
    return q;
}

}  // namespace

TEST_SUITE("m3.fixes.pure") {
    TEST_CASE("P1-2: max_line_bytes negotiation is clamped; a reply id is recovered from an over-long line's head") {
        CHECK(negotiate_max_line_bytes(FeedJson::object()) == kRpcDefaultMaxLineBytes);
        CHECK(kRpcDefaultMaxLineBytes == std::size_t{16} << 20U);
        CHECK(negotiate_max_line_bytes(parse(R"({"max_line_bytes":16777216})")) == std::size_t{16} << 20U);
        CHECK(negotiate_max_line_bytes(parse(R"({"max_line_bytes":1048576})")) == std::size_t{1} << 20U);
        CHECK(negotiate_max_line_bytes(parse(R"({"max_line_bytes":1})")) == kRpcMinMaxLineBytes);
        CHECK(negotiate_max_line_bytes(parse(R"({"max_line_bytes":4294967296})")) == kRpcMaxMaxLineBytes);
        CHECK(negotiate_max_line_bytes(parse(R"({"max_line_bytes":-5})")) == kRpcDefaultMaxLineBytes);
        CHECK(negotiate_max_line_bytes(parse(R"({"max_line_bytes":"16777216"})")) == kRpcDefaultMaxLineBytes);
        CHECK(reply_id_of_prefix(R"({"jsonrpc":"2.0","id":42,"result":{"trades":[)") == std::optional<std::int64_t>(42));
        CHECK(reply_id_of_prefix(R"({"jsonrpc":"2.0","id": 7})") == std::optional<std::int64_t>(7));
        CHECK_FALSE(reply_id_of_prefix(R"({"jsonrpc":"2.0","method":"evt.tick","params":{)").has_value());
        CHECK_FALSE(reply_id_of_prefix(R"({"jsonrpc":"2.0","id":"abc"})").has_value());
        CHECK_FALSE(reply_id_of_prefix(R"({"jsonrpc":"2.0","id":12x})").has_value());
    }

    TEST_CASE("P1-4: restart delay - back-off ladder, hourly cap and maintenance window -> the long interval") {
        SupervisorOptions o;
        o.backoff_ms = {1'000, 2'000, 5'000};
        o.maintenance_backoff_ms = 300'000;
        o.max_restarts_per_hour = 12;
        CHECK(restart_delay_ms(o, 0, 0, false) == 1'000);
        CHECK(restart_delay_ms(o, 2, 5, false) == 5'000);
        CHECK(restart_delay_ms(o, 9, 11, false) == 5'000);   // last step repeats
        CHECK(restart_delay_ms(o, 1, 12, false) == 300'000);  // 12 spawns this hour: capped
        CHECK(restart_delay_ms(o, 0, 0, true) == 300'000);    // 06:00-08:00 Taipei maintenance
        CHECK(SupervisorOptions{}.stable_reset_ms == 300'000);
        CHECK(SupervisorOptions{}.max_restarts_per_hour == 12);
    }

    TEST_CASE("P2-6: the LIVE tier accepts only sdk.name == \"shioaji\" (allow-list, not a deny-list)") {
        const auto hello = [](const char* sdk) {
            FeedJson h = parse(R"({"protocol_version":"1.1","tier":"live","pid":77})");
            if (sdk != nullptr) h["sdk"] = FeedJson{{"name", sdk}};
            return h;
        };
        CHECK_FALSE(SidecarSupervisor::validate_hello(SidecarTier::Live, hello("shioaji"), 77).has_value());
        for (const char* bad : {"fake-shioaji", "Shioaji", "shioaji2", "", "sj"}) {
            const auto refused = SidecarSupervisor::validate_hello(SidecarTier::Live, hello(bad), 77);
            REQUIRE_MESSAGE(refused.has_value(), bad);
            CHECK(refused->find("real-money firewall") != std::string::npos);
        }
        CHECK(SidecarSupervisor::validate_hello(SidecarTier::Live, hello(nullptr), 77).has_value());  // no sdk at all
        FeedJson numeric = hello(nullptr);
        numeric["sdk"] = FeedJson{{"name", 1}};
        CHECK(SidecarSupervisor::validate_hello(SidecarTier::Live, numeric, 77).has_value());
        CHECK_FALSE(SidecarSupervisor::validate_hello(SidecarTier::Sim, parse(R"({"protocol_version":"1.1","tier":"sim","pid":5,"sdk":{"name":"fake-shioaji"}})"), 5).has_value());
    }

    TEST_CASE("P1-5 / P2-14: null settlements are unverified; a NaN buying_power never falls back to the balance") {
        const std::int64_t morning = tpe("2026-12-04", 9);
        const auto tw_null = parse_tw_balance(parse(R"({"acc_balance":"1000","status":"Fetched"})"), FeedJson(), morning);
        REQUIRE(tw_null.has_value());
        CHECK_FALSE(tw_null->settlement_verified);
        const auto tw_empty = parse_tw_balance(parse(R"({"acc_balance":"1000","status":"Fetched"})"), parse("[]"), morning);
        REQUIRE(tw_empty.has_value());
        CHECK(tw_empty->settlement_verified);
        const auto us_null = parse_us_balance(parse(R"({"currency":"USD","status":"Fetched","buying_power":"10","balance":"12"})"), FeedJson());
        REQUIRE(us_null.has_value());
        CHECK_FALSE(us_null->settlement_verified);
        CHECK(us_null->available_cash == money("10"));
        CHECK(parse_us_balance(parse(R"({"currency":"USD","status":"Fetched","buying_power":"10","balance":"12"})"), parse("[]"))->settlement_verified);
        // the sidecar maps NaN / inf to null: a PRESENT canonical field that is not a finite number -> unknown
        CHECK_FALSE(parse_us_balance(parse(R"({"currency":"USD","status":"Fetched","buying_power":null,"balance":"26000"})"), parse("[]")).has_value());
        CHECK_FALSE(parse_us_balance(parse(R"({"currency":"USD","status":"Fetched","buying_power":"NaN","balance":"26000"})"), parse("[]")).has_value());
        CHECK_FALSE(parse_us_balance(parse(R"({"currency":"USD","status":"Fetched","buying_power":"5","balance":"inf"})"), parse("[]")).has_value());
        CHECK(parse_us_balance(parse(R"({"currency":"USD","status":"Fetched","available_balance":"7"})"), parse("[]"))->available_cash == money("7"));
    }

    TEST_CASE("P2-14: stream budget planning never reserves streams") {
        SessionPool pool;
        pool.acquire("s");
        CHECK(pool.grant_streams("s", "tw", 100) == 100);
        CHECK(pool.available_streams("s", "us") == 50);
        CHECK(pool.available_streams("s", "us") == 50);  // asking twice reserves nothing
        CHECK(pool.streams_in_use("s") == 100);
        CHECK(pool.available_streams("s", "tw") == 150);  // an owner's own streams do not count against it
    }

    TEST_CASE("P2-12: CurlHttpClient is HTTPS-only by default; plain http only by explicit opt-in; 4 MiB cap") {
        CHECK(feeds::HttpRequestSpec{}.max_body_bytes == std::size_t{4} << 20U);
        CHECK(feeds::url_scheme_allowed("https://query1.finance.yahoo.com/v8", false));
        CHECK(feeds::url_scheme_allowed("HTTPS://x.example/", false));
        CHECK_FALSE(feeds::url_scheme_allowed("http://127.0.0.1:1/", false));
        CHECK_FALSE(feeds::url_scheme_allowed("ftp://x/", true));
        CHECK_FALSE(feeds::url_scheme_allowed("https://", false));
        CHECK(feeds::url_scheme_allowed("http://127.0.0.1:1/", true));
        feeds::CurlHttpClient client;
        feeds::HttpRequestSpec rq;
        rq.url = "http://127.0.0.1:1/never";
        const auto r = client.perform(rq);  // refused before any socket: no network involved
        CHECK(r.outcome == feeds::HttpOutcome::Transport);
        CHECK(r.error.find("only https://") != std::string::npos);
    }
}

TEST_SUITE("m3.fixes.quote_board") {
    TEST_CASE("P1-6: QuoteBoard ordering guard - an older tick / book / snapshot never overwrites newer data") {
        market::QuoteBoard board;
        const core::Symbol s("2330");
        market::TickUpdate t;
        t.simtrade = false;
        t.close = px("600");
        t.ts_utc_ms = 2'000;
        REQUIRE(board.apply_tick(s, core::OrderLot::Common, t));
        market::TickUpdate old = t;
        old.close = px("590");
        old.ts_utc_ms = 1'999;
        CHECK_FALSE(board.apply_tick(s, core::OrderLot::Common, old));
        CHECK(board.rejected_out_of_order() == 1U);
        CHECK(board.snapshot(s, core::OrderLot::Common)->last == px("600"));
        market::TickUpdate same = t;
        same.close = px("601");
        CHECK(board.apply_tick(s, core::OrderLot::Common, same));  // equal ts is fine (same millisecond)
        market::BidAskUpdate b;
        b.simtrade = false;
        b.ts_utc_ms = 5'000;
        CHECK_FALSE(board.apply_bidask(s, core::OrderLot::Common, b));
        b.bids[0] = {px("600"), 10};
        b.asks[0] = {px("601"), 10};
        REQUIRE(board.apply_bidask(s, core::OrderLot::Common, b));
        b.ts_utc_ms = 4'000;
        CHECK_FALSE(board.apply_bidask(s, core::OrderLot::Common, b));
        // a snapshot poll is NOT a trade and never lands behind the last stream trade
        CHECK_FALSE(board.apply_snapshot(s, core::OrderLot::Common, px("580"), 1'500));
        CHECK(board.apply_snapshot(s, core::OrderLot::Common, px("602"), 3'000));
        const auto snap = board.snapshot(s, core::OrderLot::Common).value();
        CHECK(snap.last == px("601"));
        CHECK(snap.trade_ts_ms == 2'000);
        CHECK((snap.has_snapshot && snap.snapshot_px == px("602") && snap.snapshot_ts_ms == 3'000));
        CHECK_FALSE(board.apply_snapshot(s, core::OrderLot::Common, px("603"), 2'999));  // older than the last poll
        market::QuoteBoard fresh;
        REQUIRE(fresh.apply_snapshot(core::Symbol("0050"), core::OrderLot::Common, px("195"), 10));
        const auto only_poll = fresh.snapshot(core::Symbol("0050"), core::OrderLot::Common).value();
        CHECK_FALSE(only_poll.has_trade);  // has_trade stays reserved for real stream trades
        CHECK(only_poll.last.is_zero());
    }

    TEST_CASE("P1-6: put_live_quote never writes halted / not-ready / stale / synthetic prices or stream trades") {
        m3test::MockHttp http;
        core::ManualClock clock(tpe("2026-12-04", 10), 1'000);
        market::TwseCalendarRegistry cal;
        market::QuoteBoard board;
        feeds::MarketDataProvider md(feeds::MdpOptions{core::Market::TW, 60'000, false, false}, http, clock, cal, nullptr, &board);
        const std::int64_t now = clock.now_utc_ms();
        feeds::Quote halted = quote("2330", "600", now);
        halted.is_halted = true;
        md.put_live_quote(halted);
        feeds::Quote locked = quote("2317", "189.5", now);  // parse_snapshot's locked-limit price: open == 0
        locked.rth_session_ready = false;
        md.put_live_quote(locked);
        feeds::Quote stale = quote("0050", "195", now);
        stale.is_stale = true;
        md.put_live_quote(stale);
        CHECK(board.slot_count() == 0U);  // none of them reached the board
        CHECK(md.cached_raw_quote_no_override("2330").price == px("600"));  // ... but they are still cached
        market::TickUpdate t;  // a real stream trade
        t.simtrade = false;
        t.close = px("610");
        t.ts_utc_ms = now;
        REQUIRE(board.apply_tick(core::Symbol("6488"), core::OrderLot::Common, t));
        md.put_live_quote(quote("6488", "605", now - 60'000));  // an older poll
        auto s = board.snapshot(core::Symbol("6488"), core::OrderLot::Common).value();
        CHECK(s.last == px("610"));
        CHECK_FALSE(s.has_snapshot);
        md.put_live_quote(quote("6488", "611", now + 1'000));  // a newer poll: snapshot field only
        s = board.snapshot(core::Symbol("6488"), core::OrderLot::Common).value();
        CHECK(s.last == px("610"));
        CHECK(s.trade_ts_ms == now);
        CHECK((s.has_snapshot && s.snapshot_px == px("611")));
    }
}

TEST_SUITE("m3.fixes.paper") {
    TEST_CASE("P1-8: OrderType::Atc is ATC everywhere - normalized_atc, TW paper refuses, US paper rests to the close") {
        const auto a = normalized_atc(req("SMH", core::Action::Buy, 1, "100", core::OrderType::Atc, TifType::Day));
        CHECK((a.order_type == core::OrderType::Lmt && a.tif == TifType::Atc));
        CHECK(is_atc(req("SMH", core::Action::Buy, 1, "100", core::OrderType::Lmt, TifType::Atc)));
        CHECK_FALSE(is_atc(req("SMH", core::Action::Buy, 1, "100", core::OrderType::Lmt, TifType::Day)));
        const auto mkt = normalized_atc(req("SMH", core::Action::Sell, 1, nullptr, core::OrderType::Mkt, TifType::Atc));
        CHECK((mkt.order_type == core::OrderType::Mkt && mkt.tif == TifType::Atc));  // MKT stays MKT (US refuses it)
        PaperEnv tw(core::Market::TW, tpe("2026-12-04", 10));
        tw.md.set_override("2330", px("1000"));
        const auto r = tw.broker.place_order(req("2330", core::Action::Buy, 1000, "1000", core::OrderType::Atc, TifType::Day));
        CHECK(r.status == OrderOutcome::Rejected);
        CHECK(r.message.find("ATC") != std::string::npos);
        CHECK(tw.broker.resting_count() == 0U);
        PaperEnv us(core::Market::US, ny("2026-12-04", 11));
        us.md.set_override("SMH", px("100"));
        const auto u = us.broker.place_order(req("SMH", core::Action::Buy, 2, "101", core::OrderType::Atc, TifType::Day));
        REQUIRE(u.status == OrderOutcome::Submitted);  // marketable, but ATC never fills intraday
        CHECK(u.message.find("收盤(ATC)") != std::string::npos);
        CHECK(us.broker.get_order_status(u.broker_order_id)->status == TradeStatus::Submitted);
    }

    TEST_CASE("P2-15: US fee rounds ONCE (3 x 206.23 * 0.08 % = 0.494952 -> 0.49, Python parity)") {
        PaperEnv e(core::Market::US, ny("2026-12-04", 11));
        CHECK(e.broker.calc_fee(core::Action::Buy, core::Shares::of(3), px("206.23"), "SMH") == money("0.49"));
        CHECK(fee_2dp(money("618.69"), core::Ratio::from_raw(8'000'000)) == money("0.49"));
        CHECK(fee_2dp(money("571.5"), core::Ratio::from_raw(8'000'000)) == money("0.46"));
        CHECK(fee_2dp(money("625"), core::Ratio::from_raw(8'000'000)) == money("0.5"));
        CHECK(fee_2dp(money("6.25"), core::Ratio::from_raw(8'000'000)) == money("0"));  // 0.005 -> half-even 0.00
        e.md.set_override("SMH", px("206.23"));
        CHECK(e.broker.place_order(req("SMH", core::Action::Buy, 3, "206.23", core::OrderType::Lmt, TifType::Day)).fee == money("0.49"));
    }

    TEST_CASE("P2-15: a cancel that lands while a fill is being evaluated wins - never a fill after a cancel") {
        PaperEnv e(core::Market::US, ny("2026-12-04", 11));
        e.md.set_override("SMH", px("100"));
        const auto r = e.broker.place_order(req("SMH", core::Action::Buy, 1, "95", core::OrderType::Lmt, TifType::Day));
        REQUIRE(r.status == OrderOutcome::Submitted);
        e.md.set_override("SMH", px("94"));  // the limit is now touched
        e.clock.advance_ms(120'000);          // the cached quote expired: the next status poll hits the (mock) feed
        int cancels = 0;
        e.http.on_request = [&](const std::string&) {
            if (cancels++ == 0) CHECK(e.broker.cancel_order(r.broker_order_id).first);  // lands mid-evaluation
        };
        const auto st = e.broker.get_order_status(r.broker_order_id);
        e.http.on_request = nullptr;
        REQUIRE(cancels > 0);  // the interleaving really happened
        REQUIRE(st.has_value());
        CHECK(st->status == TradeStatus::Cancelled);
        CHECK(e.broker.get_order_status(r.broker_order_id)->status == TradeStatus::Cancelled);
        CHECK(e.broker.resting_count() == 0U);
    }

    TEST_CASE("P2-15: an order whose fee / notional throws is never stored") {
        PaperEnv e(core::Market::US, ny("2026-12-04", 11));
        e.md.set_override("SMH", px("100"));
        // limit 50 is not marketable (quote 100) -> resting path; 10^14 shares overflow the notional
        CHECK_THROWS_AS(e.broker.place_order(req("SMH", core::Action::Buy, 100'000'000'000'000, "50", core::OrderType::Lmt, TifType::Day)),
                        core::FixedOverflow);
        CHECK(e.broker.resting_count() == 0U);
    }
}
