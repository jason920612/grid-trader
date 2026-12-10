// M1 market unit tests with hand-derived expectations (independent of the golden vectors): ticks, lots, fees,
// calendars, session clocks, settlement.
#include "doctest_include.hpp"

#include "market/calendar_nyse.hpp"
#include "market/calendar_twse.hpp"
#include "market/fees_tw.hpp"
#include "market/fees_us.hpp"
#include "market/lot.hpp"
#include "market/session_tw.hpp"
#include "market/session_us.hpp"
#include "market/settlement.hpp"
#include "market/tick_size.hpp"

#include <string>
#include <vector>

using namespace gt;
using core::Money;
using core::Px;
using core::Round;
using core::Shares;

namespace {
Px px(const char* s) { return core::parse_px(s).value(); }
Money money(const char* s) { return core::parse_money(s).value(); }
std::int64_t utc(int y, int mo, int d, int h, int mi) {
    return core::to_utc_ms(core::CivilDateTime{{y, mo, d}, {h, mi, 0, 0}}, 0);
}
}  // namespace

TEST_SUITE("market.tick") {
    TEST_CASE("TW / US tick ladders and snapping") {
        CHECK(market::is_tw_etf("0050"));
        CHECK(market::is_tw_etf(" 00631l "));
        CHECK(market::is_tw_bond_etf("00679B"));
        CHECK_FALSE(market::is_tw_etf("2330"));
        CHECK(market::tw_tick_size(px("9.99"), false) == px("0.01"));
        CHECK(market::tw_tick_size(px("10"), false) == px("0.05"));
        CHECK(market::tw_tick_size(px("612"), false) == px("1"));
        CHECK(market::tw_tick_size(px("1005"), false) == px("5"));
        CHECK(market::tw_tick_size(px("49.99"), true) == px("0.01"));
        CHECK(market::tw_tick_size(px("50"), true) == px("0.05"));
        CHECK(market::us_tick_size(px("0.9999")) == px("0.0001"));
        CHECK(market::us_tick_size(px("1")) == px("0.01"));
        CHECK(market::snap_price(px("612.4"), core::Market::TW, "2330", Round::Ceil).px() == px("613"));
        CHECK(market::snap_price(px("99.97"), core::Market::TW, "2330", Round::Ceil).px() == px("100"));
        CHECK(market::snap_price(px("0.004"), core::Market::TW, "2330", Round::Floor).px() == px("0.01"));
        CHECK(market::snap_price(px("0.9999"), core::Market::US, "AAPL", Round::Floor).px() == px("0.9999"));  // sub-penny
        CHECK(market::snap_price(px("1.0049"), core::Market::US, "AAPL", Round::Floor).px() == px("1"));
        CHECK(market::snap_price(px("187.236"), core::Market::US, "AAPL", Round::HalfEven).px() == px("187.24"));
    }
    TEST_CASE("round_tw_price clamps only in the safe direction (P0-1)") {
        market::TwRoundOptions o;
        o.limit_down = px("90");
        o.limit_up = px("110");
        CHECK(market::round_tw_price(px("120"), "2330", Round::HalfUp, o) == px("110"));
        CHECK(market::round_tw_price(px("80"), "2330", Round::HalfUp, o) == px("90"));
        o.clamp_action = core::Action::Buy;  // a low BUY is never raised to limit_down
        CHECK(market::round_tw_price(px("80"), "2330", Round::HalfUp, o) == px("80"));
        CHECK(market::round_tw_price(px("120"), "2330", Round::HalfUp, o) == px("110"));
        o.clamp_action = core::Action::Sell;  // a high SELL is never lowered to limit_up
        CHECK(market::round_tw_price(px("120"), "2330", Round::HalfUp, o) == px("120"));
        CHECK(market::round_tw_price(px("100.25"), "2330", Round::HalfUp) == px("100.5"));
        CHECK(market::round_us_price(px("2.675")) == px("2.68"));
        CHECK(market::round_us_price(px("2.665")) == px("2.66"));
    }
    TEST_CASE("lot split rule: whole lots Common (499-lot cap) + remainder IntradayOdd") {
        const auto s = market::split_tw_common_odd(Shares::of(1'000'250));
        REQUIRE(s.size() == 4U);
        CHECK(s[0] == market::TwLeg{Shares::of(499'000), core::OrderLot::Common});
        CHECK(s[1] == market::TwLeg{Shares::of(499'000), core::OrderLot::Common});
        CHECK(s[2] == market::TwLeg{Shares::of(2'000), core::OrderLot::Common});
        CHECK(s[3] == market::TwLeg{Shares::of(250), core::OrderLot::IntradayOdd});
        CHECK(market::split_tw_common_odd(Shares::of(0)).empty());
        CHECK(market::is_valid_tw_order_qty(Shares::of(999)));
        CHECK_FALSE(market::is_valid_tw_order_qty(Shares::of(1500)));
        CHECK(market::snap_tw_order_qty(Shares::of(1500)) == Shares::of(1000));
    }
}

TEST_SUITE("market.fees") {
    TEST_CASE("TW: 1,500 sh of 2330 @ 612 = 1 Common + 500 IntradayOdd, 2-fold discount") {
        const auto buy = market::compute_tw_order_fees(core::Action::Buy, Shares::of(1500), px("612"), "2330", {});
        REQUIRE(buy.legs.size() == 2U);
        CHECK(buy.legs[0].commission == money("174"));  // floor(612000 * 0.1425% * 0.2) = floor(174.42)
        CHECK(buy.legs[1].commission == money("87"));   // floor(87.21)
        CHECK(buy.commission.money() == money("261"));
        CHECK(buy.net_settlement.money() == money("918261"));
        CHECK(buy.cash_delta.money() == money("-918261"));
        CHECK(buy.strategy == market::TwLotStrategy::CommonPlusOdd);
        CHECK(buy.lot_summary_zh == "整股＋零股一次送齊（1,000股(整股) + 500股(盤中零股)）");
        const auto sell = market::compute_tw_order_fees(core::Action::Sell, Shares::of(1500), px("612"), "2330", {});
        CHECK(sell.tax.money() == money("2754"));  // 0.3 %
        const auto etf = market::compute_tw_order_fees(core::Action::Sell, Shares::of(1000), px("200"), "0050", {});
        CHECK(etf.tax.money() == money("200"));  // 0.1 %
        const auto bond = market::compute_tw_order_fees(core::Action::Sell, Shares::of(1000), px("30"), "00679B", {});
        CHECK(bond.tax.money() == money("0"));
        const auto small = market::compute_tw_order_fees(core::Action::Buy, Shares::of(10), px("50"), "2330", {});
        CHECK(small.commission.money() == money("1"));  // NT$1 odd-lot minimum
        CHECK(small.legs[0].hit_min_fee);
        const auto common_min = market::compute_tw_order_fees(core::Action::Buy, Shares::of(1000), px("10"), "2330", {});
        CHECK(common_min.commission.money() == money("20"));  // NT$20 Common minimum
        const auto mkt = market::optimize_tw_order_legs(core::Action::Buy, Shares::of(1500), px("612"), "2330", {},
                                                        core::OrderType::Mkt, core::Tif::Ioc);
        CHECK_FALSE(mkt.has_value());
    }
    TEST_CASE("US: promo tier, overflow tier, TAF, warning") {
        const auto buy = market::compute_us_order_fees(core::Action::Buy, Shares::of(100), px("150.25"));
        CHECK(buy.gross.money() == money("15025"));
        CHECK(buy.commission.money() == money("12.02"));
        CHECK(buy.net_settlement.money() == money("15037.02"));
        CHECK_FALSE(buy.warning.has_value());
        const auto sell = market::compute_us_order_fees(core::Action::Sell, Shares::of(100), px("150.25"));
        CHECK(sell.taf_fee.money() == money("0.02"));  // ceil(1.66 cents)
        CHECK(sell.net_settlement.money() == money("15012.96"));
        market::UsFeeParams p;
        p.monthly_used_before = money("49990");
        const auto over = market::compute_us_order_fees(core::Action::Buy, Shares::of(100), px("150.25"), p);
        CHECK(over.is_overflow_rate);
        CHECK(over.commission.money() == money("150.16"));  // 10 * 0.08% + 15015 * 1%
        REQUIRE(over.warning.has_value());
        CHECK(over.warning->rfind("此筆將使本月累計交易額達 $65,015，超出 0.08% 優惠費率月額度上限 $50,000！", 0) == 0);
        const auto tiny = market::compute_us_order_fees(core::Action::Buy, Shares::of(1), px("1"));
        CHECK(tiny.commission.money() == money("0.01"));  // US$0.01 floor
    }
}

TEST_SUITE("market.calendar+session") {
    TEST_CASE("NYSE 2026 holidays, early closes, Rule 7.2 Saturday New Year") {
        std::vector<std::string> got;
        for (const auto& d : market::nyse_holidays(2026)) got.push_back(core::to_iso(d));
        CHECK(got == std::vector<std::string>{"2026-01-01", "2026-01-19", "2026-02-16", "2026-04-03", "2026-05-25",
                                              "2026-06-19", "2026-07-03", "2026-09-07", "2026-11-26", "2026-12-25"});
        CHECK(market::is_nyse_early_close({2026, 11, 27}));
        CHECK(market::is_nyse_early_close({2026, 12, 24}));
        CHECK(market::is_nyse_trading_day({2021, 12, 31}));  // Jan 1 2022 was a Saturday: no Friday closure
        CHECK_FALSE(market::is_us_settlement_day({2026, 10, 12}));  // Columbus Day: NYSE open, no settlement
        CHECK(market::is_nyse_trading_day({2026, 10, 12}));
    }
    TEST_CASE("TWSE snapshot: static, settlement-only, typhoon closure, registry copy-on-write") {
        const market::TwseCalendar cal;
        CHECK_FALSE(cal.is_trading_day({2026, 2, 12}));
        CHECK(cal.is_settlement_day({2026, 2, 12}));  // post-seal settlement-only day
        market::TwseCalendarRegistry reg;
        const auto before = reg.snapshot();
        reg.update([](const market::TwseCalendar& c) { return c.with_observed_closure({2026, 8, 5}); });
        const auto after = reg.snapshot();
        CHECK(before->is_trading_day({2026, 8, 5}));  // old snapshots are immutable
        CHECK_FALSE(after->is_trading_day({2026, 8, 5}));
        CHECK_FALSE(after->is_settlement_day({2026, 8, 5}));
        CHECK(after->is_scheduled_trading_day({2026, 8, 5}));
        CHECK(core::to_iso(*market::tw_equity_fill_settlement_date("2026-08-04T02:00:00Z", *after)) == "2026-08-07");
        CHECK(core::to_iso(*market::tw_equity_fill_settlement_date("2026-02-11T02:00:00Z", cal)) == "2026-02-13");
        CHECK(core::to_iso(*market::us_equity_fill_settlement_date("2026-10-09T15:00:00-04:00")) == "2026-10-13");
        CHECK(core::to_iso(*market::us_equity_fill_settlement_date("2026-10-12T15:00:00-04:00")) == "2026-10-13");
        CHECK_FALSE(market::us_equity_fill_settlement_date("garbage").has_value());
        CHECK(market::is_us_equity_fill_unsettled("garbage", core::Action::Buy, 0));
        CHECK_FALSE(market::is_us_equity_fill_unsettled("garbage", core::Action::Sell, 0));
    }
    TEST_CASE("US and TW session boundaries") {
        const auto buffer = market::us_market_session(utc(2026, 12, 7, 14, 31), 2);  // 09:31 ET
        CHECK(buffer.session == core::SessionCode::RthOpenBuffer);
        CHECK(buffer.label_zh == "正規開盤防插針緩衝 (2分)");
        CHECK(buffer.seconds_until_rth_exec == 60);
        const auto rth = market::us_market_session(utc(2026, 12, 7, 14, 32), 2);
        CHECK(rth.session == core::SessionCode::Rth);
        CHECK(rth.can_execute_rth_now);
        CHECK(rth.rth_hours_tw == "22:30–05:00 (冬令)");
        const auto weekend = market::us_market_session(utc(2026, 12, 5, 12, 0), 2);
        CHECK(weekend.session == core::SessionCode::Weekend);
        CHECK(weekend.next_rth_exec_iso == "2026-12-07T14:32:00+00:00");
        CHECK(weekend.next_rth_exec_tw == "12/07 22:32");
        const market::TwseCalendar cal;
        const auto pre = market::tw_market_session(utc(2026, 12, 7, 0, 30), cal);  // 08:30 Taipei
        CHECK(pre.is_preopen_auction);
        CHECK(pre.can_execute_rth_now);
        const auto close_auction = market::tw_market_session(utc(2026, 12, 7, 5, 25), cal);  // 13:25
        CHECK(close_auction.is_closing_auction);
        const auto after = market::tw_market_session(utc(2026, 12, 7, 6, 35), cal);  // 14:35
        CHECK(after.session == core::SessionCode::AfterHours);
        CHECK(market::quote_quiet_period_key(core::Market::TW, utc(2026, 12, 7, 6, 35), cal) == "TW:2026-12-08T00:30:00+00:00");
        CHECK(market::quote_quiet_period_key(core::Market::TW, utc(2026, 12, 7, 6, 34), cal).empty());
        CHECK(market::decide_tw_market_open_state({9, 20, 0, 0}, true, false, false) == market::TwOpenState::Closed);
        CHECK(market::decide_tw_market_open_state({9, 20, 0, 0}, true, false, std::nullopt) == market::TwOpenState::Pending);
    }
}
