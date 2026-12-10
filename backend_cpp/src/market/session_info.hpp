// GridTrader route C - market session snapshot shared by the US and TW session clocks (MarketSessionInfo parity).
#pragma once

#include "core/enums.hpp"

#include <cstdint>
#include <string>

namespace gt::market {

struct MarketSessionInfo {
    core::SessionCode session{core::SessionCode::Weekend};
    std::string label_zh;
    bool is_rth{false};
    bool is_open_buffer{false};
    bool can_execute_rth_now{false};
    bool is_preopen_digest_window{false};
    bool is_dst{false};
    std::string rth_hours_tw;
    std::string et_time_str;       // "HH:MM ET"
    std::string tw_time_str;       // "HH:MM TW"
    std::string next_rth_exec_tw;  // "今日 HH:MM" | "明日 HH:MM" | "MM/DD HH:MM" (Taipei)
    std::string next_rth_exec_iso; // UTC isoformat "...+00:00"
    std::int64_t next_rth_exec_utc_ms{0};
    std::int64_t seconds_until_rth_exec{0};
    int open_buffer_minutes{0};
    std::string et_date_str;            // market-local calendar date (ET for US, Taipei for TW)
    std::string effective_et_date_str;  // latest session whose open has arrived
    core::Market market{core::Market::US};
    bool is_closing_auction{false};     // TW 13:25-13:30
    bool is_preopen_auction{false};     // TW 08:30-09:00
};

// Market-local trading date an order reserved now is meant for (target_trading_date_for_session).
std::string target_trading_date_for_session(const MarketSessionInfo& session, core::Market market);

}  // namespace gt::market
