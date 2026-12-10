// GridTrader route C - M4-B desired quote / bid-ask stream subscriptions (strategy_engine.py
// _collect_subscription_symbols + p0_guards._odd_lot_subscription_symbols, ShioajiQuota / SessionPool stream caps).
//
//   priority   active bots (incl. the exit-only cooldown), every open / working order, every queued intent (spot,
//              manual, compensation) - these drive orders and are subscribed first;
//   held       bots with shares and manual positions (valuation + protective exits);
//   watch      the account watchlist (lowest priority, dropped first).
//   odd lots   TW symbols needing the intraday odd-lot streams (odd holdings, odd working / queued legs, active bots):
//              a common Tick = 1 stream, an odd-lot symbol = 2 more (odd Tick + odd BidAsk).
//   cap        the plan never exceeds the stream budget (150 per Shioaji session, shared by its TW + US brokers):
//              lower-priority symbols are dropped (reported) instead of over-subscribing; the broker is only called
//              when the planned set differs from the one applied last (diffing).
#pragma once

#include "engine/engine_context.hpp"

#include <string>
#include <vector>

namespace gt::engine {

inline constexpr std::int64_t kDefaultStreamBudget = 150;

struct SubscriptionPlan {
    std::vector<std::string> symbols;   // planned, priority order
    std::vector<std::string> priority;  // priority + held (never dropped before a watch-only symbol)
    std::vector<std::string> odd_lot;   // TW odd-lot stream symbols (subset of symbols)
    std::vector<std::string> added;
    std::vector<std::string> removed;
    std::vector<std::string> dropped;   // desired but over the stream budget
    std::int64_t budget{kDefaultStreamBudget};
    std::int64_t streams{0};
    [[nodiscard]] bool changed() const noexcept { return !added.empty() || !removed.empty(); }
    [[nodiscard]] Json to_json() const;
};

SubscriptionPlan plan_subscriptions(EngineContext& ctx, const std::vector<std::string>& watchlist,
                                    std::int64_t stream_budget = kDefaultStreamBudget);
// M4 P1-2: the plan differs from the applied set OR the broker lost its streams since (subscription_epoch moved:
// a forced re-login of the shared TW + US session, a reconnect) - then the SAME set is pushed again.
[[nodiscard]] bool subscription_apply_needed(EngineContext& ctx, const SubscriptionPlan& plan);
// Applies a needed plan (broker sync_subscriptions) and remembers it; returns the broker's subscribed count.  M5-Fix
// P2-12: remembered ONLY when the broker is healthy afterwards and its subscription_epoch did not move during the sync
// (an adapter moves it when it could not apply the whole set) - otherwise the same plan is retried next cycle.
std::int64_t apply_subscriptions(EngineContext& ctx, const SubscriptionPlan& plan);

}  // namespace gt::engine
