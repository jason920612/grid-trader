// GridTrader route C - M4-A pre-submit order guards (strategy_engine.py _assert_broker_ledger_match /
// _check_broker_healthy_for_order / _normalize_tif_for_market / _must_queue_for_rth, p0_guards._closing_auction_block,
// the place_spot_order TW / Shioaji-US order rules and the TWSE / TPEx trading rules).
//
// Every refusal here is DEFINITELY NOT SENT (GateBlocked, no ledger row):
//   all       broker adapter == ledger account (P0-7); a live broker must be healthy (never counted as a rejection);
//             quantity > 0; LMT needs a positive limit on the market's tick grid (US Rule 612 sub-penny, TW ladder);
//             the session must be able to execute (otherwise the caller queues the intent)
//   TW        no ATC; 1..999 odd lot or k x 1,000 <= 499 lots per order; an intraday odd lot (盤中零股) is LMT + ROD
//             only (IOC / FOK only exist for whole lots); a LMT outside today's limit band waits (PriceBand);
//             08:30-09:00 pre-open call auction: ROD limit orders only - since the 2026/12/07 TWSE odd-lot reform
//             IntradayOdd ROD orders are accepted from 08:30 exactly like whole lots (first match 09:00); a market
//             order waits for 09:00's first real trade (no print exists yet).
//   US        SinoPac US sub-brokerage: no BUY MKT, ATC is limit-only.
// The 13:25-13:30 TW closing call auction (MKT / IOC / FOK refused) is checked at Python's exact point - right
// before place_order. If the session changes after admission, roll the unsent pending row back.
#pragma once

#include "broker/broker_types.hpp"
#include "engine/engine_context.hpp"
#include "market/session_info.hpp"

#include <optional>
#include <string>

namespace gt::engine {

struct GuardRequest {
    std::string symbol;
    core::Action action{core::Action::Buy};
    Shares quantity;
    storage::OrderKind order_type{storage::OrderKind::Lmt};
    storage::TifType tif{storage::TifType::Day};
    Px limit_price;
    bool bypass_session{false};  // the caller already proved the session (e.g. an 08:30 reservation flush)
};

// Throws GateBlocked for the first violated rule.
void check_order_guards(EngineContext& ctx, const GuardRequest& req, const storage::AppSettings& s,
                        const market::MarketSessionInfo& session);

// p0_guards._closing_auction_block: TW 13:25-13:30 rejects MKT / IOC / FOK (definitely unsent, error code
// closing_auction_restricted).  nullopt when not applicable.
std::optional<broker::BrokerOrderResult> closing_auction_block(EngineContext& ctx, storage::OrderKind order_type,
                                                               storage::TifType tif,
                                                               const market::MarketSessionInfo& session,
                                                               bool market_reprice = false);

// _normalize_tif_for_market: TW DAY / "" -> ROD, ATC refused (EngineError); US DAY / ATC kept, anything else DAY.
inline bool immediate_tif(storage::TifType tif) {
    return tif == storage::TifType::Ioc || tif == storage::TifType::Fok;
}
storage::TifType normalize_tif_for_market(core::Market market, storage::TifType tif);
// _validate_symbol_for_market (P1-13): TW 4-6 digit codes (+ optional letter, .TW / .TWO stripped); US refuses TW codes.
std::string validate_symbol_for_market(core::Market market, const std::string& symbol);

// _round_market_price: TW tick snap (+ safe-direction clamp into today's band when clamp_action is set); US round 2 dp.
Px round_market_price(EngineContext& ctx, Px price, const std::string& symbol, core::Round direction,
                      bool clamp_limits, std::optional<core::Action> clamp_action);
// p0_guards._tw_odd_lot_adjusted_limit: odd-lot book pricing for a TW leg below 1,000 shares (live brokers only).
Px tw_odd_lot_adjusted_limit(EngineContext& ctx, core::Action action, Shares qty, const std::string& symbol,
                             Px intended_limit, Px common_ref);
// Today's TW price band from the broker contract: distinguishes contract_ready=true with no price band (e.g. TWSE
// foreign/bond ETFs 00646/00679B) from contract_ready=false (broker contract fetch failed / stale).
struct TwPriceLimitsResult {
    bool contract_ready{false};
    std::optional<Px> limit_down;
    std::optional<Px> limit_up;
    [[nodiscard]] bool has_band() const noexcept {
        return limit_down && limit_up && limit_down->is_positive() && limit_up->is_positive();
    }
};
TwPriceLimitsResult query_tw_price_limits(EngineContext& ctx, const std::string& symbol);
// Today's TW price band from the broker contract (nullopt / nullopt when unknown or US).
std::pair<std::optional<Px>, std::optional<Px>> tw_price_limits(EngineContext& ctx, const std::string& symbol);

}  // namespace gt::engine
