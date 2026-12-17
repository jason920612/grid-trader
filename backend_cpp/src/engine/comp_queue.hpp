// GridTrader route C - M4-B compensation queue management (the queued-intent half of strategy_engine.py
// _handle_buy_trigger / _handle_sell_trigger / _queue_manual_bot_order / place_spot_order queuing,
// cancel_compensation_order and the housekeeping that precedes every queue pass).
//
//   enqueue     a compensation task = an order intent that cannot execute now (session closed, explicit
//               queue-for-open, outside today's band ...).  Target date = the market's next trading session, the
//               scheduled open in Taipei wording of the account market.  Manual intents (spot / one-tap bot orders)
//               carry the 30-real-trading-day intent budget; a LMT keeps the user's limit as the cap (BUY) / floor
//               (SELL); a market BUY is capped at reference + max chase % of its trading day.  A BUY is pre-checked by
//               the anti-default cash gate (read only, never reserves) and its estimate reserves cash while queued.
//   cancel      queued / processing / legacy resting rows -> cancelled_user (never a sent order).
//   housekeep   deferred unsent rollbacks, stuck `processing` rows repaired, legacy resting rows migrated, queued
//               reservations whose date passed rolled forward (intents.hpp).
#pragma once

#include "engine/engine_context.hpp"

#include <optional>
#include <string>
#include <vector>

namespace gt::engine {

struct CompRequest {
    storage::CompSource source{storage::CompSource::Spot};
    std::string bot_id;  // bot / manual_bot rows
    std::string symbol;
    core::Action action{core::Action::Buy};
    storage::OrderKind order_type{storage::OrderKind::Lmt};
    storage::LegType leg_type{storage::LegType::Spot};
    std::int64_t leg_index{0};
    Shares quantity;
    std::optional<Px> limit_price;  // LMT: BUY cap / SELL floor
    Money budget_cap;               // BUY budget (0 = none)
    storage::TifType tif{storage::TifType::Day};
    bool is_trailing_stop{false};
    std::string reason;
    std::string note;
    std::string wait_code;
};

storage::QueuedCompensationOrder enqueue_compensation(EngineContext& ctx, const CompRequest& req);
storage::QueuedCompensationOrder cancel_queued_compensation(EngineContext& ctx, const std::string& comp_id);
// status nullopt = every active row + the latest finished ones (LedgerDb::list_compensation_orders).
std::vector<storage::QueuedCompensationOrder> list_compensation_queue(EngineContext& ctx, const std::optional<std::string>& status = {});
std::vector<storage::QueuedCompensationOrder> queued_stock_comps(EngineContext& ctx, const std::string& symbol);
std::optional<Px> stock_comp_open_price(EngineContext& ctx, const storage::QueuedCompensationOrder& item,
                                        const feeds::Quote& quote, const market::MarketSessionInfo& session);
std::vector<EngineEvent> queue_housekeeping(EngineContext& ctx, const market::MarketSessionInfo& session);
Json queue_summary(EngineContext& ctx);

}  // namespace gt::engine
