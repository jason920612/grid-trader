// GridTrader route C - NYSE / US settlement calendars (see calendar_nyse.hpp).
#include "market/calendar_nyse.hpp"

#include <algorithm>

namespace gt::market {
namespace {

using core::add_days;
using core::nth_weekday;
using core::weekday;

constexpr int kMon = 0;
constexpr int kThu = 3;
constexpr int kSat = 5;
constexpr int kSun = 6;

CivilDate observed(CivilDate d) noexcept {
    if (weekday(d) == kSat) return add_days(d, -1);
    if (weekday(d) == kSun) return add_days(d, 1);
    return d;
}

bool contains(const std::vector<CivilDate>& v, CivilDate d) { return std::binary_search(v.begin(), v.end(), d); }

void normalize(std::vector<CivilDate>& v) {
    std::sort(v.begin(), v.end());
    v.erase(std::unique(v.begin(), v.end()), v.end());
}

}  // namespace

CivilDate good_friday(int year) noexcept {
    const int a = year % 19;
    const int b = year / 100;
    const int c = year % 100;
    const int d = b / 4;
    const int e = b % 4;
    const int f = (b + 8) / 25;
    const int g = (b - f + 1) / 3;
    const int h = (19 * a + b - d - g + 15) % 30;
    const int i = c / 4;
    const int k = c % 4;
    const int l = (32 + 2 * e + 2 * i - h - k) % 7;
    const int m = (a + 11 * h + 22 * l) / 451;
    const int month = (h + l - 7 * m + 114) / 31;
    const int day = ((h + l - 7 * m + 114) % 31) + 1;
    return add_days(CivilDate{year, month, day}, -2);
}

std::vector<CivilDate> nyse_holidays(int year) {
    std::vector<CivilDate> h = {
        nth_weekday(year, 1, kMon, 3),          // MLK Day
        nth_weekday(year, 2, kMon, 3),          // Presidents' Day
        good_friday(year),                      // Good Friday
        core::last_weekday(year, 5, kMon),      // Memorial Day
        observed(CivilDate{year, 6, 19}),       // Juneteenth
        observed(CivilDate{year, 7, 4}),        // Independence Day
        nth_weekday(year, 9, kMon, 1),          // Labor Day
        nth_weekday(year, 11, kThu, 4),         // Thanksgiving
        observed(CivilDate{year, 12, 25}),      // Christmas
    };
    const CivilDate jan1{year, 1, 1};
    if (weekday(jan1) == kSun) h.push_back(CivilDate{year, 1, 2});
    else if (weekday(jan1) < kSat) h.push_back(jan1);
    normalize(h);
    return h;
}

bool is_nyse_holiday(CivilDate d) { return contains(nyse_holidays(d.year), d); }

bool is_nyse_early_close(CivilDate d) {
    if (weekday(d) >= kSat || is_nyse_holiday(d)) return false;
    if (d == add_days(nth_weekday(d.year, 11, kThu, 4), 1)) return true;
    return (d.month == 12 && d.day == 24) || (d.month == 7 && d.day == 3);
}

bool is_nyse_trading_day(CivilDate d) { return weekday(d) < kSat && !is_nyse_holiday(d); }

CivilDate prev_nyse_trading_day(CivilDate d) {
    CivilDate cur = add_days(d, -1);
    while (!is_nyse_trading_day(cur)) cur = add_days(cur, -1);
    return cur;
}

std::vector<CivilDate> us_settlement_holidays(int year) {
    std::vector<CivilDate> h = nyse_holidays(year);
    h.push_back(nth_weekday(year, 10, kMon, 2));  // Columbus Day
    const CivilDate nov11{year, 11, 11};
    if (weekday(nov11) == kSun) h.push_back(CivilDate{year, 11, 12});
    else if (weekday(nov11) < kSat) h.push_back(nov11);
    normalize(h);
    return h;
}

bool is_us_settlement_day(CivilDate d) { return weekday(d) < kSat && !contains(us_settlement_holidays(d.year), d); }

CivilDate us_add_settlement_days(CivilDate d, std::int64_t n) {
    CivilDate cur = d;
    for (std::int64_t rem = n < 0 ? 0 : n; rem > 0;) {
        cur = add_days(cur, 1);
        if (is_us_settlement_day(cur)) --rem;
    }
    return cur;
}

}  // namespace gt::market
