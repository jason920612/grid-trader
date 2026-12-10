// M4-C2 offline market-data parity: feeds::fallback_quote (watchlist -> custom-ETF constituent table via the
// engine::etf::install_etf_fallback_catalog hook -> 100 / 120 / 80), the override quote and the synthetic K-bars
// (direct / get_kbars_with_source / override paths) against tests/golden/synth_kbars.json, generated from the REAL
// backend/brokers/paper.py by tools/parity/gen_golden_synth.py with a pinned "today".  Every fallback-quote field and
// every bar field must be identical (no known differences).  Also: Binary64 (integer binary64 emulation) basics and
// the correctly rounded sin / cos against CPython's libm bit patterns (<= 1 ulp; UCRT is not always correctly rounded).
#include "doctest_include.hpp"

#include "engine/engine_types.hpp"
#include "engine/etf/etf_fallback_hook.hpp"
#include "golden_support.hpp"
#include "m3_mock_http.hpp"
#include "market/feeds/market_data_provider.hpp"
#include "market/feeds/market_data_provider_synth.hpp"

#include <cstdint>
#include <sstream>
#include <string>
#include <utility>

using namespace gt;
namespace g = gt::golden;
using feeds::pyfloat::Binary64;

namespace {

core::Market market_of(const g::Json& v) { return g::str(v) == "TW" ? core::Market::TW : core::Market::US; }

std::uint64_t hex_bits(const g::Json& v) { return std::stoull(g::str(v), nullptr, 16); }

Binary64 lit(std::int64_t num, std::int64_t den) { return Binary64::from_ratio(num, den); }

struct Mismatches {
    std::int64_t count{0};
    void add(const std::string& what) {
        if (++count <= 20) MESSAGE("MISMATCH ", what);
    }
};

void compare_quote(const feeds::Quote& q, const g::Json& ex, const std::string& tag, Mismatches& mm) {
    const auto field = [&](const char* name, bool equal) {
        if (!equal) mm.add(tag + " " + name);
    };
    field("price", q.price == g::px(ex["price"]));
    field("prev_close", q.prev_close == g::px(ex["prev_close"]));
    field("change_pct", q.change_pct == g::ratio(ex["change_pct"]));
    field("high_52w", q.high_52w == g::px(ex["high_52w"]));
    field("low_52w", q.low_52w == g::px(ex["low_52w"]));
    field("drawdown_pct", q.drawdown_pct == g::ratio(ex["drawdown_pct"]));
    field("source", feeds::to_string(q.source) == g::str(ex["source"]));
    field("is_override", q.is_override == g::flag(ex["is_override"]));
    field("is_stale", q.is_stale == g::flag(ex["is_stale"]));
    field("high_52w_is_live", q.high_52w_is_live == g::flag(ex["high_52w_is_live"]));
}

}  // namespace

