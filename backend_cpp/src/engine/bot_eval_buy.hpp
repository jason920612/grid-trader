// GridTrader route C - M4-B grid-bot BUY side (strategy_engine.py _handle_buy_trigger / _execute_buy /
// _execute_buy_all_legs, p1_intents._immediate_cap).
//
//   trigger    a buy tranche fires only when: no kill switch, the bot is active and not sell-only / exiting, no BUY
//              reject back-off, the session can execute (off-hours nothing fires: TW tranches rest at 08:30, US
//              triggers wait for a regular-session print), a tradable quote, no queued intent for the leg, shares
//              left after every working sibling order, and no disposition prepay hold.  M5-Fix P1-A: nor while the
//              tranche is in its 10 s cash-block back-off (the cash gate refused it; cash_gate.hpp).
//   price      limit = quote x (1 + slippage %) snapped UP and clamped into today's band (BUY never above limit-up);
//              an immediate first tranche never above reference x (1 + cap %).
//   execute    whole lots + odd remainder are sent together (TW, 2026/12/07 reform: odd lots from 08:30 too), every
//              leg through OrderGateway (kill switch, guards, anti-default cash gate, durable PendingSubmit
//              pre-write + tranche lock, outcome-unknown lock); the run stops at the first leg that is not clearly
//              accepted.  An odd-lot leg is priced from the odd-lot book unless it RESTS at its own target.
#pragma once

#include "engine/order_gateway.hpp"
#include "market/feeds/feed_types.hpp"
#include "market/session_info.hpp"

#include <optional>
#include <set>
#include <string>
#include <vector>

namespace gt::engine {

// Outcome of an all-legs execution (Python's first-leg result dict + "split_results").
struct LegRun {
    std::string event;  // order_submitted | order_filled | order_unknown | order_rejected | order_blocked | buy_held_disposition |
                        // disposition_reserve_failed | "" (nothing to do)
    SubmitKind kind{SubmitKind::Blocked};
    std::optional<BlockCode> block_code;
    std::optional<core::RejectCategory> reject_category;
    std::string message;
    Shares requested;
    Shares sent;    // legs that reached the broker (submitted / filled / working / unknown)
    Shares filled;
    bool unknown{false};
    std::vector<storage::OrderRecord> orders;
    std::vector<EngineEvent> events;
    [[nodiscard]] bool accepted() const noexcept { return kind == SubmitKind::Submitted || kind == SubmitKind::Filled; }
    [[nodiscard]] bool empty() const noexcept { return event.empty(); }
    [[nodiscard]] Json to_json() const;
};
// Folds one leg's gateway outcome into the run (first leg decides, an unknown leg overrides).
void absorb_leg(LegRun& run, SubmitOutcome&& out, bool first);

struct BuyExec {
    std::optional<std::int64_t> tranche_index;  // nullopt = one-tap manual bot buy (leg manual_bot)
    Shares quantity;
    Px limit;
    std::string note;
    std::string comp_id;            // the compensation row being executed (excluded from its own reservation)
    std::string idempotency_key;    // leg 0 = key, leg i = key|twleg|i
    std::set<std::string> exclude_comp_ids;
    bool resting{false};            // a resting ROD at its own target: never re-priced from the odd-lot book
    bool allow_odd{true};
    std::optional<Px> price_cap;    // hard upper bound after any odd-lot book adjustment (Wave 0 P0-3)
    // M5-Fix P1-A: an engine-originated tranche BUY (TW resting ROD, US touch trigger / immediate cap / proximity stage):
    // a leg the cash gate refuses records the 10 s cash-block back-off of (bot, tranche).  Callers: engine triggers set
    // it, compensations set comp_id, anything else is the manual one-tap buy - a user action (never backed off, its
    // forced balance refresh never throttled).
    bool cash_backoff{false};
};

LegRun execute_buy_all_legs(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id, const BuyExec& args);

// p1_intents._immediate_cap: today's cap = reference x (1 + cap %), snapped DOWN (never band-clamped).
Px immediate_cap(EngineContext& ctx, const storage::BotConfig& bot, const storage::TrancheState& tr,
                 const std::optional<feeds::Quote>& quote, const market::MarketSessionInfo& session);

// _handle_buy_trigger; an empty LegRun when nothing may be sent now.
LegRun handle_buy_trigger(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id, std::int64_t tranche_index,
                          const feeds::Quote& quote, const std::string& reason);

}  // namespace gt::engine
