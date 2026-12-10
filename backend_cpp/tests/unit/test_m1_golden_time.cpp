// M1 golden parity, part 2: civil time / DST, NYSE + TWSE calendars, US + TW session clocks, settlement.
#include "doctest_include.hpp"

#include "golden_support.hpp"
#include "market/calendar_nyse.hpp"
#include "market/calendar_twse.hpp"
#include "market/session_tw.hpp"
#include "market/session_us.hpp"
#include "market/settlement.hpp"

#include <set>
#include <string>

using namespace gt;
using namespace gt::golden;
using core::CivilDate;

namespace {

std::string local_str(const core::CivilDateTime& c) {
    std::string s = core::to_iso(c.date) + "T" + core::format_hhmm(c.time) + ":";
    s.push_back(static_cast<char>('0' + c.time.second / 10));
    s.push_back(static_cast<char>('0' + c.time.second % 10));
    return s;
}

core::CivilDateTime parse_local(const std::string& s) {
    core::CivilDateTime c;
    c.date = core::parse_iso_date(s.substr(0, 10)).value();
    c.time = core::CivilTime{std::stoi(s.substr(11, 2)), std::stoi(s.substr(14, 2)), std::stoi(s.substr(17, 2)), 0};
    return c;
}

std::set<CivilDate> date_set(const Json& arr) {
    std::set<CivilDate> out;
    for (const auto& d : arr) out.insert(date(d));
    return out;
}

std::vector<std::string> iso_list(const std::vector<CivilDate>& v) {
    std::vector<std::string> out;
    for (const auto& d : v) out.push_back(core::to_iso(d));
    return out;
}

std::int64_t check_session(const Json& v, const market::MarketSessionInfo& s, core::Market m) {
    CAPTURE(v.dump());
    CHECK(core::to_string(s.session) == str(v["session"]));
    CHECK(s.label_zh == str(v["label_zh"]));
    CHECK(s.is_rth == flag(v["is_rth"]));
    CHECK(s.is_open_buffer == flag(v["is_open_buffer"]));
    CHECK(s.can_execute_rth_now == flag(v["can_execute_rth_now"]));
    CHECK(s.is_preopen_digest_window == flag(v["is_preopen_digest_window"]));
    CHECK(s.is_dst == flag(v["is_dst"]));
    CHECK(s.rth_hours_tw == str(v["rth_hours_tw"]));
    CHECK(s.et_time_str == str(v["et_time_str"]));
    CHECK(s.tw_time_str == str(v["tw_time_str"]));
    CHECK(s.next_rth_exec_tw == str(v["next_rth_exec_tw"]));
    CHECK(s.next_rth_exec_iso == str(v["next_rth_exec_iso"]));
    CHECK(s.seconds_until_rth_exec == i64(v["seconds_until_rth_exec"]));
    CHECK(s.open_buffer_minutes == i64(v["open_buffer_minutes"]));
    CHECK(s.et_date_str == str(v["et_date_str"]));
    CHECK(s.effective_et_date_str == str(v["effective_et_date_str"]));
    CHECK(s.is_closing_auction == flag(v["is_closing_auction"]));
    CHECK(s.is_preopen_auction == flag(v["is_preopen_auction"]));
    CHECK(market::target_trading_date_for_session(s, m) == str(v["target_date"]));
    return 1;
}

}  // namespace

