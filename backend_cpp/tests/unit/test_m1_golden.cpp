// M1 golden parity, part 1: ticks / lots / TW + US fees / odd-lot pricing against the real Python backend.
// Prices, share counts and statuses must match exactly; money fields match Python except vectors the generator
// proved to sit exactly on a rounding boundary (known_diff) where the exact decimal value is required instead.
#include "doctest_include.hpp"

#include "golden_support.hpp"
#include "market/fees_tw.hpp"
#include "market/fees_us.hpp"
#include "market/lot.hpp"
#include "market/odd_lot_pricing.hpp"
#include "market/tick_size.hpp"

#include <string>

using namespace gt;
using namespace gt::golden;
using core::Round;

namespace {

Round direction(const std::string& d) {
    if (d == "down") return Round::Floor;
    if (d == "up") return Round::Ceil;
    return Round::HalfUp;  // Python "nearest" = Decimal ROUND_HALF_UP
}

core::Tif tif_of(const std::string& t) { return core::parse_enum<core::Tif>(t).value(); }
core::OrderType type_of(const std::string& t) { return core::parse_enum<core::OrderType>(t).value(); }

// decimal string truncated to 8 fractional digits (binary-float noise lives far below 1e-8)
core::Ratio to_e8(std::string s) {
    const auto dot = s.find('.');
    if (dot != std::string::npos && s.size() > dot + 9) s.resize(dot + 9);
    return core::parse_ratio(s).value();
}

void count(std::int64_t n, std::int64_t known = 0) {
    Stats::vectors += n;
    Stats::known_differences += known;
}

}  // namespace

TEST_SUITE("golden.tick_lot") {
    TEST_CASE("ETF detection, tick ladder, TW rounding, US rounding, lot split") {
        const Json& g = load("tick_lot.json");
        std::int64_t n = 0;
        std::int64_t known = 0;
        for (const auto& v : g["etf"]) {
            CAPTURE(str(v["symbol"]));
            CHECK(market::is_tw_etf(str(v["symbol"])) == flag(v["is_etf"]));
            CHECK(market::is_tw_bond_etf(str(v["symbol"])) == flag(v["is_bond_etf"]));
            ++n;
        }
        for (const auto& v : g["tick"]) {
            CHECK(market::tw_tick_size(px(v["price"]), flag(v["is_etf"])) == px(v["tick"]));
            ++n;
        }
        for (const auto& v : g["round_tw"]) {
            market::TwRoundOptions o;
            if (v.contains("limit_down")) o.limit_down = px(v["limit_down"]);
            if (v.contains("limit_up")) o.limit_up = px(v["limit_up"]);
            if (v.contains("clamp_action")) o.clamp_action = action(v["clamp_action"]);
            if (v.contains("is_etf")) o.is_etf = flag(v["is_etf"]);
            const auto got = market::round_tw_price(px(v["price"]), str(v["symbol"]), direction(str(v["direction"])), o);
            CAPTURE(v.dump());
            CHECK(got == px(v["result"]));
            // the same price through the OrderPx factory lands on a valid tick
            const auto snapped = market::snap_price(px(v["price"]), core::Market::TW, str(v["symbol"]),
                                                    direction(str(v["direction"])));
            CHECK(snapped.px().is_positive());
            ++n;
        }
        for (const auto& v : g["round_us"]) {
            CAPTURE(v.dump());
            CHECK(market::round_us_price(px(v["price"])) == px(v["result"]));
            if (v.contains("known_diff")) ++known;
            ++n;
        }
        for (const auto& v : g["lots"]) {
            const auto q = core::Shares::of(i64(v["qty"]));
            const auto split = market::split_tw_common_odd(q);
            REQUIRE(split.size() == v["split"].size());
            for (std::size_t i = 0; i < split.size(); ++i) {
                CHECK(split[i].quantity.count() == i64(v["split"][i][0]));
                CHECK(core::to_string(split[i].lot) == str(v["split"][i][1]));
            }
            CHECK(market::is_valid_tw_order_qty(q) == flag(v["valid"]));
            CHECK(market::snap_tw_order_qty(q).count() == i64(v["snap"]));
            ++n;
        }
        count(n, known);
        MESSAGE("tick_lot vectors: " << n << " (known half-cent ties: " << known << ")");
    }
}

