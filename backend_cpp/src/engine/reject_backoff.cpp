// GridTrader route C - M4-A broker-rejection back-off (see reject_backoff.hpp).
#include "engine/reject_backoff.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "market/reject_classifier.hpp"

#include <algorithm>

namespace gt::engine {

core::RejectCategory classify_order_rejection(std::string_view message, std::string_view error_code) {
    const auto category = market::classify_rejection(message, error_code);
    if (category != core::RejectCategory::Other) return category;
    // A delayed report may carry the code as message text, with no structured error code.
    const auto text = core::text::ascii_lower(std::string(error_code) + " " + std::string(message));
    for (const auto* word : {"逾時", "超時", "網路異常", "連線異常", "連線中斷", "斷線", "timeout", "timed out",
                             "network", "connection reset", "connection refused", "connection lost", "connection aborted",
                            "temporarily unavailable", "無法連線", "連線失敗", "網路中斷", "system_maintenance",
                             "systemmaintenance", "broker_unhealthy"})
        if (text.find(word) != std::string::npos) return core::RejectCategory::SystemMaintenance;
    for (const auto* word : {"rate_limited", "ratelimited"})
        if (text.find(word) != std::string::npos) return core::RejectCategory::RateLimited;
    for (const auto* word : {"market_closed", "marketclosed"})
        if (text.find(word) != std::string::npos) return core::RejectCategory::MarketClosed;
    for (const auto* word : {"out_of_price_band", "outofpriceband"})
        if (text.find(word) != std::string::npos) return core::RejectCategory::OutOfPriceBand;
    return category;
}

namespace {

bool account_wide(core::RejectCategory c) noexcept {
    switch (c) {
        case core::RejectCategory::RateLimited:
        case core::RejectCategory::SystemMaintenance:
        case core::RejectCategory::CaExpired: return true;
        case core::RejectCategory::MarketClosed:
        case core::RejectCategory::OutOfPriceBand:
        case core::RejectCategory::InsufficientSellableQty:
        case core::RejectCategory::CashOrQuotaLimit:
        case core::RejectCategory::DispositionPrepayRequired:
        case core::RejectCategory::Other: return false;
    }
    return false;
}

std::int64_t pow2_capped(std::int64_t base, std::int64_t exp, std::int64_t cap) {
    std::int64_t v = base;
    for (std::int64_t i = 0; i < exp && v < cap; ++i) v *= 2;
    return std::min(v, cap);
}

std::string side_zh(core::Action a) { return a == core::Action::Buy ? "買進" : "賣出"; }

}  // namespace

std::int64_t RejectBackoff::record(const std::string& symbol, core::Action side, core::RejectCategory category,
                                   const std::string& reason, std::int64_t now_mono_ms) {
    const std::lock_guard<std::mutex> lock(mutex_);
    // P1-05: account-wide categories (RateLimited/SystemMaintenance/CaExpired) live under a single sentinel key
    // so every symbol and side in the account shares the cooldown and escalation state.
    const bool aw = account_wide(category);
    Entry& e = entries_[aw ? Key{"*", core::Action::Buy, category} : Key{symbol, side, category}];
    const std::int64_t prior = e.consecutive;  // keeps escalating until a confirmed fill clears it
    const market::RejectDecision d =
        market::decide_rejection(category, side, side == core::Action::Buy ? prior : 0, side == core::Action::Sell ? prior : 0);
    e.consecutive = side == core::Action::Buy ? d.consecutive_buy_rejects : d.consecutive_sell_rejects;
    if (!d.counts_toward_backoff) e.consecutive = prior + 1;
    e.until_mono_ms = now_mono_ms + d.backoff_sec * core::kMsPerSecond;
    e.last_reason = py_prefix(reason, 240);
    return d.backoff_sec;
}

std::optional<std::string> RejectBackoff::blocked(const std::string& symbol, core::Action side, OrderOrigin origin,
                                                  std::int64_t now_mono_ms, const AccountProfile& profile) const {
    const std::lock_guard<std::mutex> lock(mutex_);
    const bool user = is_user_initiated(origin);
    for (const auto& [key, e] : entries_) {
        const auto& [sym, s, cat] = key;
        if (e.until_mono_ms <= now_mono_ms) continue;
        const bool aw = account_wide(cat);
        if (!aw && (sym != symbol || s != side)) continue;
        if (user && !aw) continue;
        const std::int64_t wait_s = (e.until_mono_ms - now_mono_ms + core::kMsPerSecond - 1) / core::kMsPerSecond;
        return symbol + " " + side_zh(side) + "委託最近遭" + std::string(profile.broker_zh()) + "拒單（" +
               std::string(market::reject_label_zh(cat, profile.market)) + "），冷卻中，約 " + std::to_string(wait_s) +
               " 秒後才允許再次送單（未送出）";
    }
    return std::nullopt;
}

void RejectBackoff::clear(const std::string& symbol, core::Action side) {
    const std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = entries_.begin(); it != entries_.end();) {
        const auto& [sym, s, cat] = it->first;
        if (!account_wide(cat) && sym == symbol && s == side) {
            it = entries_.erase(it);
        } else {
            ++it;
        }
    }
}

