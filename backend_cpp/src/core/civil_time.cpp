// GridTrader route C - civil time and market time zones (see civil_time.hpp).
#include "core/civil_time.hpp"

namespace gt::core {
namespace {

std::int64_t floor_div(std::int64_t a, std::int64_t b) noexcept {
    const std::int64_t q = a / b;
    return (a % b != 0 && ((a < 0) != (b < 0))) ? q - 1 : q;
}

void put2(std::string& out, int v) {
    out.push_back(static_cast<char>('0' + v / 10 % 10));
    out.push_back(static_cast<char>('0' + v % 10));
}

bool digits(std::string_view s, std::size_t pos, std::size_t n, int& out) noexcept {
    if (pos + n > s.size()) return false;
    int v = 0;
    for (std::size_t i = pos; i < pos + n; ++i) {
        if (s[i] < '0' || s[i] > '9') return false;
        v = v * 10 + (s[i] - '0');
    }
    out = v;
    return true;
}

}  // namespace

CivilDate nth_weekday(int year, int month, int weekday_mon0, int n) noexcept {
    const CivilDate first{year, month, 1};
    const int offset = ((weekday_mon0 - weekday(first)) % 7 + 7) % 7;
    return add_days(first, offset + (n - 1) * 7);
}

CivilDate last_weekday(int year, int month, int weekday_mon0) noexcept {
    const CivilDate last{year, month, days_in_month(year, month)};
    const int offset = ((weekday(last) - weekday_mon0) % 7 + 7) % 7;
    return add_days(last, -offset);
}

std::int64_t to_utc_ms(CivilDateTime local, std::int64_t offset_minutes) noexcept {
    const std::int64_t days = days_from_civil(local.date);
    const std::int64_t ms = local.time.hour * kMsPerHour + local.time.minute * kMsPerMinute +
                            local.time.second * kMsPerSecond + local.time.millis;
    return days * kMsPerDay + ms - offset_minutes * kMsPerMinute;
}

CivilDateTime civil_from_utc_ms(std::int64_t utc_ms, std::int64_t offset_minutes) noexcept {
    const std::int64_t local = utc_ms + offset_minutes * kMsPerMinute;
    const std::int64_t days = floor_div(local, kMsPerDay);
    std::int64_t rem = local - days * kMsPerDay;
    CivilTime t;
    t.hour = static_cast<int>(rem / kMsPerHour);
    rem %= kMsPerHour;
    t.minute = static_cast<int>(rem / kMsPerMinute);
    rem %= kMsPerMinute;
    t.second = static_cast<int>(rem / kMsPerSecond);
    t.millis = static_cast<int>(rem % kMsPerSecond);
    return CivilDateTime{civil_from_days(days), t};
}

DstWindow us_dst_window(int year) noexcept {
    CivilDate start;
    CivilDate end;
    if (year >= 2007) {
        start = nth_weekday(year, 3, 6, 2);
        end = nth_weekday(year, 11, 6, 1);
    } else if (year >= 1987) {
        start = nth_weekday(year, 4, 6, 1);
        end = last_weekday(year, 10, 6);
    } else {
        start = last_weekday(year, 4, 6);
        end = last_weekday(year, 10, 6);
    }
    // 02:00 local standard time (UTC-5) / 02:00 local daylight time (UTC-4)
    return DstWindow{to_utc_ms(CivilDateTime{start, CivilTime{2, 0, 0, 0}}, -5 * 60),
                     to_utc_ms(CivilDateTime{end, CivilTime{2, 0, 0, 0}}, -4 * 60), start, end};
}

ZonedDateTime to_taipei(std::int64_t utc_ms) noexcept {
    return ZonedDateTime{civil_from_utc_ms(utc_ms, kTaipeiOffsetMinutes), kTaipeiOffsetMinutes, false};
}

ZonedDateTime to_new_york(std::int64_t utc_ms) noexcept {
    const int year = civil_from_utc_ms(utc_ms, -5 * 60).date.year;
    const DstWindow w = us_dst_window(year);
    const bool dst = utc_ms >= w.start_utc_ms && utc_ms < w.end_utc_ms;
    const int offset = dst ? -4 * 60 : -5 * 60;
    return ZonedDateTime{civil_from_utc_ms(utc_ms, offset), offset, dst};
}

std::int64_t from_taipei(CivilDateTime local) noexcept { return to_utc_ms(local, kTaipeiOffsetMinutes); }

std::int64_t from_new_york(CivilDateTime local, bool fold) noexcept {
    const DstWindow w = us_dst_window(local.date.year);
    const CivilDateTime spring_gap_start{w.start_date, CivilTime{2, 0, 0, 0}};
    const CivilDateTime spring_gap_end{w.start_date, CivilTime{3, 0, 0, 0}};
    const CivilDateTime fall_overlap_start{w.end_date, CivilTime{1, 0, 0, 0}};
    const CivilDateTime fall_overlap_end{w.end_date, CivilTime{2, 0, 0, 0}};
    const bool after_start = local >= spring_gap_end || (fold && local >= spring_gap_start);
    const bool before_end = local < fall_overlap_start || (!fold && local < fall_overlap_end);
    return to_utc_ms(local, after_start && before_end ? -4 * 60 : -5 * 60);
}

std::string to_iso(CivilDate d) {
    std::string out;
    out.reserve(10);
    const int y = d.year;
    out.push_back(static_cast<char>('0' + y / 1000 % 10));
    out.push_back(static_cast<char>('0' + y / 100 % 10));
    put2(out, y % 100);
    out.push_back('-');
    put2(out, d.month);
    out.push_back('-');
    put2(out, d.day);
    return out;
}

std::optional<CivilDate> parse_iso_date(std::string_view s) noexcept {
    CivilDate d;
    if (s.size() != 10 || s[4] != '-' || s[7] != '-' || !digits(s, 0, 4, d.year) || !digits(s, 5, 2, d.month) ||
        !digits(s, 8, 2, d.day) || !is_valid(d)) {
        return std::nullopt;
    }
    return d;
}

std::string format_hhmm(CivilTime t) {
    std::string out;
    put2(out, t.hour);
    out.push_back(':');
    put2(out, t.minute);
    return out;
}

std::string format_iso_utc(std::int64_t utc_ms) {
    const CivilDateTime c = civil_from_utc_ms(utc_ms, 0);
    std::string out = to_iso(c.date);
    out.push_back('T');
    out += format_hhmm(c.time);
    out.push_back(':');
    put2(out, c.time.second);
    if (c.time.millis != 0) {
        out.push_back('.');
        out.push_back(static_cast<char>('0' + c.time.millis / 100));
        put2(out, c.time.millis % 100);
        out += "000";
    }
    out += "+00:00";
    return out;
}

std::optional<std::int64_t> parse_iso8601_utc_ms(std::string_view s, NaiveTz naive) noexcept {
    if (s.size() < 10) return std::nullopt;
    const auto date = parse_iso_date(s.substr(0, 10));
    if (!date) return std::nullopt;
    CivilTime t;
    std::int64_t offset_min = 0;
    bool has_offset = false;
    std::size_t i = 10;
    if (i < s.size()) {
        if (s[i] != 'T' && s[i] != ' ') return std::nullopt;
        ++i;
        if (!digits(s, i, 2, t.hour) || i + 2 >= s.size() || s[i + 2] != ':' || !digits(s, i + 3, 2, t.minute)) {
            return std::nullopt;
        }
        i += 5;
        if (i < s.size() && s[i] == ':') {
            if (!digits(s, i + 1, 2, t.second)) return std::nullopt;
            i += 3;
            if (i < s.size() && (s[i] == '.' || s[i] == ',')) {
                std::size_t k = i + 1;
                int ms = 0;
                int n = 0;
                while (k < s.size() && s[k] >= '0' && s[k] <= '9') {
                    if (n < 3) ms = ms * 10 + (s[k] - '0');
                    ++n;
                    ++k;
                }
                if (n == 0 || n > 9) return std::nullopt;
                for (int pad = n; pad < 3; ++pad) ms *= 10;
                t.millis = ms;
                i = k;
            }
        }
        if (t.hour > 23 || t.minute > 59 || t.second > 59) return std::nullopt;
        if (i < s.size()) {
            if (s[i] == 'Z' && i + 1 == s.size()) {
                i += 1;
                has_offset = true;
            } else if (s[i] == '+' || s[i] == '-') {
                const int sign = s[i] == '-' ? -1 : 1;
                int hh = 0;
                int mm = 0;
                const std::string_view rest = s.substr(i + 1);
                if (rest.size() == 2 && digits(rest, 0, 2, hh)) {
                } else if (rest.size() == 4 && digits(rest, 0, 2, hh) && digits(rest, 2, 2, mm)) {
                } else if (rest.size() == 5 && rest[2] == ':' && digits(rest, 0, 2, hh) && digits(rest, 3, 2, mm)) {
                } else {
                    return std::nullopt;
                }
                if (hh > 23 || mm > 59) return std::nullopt;
                offset_min = sign * (hh * 60 + mm);
                has_offset = true;
                i = s.size();
            } else {
                return std::nullopt;
            }
        }
        if (i != s.size()) return std::nullopt;
    }
    if (!has_offset) {
        switch (naive) {
            case NaiveTz::RejectNaive:
                return std::nullopt;
            case NaiveTz::Utc:
                offset_min = 0;
                break;
            case NaiveTz::Taipei:
                offset_min = kTaipeiOffsetMinutes;
                break;
        }
    }
    return to_utc_ms(CivilDateTime{*date, t}, offset_min);
}

}  // namespace gt::core
