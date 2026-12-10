// GridTrader route C - settlement dates (see settlement.hpp).
#include "market/settlement.hpp"

#include "market/calendar_nyse.hpp"

namespace gt::market {
namespace {

std::int64_t non_negative(std::int64_t v) noexcept { return v < 0 ? 0 : v; }

core::CivilDate us_settle_from_trade_date(core::CivilDate trade, std::int64_t extra_business_days,
                                          std::int64_t extra_calendar_days) {
    while (!is_nyse_trading_day(trade)) trade = core::add_days(trade, 1);
    core::CivilDate settle = us_add_settlement_days(trade, 1 + non_negative(extra_business_days));
    if (extra_calendar_days > 0) settle = core::add_days(settle, extra_calendar_days);
    return settle;
}

core::CivilDate tw_settle_from_trade_date(core::CivilDate trade, const TwseCalendar& cal,
                                          std::int64_t extra_business_days, std::int64_t extra_calendar_days) {
    while (!cal.is_trading_day(trade)) trade = core::add_days(trade, 1);
    core::CivilDate settle = cal.add_settlement_days(trade, 2 + non_negative(extra_business_days));
    if (extra_calendar_days > 0) settle = core::add_days(settle, extra_calendar_days);
    return settle;
}

}  // namespace

// `iso` is an order_fills.created_at ledger timestamp: a legacy naive value is UTC (market_hours.py parity).

std::optional<core::CivilDate> us_equity_fill_settlement_date(std::string_view iso, std::int64_t extra_business_days,
                                                              std::int64_t extra_calendar_days) {
    if (iso.empty()) return std::nullopt;
    const auto ms = core::parse_iso8601_utc_ms(iso, core::NaiveTz::Utc);
    if (!ms) return std::nullopt;
    return us_settle_from_trade_date(core::to_new_york(*ms).local.date, extra_business_days, extra_calendar_days);
}

std::optional<core::CivilDate> us_equity_fill_settlement_date_for_order(std::string_view session_date_iso,
                                                                        std::string_view fill_created_at_iso,
                                                                        std::int64_t extra_business_days,
                                                                        std::int64_t extra_calendar_days) {
    if (const auto d = core::parse_iso_date(session_date_iso)) {
        return us_settle_from_trade_date(*d, extra_business_days, extra_calendar_days);
    }
    return us_equity_fill_settlement_date(fill_created_at_iso, extra_business_days, extra_calendar_days);
}

bool is_us_equity_fill_unsettled(std::string_view iso, core::Action action, std::int64_t now_utc_ms,
                                 std::int64_t buy_extra_business_days, std::int64_t buy_extra_calendar_days) {
    return is_us_equity_fill_unsettled_for_order({}, iso, action, now_utc_ms, buy_extra_business_days,
                                                 buy_extra_calendar_days);
}

bool is_us_equity_fill_unsettled_for_order(std::string_view session_date_iso, std::string_view iso, core::Action action,
                                           std::int64_t now_utc_ms, std::int64_t buy_extra_business_days,
                                           std::int64_t buy_extra_calendar_days) {
    const core::CivilDate today = core::to_new_york(now_utc_ms).local.date;
    if (action == core::Action::Buy) {
        const auto settle = us_equity_fill_settlement_date_for_order(session_date_iso, iso, buy_extra_business_days,
                                                                     buy_extra_calendar_days);
        return !settle || today <= *settle;  // fail conservative on an unparsable BUY timestamp
    }
    const auto settle = us_equity_fill_settlement_date_for_order(session_date_iso, iso, 0, 0);
    return settle && today < *settle;
}

std::optional<core::CivilDate> tw_equity_fill_settlement_date(std::string_view iso, const TwseCalendar& cal,
                                                              std::int64_t extra_business_days,
                                                              std::int64_t extra_calendar_days) {
    if (iso.empty()) return std::nullopt;
    const auto ms = core::parse_iso8601_utc_ms(iso, core::NaiveTz::Utc);
    if (!ms) return std::nullopt;
    return tw_settle_from_trade_date(core::to_taipei(*ms).local.date, cal, extra_business_days, extra_calendar_days);
}

std::optional<core::CivilDate> tw_equity_fill_settlement_date_for_order(std::string_view session_date_iso,
                                                                        std::string_view fill_created_at_iso,
                                                                        const TwseCalendar& cal,
                                                                        std::int64_t extra_business_days,
                                                                        std::int64_t extra_calendar_days) {
    if (const auto d = core::parse_iso_date(session_date_iso)) {
        return tw_settle_from_trade_date(*d, cal, extra_business_days, extra_calendar_days);
    }
    return tw_equity_fill_settlement_date(fill_created_at_iso, cal, extra_business_days, extra_calendar_days);
}

bool is_tw_equity_fill_unsettled(std::string_view iso, core::Action action, std::int64_t now_utc_ms,
                                 const TwseCalendar& cal, std::int64_t buy_extra_business_days,
                                 std::int64_t buy_extra_calendar_days) {
    return is_tw_equity_fill_unsettled_for_order({}, iso, action, now_utc_ms, cal, buy_extra_business_days,
                                                 buy_extra_calendar_days);
}

bool is_tw_equity_fill_unsettled_for_order(std::string_view session_date_iso, std::string_view iso, core::Action action,
                                           std::int64_t now_utc_ms, const TwseCalendar& cal,
                                           std::int64_t buy_extra_business_days, std::int64_t buy_extra_calendar_days) {
    const core::CivilDate today = core::to_taipei(now_utc_ms).local.date;
    if (action == core::Action::Buy) {
        const auto settle = tw_equity_fill_settlement_date_for_order(session_date_iso, iso, cal,
                                                                     buy_extra_business_days, buy_extra_calendar_days);
        return !settle || today <= *settle;
    }
    const auto settle = tw_equity_fill_settlement_date_for_order(session_date_iso, iso, cal, 0, 0);
    return settle && today < *settle;
}

}  // namespace gt::market
