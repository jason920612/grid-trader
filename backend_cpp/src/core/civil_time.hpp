// GridTrader route C - pure-integer civil time (Howard Hinnant's days_from_civil / civil_from_days), with the
// two market time zones computed from their rules: no OS tz database, no floating point.
//
//   Asia/Taipei       UTC+8, no DST (since 1980).
//   America/New_York  EST UTC-5 / EDT UTC-4.  2007+: 2nd Sunday of March 02:00 EST -> 03:00 EDT, 1st Sunday of
//                     November 02:00 EDT -> 01:00 EST.  1987-2006: 1st Sunday of April -> last Sunday of October.
//                     1976-1986 (and earlier): last Sunday of April -> last Sunday of October.
//
// Weekdays follow Python's date.weekday(): Monday = 0 ... Sunday = 6.
#pragma once

#include <compare>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace gt::core {

inline constexpr std::int64_t kMsPerSecond = 1'000;
inline constexpr std::int64_t kMsPerMinute = 60 * kMsPerSecond;
inline constexpr std::int64_t kMsPerHour = 60 * kMsPerMinute;
inline constexpr std::int64_t kMsPerDay = 24 * kMsPerHour;

struct CivilDate {
    int year{1970};
    int month{1};
    int day{1};
    friend constexpr bool operator==(const CivilDate&, const CivilDate&) = default;
    friend constexpr std::strong_ordering operator<=>(const CivilDate&, const CivilDate&) = default;
};

struct CivilTime {
    int hour{0};
    int minute{0};
    int second{0};
    int millis{0};
    friend constexpr bool operator==(const CivilTime&, const CivilTime&) = default;
    friend constexpr std::strong_ordering operator<=>(const CivilTime&, const CivilTime&) = default;
    [[nodiscard]] constexpr int minute_of_day() const noexcept { return hour * 60 + minute; }
};

struct CivilDateTime {
    CivilDate date;
    CivilTime time;
    friend constexpr bool operator==(const CivilDateTime&, const CivilDateTime&) = default;
    friend constexpr std::strong_ordering operator<=>(const CivilDateTime&, const CivilDateTime&) = default;
};

// Days since 1970-01-01 (proleptic Gregorian, any int year).
constexpr std::int64_t days_from_civil(CivilDate d) noexcept {
    const std::int64_t y = static_cast<std::int64_t>(d.year) - (d.month <= 2 ? 1 : 0);
    const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
    const std::int64_t yoe = y - era * 400;
    const std::int64_t m = d.month;
    const std::int64_t doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d.day - 1;
    const std::int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

constexpr CivilDate civil_from_days(std::int64_t z) noexcept {
    z += 719468;
    const std::int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const std::int64_t doe = z - era * 146097;
    const std::int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const std::int64_t y = yoe + era * 400;
    const std::int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const std::int64_t mp = (5 * doy + 2) / 153;
    const std::int64_t d = doy - (153 * mp + 2) / 5 + 1;
    const std::int64_t m = mp < 10 ? mp + 3 : mp - 9;
    return CivilDate{static_cast<int>(y + (m <= 2 ? 1 : 0)), static_cast<int>(m), static_cast<int>(d)};
}

constexpr int weekday(CivilDate d) noexcept {  // Monday = 0 ... Sunday = 6
    const std::int64_t z = days_from_civil(d);
    const std::int64_t w = (z + 3) % 7;  // 1970-01-01 was a Thursday (3)
    return static_cast<int>(w < 0 ? w + 7 : w);
}

constexpr bool is_leap_year(int y) noexcept { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }
// Days in month `m` of year `y`; 0 for a month outside 1..12 (red-team P2-6: never an out-of-bounds table read).
constexpr int days_in_month(int y, int m) noexcept {
    constexpr int kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m < 1 || m > 12) return 0;
    return m == 2 && is_leap_year(y) ? 29 : kDays[m - 1];
}
static_assert(days_in_month(2024, 2) == 29 && days_in_month(2026, 12) == 31 && days_in_month(2026, 0) == 0 &&
              days_in_month(2026, 13) == 0 && days_in_month(2026, -11) == 0);
constexpr bool is_valid(CivilDate d) noexcept {
    return d.year >= 1 && d.year <= 9999 && d.month >= 1 && d.month <= 12 && d.day >= 1 &&
           d.day <= days_in_month(d.year, d.month);
}
constexpr CivilDate add_days(CivilDate d, std::int64_t n) noexcept { return civil_from_days(days_from_civil(d) + n); }

// n-th (1-based) given weekday of a month; last_weekday = last one of the month.
CivilDate nth_weekday(int year, int month, int weekday_mon0, int n) noexcept;
CivilDate last_weekday(int year, int month, int weekday_mon0) noexcept;

// UTC milliseconds <-> civil.
std::int64_t to_utc_ms(CivilDateTime local, std::int64_t offset_minutes) noexcept;
CivilDateTime civil_from_utc_ms(std::int64_t utc_ms, std::int64_t offset_minutes) noexcept;

struct ZonedDateTime {
    CivilDateTime local;
    int utc_offset_minutes{0};
    bool is_dst{false};
};

inline constexpr int kTaipeiOffsetMinutes = 8 * 60;
ZonedDateTime to_taipei(std::int64_t utc_ms) noexcept;
ZonedDateTime to_new_york(std::int64_t utc_ms) noexcept;
std::int64_t from_taipei(CivilDateTime local) noexcept;
// Wall time -> UTC with Python zoneinfo semantics: fold = 0 picks the offset in force BEFORE a transition for both
// the spring gap (02:00-02:59 -> EST) and the autumn overlap (01:00-01:59 -> EDT); fold = 1 the one after.
std::int64_t from_new_york(CivilDateTime local, bool fold = false) noexcept;
// US DST interval for `year` in UTC ms: [start, end).
struct DstWindow {
    std::int64_t start_utc_ms;
    std::int64_t end_utc_ms;
    CivilDate start_date;
    CivilDate end_date;
};
DstWindow us_dst_window(int year) noexcept;

// ISO 8601 / Python formatting.
std::string to_iso(CivilDate d);                     // 2026-12-07
std::optional<CivilDate> parse_iso_date(std::string_view s) noexcept;  // strict YYYY-MM-DD, validated
std::string format_hhmm(CivilTime t);                // 09:32
// Python datetime(..., tzinfo=timezone.utc).isoformat(): 2026-12-07T14:32:00+00:00 (".123000" when ms != 0).
std::string format_iso_utc(std::int64_t utc_ms);

// How a timestamp WITHOUT a UTC offset ("naive", incl. a bare date) is interpreted.  There is deliberately no
// default: every caller states its source's convention (red-team P1-3).
//   RejectNaive  naive input is invalid (wire data that must carry an offset, e.g. the broker sidecar)
//   Utc          naive = UTC: GridTrader's own ledger timestamps (Python treats a legacy naive value as UTC)
//   Taipei       naive = Asia/Taipei wall time (UTC+8): Shioaji SDK datetimes
enum class NaiveTz : std::uint8_t { RejectNaive, Utc, Taipei };

// Python datetime.fromisoformat(s) (3.11 subset): YYYY-MM-DD[(T| )HH:MM[:SS[.f{1,9}]][Z|±HH[:]MM|±HH]].
// Sub-millisecond digits are truncated.  A value without an offset follows `naive` (see NaiveTz).
std::optional<std::int64_t> parse_iso8601_utc_ms(std::string_view s, NaiveTz naive) noexcept;

}  // namespace gt::core
