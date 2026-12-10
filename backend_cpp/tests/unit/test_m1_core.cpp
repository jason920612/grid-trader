// M1 core unit tests: 128-bit arithmetic, fixed point, strong ids, enums + transitions, clocks, civil time, text,
// structured log.  Expected values are independent (hand-derived or from published references).
#include "doctest_include.hpp"

#include "core/civil_time.hpp"
#include "core/clock.hpp"
#include "core/enums.hpp"
#include "core/fixed.hpp"
#include "core/int128.hpp"
#include "core/log.hpp"
#include "core/strong_id.hpp"
#include "core/text.hpp"

#include <cstdint>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_set>
#include <vector>

using namespace gt::core;

namespace {
Px px(const char* s) { return parse_px(s).value(); }
Money money(const char* s) { return parse_money(s).value(); }
}  // namespace

TEST_SUITE("int128") {
    TEST_CASE("portable 64x64 products and division") {
        const auto p = wide::mul_64x64(0xFFFF'FFFF'FFFF'FFFFULL, 0xFFFF'FFFF'FFFF'FFFFULL);
        CHECK(p.hi == 0xFFFF'FFFF'FFFF'FFFEULL);
        CHECK(p.lo == 1U);
        wide::U128 q{};
        std::uint64_t r = 0;
        wide::divmod(p, 0xFFFF'FFFF'FFFF'FFFFULL, q, r);
        CHECK(q == wide::U128{0, 0xFFFF'FFFF'FFFF'FFFFULL});
        CHECK(r == 0U);
        PortableI128 x;
        CHECK(PortableI128::mul(PortableI128::from_i64(INT64_MAX), PortableI128::from_i64(INT64_MAX), x));
        CHECK(x.to_string() == "85070591730234615847396907784232501249");
        CHECK(PortableI128::mul(x, PortableI128::from_i64(-1), x));
        CHECK(x.to_string() == "-85070591730234615847396907784232501249");
        PortableI128 y;
        CHECK_FALSE(PortableI128::mul(x, PortableI128::from_i64(4), y));  // overflow detected
    }
    TEST_CASE("rounding modes on positive and negative quotients") {
        auto dr = [](std::int64_t a, std::int64_t d, Round m) { return div_round(a, d, m).value(); };
        CHECK(dr(25, 10, Round::HalfEven) == 2);
        CHECK(dr(35, 10, Round::HalfEven) == 4);
        CHECK(dr(-25, 10, Round::HalfEven) == -2);
        CHECK(dr(25, 10, Round::HalfUp) == 3);
        CHECK(dr(-25, 10, Round::HalfUp) == -3);
        CHECK(dr(21, 10, Round::Ceil) == 3);
        CHECK(dr(-21, 10, Round::Ceil) == -2);
        CHECK(dr(-21, 10, Round::Floor) == -3);
        CHECK(dr(29, 10, Round::Floor) == 2);
        CHECK(dr(26, 10, Round::HalfEven) == 3);
        CHECK_FALSE(div_round(1, 0, Round::Floor));
        CHECK(mul_div(INT64_MAX, INT64_MAX, INT64_MAX, Round::Floor).value() == INT64_MAX);
        CHECK(mul_div(INT64_MAX, 3, 2, Round::Floor).error() == FixedError::Overflow);
    }
#if defined(GT_HAS_NATIVE_INT128)
    TEST_CASE("portable I128 agrees with native __int128 (200k random cases)") {
        std::mt19937_64 rng(42);
        for (int i = 0; i < 200'000; ++i) {
            const auto a = static_cast<std::int64_t>(rng());
            const auto b = static_cast<std::int64_t>(rng() >> (rng() % 64));
            const auto d = static_cast<std::int64_t>((rng() >> (rng() % 63 + 1)) | 1U);
            const auto mode = static_cast<Round>(rng() % 4);
            PortableI128 pp;
            NativeI128 nn;
            const bool okp = PortableI128::mul(PortableI128::from_i64(a), PortableI128::from_i64(b), pp);
            const bool okn = NativeI128::mul(NativeI128::from_i64(a), NativeI128::from_i64(b), nn);
            REQUIRE(okp == okn);
            REQUIRE(pp.to_string() == nn.to_string());
            PortableI128 qp;
            NativeI128 qn;
            REQUIRE(PortableI128::div_round(pp, d, mode, qp) == NativeI128::div_round(nn, d, mode, qn));
            REQUIRE(qp.to_string() == qn.to_string());
            PortableI128 sp;
            NativeI128 sn;
            REQUIRE(PortableI128::add(pp, qp, sp) == NativeI128::add(nn, qn, sn));
            REQUIRE(sp.to_string() == sn.to_string());
        }
    }
#endif
}

TEST_SUITE("fixed") {
    TEST_CASE("types are distinct and explicit") {
        static_assert(!std::is_convertible_v<Px, Money>);
        static_assert(!std::is_convertible_v<std::int64_t, Px>);
        static_assert(!std::is_constructible_v<OrderPx, Px>);  // only OrderPx::snap
        static_assert(!std::is_same_v<Usd, Twd>);
        CHECK(Px::kScale == 10'000);
        CHECK(Ratio::kScale == 100'000'000);
    }
    TEST_CASE("strict parsing") {
        CHECK(parse_px("612.5").value().raw() == 6'125'000);
        CHECK(parse_px("-1.25").value().raw() == -12'500);
        CHECK(parse_px("+7").value().raw() == 70'000);
        CHECK(parse_px("1.500000000").value().raw() == 15'000);  // trailing zeros beyond 8 digits are harmless
        CHECK(parse_ratio("0.00000001").value().raw() == 1);
        CHECK(parse_ratio("0.001425").value().raw() == 142'500);
        CHECK(parse_px("0.00005").error() == FixedError::TooManyDecimals);
        CHECK(parse_px("0.00005", Round::HalfEven).value().raw() == 0);
        CHECK(parse_px("0.00015", Round::HalfEven).value().raw() == 2);
        CHECK(parse_px("0.00015", Round::Floor).value().raw() == 1);
        CHECK(parse_px("-0.00015", Round::Floor).value().raw() == -2);
        CHECK(parse_px("1.123456789").error() == FixedError::TooManyDecimals);
        for (const char* bad : {"", "-", ".5", "1.", "1e3", " 1", "1 ", "1,000", "nan", "inf", "1.2.3", "+-1", "0x10"}) {
            CAPTURE(bad);
            CHECK_FALSE(parse_money(bad));
        }
        CHECK(parse_money("922337203685477.5807").value().raw() == INT64_MAX);
        CHECK(parse_money("922337203685477.5808").error() == FixedError::Overflow);
        CHECK(parse_money("-922337203685477.5808").value().raw() == INT64_MIN);
    }
    TEST_CASE("red-team P1-4: explicit rounding accepts any number of digits (exact sticky bit)") {
        // a 17-significant-digit float repr
        CHECK(parse_ratio("0.30000000000000004", Round::HalfEven).value().raw() == 30'000'000);
        CHECK(parse_px("0.30000000000000004", Round::HalfEven).value().raw() == 3'000);
        CHECK(parse_px("0.30000000000000004", Round::Ceil).value().raw() == 3'001);
        CHECK(parse_px("0.30000000000000004", Round::Floor).value().raw() == 3'000);
        CHECK(parse_px("0.30000000000000004").error() == FixedError::TooManyDecimals);  // exact overload still strict
        CHECK(parse_ratio("0.1000000000000000055511151231257827", Round::HalfEven).value().raw() == 10'000'000);
        // ties vs sticky: only the full tail decides
        CHECK(parse_px("0.00005", Round::HalfEven).value().raw() == 0);              // exact tie -> even
        CHECK(parse_px("0.00005000000000000001", Round::HalfEven).value().raw() == 1);  // sticky -> above half
        CHECK(parse_px("0.00004999999999999999", Round::HalfEven).value().raw() == 0);
        CHECK(parse_px("0.00004999999999999999", Round::HalfUp).value().raw() == 0);
        CHECK(parse_px("0.00015000000000000000", Round::HalfEven).value().raw() == 2);  // trailing zeros: still a tie
        CHECK(parse_px("0.00025", Round::HalfEven).value().raw() == 2);
        CHECK(parse_px("0.00025", Round::HalfUp).value().raw() == 3);
        CHECK(parse_px("-0.00025", Round::HalfUp).value().raw() == -3);
        CHECK(parse_px("-0.000250000000001", Round::HalfEven).value().raw() == -3);
        CHECK(parse_px("-0.000000000000001", Round::Floor).value().raw() == -1);
        CHECK(parse_px("-0.000000000000001", Round::Ceil).value().raw() == 0);
        CHECK(parse_px("0.000000000000001", Round::Ceil).value().raw() == 1);
        CHECK(parse_money("2.5", Round::HalfEven).value().raw() == 25'000);
        CHECK(parse_scaled("2.5", 0, Round::HalfEven).value() == 2);      // integer precision: whole-part parity
        CHECK(parse_scaled("3.5", 0, Round::HalfEven).value() == 4);
        CHECK(parse_scaled("3.50000000000000001", 0, Round::HalfEven).value() == 4);
        CHECK(parse_scaled("2.50000000000000001", 0, Round::HalfEven).value() == 3);
        CHECK(parse_scaled("-2.5", 0, Round::HalfUp).value() == -3);
        CHECK(parse_money("922337203685477.58069", Round::HalfEven).value().raw() == INT64_MAX);
        CHECK(parse_money("922337203685477.58065", Round::HalfEven).value().raw() == INT64_MAX - 1);  // tie -> even
        CHECK(parse_money("922337203685477.58075", Round::HalfEven).error() == FixedError::Overflow);
        CHECK(parse_money("-922337203685477.58075", Round::HalfEven).value().raw() == INT64_MIN);
        CHECK(parse_money("-922337203685477.58085", Round::HalfUp).error() == FixedError::Overflow);
        // brute-force cross-check against an independent digit-string reference
        std::mt19937_64 rng(7);
        for (int it = 0; it < 20'000; ++it) {
            std::string frac;
            const int len = 1 + static_cast<int>(rng() % 24);
            for (int k = 0; k < len; ++k) frac.push_back(static_cast<char>('0' + rng() % 10));
            const bool neg = (rng() & 1U) != 0;
            const std::string whole = std::to_string(rng() % 100'000);
            const std::string text = (neg ? "-" : "") + whole + "." + frac;
            const auto mode = static_cast<Round>(rng() % 4);
            // reference: decide from "<kept 4 digits> | rest" by direct string comparison against "5000..."
            std::string kept = frac.substr(0, std::min<std::size_t>(4, frac.size()));
            kept.append(4 - kept.size(), '0');
            const std::string rest = frac.size() > 4 ? frac.substr(4) : std::string();
            const bool nonzero_rest = rest.find_first_not_of('0') != std::string::npos;
            const std::string half = "5" + std::string(rest.empty() ? 0 : rest.size() - 1, '0');
            const int cmp_half = rest.empty() ? -1 : rest.compare(half);
            std::int64_t mag = std::stoll(whole) * 10'000 + std::stoll(kept);
            bool up = false;
            if (nonzero_rest) {
                switch (mode) {
                    case Round::Floor: up = neg; break;
                    case Round::Ceil: up = !neg; break;
                    case Round::HalfUp: up = cmp_half >= 0; break;
                    case Round::HalfEven: up = cmp_half > 0 || (cmp_half == 0 && mag % 2 == 1); break;
                }
            }
            mag += up ? 1 : 0;
            CAPTURE(text);
            CAPTURE(static_cast<int>(mode));
            REQUIRE(parse_px(text, mode).value().raw() == (neg ? -mag : mag));
        }
    }
    TEST_CASE("formatting is the exact inverse") {
        for (const char* s : {"612.5", "0.0001", "-1.25", "0", "1085", "33.05", "-922337203685477.5808"}) {
            CAPTURE(s);
            CHECK(to_string(parse_money(s).value()) == s);
        }
        CHECK(format_scaled_fixed(money("20").raw(), 4, 2, Round::HalfEven) == "20.00");
        CHECK(format_scaled_fixed(money("2.675").raw(), 4, 2, Round::HalfEven) == "2.68");
        CHECK(format_grouped(1234567) == "1,234,567");
        CHECK(format_grouped(-999) == "-999");
        CHECK(format_python_g(10'000, 4) == "1");
        CHECK(format_python_g(800, 4) == "0.08");
        CHECK(format_python_g(5'000, 4) == "0.5");
        CHECK(format_python_g(12'345'670'000, 4) == "1.23457e+06");
        CHECK(format_python_g(1, 8) == "1e-08");
        CHECK(format_python_g(100'000'000'000, 4) == "1e+07");
    }
    TEST_CASE("checked arithmetic and cross-type products") {
        CHECK(notional(px("612.5"), Shares::of(3)) == money("1837.5"));
        CHECK(mul_ratio(money("100"), parse_ratio("0.001425").value(), Round::HalfEven) == money("0.1425"));
        CHECK(mul_pct(money("1000"), parse_ratio("0.1425").value(), Round::Floor) == money("1.425"));
        CHECK(round_to(money("2.675"), 2, Round::HalfEven) == money("2.68"));
        CHECK(round_to(money("2.665"), 2, Round::HalfEven) == money("2.66"));
        CHECK(round_to(money("-2.665"), 2, Round::HalfUp) == money("-2.67"));
        CHECK_THROWS_AS((void)(Money::from_raw(INT64_MAX) + Money::from_raw(1)), FixedOverflow);
        CHECK_THROWS_AS((void)Px::from_raw(INT64_MIN).times(-1), FixedOverflow);
        CHECK(Shares::tw_lots(3).count() == 3000);
        CHECK((Usd{money("1")} + Usd{money("2")}).money() == money("3"));
    }
    TEST_CASE("OrderPx only via snap") {
        CHECK(OrderPx::snap(px("612.37"), px("0.5"), Round::Floor).value().px() == px("612"));
        CHECK(OrderPx::snap(px("612.37"), px("0.5"), Round::Ceil).value().px() == px("612.5"));
        CHECK(OrderPx::snap(px("612.25"), px("0.5"), Round::HalfEven).value().px() == px("612"));
        CHECK(OrderPx::snap(px("612.25"), px("0.5"), Round::HalfUp).value().px() == px("612.5"));
        CHECK(OrderPx::snap(px("1"), px("0"), Round::Floor).error() == FixedError::InvalidTick);
    }
}

TEST_SUITE("strong_id") {
    TEST_CASE("distinct, hashable, ordered") {
        static_assert(!std::is_convertible_v<BotId, OrderId>);
        static_assert(!std::is_convertible_v<std::string, Symbol>);
        static_assert(!std::is_constructible_v<BotId, OrderId>);
        const BotId a("bot-1");
        const BotId b("bot-2");
        CHECK(a < b);
        CHECK(a == BotId("bot-1"));
        std::unordered_set<Symbol> s{Symbol("2330"), Symbol("0050"), Symbol("2330")};
        CHECK(s.size() == 2U);
        CHECK(Symbol("2330").value() == "2330");
    }
}

TEST_SUITE("enums") {
    TEST_CASE("JSON round trip of every enumerator") {
        auto all_round_trip = [](auto tag) {
            using E = decltype(tag);
            std::set<std::string> seen;
            std::size_t i = 0;
            for (const E e : EnumValues<E>::all) {
                CHECK(static_cast<std::size_t>(e) == i++);  // contiguous 0..N-1
                const auto s = std::string(to_string(e));
                CHECK_FALSE(s.empty());
                CHECK(seen.insert(s).second);
                CHECK(parse_enum<E>(s) == e);
            }
            CHECK_FALSE(parse_enum<E>("no_such_value"));
        };
        all_round_trip(Market{});
        all_round_trip(BrokerType{});
        all_round_trip(Action{});
        all_round_trip(OrderType{});
        all_round_trip(Tif{});
        all_round_trip(OrderLot{});
        all_round_trip(OrderStatus{});
        all_round_trip(TrancheStatus{});
        all_round_trip(TierStatus{});
        all_round_trip(CompStatus{});
        all_round_trip(BotStatus{});
        all_round_trip(RejectCategory{});
        all_round_trip(SessionCode{});
        all_round_trip(CorpActionKind{});
        all_round_trip(EvalMode{});
        CHECK(to_string(BrokerType::ShioajiTwLive) == "shioaji_tw_live");
        CHECK(to_string(OrderStatus::NeedsReview) == "needs_review");
        CHECK(to_string(SessionCode::Overnight23h) == "overnight_23h");
        CHECK(to_string(EvalMode::Poll10s) == "poll_10s");
        CHECK(to_shioaji_string(Action::Sell) == "Sell");
        CHECK(parse_enum<Action>("Buy") == std::nullopt);  // case sensitive: wire uses "BUY"
    }
    TEST_CASE("broker helpers and legacy TIF") {
        CHECK(market_of(BrokerType::ShioajiTwSim) == Market::TW);
        CHECK(market_of(BrokerType::Ibkr) == Market::US);
        CHECK(is_live(BrokerType::ShioajiLive));
        CHECK_FALSE(is_live(BrokerType::ShioajiTwSim));
        CHECK(is_paper(BrokerType::PaperTw));
        const auto atc = parse_legacy_tif("ATC").value();
        CHECK((atc.order_type == OrderType::Atc && atc.tif == Tif::Day));
        CHECK(parse_legacy_tif("IOC", OrderType::Mkt).value().order_type == OrderType::Mkt);
        CHECK_FALSE(parse_legacy_tif("GTC"));
    }
    TEST_CASE("transition whitelists") {
        using S = OrderStatus;
        CHECK(can_transition(S::PendingSubmit, S::Submitted));
        CHECK(can_transition(S::Submitted, S::PartiallyFilled));
        CHECK(can_transition(S::PartiallyFilled, S::PartiallyFilled));
        CHECK(can_transition(S::CancelPending, S::Submitted));  // cancel refused: still working
        CHECK(can_transition(S::Expired, S::Filled));           // late fill recovery
        CHECK(can_transition(S::Rejected, S::Cancelled));
        CHECK_FALSE(can_transition(S::Filled, S::Cancelled));
        CHECK_FALSE(can_transition(S::Cancelled, S::Submitted));
        CHECK_FALSE(can_transition(S::Submitted, S::PendingSubmit));
        // red-team P1-1: the four transitions the Python engine really performs
        CHECK(can_transition(S::CancelPending, S::Rejected));
        CHECK(can_transition(S::PartiallyFilled, S::Rejected));
        CHECK(can_transition(S::NeedsReview, S::Submitted));
        CHECK(can_transition(CompStatus::RestingLimit, CompStatus::CancelledUser));
        CHECK_FALSE(can_transition(S::Filled, S::Rejected));
        CHECK_FALSE(can_transition(S::NeedsReview, S::PendingSubmit));
        // red-team P2-6: out-of-range bytes are never shifted and never valid
        for (const unsigned raw : {10U, 31U, 32U, 33U, 64U, 200U, 255U}) {
            CAPTURE(raw);
            const auto bad = static_cast<S>(raw);
            CHECK_FALSE(is_known_enum(bad));
            CHECK_FALSE(can_transition(S::Submitted, bad));
            CHECK_FALSE(can_transition(bad, S::Submitted));
            CHECK_FALSE(can_transition(bad, bad));
            CHECK_FALSE(can_transition(static_cast<CompStatus>(raw), CompStatus::Queued));
            CHECK_FALSE(can_transition(static_cast<TierStatus>(raw), static_cast<TierStatus>(raw)));
        }
        for (const S from : EnumValues<S>::all) {
            CHECK(can_transition(from, from));
            CHECK(is_terminal(from) == (from == S::Filled || from == S::Cancelled || from == S::Rejected || from == S::Expired));
        }
        CHECK(can_transition(TrancheStatus::Filled, TrancheStatus::Waiting));
        CHECK_FALSE(can_transition(TrancheStatus::Skipped, TrancheStatus::Filled));
        CHECK(can_transition(TierStatus::Filled, TierStatus::Armed));
        CHECK_FALSE(can_transition(TierStatus::PendingApproval, TierStatus::Filled));
        CHECK(can_transition(CompStatus::Processing, CompStatus::Queued));
        CHECK_FALSE(can_transition(CompStatus::Failed, CompStatus::Queued));
        CHECK_FALSE(can_transition(CompStatus::RestingLimit, CompStatus::Executed));
        CHECK(can_transition(BotStatus::Paused, BotStatus::Monitoring));
    }
}

TEST_SUITE("clock") {
    TEST_CASE("manual clock is deterministic and thread safe") {
        ManualClock c(1'765'000'000'000, 5);
        const IClock& ic = c;
        CHECK(ic.now_utc_ms() == 1'765'000'000'000);
        c.advance_ms(1500);
        c.advance_ms(-10);  // ignored
        CHECK(ic.now_mono_ms() == 1505);
        c.set_utc_ms(0);
        CHECK(ic.now_mono_ms() == 1505);
        std::vector<std::thread> ts;
        for (int i = 0; i < 4; ++i) ts.emplace_back([&c] { for (int k = 0; k < 1000; ++k) c.advance_ms(1); });
        for (auto& t : ts) t.join();
        CHECK(c.now_mono_ms() == 5505);
        SystemClock sys;
        CHECK(sys.now_utc_ms() > 1'700'000'000'000);
        CHECK(sys.now_mono_ms() <= sys.now_mono_ms());
    }
}

TEST_SUITE("civil_time") {
    TEST_CASE("Hinnant algorithms round trip over 1600..2400") {
        for (std::int64_t z = days_from_civil({1600, 1, 1}); z <= days_from_civil({2400, 12, 31}); z += 7) {
            REQUIRE(days_from_civil(civil_from_days(z)) == z);
        }
        CHECK(days_from_civil({1970, 1, 1}) == 0);
        CHECK(days_from_civil({2000, 3, 1}) == 11017);
        CHECK(weekday({2026, 12, 7}) == 0);  // Monday
        CHECK(weekday({1970, 1, 1}) == 3);   // Thursday
        CHECK(is_valid({2028, 2, 29}));
        CHECK_FALSE(is_valid({2026, 2, 29}));
        CHECK_FALSE(is_valid({2100, 2, 29}));
        CHECK(nth_weekday(2026, 3, 6, 2) == CivilDate{2026, 3, 8});
        CHECK(last_weekday(2026, 5, 0) == CivilDate{2026, 5, 25});
    }
    TEST_CASE("New York DST transitions") {
        const auto w = us_dst_window(2026);
        CHECK(w.start_date == CivilDate{2026, 3, 8});
        CHECK(w.end_date == CivilDate{2026, 11, 1});
        CHECK(format_iso_utc(w.start_utc_ms) == "2026-03-08T07:00:00+00:00");
        CHECK(format_iso_utc(w.end_utc_ms) == "2026-11-01T06:00:00+00:00");
        const auto before = to_new_york(w.start_utc_ms - 1);
        CHECK(before.local.time == CivilTime{1, 59, 59, 999});
        CHECK_FALSE(before.is_dst);
        const auto after = to_new_york(w.start_utc_ms);
        CHECK(after.local.time == CivilTime{3, 0, 0, 0});
        CHECK(after.utc_offset_minutes == -240);
        CHECK(to_new_york(w.end_utc_ms - 1).local.time == CivilTime{1, 59, 59, 999});
        CHECK(to_new_york(w.end_utc_ms).local.time == CivilTime{1, 0, 0, 0});
        // 1987-2006 rule
        CHECK(us_dst_window(2006).start_date == CivilDate{2006, 4, 2});
        CHECK(us_dst_window(2006).end_date == CivilDate{2006, 10, 29});
        // wall -> UTC: gap and overlap follow zoneinfo fold semantics
        CHECK(format_iso_utc(from_new_york({{2026, 3, 8}, {2, 30, 0, 0}})) == "2026-03-08T07:30:00+00:00");
        CHECK(format_iso_utc(from_new_york({{2026, 3, 8}, {2, 30, 0, 0}}, true)) == "2026-03-08T06:30:00+00:00");
        CHECK(format_iso_utc(from_new_york({{2026, 11, 1}, {1, 30, 0, 0}})) == "2026-11-01T05:30:00+00:00");
        CHECK(format_iso_utc(from_new_york({{2026, 11, 1}, {1, 30, 0, 0}}, true)) == "2026-11-01T06:30:00+00:00");
        CHECK(to_taipei(0).local == CivilDateTime{{1970, 1, 1}, {8, 0, 0, 0}});
    }
    TEST_CASE("ISO 8601") {
        constexpr auto kUtc = NaiveTz::Utc;
        CHECK(parse_iso8601_utc_ms("2026-12-07T14:32:00+00:00", kUtc).value() == 1'796'653'920'000);
        CHECK(parse_iso8601_utc_ms("2026-12-07T22:32:00+08:00", kUtc).value() == 1'796'653'920'000);
        CHECK(parse_iso8601_utc_ms("2026-12-07 14:32:00.5Z", kUtc).value() == 1'796'653'920'500);
        CHECK(parse_iso8601_utc_ms("2026-12-07", kUtc).value() == 1'796'601'600'000);
        for (const char* bad : {"", "2026-13-01", "2026-12-07T25:00", "2026-12-07T14:32:00+2", "2026-12-07X", "20261207"}) {
            CAPTURE(bad);
            CHECK_FALSE(parse_iso8601_utc_ms(bad, kUtc));
        }
        // red-team P1-3: the naive interpretation is explicit, never an implicit UTC
        CHECK(parse_iso8601_utc_ms("2026-12-07T22:32:00", NaiveTz::Taipei).value() == 1'796'653'920'000);
        CHECK(parse_iso8601_utc_ms("2026-12-07T22:32:00", NaiveTz::Utc).value() == 1'796'653'920'000 + 8 * kMsPerHour);
        CHECK_FALSE(parse_iso8601_utc_ms("2026-12-07T22:32:00", NaiveTz::RejectNaive));
        CHECK_FALSE(parse_iso8601_utc_ms("2026-12-07", NaiveTz::RejectNaive));
        CHECK(parse_iso8601_utc_ms("2026-12-08", NaiveTz::Taipei).value() == 1'796'601'600'000 + 16 * kMsPerHour);
        for (const auto tz : {NaiveTz::RejectNaive, NaiveTz::Utc, NaiveTz::Taipei}) {  // an explicit offset always wins
            CHECK(parse_iso8601_utc_ms("2026-12-07T22:32:00+08:00", tz).value() == 1'796'653'920'000);
            CHECK(parse_iso8601_utc_ms("2026-12-07T14:32:00Z", tz).value() == 1'796'653'920'000);
        }
        // red-team P2-6: out-of-range months never index the table
        CHECK(days_in_month(2026, 0) == 0);
        CHECK(days_in_month(2026, 13) == 0);
        CHECK(days_in_month(2026, -1) == 0);
        CHECK_FALSE(is_valid(CivilDate{2026, 0, 1}));
        CHECK_FALSE(is_valid(CivilDate{2026, -5, 1}));
        CHECK(format_iso_utc(1'796'653'920'123) == "2026-12-07T14:32:00.123000+00:00");
        CHECK(to_iso(CivilDate{987, 6, 5}) == "0987-06-05");
        CHECK_FALSE(parse_iso_date("2026-02-30"));
    }
}

TEST_SUITE("text+log") {
    TEST_CASE("Python str.strip semantics") {
        CHECK(text::py_strip("  a b \t\n") == "a b");
        CHECK(text::py_strip("\xe3\x80\x80pin\xc2\xa0") == "pin");  // U+3000, U+00A0
        CHECK(text::py_strip("\x1c" "x" "\x1f") == "x");
        CHECK(text::py_strip("\xe2\x80\x8bx") == "\xe2\x80\x8bx");  // U+200B is not whitespace for Python
        CHECK(text::py_strip("\xff x") == "\xff x");                // invalid UTF-8 is never stripped
        CHECK(text::py_strip("   ").empty());
        CHECK(text::valid_utf8("台積電"));
        CHECK_FALSE(text::valid_utf8("\xed\xa0\x80"));  // surrogate
    }
    TEST_CASE("structured log never leaks secrets") {
        auto sink = std::make_shared<MemoryLogSink>();
        const Logger log(sink, LogLevel::Info);
        log.log(1, LogLevel::Debug, "dropped");
        log.log(2, LogLevel::Info, "session.open",
                {{"api_key", "AKIA-very-secret"}, {"secret_key", "s3cr3t"}, {"user", "a\"b\n"},
                 {"qty", 3}, {"ok", true}, {"token_x", std::string("t")}, {"value", Secret<std::string>("pw")}});
        const auto lines = sink->lines();
        REQUIRE(lines.size() == 1U);
        CHECK(lines[0] == "{\"ts_ms\":2,\"level\":\"info\",\"event\":\"session.open\",\"api_key\":\"***\","
                          "\"secret_key\":\"***\",\"user\":\"a\\\"b\\u000a\",\"qty\":3,\"ok\":true,"
                          "\"token_x\":\"***\",\"value\":\"***\"}");
        CHECK(lines[0].find("s3cr3t") == std::string::npos);
        CHECK(is_secret_key("GRIDTRADER_MASTER_KEY"));
        CHECK_FALSE(is_secret_key("symbol"));
    }
}