TEST_SUITE("m4c.synth") {
    TEST_CASE("Binary64: exact IEEE-754 binary64 arithmetic and CPython round(x, 2) / int(x)") {
        CHECK((lit(1, 10) + lit(2, 10)).bits() == 0x3FD3333333333334ULL);  // 0.1 + 0.2 == 0.30000000000000004
        CHECK(lit(3, 10).bits() == 0x3FD3333333333333ULL);
        CHECK(Binary64::from_bits(0x400921FB54442D18ULL).bits() == 0x400921FB54442D18ULL);
        CHECK((lit(1, 1) / lit(3, 1)).bits() == 0x3FD5555555555555ULL);
        CHECK((lit(7, 10) * lit(3, 1)).bits() == 0x4000CCCCCCCCCCCCULL);  // 2.0999999999999996
        CHECK((lit(1, 1) - lit(9, 10)).bits() == 0x3FB9999999999998ULL);  // 0.09999999999999998
        CHECK(lit(2675, 1000).round_cents() == 267);                       // 2.675 is 2.67499999...
        CHECK(lit(125, 1000).round_cents() == 12);                         // exact tie -> even
        CHECK(lit(375, 1000).round_cents() == 38);
        CHECK(lit(-125, 1000).round_cents() == -12);
        CHECK(lit(1005, 1000).round_cents() == 100);                       // 1.00499999...
        CHECK(lit(-27, 10).to_int_trunc() == -2);
        CHECK((Binary64::from_int(2'000'000) + lit(9, 10) * Binary64::from_int(6'500'000)).to_int_trunc() == 7'850'000);
        CHECK(feeds::pyfloat::py_round2(core::parse_px("123.455").value()) == core::parse_px("123.45").value());
        CHECK(feeds::pyfloat::py_round2(core::parse_px("123.465").value()) == core::parse_px("123.47").value());
        CHECK(feeds::pyfloat::sin_of(Binary64{}).is_zero());
        CHECK(feeds::pyfloat::cos_of(Binary64{}).bits() == 0x3FF0000000000000ULL);
        CHECK(feeds::pyfloat::sin_of(Binary64::from_int(1)).bits() == 0x3FEAED548F090CEEULL);  // sin(1.0)
        CHECK(feeds::pyfloat::cos_of(Binary64::from_int(1)).bits() == 0x3FE14A280FB5068CULL);  // cos(1.0)
        CHECK(feeds::pyfloat::sin_of(lit(-1, 1)).bits() == 0xBFEAED548F090CEEULL);
        CHECK(lit(1, 10) < lit(2, 10));
        CHECK(lit(-1, 10) < Binary64{});
        CHECK(feeds::pyfloat::py_max(lit(1, 1), lit(2, 1)) == lit(2, 1));
        // math.sqrt (correctly rounded), round(x) half-even, round(x, 1)
        CHECK(feeds::pyfloat::sqrt_of(Binary64::from_int(2)).bits() == 0x3FF6A09E667F3BCDULL);
        CHECK(feeds::pyfloat::sqrt_of(Binary64::from_int(252)).bits() == 0x402FBFBF7EBC755FULL);
        CHECK(feeds::pyfloat::sqrt_of(lit(1, 4)).bits() == 0x3FE0000000000000ULL);
        CHECK(lit(25, 10).round_scaled(0) == 2);
        CHECK(lit(35, 10).round_scaled(0) == 4);
        CHECK(lit(6665, 100).round_scaled(1) == 667);  // f"{66.65:.1f}" == "66.7" (66.650000000000006)
        // engine buffer gate: round(98953 * (1.0 + 1.5 / 100.0), 2) == 100437.29 (exact decimal tie would give .30)
        CHECK(engine::with_pct_2dp(core::Money::from_units(98'953), core::parse_ratio("1.5").value()) ==
              core::parse_money("100437.29").value());
    }

    TEST_CASE("golden: sin / cos within 1 ulp of CPython libm (correctly rounded port)") {
        const auto& gj = g::load("synth_kbars.json");
        std::int64_t n = 0, exact = 0, off = 0;
        for (const auto& v : gj["trig"]) {
            const Binary64 x = Binary64::from_bits(hex_bits(v[0]));
            const std::uint64_t s = feeds::pyfloat::sin_of(x).bits(), c = feeds::pyfloat::cos_of(x).bits();
            const std::uint64_t ps = hex_bits(v[1]), pc = hex_bits(v[2]);
            for (const auto& [mine, py] : {std::pair{s, ps}, std::pair{c, pc}}) {
                ++n;
                if (mine == py) {
                    ++exact;
                } else if ((mine > py ? mine - py : py - mine) > 1 || ((mine ^ py) >> 63) != 0) {
                    ++off;
                    std::ostringstream os;
                    os << std::hex << "arg " << hex_bits(v[0]) << " mine " << mine << " python " << py;
                    MESSAGE("trig off by more than 1 ulp: ", os.str());
                }
            }
        }
        CHECK(n == 3200);
        CHECK(off == 0);
        CHECK(exact * 100 >= n * 90);
        MESSAGE("trig: ", n, " values, ", exact, " bit-identical to CPython libm, the rest 1 ulp (libm not correctly rounded)");
    }

    TEST_CASE("golden: fallback quotes (watchlist -> custom-ETF constituent table -> 100 / 120 / 80), both markets") {
        engine::etf::install_etf_fallback_catalog();
        const auto& gj = g::load("synth_kbars.json");
        Mismatches mm;
        std::int64_t n = 0;
        for (const auto& row : gj["fallback"]) {
            const std::string sym = g::str(row["symbol"]);
            const auto q = feeds::fallback_quote(market_of(row["market"]), sym, 1'796'655'600'000);
            compare_quote(q, row, g::str(row["market"]) + ":" + sym, mm);
            CHECK(q.symbol == sym);
            ++n;
        }
        CHECK(n == 130);
        CHECK(mm.count == 0);
        MESSAGE("fallback quotes: ", n, " vectors, ", mm.count, " mismatching fields");
    }

    TEST_CASE("golden: synthetic K-bars (direct / get_kbars_with_source / override), pinned today, bit-exact") {
        engine::etf::install_etf_fallback_catalog();
        const auto& gj = g::load("synth_kbars.json");
        Mismatches mm;
        std::int64_t cases = 0, bars_total = 0;
        for (const auto& c : gj["synth"]) {
            const std::string mode = g::str(c["mode"]), sym = g::str(c["symbol"]);
            const int days = static_cast<int>(g::i64(c["days"]));
            const std::string tag = mode + " " + g::str(c["market"]) + ":" + sym + " days=" + std::to_string(days);
            m3test::MockHttp http;
            core::ManualClock clock(g::i64(c["now_ms"]), 1'000'000);
            market::TwseCalendarRegistry cal;
            feeds::MdpOptions o;
            o.market = market_of(c["market"]);
            o.enable_live = false;
            o.allow_overrides = true;
            feeds::MarketDataProvider md(o, http, clock, cal);
            std::vector<feeds::KBar> bars;
            if (mode == "direct") {  // get_simulated_kbars_direct(apply_override=False) == the custom-ETF engine path
                feeds::Quote q = md.cached_or_fallback_quote(sym);
                q.symbol = sym;
                bars = feeds::synthetic_kbars(q, days, clock.now_utc_ms());
            } else {
                if (mode == "override") {
                    const auto ov = core::parse_px(g::str(c["override"]), core::Round::HalfEven).value();
                    compare_quote(md.set_override(sym, ov), c["quote"], tag + " quote", mm);
                }
                const auto r = md.get_kbars_with_source(sym, days);
                if (r.source != feeds::KbarSource::Simulated) mm.add(tag + " source");
                bars = r.bars;
            }
            const auto& ex = c["bars"];
            if (bars.size() != ex.size()) {
                mm.add(tag + " bar count " + std::to_string(bars.size()) + " != " + std::to_string(ex.size()));
                continue;
            }
            for (std::size_t i = 0; i < bars.size(); ++i) {
                const auto& e = ex[i];
                const feeds::KBar& b = bars[i];
                const std::string at = tag + " bar " + std::to_string(i) + " ";
                if (b.time != g::str(e[0])) mm.add(at + "time " + b.time);
                if (b.open != g::px(e[1])) mm.add(at + "open " + core::to_string(b.open));
                if (b.high != g::px(e[2])) mm.add(at + "high " + core::to_string(b.high));
                if (b.low != g::px(e[3])) mm.add(at + "low " + core::to_string(b.low));
                if (b.close != g::px(e[4])) mm.add(at + "close " + core::to_string(b.close));
                if (b.volume != g::i64(e[5])) mm.add(at + "volume " + std::to_string(b.volume));
            }
            bars_total += static_cast<std::int64_t>(bars.size());
            ++cases;
        }
        CHECK(cases == 115);
        CHECK(bars_total == 27'450);
        CHECK(mm.count == 0);
        MESSAGE("synthetic K-bars: ", cases, " cases, ", bars_total, " bars, ", mm.count, " mismatching fields");
    }

    TEST_CASE("secondary catalog hook: cleared -> 100 / 120 / 80, TW never reads the US table") {
        feeds::set_secondary_fallback_catalog({});
        CHECK(feeds::fallback_quote(core::Market::US, "NVDA", 0).price == core::Px::from_units(100));
        CHECK(feeds::fallback_quote(core::Market::US, "SMH", 0).price == core::parse_px("449.22").value());
        engine::etf::install_etf_fallback_catalog();
        CHECK(feeds::fallback_quote(core::Market::US, "NVDA", 0).price == core::parse_px("138.5").value());
        CHECK(feeds::fallback_quote(core::Market::TW, "NVDA", 0).price == core::Px::from_units(100));
        CHECK(feeds::fallback_quote(core::Market::US, "2330", 0).price == core::Px::from_units(100));
        CHECK(feeds::fallback_quote(core::Market::TW, "2330", 0).price == core::Px::from_units(1050));
    }
}
