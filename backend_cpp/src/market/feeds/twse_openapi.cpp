// GridTrader route C - TWSE holiday schedule + TWT48U_ALL fetchers (see twse_openapi.hpp).
#include "market/feeds/twse_openapi.hpp"

namespace gt::feeds {

std::optional<FeedJson> fetch_json(IHttpClient& http, const std::string& url, int timeout_ms) {
    HttpRequestSpec rq;
    rq.url = url;
    rq.headers = {{"Accept", "application/json"}};
    rq.connect_timeout_ms = timeout_ms;
    rq.total_timeout_ms = timeout_ms;
    const HttpResult r = http.perform(rq);
    if (!r.ok_200()) return std::nullopt;
    try {
        return parse_feed_json(r.body);
    } catch (const FeedParseError&) {
        return std::nullopt;
    }
}

std::optional<TwseHolidaySchedule> fetch_twse_holiday_schedule(IHttpClient& http, int year, int timeout_ms) {
    const std::string urls[] = {
        "https://www.twse.com.tw/rwd/zh/holidaySchedule/holidaySchedule?date=" + std::to_string(year) +
            "0101&response=json",
        "https://www.twse.com.tw/holidaySchedule/holidaySchedule?response=json&queryYear=" + std::to_string(year - 1911),
    };
    for (const std::string& url : urls) {
        const auto doc = fetch_json(http, url, timeout_ms);
        if (!doc) continue;
        auto [hol, so] = market::parse_twse_holiday_schedule(*doc);
        TwseHolidaySchedule s;
        s.year = year;
        s.source_url = url;
        for (const auto& d : hol) {
            if (d.year == year) s.holidays.insert(d);
        }
        for (const auto& d : so) {
            if (d.year == year) s.settlement_only.insert(d);
        }
        if (s.holidays.size() >= 5) return s;
    }
    return std::nullopt;
}

void apply_twse_holiday_schedule(market::TwseCalendarRegistry& registry, const TwseHolidaySchedule& schedule) {
    registry.update([&schedule](const market::TwseCalendar& cal) {
        return cal.with_dynamic_year(schedule.year, schedule.holidays, schedule.settlement_only);
    });
}

std::optional<market::ExRightsSchedule> fetch_twt48u_all(IHttpClient& http, int timeout_ms) {
    const auto doc = fetch_json(http, std::string(kTwt48uUrl), timeout_ms);
    if (!doc) return std::nullopt;
    return market::parse_ex_rights_schedule(*doc);
}

}  // namespace gt::feeds