std::size_t RejectBackoff::active_count(std::int64_t now_mono_ms) const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<std::size_t>(std::count_if(entries_.begin(), entries_.end(),
                                                  [now_mono_ms](const auto& kv) { return kv.second.until_mono_ms > now_mono_ms; }));
}

std::string py_prefix(const std::string& utf8, std::size_t max_code_points) {
    std::size_t i = 0;
    std::size_t cps = 0;
    while (i < utf8.size() && cps < max_code_points) {
        const auto c = static_cast<unsigned char>(utf8[i]);
        std::size_t len = 1;
        if (c >= 0xF0) {
            len = 4;
        } else if (c >= 0xE0) {
            len = 3;
        } else if (c >= 0xC0) {
            len = 2;
        }
        i = std::min(utf8.size(), i + len);
        ++cps;
    }
    return utf8.substr(0, i);
}

std::optional<EngineEvent> record_bot_rejection(storage::BotConfig& bot, const std::string& reason, core::Action side,
                                                core::RejectCategory category, std::int64_t now_utc_ms,
                                                const AccountProfile& profile) {
    const std::string cat_s(core::to_string(category));
    if (side == core::Action::Sell || !market::is_counting_rejection(category)) {
        // p0_guards._record_side_rejection: fixed short waits, never escalates into a bot pause
        bot.last_reject_reason = py_prefix(reason, 240);
        bot.last_reject_category = cat_s;
        if (side == core::Action::Sell) {
            std::int64_t delay = 0;
            if (market::is_counting_rejection(category)) {
                bot.sell_consecutive_rejects += 1;
                delay = pow2_capped(15, std::clamp<std::int64_t>(bot.sell_consecutive_rejects - 1, 0, 6), 120);
            } else {
                delay = market::non_counting_retry_delay_sec(category, core::Action::Sell);
            }
            bot.sell_reject_backoff_until = core::format_iso_utc(now_utc_ms + delay * core::kMsPerSecond);
            return std::nullopt;
        }
        bot.reject_backoff_until = core::format_iso_utc(
            now_utc_ms + market::non_counting_retry_delay_sec(category, core::Action::Buy) * core::kMsPerSecond);
        return std::nullopt;
    }
    bot.last_reject_category = cat_s;
    bot.consecutive_rejects += 1;
    bot.last_reject_reason = py_prefix(reason, 240);
    const std::int64_t backoff = pow2_capped(30, std::clamp<std::int64_t>(bot.consecutive_rejects - 1, 0, 10), 600);
    bot.reject_backoff_until = core::format_iso_utc(now_utc_ms + backoff * core::kMsPerSecond);
    const bool paused = bot.is_paused || bot.status == core::BotStatus::Paused;
    if (paused && bot.pause_reason.value_or("") != "auto_reject_cooldown") return std::nullopt;  // R1-P1-2
    if (bot.consecutive_rejects < 3) return std::nullopt;
    bot.is_paused = true;
    if (core::can_transition(bot.status, core::BotStatus::Paused)) bot.status = core::BotStatus::Paused;
    bot.pause_reason = "auto_reject_cooldown";
    const std::int64_t cooldown_min = pow2_capped(15, std::clamp<std::int64_t>(bot.auto_recovery_attempts, 0, 3), 120);
    bot.auto_resume_at = core::format_iso_utc(now_utc_ms + cooldown_min * core::kMsPerMinute);
    Json p = Json::object();
    p["bot_id"] = bot.id;
    p["bot_name"] = bot.name;
    p["symbol"] = bot.symbol;
    p["auto_resume_at"] = *bot.auto_resume_at;
    p["cooldown_minutes"] = cooldown_min;
    p["reason"] = "連續 " + std::to_string(bot.consecutive_rejects) + " 次遭" + std::string(profile.broker_zh()) +
                  "拒單，已暫停新買進進入安全冷卻（停利／移動停利出場保護持續運作），將於 " + std::to_string(cooldown_min) +
                  " 分鐘後自動檢查" + (profile.paper ? "行情" : "券商與行情") + "安全恢復（最近原因：" + reason + "）";
    return make_event("bot_paused_rejections", std::move(p));
}

}  // namespace gt::engine
