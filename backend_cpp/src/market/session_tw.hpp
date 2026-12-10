// GridTrader route C - Taiwan (TWSE / TPEx) session clock (market_hours.py get_tw_market_session parity).
//
//   08:30-09:00 pre-open call auction (real ROD limit orders are sent: can_execute, is_preopen_auction)
//   09:00-13:30 regular session (13:25-13:30 closing call auction: LMT/ROD only)
//   after 13:30 after_hours; weekends; TWSE holidays (observed typhoon closures labelled separately)
#pragma once

#include "core/civil_time.hpp"
#include "market/calendar_twse.hpp"
#include "market/session_info.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace gt::market {

MarketSessionInfo tw_market_session(std::int64_t utc_ms, const TwseCalendar& calendar);
MarketSessionInfo market_session(core::Market market, std::int64_t utc_ms, const TwseCalendar& calendar,
                                 int open_buffer_minutes = 2);
// "" while prices may move, else "<market>:<next_rth_exec_iso>" (one key per price-frozen window).
std::string quote_quiet_period_key(core::Market market, std::int64_t utc_ms, const TwseCalendar& calendar);

std::string effective_market_tw_date(std::int64_t utc_ms, const TwseCalendar& calendar);
std::string effective_market_tw_date_from_iso(std::string_view iso, const TwseCalendar& calendar);

enum class TwOpenState : std::uint8_t { Open, Closed, Pending };
std::string_view to_string(TwOpenState s) noexcept;
// Open facts beat the calendar (decide_tw_market_open_state).
TwOpenState decide_tw_market_open_state(core::CivilTime now_tw, bool contract_fresh_today, bool real_tick_after_open,
                                        std::optional<bool> snapshot_today_activity) noexcept;

bool is_sinopac_maintenance_window(std::int64_t utc_ms) noexcept;  // 06:00-08:00 Taipei
bool is_tw_closing_auction(std::int64_t utc_ms, const TwseCalendar& calendar);
std::int64_t tw_market_close_utc_ms(const core::CivilDate& session_date) noexcept;  // 13:30 Taipei

}  // namespace gt::market
