// GridTrader route C - Taiwan session clock (see session_tw.hpp).
#include "market/session_tw.hpp"

#include "core/text.hpp"
#include "market/session_us.hpp"

namespace gt::market {
namespace {

using core::CivilDate;
using core::CivilDateTime;
using core::CivilTime;
using core::SessionCode;

constexpr CivilTime hm(int h, int m) noexcept { return CivilTime{h, m, 0, 0}; }

std::string tw_relative(std::int64_t next_utc_ms, const CivilDate& today_tw) {
    const auto next_tw = core::to_taipei(next_utc_ms).local;
    const std::string hhmm = core::format_hhmm(next_tw.time);
    if (next_tw.date == today_tw) return "今日 " + hhmm;
    if (next_tw.date == core::add_days(today_tw, 1)) return "明日 " + hhmm;
    std::string md = core::to_iso(next_tw.date).substr(5);
    md[2] = '/';
    return md + " " + hhmm;
}

}  // namespace

MarketSessionInfo tw_market_session(std::int64_t utc_ms, const TwseCalendar& cal) {
    const auto tw = core::to_taipei(utc_ms).local;
    const auto et = core::to_new_york(utc_ms).local;
    const CivilDate today = tw.date;
    const CivilTime t = tw.time;
    MarketSessionInfo s;
    s.market = core::Market::TW;
    s.rth_hours_tw = "09:00–13:30 (台北時間)";
    if (core::weekday(today) >= 5) {
        s.session = SessionCode::Weekend;
        s.label_zh = "台股週末休市";
    } else if (cal.is_holiday(today)) {
        s.session = SessionCode::Holiday;
        s.label_zh = cal.is_observed_closure(today) ? "台股臨時休市（颱風假等，待機補償）" : "台股國定假日休市（待機補償）";
    } else if (t < hm(9, 0)) {
        s.session = SessionCode::PreMarket;
        s.is_preopen_digest_window = t >= hm(8, 45);
        if (t >= hm(8, 30)) {
            s.is_preopen_auction = true;
            s.can_execute_rth_now = true;
            s.label_zh = "台股盤前集合競價（08:30–09:00，ROD 限價單直接掛出參與開盤）";
        } else {
            s.label_zh = "台股盤前待機（08:30 起掛出 ROD 限價單）";
        }
    } else if (t < hm(13, 30)) {
        s.is_rth = true;
        s.session = SessionCode::Rth;
        s.can_execute_rth_now = true;
        s.label_zh = "台股盤中交易（09:00–13:30，可即時送單）";
        if (t >= hm(13, 25)) {
            s.is_closing_auction = true;
            s.label_zh = "台股收盤集合競價（13:25–13:30，僅限價 ROD）";
        }
    } else {
        s.session = SessionCode::AfterHours;
        s.label_zh = "台股已收盤（待機至次一交易日 08:30 掛出 ROD）";
    }
    CivilDate exec_day = today;
    if (!(cal.is_trading_day(today) && t < hm(8, 30))) {
        exec_day = core::add_days(today, 1);
        while (!cal.is_trading_day(exec_day)) exec_day = core::add_days(exec_day, 1);
    }
    s.next_rth_exec_utc_ms = core::from_taipei(CivilDateTime{exec_day, hm(8, 30)});
    s.next_rth_exec_iso = core::format_iso_utc(s.next_rth_exec_utc_ms);
    const std::int64_t diff = s.next_rth_exec_utc_ms - utc_ms;
    s.seconds_until_rth_exec = s.can_execute_rth_now ? 0 : (diff > 0 ? diff / 1000 : 0);
    s.next_rth_exec_tw = tw_relative(s.next_rth_exec_utc_ms, today);
    s.et_time_str = core::format_hhmm(et.time) + " ET";
    s.tw_time_str = core::format_hhmm(t) + " TW";
    s.et_date_str = core::to_iso(today);
    s.effective_et_date_str = core::to_iso(cal.is_trading_day(today) && t >= hm(9, 0) ? today : cal.prev_trading_day(today));
    return s;
}

MarketSessionInfo market_session(core::Market market, std::int64_t utc_ms, const TwseCalendar& cal,
                                 int open_buffer_minutes) {
    switch (market) {
        case core::Market::TW:
            return tw_market_session(utc_ms, cal);
        case core::Market::US:
            return us_market_session(utc_ms, open_buffer_minutes);
    }
    return us_market_session(utc_ms, open_buffer_minutes);
}

std::string quote_quiet_period_key(core::Market market, std::int64_t utc_ms, const TwseCalendar& cal) {
    const MarketSessionInfo s = market_session(market, utc_ms, cal);
    const bool closed_day = s.session == SessionCode::Weekend || s.session == SessionCode::Holiday;
    bool quiet = closed_day;
    if (market == core::Market::TW) {
        const CivilTime t = core::to_taipei(utc_ms).local.time;
        quiet = closed_day || (s.session == SessionCode::AfterHours && t >= hm(14, 35)) ||
                (s.session == SessionCode::PreMarket && t < hm(8, 30));
    }
    return quiet ? std::string(core::to_string(market)) + ":" + s.next_rth_exec_iso : std::string();
}

std::string effective_market_tw_date(std::int64_t utc_ms, const TwseCalendar& cal) {
    const auto tw = core::to_taipei(utc_ms).local;
    if (cal.is_trading_day(tw.date) && tw.time >= hm(9, 0)) return core::to_iso(tw.date);
    return core::to_iso(cal.prev_trading_day(tw.date));
}

// Ledger timestamp (utc_now_iso): a legacy naive value is UTC, as in market_hours.py -> NaiveTz::Utc.
std::string effective_market_tw_date_from_iso(std::string_view iso, const TwseCalendar& cal) {
    const std::string_view s = core::text::py_strip(iso);
    if (s.empty()) return "";
    if (s.size() == 10 && s[4] == '-' && s[7] == '-') return std::string(s);
    const auto ms = core::parse_iso8601_utc_ms(s, core::NaiveTz::Utc);
    return ms ? effective_market_tw_date(*ms, cal) : "";
}

std::string_view to_string(TwOpenState s) noexcept {
    switch (s) {
        case TwOpenState::Open: return "open";
        case TwOpenState::Closed: return "closed";
        case TwOpenState::Pending: return "pending";
    }
    return "";
}

TwOpenState decide_tw_market_open_state(CivilTime t, bool contract_fresh_today, bool real_tick_after_open,
                                        std::optional<bool> snapshot_today_activity) noexcept {
    if (real_tick_after_open || snapshot_today_activity == true) return TwOpenState::Open;
    if (t < hm(9, 5) || snapshot_today_activity != false) return TwOpenState::Pending;
    if (!contract_fresh_today) return TwOpenState::Closed;
    if (t >= hm(9, 15)) return TwOpenState::Closed;
    return TwOpenState::Pending;
}

bool is_sinopac_maintenance_window(std::int64_t utc_ms) noexcept {
    const CivilTime t = core::to_taipei(utc_ms).local.time;
    return t >= hm(6, 0) && t < hm(8, 0);
}

bool is_tw_closing_auction(std::int64_t utc_ms, const TwseCalendar& cal) {
    const auto tw = core::to_taipei(utc_ms).local;
    return cal.is_trading_day(tw.date) && tw.time >= hm(13, 25) && tw.time < hm(13, 30);
}

std::int64_t tw_market_close_utc_ms(const CivilDate& session_date) noexcept {
    return core::from_taipei(CivilDateTime{session_date, hm(13, 30)});
}

}  // namespace gt::market
