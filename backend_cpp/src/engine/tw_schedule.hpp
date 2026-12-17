#pragma once

#include "core/civil_time.hpp"
#include "storage/domain_models.hpp"

namespace gt::engine {

// Split and expiry receipts historically use explicit dates for future sessions.
enum class TwOpenDate { Relative, Iso, MonthDay };

inline std::string tw_scheduled_open_for_date(core::CivilDate today, const std::string& target,
                                              const std::string& open_hhmm, TwOpenDate future = TwOpenDate::Relative) {
    if (target == core::to_iso(today)) return "今日 " + open_hhmm;
    if (!core::parse_iso_date(target)) return open_hhmm;
    if (future == TwOpenDate::Iso) return target + " " + open_hhmm;
    if (future == TwOpenDate::Relative && target == core::to_iso(core::add_days(today, 1))) return "明日 " + open_hhmm;
    return target.substr(5, 2) + "/" + target.substr(8, 2) + " " + open_hhmm;
}

inline std::string tw_comp_open_time(storage::OrderKind kind, storage::TifType tif) {
    const bool rod = tif == storage::TifType::Rod || tif == storage::TifType::Day;
    return rod && kind == storage::OrderKind::Lmt ? "08:30" : "09:00";
}

inline bool tw_manual_intent(const storage::QueuedCompensationOrder& item) {
    return item.source == storage::CompSource::Spot || item.leg_type == storage::LegType::ManualBot;
}

inline bool tw_preopen_eligible(const storage::QueuedCompensationOrder& item, bool force = false) {
    if (item.action == core::Action::Sell && item.is_trailing_stop && item.id.starts_with("comp-pprot-")) return true;
    const auto limit = item.action == core::Action::Buy ? item.max_buy_limit_price : item.min_sell_floor_price;
    return tw_comp_open_time(item.order_type, item.tif) == "08:30" &&
           (!tw_manual_intent(item) || force || limit.has_value());
}

inline std::string tw_comp_open_time(const storage::QueuedCompensationOrder& item) {
    return tw_preopen_eligible(item) ? "08:30" : "09:00";
}

inline std::string scheduled_open(const storage::QueuedCompensationOrder& item, bool tw, std::int64_t now_ms,
                                  const std::string& fallback, TwOpenDate future = TwOpenDate::Relative) {
    if (!tw || !item.target_et_date || item.target_et_date->empty()) return fallback;
    return tw_scheduled_open_for_date(core::to_taipei(now_ms).local.date, *item.target_et_date, tw_comp_open_time(item), future);
}

}  // namespace gt::engine
