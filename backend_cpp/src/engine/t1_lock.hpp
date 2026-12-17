// GridTrader route C - M4-B Taiwan same-day sell lock (p1_intents.py _t0_buy_rows / _t0_locked / _tw_yd_map /
// _odd_lot_yd_truncation_suspect / _tw_symbol_committed_sells / _tw_broker_sell_cap / _t1_cap, Phase 19 A3).
//
//   T+0 lock       shares bought TODAY (the order's own Taipei session date) are never sold the same day: no
//                  intraday short sale of unsettled shares (reservations.hpp t0_locked).
//   yd cross-check the broker's yd_quantity (held since yesterday) minus every SELL filled / still working today caps
//                  the sellable shares.  Fetched only from 08:00 Taipei (the broker rolls its books overnight), cached
//                  for the day, and re-verified once (60 s throttle) before a cap BELOW our own books may block an
//                  exit.  A symbol reported without yd_quantity is UNKNOWN (no extra cap), never 0.
//   pure odd lot   yd = 0 on a pure odd-lot holding (0 < broker quantity < 1,000) with nothing of the symbol bought
//                  today is the Unit.Share truncation bug, not a real lock: the local books decide, so a protective
//                  exit is never blocked by it.
// US accounts have no lock (settlement does not restrict selling).  Paper accounts never consult a broker yd.
#pragma once

#include "engine/engine_context.hpp"

#include <map>
#include <optional>
#include <string>

namespace gt::engine {

using YdMap = std::map<std::string, std::optional<Shares>>;

// Broker yd_quantity per (upper-case) symbol; nullopt = unknown / not applicable (US, paper, before 08:00, no data).
const std::optional<YdMap>& tw_yd_map(EngineContext& ctx, bool force = false);
// Today's SELL fills + the unfilled remainder of every working SELL of `symbol` across every owner.
// P2-12: committed_sells_today_checked returns nullopt on DB read failure so callers fail closed instead of undercounting!
std::optional<Shares> committed_sells_today_checked(EngineContext& ctx, const std::string& symbol);
Shares committed_sells_today(EngineContext& ctx, const std::string& symbol);
struct BrokerSellCapResult {
    enum class Status : std::uint8_t { Confirmed = 0, Unavailable = 1, Error = 2 };
    Status status{Status::Unavailable};
    Shares cap;
};
// M05: explicit status distinguishes DB read errors (Error -> fail closed 0) from broker unavailability (Unavailable).
BrokerSellCapResult broker_sell_cap_status(EngineContext& ctx, const std::string& symbol, bool force = false);
// max(yd - committed today, 0); nullopt when the broker did not report a yd for the symbol.
std::optional<Shares> broker_sell_cap(EngineContext& ctx, const std::string& symbol, bool force = false);
// Red-team P2-6 + CRO-P2-02: Unit.Share odd-lot yd truncation detection & full-ledger verified override.
bool odd_lot_yd_truncation_suspect(EngineContext& ctx, const std::string& symbol, Shares local_free);
std::optional<Shares> tw_verified_odd_lot_yd_override(EngineContext& ctx, const std::string& symbol, Shares broker_yd);

struct SellLockReport {
    std::string symbol;
    Shares held;                       // the owner's local shares
    Shares t0_locked;                  // bought today (TW)
    Shares reserved;                   // working SELL orders / in-flight tiers / queued SELL intents of the owner
    Shares local_free;                 // held - t0 - reserved
    std::optional<Shares> broker_yd;   // nullopt = unknown
    Shares committed_today;
    std::optional<Shares> broker_cap;  // nullopt = no broker cap
    bool odd_lot_truncation{false};
    Shares sellable;                   // what may be sold right now
};

SellLockReport bot_sell_lock(EngineContext& ctx, const storage::BotConfig& bot, const std::string& exclude_comp_id = {});
SellLockReport manual_sell_lock(EngineContext& ctx, const std::string& symbol, const std::string& exclude_comp_id = {});
// The account-market wording for a SELL of `requested` shares beyond `r.sellable` ("" when it fits).
std::string sell_lock_reason(const AccountProfile& p, const SellLockReport& r, Shares requested);
// TW: true when the shortfall is (at least partly) today's buys -> the intent waits for the next 08:30.
bool sell_waits_for_next_session(const AccountProfile& p, const SellLockReport& r, Shares requested);

}  // namespace gt::engine
