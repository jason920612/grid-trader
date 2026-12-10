// GridTrader route C - M4-A pool accounting (strategy_engine.py patch_pools, withdraw_skimmed_cash, delete_bot's
// transfer_shares_to_manual and the manual-position / bot share transfers).
//
//   cash pools      broker cash (交割戶), emergency reserve, skimmed profit pool, SGOV parking; optimistic version lock;
//                   balance_confirmed only when explicitly confirmed or a cash field is edited.
//   unallocated     shares no bot owns = manual positions (average cost, cost basis, realized PnL).
//   transfers       bot -> manual (bot deletion) and manual -> bot (adoption) move shares WITH their cost basis;
//                   no cash moves, no realized PnL is created, the weighted average cost is preserved; refused while
//                   the source has reserved (in-flight) sell shares.
// Every mutation is one LedgerDb::atomic() transaction.
#pragma once

#include "engine/engine_context.hpp"

#include <optional>
#include <string>

namespace gt::engine {

struct PoolPatch {
    std::optional<std::int64_t> expected_version;
    std::optional<bool> confirm_balance;
    std::optional<Money> total_capital_usd;
    std::optional<Money> broker_cash_usd;
    std::optional<Money> emergency_cash_usd;
    std::optional<Money> skimmed_cash_pool_usd;
    std::optional<Money> sgov_parked_usd;
    std::optional<Ratio> core_stock_target_pct;
    std::optional<Ratio> emergency_reserve_target_pct;
    std::optional<Ratio> wide_grid_target_pct;
};

// Clears an unconfirmed same-day TW T=0 settlement watch whenever local cash pools are manually edited/withdrawn.
void reset_unconfirmed_tw_t0_watch(EngineContext& ctx);
Json patch_pools(EngineContext& ctx, const PoolPatch& patch);
// destination: "external" | "emergency"; idempotent per key (kind "withdraw_skimmed").
Json withdraw_skimmed_cash(EngineContext& ctx, Money amount, const std::string& destination,
                           const std::string& idempotency_key = {});
// Moves ALL of a bot's shares (with cost basis) into the manual position of its symbol.
Json transfer_bot_shares_to_manual(EngineContext& ctx, const std::string& bot_id);
// Adopts `shares` of the manual position into a bot (same symbol), proportional cost basis.
Json transfer_manual_shares_to_bot(EngineContext& ctx, const std::string& bot_id, Shares shares);

}  // namespace gt::engine