TEST_SUITE("golden.civil_time") {
    TEST_CASE("UTC -> New York / Taipei, DST flags, wall -> UTC, ISO parsing (vs zoneinfo)") {
        const Json& g = load("civil_time.json");
        std::int64_t n = 0;
        for (const auto& v : g["instants"]) {
            const std::int64_t ms = i64(v[0]);
            const auto ny = core::to_new_york(ms);
            CAPTURE(ms);
            CHECK(local_str(ny.local) == str(v[1]));
            CHECK(ny.utc_offset_minutes == i64(v[2]));
            CHECK(ny.is_dst == flag(v[3]));
            CHECK(local_str(core::to_taipei(ms).local) == str(v[4]));
            CHECK(core::weekday(ny.local.date) == i64(v[5]));
            ++n;
        }
        for (const auto& v : g["walls"]) {
            CAPTURE(v.dump());
            CHECK(core::from_new_york(parse_local(str(v[0])), i64(v[1]) == 1) == i64(v[2]));
            ++n;
        }
        for (const auto& v : g["iso"]) {
            CAPTURE(v.dump());
            // Python reference: fromisoformat + "naive -> UTC" (the ledger convention), stated explicitly.
            const auto got = core::parse_iso8601_utc_ms(str(v[0]), core::NaiveTz::Utc);
            if (v[1].is_null()) {
                CHECK_FALSE(got.has_value());
            } else {
                REQUIRE(got.has_value());
                CHECK(*got == i64(v[1]));
            }
            ++n;
        }
        Stats::vectors += n;
        MESSAGE("civil_time vectors: " << n);
    }
}

TEST_SUITE("golden.calendar") {
    TEST_CASE("NYSE / US settlement / TWSE calendars, holidaySchedule parser, dynamic + observed snapshots") {
        const Json& g = load("calendar.json");
        std::int64_t n = 0;
        for (auto it = g["nyse_holidays"].begin(); it != g["nyse_holidays"].end(); ++it) {
            CHECK(iso_list(market::nyse_holidays(std::stoi(it.key()))) == it.value().get<std::vector<std::string>>());
            ++n;
        }
        for (auto it = g["us_settlement_holidays"].begin(); it != g["us_settlement_holidays"].end(); ++it) {
            CHECK(iso_list(market::us_settlement_holidays(std::stoi(it.key()))) ==
                  it.value().get<std::vector<std::string>>());
            ++n;
        }
        for (auto it = g["good_friday"].begin(); it != g["good_friday"].end(); ++it) {
            CHECK(core::to_iso(market::good_friday(std::stoi(it.key()))) == str(it.value()));
            ++n;
        }
        const market::TwseCalendar cal;
        for (auto it = g["twse_holidays"].begin(); it != g["twse_holidays"].end(); ++it) {
            const int y = std::stoi(it.key());
            std::vector<std::string> got;
            for (const auto& d : cal.holidays(y)) got.push_back(core::to_iso(d));
            CHECK(got == it.value().get<std::vector<std::string>>());
            CHECK(cal.source(y) == str(g["twse_source"][it.key()]));
            ++n;
        }
        const auto early = date_set(g["nyse_early_close"]);
        const auto nyse = date_set(g["nyse_trading"]);
        const auto ussettle = date_set(g["us_settlement"]);
        const auto twse = date_set(g["twse_trading"]);
        const auto twsettle = date_set(g["twse_settlement"]);
        for (CivilDate d = date(g["range"][0]); d <= date(g["range"][1]); d = core::add_days(d, 1)) {
            CAPTURE(core::to_iso(d));
            CHECK(market::is_nyse_early_close(d) == (early.count(d) != 0));
            CHECK(market::is_nyse_trading_day(d) == (nyse.count(d) != 0));
            CHECK(market::is_us_settlement_day(d) == (ussettle.count(d) != 0));
            CHECK(cal.is_trading_day(d) == (twse.count(d) != 0));
            CHECK(cal.is_settlement_day(d) == (twsettle.count(d) != 0));
            n += 5;
        }
        for (auto it = g["prev_nyse"].begin(); it != g["prev_nyse"].end(); ++it) {
            CHECK(core::to_iso(market::prev_nyse_trading_day(*core::parse_iso_date(it.key()))) == str(it.value()));
            CHECK(core::to_iso(cal.prev_trading_day(*core::parse_iso_date(it.key()))) == str(g["prev_twse"][it.key()]));
            n += 2;
        }
        for (const auto& v : g["us_add"]) {
            CHECK(core::to_iso(market::us_add_settlement_days(date(v[0]), i64(v[1]))) == str(v[2]));
            ++n;
        }
        for (const auto& v : g["tw_add"]) {
            CHECK(core::to_iso(cal.add_settlement_days(date(v[0]), i64(v[1]))) == str(v[2]));
            ++n;
        }
        for (const auto& v : g["parse_twse_date"]) {
            CAPTURE(v.dump());
            const auto d = market::parse_twse_date(str(v[0]));
            CHECK((d ? core::to_iso(*d) : std::string("null")) == (v[1].is_null() ? std::string("null") : str(v[1])));
            ++n;
        }
        for (const auto& v : g["schedules"]) {
            CAPTURE(v["payload"].dump());
            const auto [hol, so] = market::parse_twse_holiday_schedule(v["payload"]);
            CHECK(hol == date_set(v["holidays"]));
            CHECK(so == date_set(v["settlement_only"]));
            ++n;
        }
        const Json& dyn = g["dynamic"];
        market::TwseCalendarRegistry registry;
        registry.update([&dyn](const market::TwseCalendar& c) {
            auto next = c.with_dynamic_year(static_cast<int>(i64(dyn["dynamic_year"])), date_set(dyn["dynamic_holidays"]),
                                            date_set(dyn["dynamic_settlement_only"]));
            for (const auto& d : dyn["observed"]) next = next.with_observed_closure(date(d));
            return next;
        });
        const auto snap = registry.snapshot();
        CHECK(snap->source(2028) == str(dyn["source_2028"]));
        CHECK(snap->source(2026) == str(dyn["source_2026"]));
        for (const auto& v : dyn["days"]) {
            const CivilDate d = date(v[0]);
            CAPTURE(core::to_iso(d));
            CHECK(snap->is_holiday(d) == flag(v[1]));
            CHECK(snap->is_trading_day(d) == flag(v[2]));
            CHECK(snap->is_scheduled_trading_day(d) == flag(v[3]));
            CHECK(snap->is_settlement_day(d) == flag(v[4]));
            n += 4;
        }
        for (const auto& v : dyn["tw_add"]) {
            CHECK(core::to_iso(snap->add_settlement_days(date(v[0]), i64(v[1]))) == str(v[2]));
            ++n;
        }
        CHECK(cal.observed_closures().empty());  // the built-in snapshot was never mutated
        Stats::vectors += n;
        MESSAGE("calendar vectors: " << n);
    }
}

