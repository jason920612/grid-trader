// GridTrader route C - M4-C2 read-only previews (strategy_engine.py preview_bot / etf_bot.py _preview_etf_bot /
// strategy_engine.py preview_spot_order + _calc_max_buyable_shares / _ensure_live_52w_reference).
//
//   preview_bot         the create-bot preview: Calculator port (estimate_preview) with the account's effective buy
//                       fee rate on the live quote (a broker account without an explicit reference high needs a REAL
//                       52-week high, never the static fallback); a custom-ETF bot previews the basket plan
//                       (every batch must buy >= 1 share of every constituent) on the synthetic NAV.
//   preview_spot_order  the manual spot order preview: snapped unit price (LMT tick snap without band clamping; a TW
//                       MKT BUY is reserved at today's contract limit-up or, queued, at its own gap-chase bound), the
//                       full FeeBreakdown, free cash after every reservation, the anti-default cash gate (read only,
//                       never notifies), free / T+0-locked shares, the exact max buyable shares (binary search over
//                       the fee schedule incl. the cash buffer) and the estimated realized PnL of a SELL.
// Nothing is written: no ledger row, no event, no notification.
#pragma once

#include "engine/manual_orders.hpp"
#include "market/feeds/feed_types.hpp"

#include <optional>
#include <string>
#include <vector>

namespace gt::engine {

// models.PreviewBotRequest (backend/models.py 388-410), already validated + normalized by the HTTP layer
// (symbol upper/stripped, or "" for a custom-ETF bot).
struct PreviewBotRequest {
    std::optional<std::string> custom_etf_id;
    std::string symbol;
    storage::StrategyType strategy_type{storage::StrategyType::WideGrid};
    storage::AnchorMode anchor_mode{storage::AnchorMode::DeepDip};
    Money budget_usd;
    std::vector<Ratio> tranche_weights;   // HTTP default [25, 31, 44]
    std::vector<Ratio> buy_drops_pct;     // HTTP default [0, 10, 20]
    Ratio tp1_pct;                         // 18
    Ratio tp2_pct;                         // 30
    Ratio trailing_stop_pct;               // 9
    std::optional<Px> reference_high;
    std::optional<Px> current_price;
    Ratio slippage_limit_pct;              // 0.3
};

// strategy_engine.preview_bot (backend/engine/strategy_engine.py 1758-1788); ValueError -> engine::EngineError.
Json preview_bot(EngineContext& ctx, const PreviewBotRequest& req);
// strategy_engine.preview_spot_order (strategy_engine.py 9706-9866) for models.SpotOrderRequest (models.py 490-505),
// given as the existing engine::ManualOrderRequest (src/engine/manual_orders.hpp); ValueError -> EngineError.
Json preview_spot_order(EngineContext& ctx, const ManualOrderRequest& req);

struct UsBuyBook;
// _calc_max_buyable_shares: largest whole quantity whose net settlement x (1 + buffer %) fits free_cash.
Shares max_buyable_shares(EngineContext& ctx, Px unit, Money free_cash, Ratio buf_pct, Money other_open_buy_gross,
                          const std::string& symbol, const storage::AppSettings& s, const UsBuyBook* us_book = nullptr);

// CRO-P1-04: enrich a live broker quote with real 52-week high/low from the free feed when broker snapshots omit it.
feeds::Quote ensure_live_52w_reference(EngineContext& ctx, const std::string& sym, feeds::Quote q);

// Python Quote.model_dump() (models.Quote field order; `display_only` is C++-only and not emitted).
Json quote_json(const feeds::Quote& q);
// Python FeeBreakdown.model_dump() of strategy_engine._calc_fees (US compute_order_fees / TW compute_tw_order_fees with
// the account settings, the month's executed volume + `args.extra_monthly_volume`).
Json fee_breakdown_json(EngineContext& ctx, core::Action action, Shares qty, Px price, const std::string& symbol,
                        const FeeArgs& args, const storage::AppSettings& s);

}  // namespace gt::engine
