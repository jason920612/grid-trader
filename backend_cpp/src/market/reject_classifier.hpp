// GridTrader route C - broker rejection classifier and back-off policy (reject_classifier.py + the p0_guards /
// strategy_engine back-off rules).
//
// Only `other` (an unexplained rejection) counts toward back-off; a counting BUY rejection may enter the
// recoverable `auto_reject_cooldown` (new buys only).  SELL / protective exits use an independent short back-off and
// NEVER pause the bot.
#pragma once

#include "core/enums.hpp"

#include <cstdint>
#include <string_view>

namespace gt::market {

core::RejectCategory classify_rejection(std::string_view message, std::string_view error_code = {});
bool is_counting_rejection(core::RejectCategory category) noexcept;
std::int64_t non_counting_retry_delay_sec(core::RejectCategory category, core::Action side) noexcept;
// US accounts read band / disposition categories in US terms.
std::string_view reject_label_zh(core::RejectCategory category, core::Market market) noexcept;

struct RejectDecision {
    bool counts_toward_backoff{false};
    bool may_pause_bot{false};           // only a counting BUY rejection (auto_reject_cooldown, new buys only)
    std::int64_t backoff_sec{0};
    std::int64_t consecutive_buy_rejects{0};
    std::int64_t consecutive_sell_rejects{0};
};
// prior_* are the counters before this rejection.
RejectDecision decide_rejection(core::RejectCategory category, core::Action side, std::int64_t prior_buy_rejects,
                                std::int64_t prior_sell_rejects) noexcept;
// _requeue_after_broker_reject delay: min(max(non_counting_retry_delay_sec, 60), 300).
std::int64_t comp_requeue_delay_sec(core::RejectCategory category, core::Action side) noexcept;

}  // namespace gt::market
