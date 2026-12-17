// GridTrader route C - M4-A fill settlement (strategy_engine.py _apply_buy_fill / _apply_sell_fill / _apply_spot_fill).
//
// Every function here MUST run inside LedgerDb::atomic() (it throws std::logic_error otherwise): position, average
// cost, realized PnL, skim, cash pools, tranche / tier state, cashflow ledger and order bookkeeping land together or
// not at all.  Events are RETURNED (never emitted from inside the transaction), so a rollback can never publish a
// phantom fill.  Idempotency against duplicate fill reports is enforced one level up (order_updates.cpp):
// order_fills UNIQUE(order_id, cum_filled_qty) + the cumulative filled_qty delta.
//
//   BUY   cost basis += gross + fee, avg = (prev qty x avg + gross) / qty (2 dp), cash -= net (negative cash is
//         allowed and alerted, never masked), tranche filled / sibling-aware relock, deep_dip T1 anchor re-plan,
//         take-profit tiers rebuilt, reject counters reset on a CONFIRMED fill.
//   SELL  overfill beyond the bot's shares is credited to cash with an audit row (never dropped); realized PnL via
//         compute_profit_skim on the pro-rata cost basis; skimmed profit to the skim pool, principal + compounded
//         profit back to cash; Tier 3 keeps `exiting` while shares remain; flat + auto_reset_cycle rolls the cycle.
//   SPOT  manual position (weighted average cost) / realized PnL row (even when selling down to 0).
#pragma once

#include "engine/engine_context.hpp"

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace gt::engine {

struct FillDelta {
    Shares qty;
    Px price;
    std::optional<Money> gross;  // exact delta gross (partial fills with a moving cumulative average)
    std::optional<Money> fee;    // exact delta fee (cumulative fee - booked fee)
    bool is_complete{true};
    std::string fill_id{};
    bool check_chronology{false};
};

struct FillResult {
    EngineEvent event;                       // order_filled | order_partial_filled (| late spot fallback)
    std::vector<EngineEvent> alerts;         // cash_overdraft_alert, sell_overfill_alert, spot_order_filled ...
    std::optional<std::int64_t> cycle_reset_prev;  // the bot rolled its cycle: the previous cycle number
    Money broker_cash;
};

// Throws std::logic_error when no transaction is open on the account ledger.
void require_open_transaction(EngineContext& ctx, const char* what);

FillResult apply_buy_fill(EngineContext& ctx, storage::BotConfig& bot, std::optional<std::int64_t> tranche_index,
                          const FillDelta& d, storage::OrderRecord& order, const storage::AppSettings& s);
FillResult apply_sell_fill(EngineContext& ctx, storage::BotConfig& bot, std::optional<std::int64_t> tier_index,
                           const FillDelta& d, storage::OrderRecord& order, Px quote_price, const storage::AppSettings& s);
FillResult apply_spot_fill(EngineContext& ctx, storage::OrderRecord& order, const FillDelta& d,
                           const storage::AppSettings& s);

// Shared reset of the rejection counters on a confirmed exchange fill (P0-1).
void reset_bot_rejects(storage::BotConfig& bot);
storage::CashflowEntry cashflow_row(EngineContext& ctx, const storage::BotConfig& bot, std::string tier_label);

}  // namespace gt::engine
