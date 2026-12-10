// GridTrader route C - equity settlement dates (market_hours.py parity).
//
//   US T+1 in America/New_York: trade date = NYSE trading day (rolled forward), settlement on US bank / DTCC
//          settlement days (NYSE holidays + Columbus Day + Veterans Day skipped).
//   TW T+2 in Asia/Taipei: settlement days include the post-seal settlement-only days; observed (typhoon) closures
//          postpone settlement.
// Unsettled: BUY conservatively while today <= settlement date (+ optional margins); SELL strictly before it.
#pragma once

#include "core/civil_time.hpp"
#include "core/enums.hpp"
#include "market/calendar_twse.hpp"

#include <optional>
#include <string_view>

namespace gt::market {

std::optional<core::CivilDate> us_equity_fill_settlement_date(std::string_view fill_created_at_iso,
                                                              std::int64_t extra_business_days = 0,
                                                              std::int64_t extra_calendar_days = 0);
std::optional<core::CivilDate> us_equity_fill_settlement_date_for_order(std::string_view session_date_iso,
                                                                        std::string_view fill_created_at_iso,
                                                                        std::int64_t extra_business_days = 0,
                                                                        std::int64_t extra_calendar_days = 0);
bool is_us_equity_fill_unsettled(std::string_view fill_created_at_iso, core::Action action, std::int64_t now_utc_ms,
                                 std::int64_t buy_extra_business_days = 0, std::int64_t buy_extra_calendar_days = 0);
bool is_us_equity_fill_unsettled_for_order(std::string_view session_date_iso, std::string_view fill_created_at_iso,
                                           core::Action action, std::int64_t now_utc_ms,
                                           std::int64_t buy_extra_business_days = 0,
                                           std::int64_t buy_extra_calendar_days = 0);

std::optional<core::CivilDate> tw_equity_fill_settlement_date(std::string_view fill_created_at_iso,
                                                              const TwseCalendar& calendar,
                                                              std::int64_t extra_business_days = 0,
                                                              std::int64_t extra_calendar_days = 0);
std::optional<core::CivilDate> tw_equity_fill_settlement_date_for_order(std::string_view session_date_iso,
                                                                        std::string_view fill_created_at_iso,
                                                                        const TwseCalendar& calendar,
                                                                        std::int64_t extra_business_days = 0,
                                                                        std::int64_t extra_calendar_days = 0);
bool is_tw_equity_fill_unsettled(std::string_view fill_created_at_iso, core::Action action, std::int64_t now_utc_ms,
                                 const TwseCalendar& calendar, std::int64_t buy_extra_business_days = 0,
                                 std::int64_t buy_extra_calendar_days = 0);
bool is_tw_equity_fill_unsettled_for_order(std::string_view session_date_iso, std::string_view fill_created_at_iso,
                                           core::Action action, std::int64_t now_utc_ms, const TwseCalendar& calendar,
                                           std::int64_t buy_extra_business_days = 0,
                                           std::int64_t buy_extra_calendar_days = 0);

}  // namespace gt::market