TEST_SUITE("golden.fees") {
    TEST_CASE("Taiwan commission + transaction tax (compute_tw_order_fees)") {
        const Json& g = load("fees_tw.json");
        std::int64_t n = 0;
        std::int64_t known = 0;
        for (const auto& v : g["vectors"]) {
            CAPTURE(v["id"].get<int>());
            market::TwFeeParams p;
            p.fee_discount = ratio(v["discount"]);
            p.odd_lot_min_fee = money(v["odd_min"]);
            p.common_lot_min_fee = money(v["common_min"]);
            p.stock_tax_rate_pct = ratio(v["stock_tax"]);
            p.etf_tax_rate_pct = ratio(v["etf_tax"]);
            std::optional<core::OrderLot> lot;
            if (!v["actual_lot"].is_null()) lot = core::parse_enum<core::OrderLot>(str(v["actual_lot"])).value();
            const auto fb = market::compute_tw_order_fees(action(v["action"]), core::Shares::of(i64(v["qty"])),
                                                          px(v["price"]), str(v["symbol"]), p,
                                                          type_of(str(v["order_type"])), tif_of(str(v["tif"])), lot);
            const Json& e = v["expected"];
            CHECK(fb.unit_price == px(e["unit_price"]));
            CHECK(fb.gross.money() == money(e["gross"]));
            CHECK(fb.applied_fee_rate_pct == ratio(e["rate_pct"]));
            CHECK(fb.commission.money() == money(e["commission"]));
            CHECK(fb.tax.money() == money(e["tax"]));
            CHECK(fb.total_fees.money() == money(e["total_fees"]));
            CHECK(fb.net_settlement.money() == money(e["net"]));
            CHECK(fb.cash_delta.money() == money(e["cash_delta"]));
            if (v["strategy"].is_null()) {
                CHECK_FALSE(fb.strategy.has_value());
            } else {
                REQUIRE(fb.strategy.has_value());
                CHECK(market::to_string(*fb.strategy) == str(v["strategy"]));
                CHECK(fb.lot_summary_zh == str(v["label"]));
            }
            REQUIRE(fb.legs.size() == v["legs"].size());
            core::Money reserve;
            for (std::size_t i = 0; i < fb.legs.size(); ++i) {
                const auto& el = v["legs"][i];
                const auto& l = fb.legs[i];
                CHECK(l.quantity.count() == i64(el["quantity"]));
                CHECK(core::to_string(l.lot) == str(el["order_lot"]));
                CHECK(l.gross == money(el["gross"]));
                CHECK(l.raw_commission == money(el["raw_commission"]));
                CHECK(l.hit_min_fee == flag(el["hit_min_fee"]));
                CHECK(l.commission == money(el["commission"]));
                CHECK(l.tax == money(el["tax"]));
                CHECK(l.total_fees == money(el["total_fees"]));
                if (fb.action == core::Action::Buy) {
                    const auto part = market::tw_buy_leg_reserve(l.quantity, l.gross, l.total_fees);
                    CHECK(part == money(el["reserve_twd"]));
                    reserve += part;
                } else {
                    CHECK(el.at("reserve_twd").is_null());
                }
            }
            if (fb.action == core::Action::Buy) {
                CHECK(reserve == money(e["reserve_net"]));
            } else {
                CHECK(e.at("reserve_net").is_null());
            }
            if (v.contains("known_diff")) ++known;
            ++n;
        }
        for (const auto& v : g["optimize_errors"]) {
            const auto r = market::optimize_tw_order_legs(core::Action::Buy, core::Shares::of(i64(v["qty"])),
                                                          core::Px::from_units(100), "2330", market::TwFeeParams{},
                                                          type_of(str(v["order_type"])), tif_of(str(v["tif"])));
            if (v["error"].is_null()) {
                CHECK(r.has_value());
            } else {
                REQUIRE_FALSE(r.has_value());
                CHECK(r.error() == str(v["error"]));
            }
            ++n;
        }
        count(n, known);
        MESSAGE("fees_tw vectors: " << n << " (known boundary ties: " << known << ")");
    }

    TEST_CASE("US tiered commission + TAF + SEC + quota warning (compute_order_fees)") {
        const Json& g = load("fees_us.json");
        std::int64_t n = 0;
        std::int64_t known = 0;
        for (const auto& v : g["vectors"]) {
            CAPTURE(v["id"].get<int>());
            market::UsFeeParams p;
            p.monthly_used_before = money(v["used_before"]);
            p.monthly_cap = money(v["cap"]);
            p.promo_fee_rate_pct = ratio(v["promo_pct"]);
            p.overflow_fee_rate_pct = ratio(v["overflow_pct"]);
            p.overflow_min_fee = money(v["overflow_min"]);
            p.taf_per_share = ratio(v["taf_per_share"]);
            p.taf_max = money(v["taf_max"]);
            p.sec_rate_per_million = ratio(v["sec_per_million"]);
            const auto fb = market::compute_us_order_fees(action(v["action"]), core::Shares::of(i64(v["qty"])),
                                                          px(v["price"]), p);
            const Json& e = v["expected"];
            CHECK(fb.unit_price == px(e["unit_price"]));
            CHECK(fb.gross.money() == money(e["gross"]));
            CHECK(fb.applied_fee_rate_pct == ratio(e["rate_pct"]));
            CHECK(fb.monthly_used_before.money() == money(e["used_before_r"]));
            CHECK(fb.monthly_used_after.money() == money(e["used_after"]));
            CHECK(fb.monthly_cap.money() == money(e["cap_r"]));
            CHECK(fb.commission.money() == money(e["commission"]));
            CHECK(fb.taf_fee.money() == money(e["taf"]));
            CHECK(fb.sec_fee.money() == money(e["sec"]));
            CHECK(fb.total_fees.money() == money(e["total_fees"]));
            CHECK(fb.net_settlement.money() == money(e["net"]));
            CHECK(fb.cash_delta.money() == money(e["cash_delta"]));
            CHECK(fb.is_overflow_rate == flag(e["is_overflow"]));
            if (fb.action == core::Action::Buy) {
                CHECK(fb.net_settlement.money() == money(e["reserve_net"]));
            } else {
                CHECK(e.at("reserve_net").is_null());
            }
            if (e["warning"].is_null()) {
                CHECK_FALSE(fb.warning.has_value());
            } else {
                REQUIRE(fb.warning.has_value());
                CHECK(*fb.warning == str(e["warning"]));
            }
            if (v.contains("known_diff")) ++known;
            ++n;
        }
        count(n, known);
        MESSAGE("fees_us vectors: " << n << " (known boundary ties: " << known << ")");
    }
}