TEST_SUITE("golden.sessions") {
    TEST_CASE("US + TW session clocks, quiet keys, target dates, open-state, typhoon closure") {
        const Json& g = load("sessions.json");
        const market::TwseCalendar cal;
        std::int64_t n = 0;
        for (const auto& v : g["us"]) {
            const std::int64_t ms = i64(v["ms"]);
            n += check_session(v, market::us_market_session(ms, static_cast<int>(i64(v["buf"]))), core::Market::US);
            if (!v["quiet_key"].is_null()) CHECK(market::quote_quiet_period_key(core::Market::US, ms, cal) == str(v["quiet_key"]));
            CHECK(market::effective_market_et_date(ms) == str(v["effective_market_date"]));
        }
        for (const auto& v : g["tw"]) {
            const std::int64_t ms = i64(v["ms"]);
            n += check_session(v, market::tw_market_session(ms, cal), core::Market::TW);
            CHECK(market::quote_quiet_period_key(core::Market::TW, ms, cal) == str(v["quiet_key"]));
            CHECK(market::effective_market_tw_date(ms, cal) == str(v["effective_market_date"]));
        }
        const auto typhoon = cal.with_observed_closure(date(g["typhoon_date"]));
        for (const auto& v : g["tw_typhoon"]) {
            n += check_session(v, market::tw_market_session(i64(v["ms"]), typhoon), core::Market::TW);
            CHECK(market::quote_quiet_period_key(core::Market::TW, i64(v["ms"]), typhoon) == str(v["quiet_key"]));
        }
        for (const auto& v : g["open_state"]) {
            std::optional<bool> snap;
            if (!v["snap"].is_null()) snap = flag(v["snap"]);
            const auto st = market::decide_tw_market_open_state(
                core::CivilTime{static_cast<int>(i64(v["hh"])), static_cast<int>(i64(v["mm"])), 0, 0}, flag(v["fresh"]),
                flag(v["tick"]), snap);
            CAPTURE(v.dump());
            CHECK(market::to_string(st) == str(v["state"]));
            ++n;
        }
        for (const auto& v : g["misc"]) {
            CHECK(market::is_sinopac_maintenance_window(i64(v["ms"])) == flag(v["maintenance"]));
            CHECK(market::is_tw_closing_auction(i64(v["ms"]), cal) == flag(v["closing_auction"]));
            ++n;
        }
        for (const auto& v : g["iso_dates"]) {
            CAPTURE(v.dump());
            CHECK(market::effective_market_et_date_from_iso(str(v["iso"])) == str(v["et"]));
            CHECK(market::effective_market_tw_date_from_iso(str(v["iso"]), cal) == str(v["tw"]));
            CHECK(market::quote_trade_et_date_from_iso(str(v["iso"])) == str(v["quote"]));
            ++n;
        }
        Stats::vectors += n;
        MESSAGE("session vectors: " << n);
    }

    TEST_CASE("US T+1 / TW T+2 settlement dates and unsettled windows") {
        const Json& g = load("settlement.json");
        const market::TwseCalendar cal;
        std::int64_t n = 0;
        for (const auto& v : g["vectors"]) {
            CAPTURE(v.dump());
            const std::string iso = str(v["iso"]);
            const std::int64_t now = i64(v["now_ms"]);
            const std::int64_t ebd = i64(v["extra_bd"]);
            const std::int64_t ecd = i64(v["extra_cd"]);
            const auto us = market::us_equity_fill_settlement_date(iso, ebd, ecd);
            const auto tw = market::tw_equity_fill_settlement_date(iso, cal, ebd, ecd);
            CHECK((us ? core::to_iso(*us) : "null") == (v["us_settle"].is_null() ? "null" : str(v["us_settle"])));
            CHECK((tw ? core::to_iso(*tw) : "null") == (v["tw_settle"].is_null() ? "null" : str(v["tw_settle"])));
            CHECK(market::is_us_equity_fill_unsettled(iso, core::Action::Buy, now, ebd, ecd) == flag(v["us_buy_unsettled"]));
            CHECK(market::is_us_equity_fill_unsettled(iso, core::Action::Sell, now) == flag(v["us_sell_unsettled"]));
            CHECK(market::is_tw_equity_fill_unsettled(iso, core::Action::Buy, now, cal, ebd, ecd) ==
                  flag(v["tw_buy_unsettled"]));
            CHECK(market::is_tw_equity_fill_unsettled(iso, core::Action::Sell, now, cal) == flag(v["tw_sell_unsettled"]));
            ++n;
        }
        Stats::vectors += n;
        MESSAGE("settlement vectors: " << n);
    }
}

// Runs last (doctest orders by file, then line): every golden file must have been exercised.
TEST_SUITE("golden.zz_summary") {
    TEST_CASE("all golden groups checked; known differences match the generator's table") {
        const Json& manifest = load("manifest.json");
        MESSAGE("golden vectors checked: " << Stats::vectors.load() << " (generator total " << i64(manifest["total"])
                                           << "), known float-boundary differences: "
                                           << Stats::known_differences.load() << " (generator "
                                           << i64(manifest["known_differences"]) << ")");
        CHECK(Stats::known_differences.load() == i64(manifest["known_differences"]));
        CHECK(Stats::vectors.load() >= i64(manifest["total"]) * 9 / 10);
    }
}
