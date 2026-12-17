// GridTrader route C - M4-C1 custom-ETF basket trade planning (strategy_engine.py _plan_custom_etf_legs /
// preview_custom_etf_trade + models.TradeCustomETFRequest).
//
//   BUY        the budget (trimmed to leave the buy_cash_buffer_pct cushion when it equals the free cash) is split by
//              target weight into whole shares at limit = reference x (1 + slippage) snapped UP; legs that cannot
//              afford one share are skipped with a reason; sequential fee tiers (US monthly volume) are applied leg
//              by leg; proportional then exact over-weight trimming keeps the net settlement inside the budget; the
//              anti-default cash gate decides `sufficient_funds`.
//   SELL       sell_ratio_pct of each constituent's FREE shares (reserved sells, queued rows and the TW T+0 / T+1
//              locks excluded) at limit = reference x (1 - slippage) snapped DOWN.
//   REBALANCE  sells over-weight constituents first, then buys under-weight ones (deviation >= 1 share); a live /
//              SinoPac account never counts unsettled sell proceeds as buy cash.
// JSON shape follows Python per action: BUY rows end "... skipped_reason, actual_weight_pct", SELL / REBALANCE rows
// "... actual_weight_pct, skipped_reason"; SELL omits the cash-gate keys (local_free_cash_usd ... block reason),
// REBALANCE omits effective_required_usd.
// Off-hours planning (queue_for_open or a closed session) prices from the extended print / last real close and
// only needs a real (non-placeholder, non-halted) quote; regular hours need a tradable quote.
#pragma once

#include "engine/etf/etf_common.hpp"

#include <optional>
#include <string>
#include <vector>

namespace gt::engine::etf {

struct TradeRequest {
    storage::EtfTradeAction action{storage::EtfTradeAction::Buy};
    std::optional<Money> budget;
    std::optional<Ratio> sell_ratio_pct;
    storage::TifType tif{storage::TifType::Day};
    std::optional<Ratio> slippage_limit_pct;
    std::string note;
    bool queue_for_open{false};
    std::string idempotency_key;
};
bool queue_trade(EngineContext& ctx, const TradeRequest& req, const market::MarketSessionInfo& session,
                 const storage::AppSettings& settings);
void validate_trade_request(const TradeRequest& req);  // models.TradeCustomETFRequest

struct PlanLeg {
    std::int64_t leg_index{0};
    std::string symbol, name_zh, role;
    std::string action;  // BUY | SELL | HOLD
    Ratio target_weight_pct;
    Px current_price;
    Px limit_price;
    bool tradable{false};
    Shares held_shares;
    Shares free_sell_shares;
    Shares planned_shares;
    Money notional;
    Money fee;
    Money net, reserve_net;
    Ratio actual_weight_pct;
    std::string skipped_reason;
    // Python emits the FeeBreakdown TW lot fields only on priced (planned_shares > 0) rows: tw_lot_summary_zh (null
    // on US), tw_saved_fee_twd (always 0), tw_legs ([] on US).
    bool priced{false};
    std::optional<std::string> tw_lot_summary_zh;
    Json tw_legs = Json::array();
};

struct TradePlan {
    std::string etf_id, ticker, name;
    storage::EtfTradeAction action{storage::EtfTradeAction::Buy};
    storage::TifType tif{storage::TifType::Day};
    Ratio slippage_pct;
    Money budget, total_buy_reserve;
    Ratio sell_ratio_pct;
    std::vector<PlanLeg> legs;
    Money total_buy_notional, total_sell_notional, total_fees, total_buy_net, total_sell_net, unallocated_cash;
    Money free_cash, local_free_cash, effective_required, active_bots_reserve;
    bool protect_active_bot_reserve{true};
    std::optional<Money> broker_available;
    std::string block_code;
    std::string block_reason;
    bool blocked_only_by_bot_reserve{false};
    bool sufficient_funds{true};
    bool has_untradable{false};
    std::vector<std::string> untradable_symbols;
    std::int64_t open_orders{0};
    std::int64_t queued_comps{0};
    bool has_pending_resume{false};
    bool has_cancellable_remainder{false};
    bool has_unclear_orders{false};
    bool will_queue{false};
    std::string scheduled_open_tw;
    std::vector<std::string> warnings;
    [[nodiscard]] std::vector<const PlanLeg*> executable() const;
    [[nodiscard]] Json to_json() const;
};

TradePlan plan_custom_etf_legs(EngineContext& ctx, const storage::CustomEtf& etf, const TradeRequest& req, const QuoteMap* prefetched,
                               bool force_refresh_broker, bool read_only);
Json preview_custom_etf_trade(EngineContext& ctx, const std::string& etf_id, const TradeRequest& req);

}  // namespace gt::engine::etf