TEST_SUITE("golden.odd_lot") {
    TEST_CASE("odd-lot limit pricing + snap + band clamp (p0_guards pipeline)") {
        const Json& g = load("odd_lot.json");
        std::int64_t n = 0;
        for (const auto& v : g["vectors"]) {
            CAPTURE(v.dump());
            std::optional<market::OddLotQuote> odd;
            if (!v["odd"].is_null()) {
                const Json& o = v["odd"];
                market::OddLotQuote q;
                q.ask1 = opt_px(o["ask1"]);
                q.bid1 = opt_px(o["bid1"]);
                q.last = opt_px(o["last"]);
                if (!o["book_age_ms"].is_null()) q.book_age_ms = i64(o["book_age_ms"]);
                if (!o["trade_age_ms"].is_null()) q.trade_age_ms = i64(o["trade_age_ms"]);
                odd = q;
            }
            const auto act = action(v["action"]);
            const auto final_px = market::tw_odd_lot_adjusted_limit(act, px(v["intended"]), px(v["common"]), odd,
                                                                    str(v["symbol"]), opt_px(v["limit_down"]),
                                                                    opt_px(v["limit_up"]));
            CHECK(final_px == px(v["final"]));
            // Python's raw value is a binary float: equal to the exact value within 1e-8
            const auto exact = to_e8(market::odd_lot_limit_price_exact(act, px(v["intended"]), px(v["common"]), odd));
            const auto python = to_e8(str(v["raw"]));
            const std::int64_t diff = exact.raw() - python.raw();
            CHECK((diff >= -2 && diff <= 2));
            ++n;
        }
        count(n);
        MESSAGE("odd_lot vectors: " << n);
    }
}
