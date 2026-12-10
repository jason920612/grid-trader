// GridTrader route C - TWSE / TPEx calendar (market_hours.py parity) as an IMMUTABLE snapshot.
//
// Market facts beat the static calendar:
//   static tables    official 2025-2027 non-trading weekdays (incl. the post-seal settlement-only days);
//   dynamic years    the official TWSE holidaySchedule (parse_twse_holiday_schedule) replaces a year's table;
//   observed         unscheduled closures seen live (typhoon days): no trading AND no settlement.
// A TwseCalendar never changes after construction; the with_* functions return a new snapshot.
// TwseCalendarRegistry publishes the current snapshot to many readers (copy-on-write under a tiny mutex).
#pragma once

#include "core/civil_time.hpp"

#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string_view>
#include <utility>

#include <nlohmann/json.hpp>

namespace gt::market {

using core::CivilDate;
using DateSet = std::set<CivilDate>;

class TwseCalendar {
public:
    TwseCalendar();  // the built-in static tables, no dynamic years, no observed closures

    [[nodiscard]] TwseCalendar with_dynamic_year(int year, const DateSet& holidays, const DateSet& settlement_only) const;
    [[nodiscard]] TwseCalendar without_dynamic_year(std::optional<int> year) const;  // nullopt = all years
    [[nodiscard]] TwseCalendar with_observed_closure(CivilDate d) const;
    [[nodiscard]] TwseCalendar without_observed_closure(CivilDate d) const;

    [[nodiscard]] DateSet holidays(int year) const;                  // get_twse_holidays
    [[nodiscard]] std::string_view source(int year) const;           // "dynamic" | "static" | "unknown"
    [[nodiscard]] const DateSet& observed_closures() const noexcept { return observed_; }
    [[nodiscard]] bool is_observed_closure(CivilDate d) const { return observed_.count(d) != 0; }
    [[nodiscard]] bool is_holiday(CivilDate d) const;
    [[nodiscard]] bool is_trading_day(CivilDate d) const;
    [[nodiscard]] bool is_scheduled_trading_day(CivilDate d) const;  // ignores observed closures
    [[nodiscard]] CivilDate prev_trading_day(CivilDate d) const;
    [[nodiscard]] bool is_settlement_day(CivilDate d) const;
    [[nodiscard]] CivilDate add_settlement_days(CivilDate d, std::int64_t n) const;

private:
    [[nodiscard]] const DateSet& base(int year) const;
    std::map<int, DateSet> dynamic_holidays_;
    std::map<int, DateSet> dynamic_settlement_only_;
    DateSet observed_;
};

class TwseCalendarRegistry {
public:
    TwseCalendarRegistry() : current_(std::make_shared<const TwseCalendar>()) {}
    [[nodiscard]] std::shared_ptr<const TwseCalendar> snapshot() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return current_;
    }
    template <class Fn>  // Fn: const TwseCalendar& -> TwseCalendar
    void update(Fn&& fn) {
        const std::lock_guard<std::mutex> lock(mutex_);
        current_ = std::make_shared<const TwseCalendar>(std::forward<Fn>(fn)(*current_));
    }

private:
    mutable std::mutex mutex_;
    std::shared_ptr<const TwseCalendar> current_;
};

const DateSet& static_twse_holidays(int year);
const DateSet& static_twse_settlement_only(int year);

// _parse_twse_date: ROC "1150101", "20260101", "2026-01-01" / "115/01/01" -> date (None when invalid).
std::optional<CivilDate> parse_twse_date(std::string_view raw);
// parse_twse_holiday_schedule: rwd {"data": [[name, date, wd, desc], ...]} or OpenAPI [{"Name","Date",...}]
// -> (non_trading_weekdays, settlement_only_days).
std::pair<DateSet, DateSet> parse_twse_holiday_schedule(const nlohmann::ordered_json& payload);

}  // namespace gt::market
