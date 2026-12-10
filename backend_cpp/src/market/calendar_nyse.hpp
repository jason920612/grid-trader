// GridTrader route C - NYSE trading calendar and the US bank / DTCC settlement calendar (market_hours.py parity).
//
// NYSE Rule 7.2 full-day holidays: New Year's Day (Sunday -> Monday Jan 2; a SATURDAY Jan 1 closes nothing),
// MLK Day, Presidents' Day, Good Friday, Memorial Day, Juneteenth, Independence Day, Labor Day, Thanksgiving,
// Christmas (Saturday -> Friday, Sunday -> Monday).  13:00 ET early closes: day after Thanksgiving, Dec 24 and
// Jul 3 when they are trading weekdays.  Settlement additionally skips Columbus Day and Veterans Day.
#pragma once

#include "core/civil_time.hpp"

#include <vector>

namespace gt::market {

using core::CivilDate;

CivilDate good_friday(int year) noexcept;
std::vector<CivilDate> nyse_holidays(int year);  // sorted
bool is_nyse_holiday(CivilDate d);
bool is_nyse_early_close(CivilDate d);
bool is_nyse_trading_day(CivilDate d);
CivilDate prev_nyse_trading_day(CivilDate d);
std::vector<CivilDate> us_settlement_holidays(int year);  // sorted
bool is_us_settlement_day(CivilDate d);
CivilDate us_add_settlement_days(CivilDate d, std::int64_t n);

}  // namespace gt::market
