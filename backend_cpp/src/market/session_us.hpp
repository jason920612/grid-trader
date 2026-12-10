// GridTrader route C - US 23/5 session clock vs SinoPac RTH execution (market_hours.py get_us_market_session
// parity, including Python's quirk that seconds_until_rth_exec is a WALL-CLOCK difference in America/New_York:
// both datetimes share one tzinfo, so a DST change in between is not subtracted).
#pragma once

#include "core/civil_time.hpp"
#include "market/session_info.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace gt::market {

MarketSessionInfo us_market_session(std::int64_t utc_ms, int open_buffer_minutes = 2);
// Latest NYSE trading day whose 09:30 ET open has arrived ("YYYY-MM-DD").
std::string effective_market_et_date(std::int64_t utc_ms);
// ISO timestamp (or a bare YYYY-MM-DD, returned verbatim) -> effective NYSE session date; "" when unparsable.
std::string effective_market_et_date_from_iso(std::string_view iso);
// Split-applicable NYSE date of a quote print (04:00 ET cutoff).
std::string quote_trade_et_date_from_iso(std::string_view iso);
// Regular close of `session_date` in UTC ms: 16:00 ET (13:00 on early-close days).
std::int64_t us_market_close_utc_ms(const core::CivilDate& session_date);

}  // namespace gt::market
