// GridTrader route C - US session clock (see session_us.hpp).
#include "market/session_us.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "market/calendar_nyse.hpp"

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
    std::string md = core::to_iso(next_tw.date).substr(5);  // MM-DD
    md[2] = '/';
    return md + " " + hhmm;
}

}  // namespace

std::string target_trading_date_for_session(const MarketSessionInfo& session, core::Market market) {
    if (!(session.is_rth || session.can_execute_rth_now) && !session.next_rth_exec_iso.empty()) {
        const auto zoned = market == core::Market::TW ? core::to_taipei(session.next_rth_exec_utc_ms)
                                                      : core::to_new_york(session.next_rth_exec_utc_ms);
        return core::to_iso(zoned.local.date);
    }
    return session.et_date_str;
}

MarketSessionInfo us_market_session(std::int64_t utc_ms, int open_buffer_minutes) {
    const int buf = open_buffer_minutes < 0 ? 0 : (open_buffer_minutes > 30 ? 30 : open_buffer_minutes);
    const auto et = core::to_new_york(utc_ms);
    const auto tw = core::to_taipei(utc_ms);
    const CivilDate today = et.local.date;
    const CivilTime t = et.local.time;
    const bool early_close = is_nyse_early_close(today);
    const CivilTime rth_open = hm(9, 30);
    const CivilTime rth_close = early_close ? hm(13, 0) : hm(16, 0);

    MarketSessionInfo s;
    s.market = core::Market::US;
    s.is_dst = et.is_dst;
    s.open_buffer_minutes = buf;
    s.rth_hours_tw = early_close ? (et.is_dst ? "21:30–01:00 (夏令半日)" : "22:30–02:00 (冬令半日)")
                                 : (et.is_dst ? "21:30–04:00 (夏令)" : "22:30–05:00 (冬令)");
    const int wd = core::weekday(today);
    const int exec_start_min = 9 * 60 + 30 + buf;  // 09:30 ET + open buffer
    const auto t_ms = static_cast<std::int64_t>(t.minute_of_day()) * 60'000 + t.second * 1'000 + t.millis;
    auto at = [](int minute_of_day) { return static_cast<std::int64_t>(minute_of_day) * 60'000; };

    if (wd == 5 || (wd == 4 && t >= hm(20, 0)) || (wd == 6 && t < hm(21, 0))) {
        s.session = SessionCode::Weekend;
        s.label_zh = "週末休市";
    } else if (is_nyse_holiday(today)) {
        s.session = SessionCode::Holiday;
        s.label_zh = "美股國定假日休市（待機補償）";
    } else if (wd == 6 && t >= hm(21, 0)) {
        s.session = SessionCode::Overnight23h;
        s.label_zh = "美股 23H 夜盤時段（正規盤外待機補償）";
    } else if (t >= hm(20, 0) && t < hm(21, 0)) {
        s.session = SessionCode::SettlementPause;
        s.label_zh = "美股每日結算空檔";
    } else if (t >= hm(21, 0) || t < hm(4, 0)) {
        s.session = SessionCode::Overnight23h;
        s.label_zh = "美股 23H 夜盤時段（正規盤外待機補償）";
    } else if (t < rth_open) {
        s.session = SessionCode::PreMarket;
        s.label_zh = "美股盤前（正規盤外待機補償）";
        s.is_preopen_digest_window = t >= hm(9, 15);
    } else if (t < rth_close) {
        s.is_rth = true;
        if (buf > 0 && t_ms < at(exec_start_min)) {
            s.session = SessionCode::RthOpenBuffer;
            s.is_open_buffer = true;
            s.label_zh = "正規開盤防插針緩衝 (" + std::to_string(buf) + "分)";
        } else {
            s.session = SessionCode::Rth;
            s.can_execute_rth_now = true;
            s.label_zh = early_close ? "美股半日正規盤中（13:00 ET 收盤）" : "美股正規盤中（可即時送單）";
        }
    } else {
        s.session = SessionCode::AfterHours;
        s.label_zh = "美股盤後（正規盤外待機補償）";
    }

    // _next_rth_exec_dt: 09:30 ET + buffer on the next NYSE trading day (today if still ahead)
    const CivilTime exec_time{exec_start_min / 60, exec_start_min % 60, 0, 0};
    CivilDate exec_day = today;
    if (!(is_nyse_trading_day(today) && t_ms < at(exec_start_min))) {
        exec_day = core::add_days(today, 1);
        while (!is_nyse_trading_day(exec_day)) exec_day = core::add_days(exec_day, 1);
    }
    const CivilDateTime exec_local{exec_day, exec_time};
    s.next_rth_exec_utc_ms = core::from_new_york(exec_local);
    s.next_rth_exec_iso = core::format_iso_utc(s.next_rth_exec_utc_ms);
    // Python subtracts two datetimes sharing one tzinfo -> naive wall-clock difference
    const std::int64_t wall_diff_ms = core::to_utc_ms(exec_local, 0) - core::to_utc_ms(et.local, 0);
    s.seconds_until_rth_exec = s.can_execute_rth_now ? 0 : (wall_diff_ms > 0 ? wall_diff_ms / 1000 : 0);
    s.next_rth_exec_tw = tw_relative(s.next_rth_exec_utc_ms, tw.local.date);
    s.et_time_str = core::format_hhmm(t) + " ET";
    s.tw_time_str = core::format_hhmm(tw.local.time) + " TW";
    s.et_date_str = core::to_iso(today);
    s.effective_et_date_str =
        core::to_iso(is_nyse_trading_day(today) && t >= rth_open ? today : prev_nyse_trading_day(today));
    return s;
}

std::string effective_market_et_date(std::int64_t utc_ms) {
    const auto et = core::to_new_york(utc_ms).local;
    if (is_nyse_trading_day(et.date) && et.time >= hm(9, 30)) return core::to_iso(et.date);
    return core::to_iso(prev_nyse_trading_day(et.date));
}

namespace {
bool bare_date(std::string_view s) noexcept { return s.size() == 10 && s[4] == '-' && s[7] == '-'; }
}  // namespace

// The *_from_iso helpers read GridTrader ledger timestamps (written by utc_now_iso(), always "+00:00"); a legacy
// value without an offset is UTC exactly as in market_hours.py (`dt.replace(tzinfo=timezone.utc)`): NaiveTz::Utc.

std::string effective_market_et_date_from_iso(std::string_view iso) {
    const std::string_view s = core::text::py_strip(iso);
    if (s.empty()) return "";
    if (bare_date(s)) return std::string(s);
    const auto ms = core::parse_iso8601_utc_ms(s, core::NaiveTz::Utc);
    return ms ? effective_market_et_date(*ms) : "";
}

std::string quote_trade_et_date_from_iso(std::string_view iso) {
    const std::string_view s = core::text::py_strip(iso);
    if (s.empty()) return "";
    if (bare_date(s)) return std::string(s);
    const auto ms = core::parse_iso8601_utc_ms(s, core::NaiveTz::Utc);
    if (!ms) return "";
    const auto et = core::to_new_york(*ms).local;
    if (is_nyse_trading_day(et.date) && et.time >= hm(4, 0)) return core::to_iso(et.date);
    return core::to_iso(prev_nyse_trading_day(et.date));
}

std::int64_t us_market_close_utc_ms(const core::CivilDate& session_date) {
    return core::from_new_york(CivilDateTime{session_date, is_nyse_early_close(session_date) ? hm(13, 0) : hm(16, 0)});
}

}  // namespace gt::market
