// GridTrader route C - TWSE official open data (Phase 19 Python parity), parsed by the M1 parsers:
//
//   holidaySchedule  engine/market_hours.fetch_twse_holiday_schedule: tries
//                      https://www.twse.com.tw/rwd/zh/holidaySchedule/holidaySchedule?date=<Y>0101&response=json
//                      https://www.twse.com.tw/holidaySchedule/holidaySchedule?response=json&queryYear=<Y-1911>
//                    in order; market::parse_twse_holiday_schedule; only dates inside <Y>; the first source with
//                    >= 5 holidays wins (settlement-only days do not count); nullopt when none qualifies.
//   TWT48U_ALL       engine/corporate_actions.fetch_twt48u_all: https://openapi.twse.com.tw/v1/exchangeReport/TWT48U_ALL
//                    (Accept: application/json), market::parse_ex_rights_schedule; nullopt on failure.
#pragma once

#include "market/calendar_twse.hpp"
#include "market/corporate_actions.hpp"
#include "market/feeds/feed_json_parse.hpp"
#include "market/feeds/http_client.hpp"

#include <optional>
#include <string>
#include <utility>

namespace gt::feeds {

inline constexpr std::string_view kTwt48uUrl = "https://openapi.twse.com.tw/v1/exchangeReport/TWT48U_ALL";

struct TwseHolidaySchedule {
    int year{0};
    market::DateSet holidays;
    market::DateSet settlement_only;
    std::string source_url;
};

std::optional<TwseHolidaySchedule> fetch_twse_holiday_schedule(IHttpClient& http, int year, int timeout_ms = 5000);
// Applies a fetched schedule to the shared calendar (set_dynamic_twse_calendar: holidays U settlement-only).
void apply_twse_holiday_schedule(market::TwseCalendarRegistry& registry, const TwseHolidaySchedule& schedule);
std::optional<market::ExRightsSchedule> fetch_twt48u_all(IHttpClient& http, int timeout_ms = 5000);
// GET + parse_feed_json (Accept: application/json); nullopt on non-200 / transport / parse failure.
std::optional<FeedJson> fetch_json(IHttpClient& http, const std::string& url, int timeout_ms);

}  // namespace gt::feeds
