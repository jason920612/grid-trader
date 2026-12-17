// GridTrader route C - M4-B grid-bot SELL side (strategy_engine.py _handle_sell_trigger / _execute_sell /
// _execute_sell_all_legs and the Tier 3 arming of evaluate_bot).
//
//   trigger   a take-profit / exit fires only when: no kill switch, the bot is active OR in the exit-only reject
//             cooldown (protective exits are NEVER blocked by BUY-side rejections), no SELL back-off, an exit-tradable
//             quote, no queued intent for the leg, the session can execute (TW take-profits rest as real ROD orders
//             from 08:30; US never fires on an extended / overnight print) and free shares after T+0 / yd / working
//             sells.
//   price     limit = quote x (1 - slippage %) snapped DOWN and clamped into today's band (SELL never below
//             limit-down); Tier 3 uses at least 0.5 % slippage.
//   execute   the SELL quantity is capped by the free shares (reservations + TW same-day lock + broker yd); a TW
//             disposition stock that needs prepayment first reserve_stock()s the missing shares (a failed reservation
//             never sends and is backed off as `disposition_prepay_required`); whole lots + odd remainder together, every
//             leg through OrderGateway.  A synchronous fill that empties the position and rolls the cycle cancels the
//             old cycle's leftover orders.
#pragma once

#include "engine/bot_eval_buy.hpp"

#include <functional>
#include <optional>
#include <string>

namespace gt::engine {

struct SellExec {
    std::optional<std::int64_t> tier_index;  // nullopt = one-tap manual bot sell (leg manual_bot)
    Shares quantity;
    Px limit;
    std::string note;
    std::string comp_id;
    std::string idempotency_key;
    bool resting{false};
    bool allow_odd{true};
    std::optional<Px> price_floor;  // hard lower bound after any odd-lot book adjustment (Wave 0 P0-3)
    std::optional<Px> quote_ref;  // reference for the odd-lot book (fetched when absent)
    std::int64_t reprice_attempts{0};
    std::function<void(const storage::OrderRecord&)> persist_pending{};
};

LegRun execute_sell_all_legs(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id, const SellExec& args);

LegRun handle_sell_trigger(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id, std::int64_t tier_index,
                           const feeds::Quote& quote, const std::string& reason);

// profit_pct >= pct, exactly: price >= avg x (1 + pct / 100).
[[nodiscard]] bool profit_reached(Px price, Px avg_cost, Ratio pct);
// Tier 3 arming once TP1 and TP2 are done (or have nothing planned and the profit already passed them).  Saves the bot
// and returns true when it armed.
bool arm_trailing_if_ready(EngineContext& ctx, storage::BotConfig& bot, Px eval_price);

}  // namespace gt::engine
