// GridTrader route C - Internal helpers shared between position_protections.cpp and position_protections_reconcile.cpp.
#pragma once

#include "engine/position_protections.hpp"
#include "market/session_info.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace gt::engine::pprot_detail {

inline constexpr std::int64_t kMaxConsecutiveRejects = 3;
inline constexpr std::int64_t kMaxSlChaseReprices = 3;
inline constexpr std::int64_t kTransientRetryDelayMs = 60'000;
inline constexpr std::int64_t kDispositionRetryDelayMs = 120'000;
inline constexpr std::int64_t kBlockedNotifyThrottleMs = 300'000;
inline constexpr Ratio kTwMarketFloorSlipPct = Ratio::from_raw(150'000'000);  // 1.50 % protective downward allowance on TW
inline constexpr std::string_view kOcoCancelTag = "觸發止損 OCO";

[[nodiscard]] std::string kv_key_for(const std::string& symbol);
[[nodiscard]] std::string rule_idem_key(const PositionProtectionRule& r);
[[nodiscard]] std::string rule_comp_id(const PositionProtectionRule& r);
[[nodiscard]] std::string kind_zh(ProtectionKind k);
[[nodiscard]] bool is_terminal_order(core::OrderStatus s) noexcept;
void save_plan_now(EngineContext& ctx, PositionProtectionPlan& plan, bool bump_rev = true);
[[nodiscard]] PositionProtectionRule* find_rule_mut(PositionProtectionPlan& plan, const std::string& rule_id);
[[nodiscard]] Shares desired_sell_shares(const PositionProtectionPlan& plan, const PositionProtectionRule& rule, Shares held_shares);

bool reconcile_triggered_rule(EngineContext& ctx, const std::string& sym, PositionProtectionRule& r, const std::string& now);
// D06-P1-5 + V-P1-12: relink crash-orphaned pprot:<rule_id>:* orders or comp rows for an Active rule with full target_shares.
bool relink_active_rule_orphans(EngineContext& ctx, const PositionProtectionPlan& plan, PositionProtectionRule& r,
                                const std::string& now);
void cancel_unowned_comps(EngineContext& ctx, const std::string& sym, const std::vector<PositionProtectionRule>& rules);

[[nodiscard]] storage::QueuedCompensationOrder build_tw_t1_comp(EngineContext& ctx, const PositionProtectionRule& r,
                                                                const std::string& sym, Shares qty, Px eval_price,
                                                                const market::MarketSessionInfo& session,
                                                                const std::string& now);

bool release_tp_shares_for_sl(EngineContext& ctx, PositionProtectionPlan& plan, std::vector<EngineEvent>& events,
                              const std::string& now);

void chase_stale_sl_limits(EngineContext& ctx, PositionProtectionPlan& plan, Px eval_price, std::vector<EngineEvent>& events,
                           const std::string& now);

}  // namespace gt::engine::pprot_detail
