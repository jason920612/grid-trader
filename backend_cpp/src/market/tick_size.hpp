// GridTrader route C - exchange tick sizes and price snapping (backend/engine/calculator.py parity).
//
//   TW (TWSE / TPEx): stocks 0.01 <10, 0.05 <50, 0.10 <100, 0.50 <500, 1.00 <1000, 5.00 ; ETFs 0.01 <50, 0.05.
//   US: SEC Rule 612 sub-penny rule: 0.01 at or above $1.00, 0.0001 below.
//
// Rounding directions map Python's "nearest" / "down" / "up" to Round::HalfUp / Round::Floor / Round::Ceil
// (Round::HalfEven is accepted as nearest-with-ties-to-even).
#pragma once

#include "core/enums.hpp"
#include "core/fixed.hpp"

#include <optional>
#include <string_view>

namespace gt::market {

using core::Action;
using core::Market;
using core::OrderPx;
using core::Px;
using core::Round;

bool is_tw_etf(std::string_view symbol);       // ^00\d{2,4}[A-Z]?$ after upper().strip()
bool is_tw_bond_etf(std::string_view symbol);  // ^00\d{2,4}B$
Px tw_tick_size(Px price, bool is_etf) noexcept;
Px us_tick_size(Px price) noexcept;

// Tick-exact snapping.  TW: minimum 0.01 and re-snapped when rounding crosses into a coarser tick tier
// (_snap_tw_decimal); US: sub-penny rule.
OrderPx snap_price(Px raw, Market market, std::string_view symbol, Round direction);
OrderPx snap_tw_price(Px raw, bool is_etf, Round direction);

struct TwRoundOptions {
    std::optional<bool> is_etf;          // default: is_tw_etf(symbol)
    std::optional<Px> limit_down;        // today's band (ignored when <= 0)
    std::optional<Px> limit_up;
    std::optional<Action> clamp_action;  // P0-1: BUY only clamps down to limit_up, SELL only up to limit_down
};
// round_tw_price(price, symbol, direction, ...) -> tick-valid price clamped into the daily band.
Px round_tw_price(Px price, std::string_view symbol, Round direction, const TwRoundOptions& options = {});
// US prices in the engine: Python round(px, 2) (cents, ties to even).
Px round_us_price(Px price, Round mode = Round::HalfEven);

}  // namespace gt::market
