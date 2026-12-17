// GridTrader route C - TWSE / TPEx calendar snapshot (see calendar_twse.hpp).
#include "market/calendar_twse.hpp"

#include "core/text.hpp"
#include "market/py_json.hpp"

#include <string>

namespace gt::market {
namespace {

using core::weekday;

DateSet make(int year, std::initializer_list<std::pair<int, int>> md) {
    DateSet s;
    for (const auto& [m, d] : md) s.insert(CivilDate{year, m, d});
    return s;
}

const std::map<int, DateSet>& static_holidays_table() {
    static const std::map<int, DateSet> table = {
        {2025, make(2025, {{1, 1}, {1, 23}, {1, 24}, {1, 27}, {1, 28}, {1, 29}, {1, 30}, {1, 31}, {2, 28}, {4, 3},
                           {4, 4}, {5, 1}, {5, 30}, {9, 29}, {10, 6}, {10, 10}, {10, 24}, {12, 25}})},
        {2026, make(2026, {{1, 1}, {2, 12}, {2, 13}, {2, 16}, {2, 17}, {2, 18}, {2, 19}, {2, 20}, {2, 27}, {4, 3},
                           {4, 6}, {5, 1}, {6, 19}, {9, 25}, {9, 28}, {10, 9}, {10, 26}, {12, 25}})},
        {2027, make(2027, {{1, 1}, {2, 2}, {2, 3}, {2, 4}, {2, 5}, {2, 8}, {2, 9}, {2, 10}, {3, 1}, {4, 5}, {4, 6}, {4, 30},
                           {6, 9}, {9, 15}, {9, 28}, {10, 11}, {10, 25}, {12, 24}, {12, 31}})},
    };
    return table;
}

const std::map<int, DateSet>& static_settlement_only_table() {
    static const std::map<int, DateSet> table = {
        {2025, make(2025, {{1, 23}, {1, 24}})},
        {2026, make(2026, {{2, 12}, {2, 13}})},
        {2027, make(2027, {{2, 2}, {2, 3}})},
    };
    return table;
}

const DateSet& empty_set() {
    static const DateSet s;
    return s;
}

const DateSet& lookup(const std::map<int, DateSet>& table, int year) {
    const auto it = table.find(year);
    return it == table.end() ? empty_set() : it->second;
}

bool all_digits(std::string_view s) { return core::text::all_ascii_digits(s); }

int to_int(std::string_view s) {
    int v = 0;
    for (const char c : s) v = v * 10 + (c - '0');
    return v;
}

std::optional<CivilDate> make_date(int y, int m, int d) {
    if (y < 1911) y += 1911;
    const CivilDate date{y, m, d};
    if (!core::is_valid(date)) return std::nullopt;
    return date;
}

std::optional<CivilDate> parse_json_date(const pyjson::Json& raw) {
    return parse_twse_date(pyjson::truthy(raw) ? pyjson::py_str(raw) : std::string());
}

}  // namespace

const DateSet& static_twse_holidays(int year) { return lookup(static_holidays_table(), year); }
const DateSet& static_twse_settlement_only(int year) { return lookup(static_settlement_only_table(), year); }

TwseCalendar::TwseCalendar() = default;

TwseCalendar TwseCalendar::with_dynamic_year(int year, const DateSet& holidays, const DateSet& settlement_only) const {
    TwseCalendar next = *this;
    DateSet hol;
    DateSet so;
    for (const CivilDate d : holidays) {
        if (d.year == year) hol.insert(d);
    }
    for (const CivilDate d : settlement_only) {
        if (d.year == year) so.insert(d);
    }
    DateSet merged = hol;
    merged.insert(so.begin(), so.end());
    next.dynamic_holidays_[year] = merged;
    next.dynamic_settlement_only_[year] = so;
    return next;
}

TwseCalendar TwseCalendar::without_dynamic_year(std::optional<int> year) const {
    TwseCalendar next = *this;
    if (!year) {
        next.dynamic_holidays_.clear();
        next.dynamic_settlement_only_.clear();
    } else {
        next.dynamic_holidays_.erase(*year);
        next.dynamic_settlement_only_.erase(*year);
    }
    return next;
}

TwseCalendar TwseCalendar::with_observed_closure(CivilDate d) const {
    TwseCalendar next = *this;
    next.observed_.insert(d);
    return next;
}

TwseCalendar TwseCalendar::without_observed_closure(CivilDate d) const {
    TwseCalendar next = *this;
    next.observed_.erase(d);
    return next;
}

const DateSet& TwseCalendar::base(int year) const {
    const auto it = dynamic_holidays_.find(year);
    return it != dynamic_holidays_.end() ? it->second : static_twse_holidays(year);
}

DateSet TwseCalendar::holidays(int year) const {
    DateSet out = base(year);
    for (const CivilDate d : observed_) {
        if (d.year == year) out.insert(d);
    }
    return out;
}

std::string_view TwseCalendar::source(int year) const {
    if (dynamic_holidays_.count(year) != 0) return "dynamic";
    return static_holidays_table().count(year) != 0 ? "static" : "unknown";
}

bool TwseCalendar::is_holiday(CivilDate d) const { return base(d.year).count(d) != 0 || observed_.count(d) != 0; }

bool TwseCalendar::is_trading_day(CivilDate d) const { return weekday(d) < 5 && !is_holiday(d); }

bool TwseCalendar::is_scheduled_trading_day(CivilDate d) const { return weekday(d) < 5 && base(d.year).count(d) == 0; }

CivilDate TwseCalendar::prev_trading_day(CivilDate d) const {
    CivilDate cur = core::add_days(d, -1);
    while (!is_trading_day(cur)) cur = core::add_days(cur, -1);
    return cur;
}

bool TwseCalendar::is_settlement_day(CivilDate d) const {
    if (weekday(d) >= 5) return false;
    if (observed_.count(d) != 0) return false;  // typhoon closure postpones settlement too
    const auto it = dynamic_settlement_only_.find(d.year);
    const DateSet& so = it != dynamic_settlement_only_.end() ? it->second : static_twse_settlement_only(d.year);
    if (so.count(d) != 0) return true;
    return !is_holiday(d);
}

CivilDate TwseCalendar::add_settlement_days(CivilDate d, std::int64_t n) const {
    CivilDate cur = d;
    for (std::int64_t rem = n < 0 ? 0 : n; rem > 0;) {
        cur = core::add_days(cur, 1);
        if (is_settlement_day(cur)) --rem;
    }
    return cur;
}

std::optional<CivilDate> parse_twse_date(std::string_view raw) {
    const std::string_view s = core::text::py_strip(raw);
    if (s.size() == 7 && all_digits(s)) return make_date(to_int(s.substr(0, 3)), to_int(s.substr(3, 2)), to_int(s.substr(5, 2)));
    if (s.size() == 8 && all_digits(s)) return make_date(to_int(s.substr(0, 4)), to_int(s.substr(4, 2)), to_int(s.substr(6, 2)));
    // ^(\d{2,4})[-/](\d{1,2})[-/](\d{1,2})$
    const auto sep1 = s.find_first_of("-/");
    if (sep1 == std::string_view::npos) return std::nullopt;
    const auto sep2 = s.find_first_of("-/", sep1 + 1);
    if (sep2 == std::string_view::npos) return std::nullopt;
    const std::string_view y = s.substr(0, sep1);
    const std::string_view m = s.substr(sep1 + 1, sep2 - sep1 - 1);
    const std::string_view d = s.substr(sep2 + 1);
    if (y.size() < 2 || y.size() > 4 || m.empty() || m.size() > 2 || d.empty() || d.size() > 2 || !all_digits(y) ||
        !all_digits(m) || !all_digits(d)) {
        return std::nullopt;
    }
    return make_date(to_int(y), to_int(m), to_int(d));
}

std::pair<DateSet, DateSet> parse_twse_holiday_schedule(const nlohmann::ordered_json& payload) {
    struct Row {
        std::string name;
        const pyjson::Json* date;
        std::string desc;
    };
    std::vector<Row> rows;
    if (payload.is_object()) {
        // P1-05: locate columns dynamically from TWSE `fields` header when present (fallback to 0, 1, 3).
        std::size_t idx_name = 0;
        std::size_t idx_date = 1;
        std::size_t idx_desc = 3;
        const auto& fields = pyjson::get(payload, "fields");
        if (fields.is_array()) {
            bool found_name = false, found_date = false, found_desc = false;
            for (std::size_t i = 0; i < fields.size(); ++i) {
                const std::string f = pyjson::py_str(fields[i]);
                if (!found_name && (core::text::contains(f, "名稱") || core::text::ascii_lower(f) == "name")) {
                    idx_name = i;
                    found_name = true;
                } else if (!found_date && (core::text::contains(f, "日期") || core::text::ascii_lower(f) == "date")) {
                    idx_date = i;
                    found_date = true;
                } else if (!found_desc && (core::text::contains(f, "說明") || core::text::ascii_lower(f) == "description")) {
                    idx_desc = i;
                    found_desc = true;
                }
            }
        }
        const auto& data = pyjson::get(payload, "data");
        if (data.is_array()) {
            for (const auto& r : data) {
                if (r.is_array() && idx_date < r.size()) {
                    rows.push_back(Row{idx_name < r.size() ? pyjson::py_str(r[idx_name]) : "", &r[idx_date],
                                       idx_desc < r.size() ? pyjson::py_str(r[idx_desc]) : ""});
                }
            }
        }
    } else if (payload.is_array()) {
        for (const auto& r : payload) {
            if (!r.is_object()) continue;
            auto first_truthy = [&r](std::initializer_list<std::string_view> keys) -> const pyjson::Json& {
                const pyjson::Json* last = nullptr;
                for (const auto k : keys) {
                    last = &pyjson::get(r, k);
                    if (pyjson::truthy(*last)) return *last;
                }
                return *last;
            };
            const auto& name = first_truthy({"Name", "名稱"});
            const auto& date = first_truthy({"Date", "日期"});
            const auto& desc = first_truthy({"Description", "說明"});
            rows.push_back(Row{pyjson::truthy(name) ? pyjson::py_str(name) : "", &date,
                               pyjson::truthy(desc) ? pyjson::py_str(desc) : ""});
        }
    }
    DateSet holidays;
    DateSet settle_only;
    for (const auto& row : rows) {
        const auto d = parse_json_date(*row.date);
        if (!d || weekday(*d) >= 5) continue;
        const std::string txt = row.name + " " + row.desc;
        using core::text::contains;
        if (contains(txt, "開始交易") || contains(txt, "最後交易")) continue;
        if (contains(txt, "結算交割") && (contains(txt, "無交易") || contains(txt, "僅辦理"))) {
            settle_only.insert(*d);
        } else {
            holidays.insert(*d);
        }
    }
    return {holidays, settle_only};
}

}  // namespace gt::market
