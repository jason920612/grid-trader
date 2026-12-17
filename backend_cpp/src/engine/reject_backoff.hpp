// GridTrader route C - M4-A broker-rejection back-off.
//
//   RejectBackoff          gateway-level cooldown per (symbol, side, category) so repeated permanent / rate-limit
//                          rejections never spam the broker.  Delays come from market::decide_rejection (the
//                          reject_classifier.py / p0_guards.py policy): an unexplained (`other`) BUY rejection backs off
//                          30 s x 2^(n-1) up to 600 s, a SELL one 15 s x 2^(n-1) up to 120 s, every other category
//                          its fixed retry delay.  Automated orders (bot legs, queued intents) honour every active
//                          cooldown of their (symbol, side); a user-initiated order only the account-wide ones
//                          (rate limit, broker maintenance, CA expiry) - a user may fix a price and resend.
//                          A confirmed fill of (symbol, side) clears its cooldowns.
//   record_bot_rejection   strategy_engine._record_bot_rejection / p0_guards._record_side_rejection on the BotConfig:
//                          only a counting BUY rejection escalates and, at 3 in a row, enters the recoverable
//                          `auto_reject_cooldown` (new buys only); SELL / protective exits never pause the bot and
//                          a user / legacy pause is never converted into an auto-resuming cooldown.
#pragma once

#include "core/enums.hpp"
#include "engine/engine_types.hpp"
#include "storage/domain_models.hpp"

#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <tuple>

namespace gt::engine {

core::RejectCategory classify_order_rejection(std::string_view message, std::string_view error_code = {});

class RejectBackoff {
public:
    struct Entry {
        std::int64_t until_mono_ms{0};
        std::int64_t consecutive{0};
        std::string last_reason;
    };
    // Records a DEFINITE broker rejection; returns the cooldown in seconds.
    std::int64_t record(const std::string& symbol, core::Action side, core::RejectCategory category,
                        const std::string& reason, std::int64_t now_mono_ms);
    // The refusal message when (symbol, side) is cooling down for this origin, else nullopt.
    [[nodiscard]] std::optional<std::string> blocked(const std::string& symbol, core::Action side, OrderOrigin origin,
                                                     std::int64_t now_mono_ms, const AccountProfile& profile) const;
    void clear(const std::string& symbol, core::Action side);
    [[nodiscard]] std::size_t active_count(std::int64_t now_mono_ms) const;

private:
    using Key = std::tuple<std::string, core::Action, core::RejectCategory>;
    mutable std::mutex mutex_;
    std::map<Key, Entry> entries_;
};

// Python str[:n] on UTF-8 text (code points, never a split sequence).
std::string py_prefix(const std::string& utf8, std::size_t max_code_points);

// Returns the bot_paused_rejections event when the bot entered the auto cooldown.
std::optional<EngineEvent> record_bot_rejection(storage::BotConfig& bot, const std::string& reason, core::Action side,
                                                core::RejectCategory category, std::int64_t now_utc_ms,
                                                const AccountProfile& profile);

}  // namespace gt::engine
