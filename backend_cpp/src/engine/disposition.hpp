// GridTrader route C - M4-B Taiwan disposition stocks (處置股; p1_intents.py _disposition / _disposition_blocks_buy /
// _ensure_disposition_sell_reserve / _sync_bot_disposition_hold / _exit_reprice_cooldown_sec, broker StockInfo v2).
//
//   detect      broker->get_disposition_info (TW only): active = level > 0 or a prepay ratio.  A failed lookup is "no
//               disposition" (Python parity; the exchange's prepay rejection is then classified and backed off).
//   buys        a disposition stock that needs prepayment for the quantity HOLDS every new bot buy (exit-only): the
//               bot's working BUY orders are pulled, disposition_buy_hold is set (one notification), the intent is
//               kept (tranches stay waiting, queued intents keep their row) and NOTHING ever calls reserve_earmarking.
//   sells       before a SELL that needs prepayment, reserve_stock(symbol, missing) pre-collects (圈券) exactly what is
//               not yet reserved today (sold + working today + this order - already reserved); persisted per Taipei
//               day in kv `disposition_reserved_today`.  A failed reservation never sends the order.
//   resume      once the disposition ended (or no longer needs prepayment) the hold is cleared automatically and the
//               bot re-places its buys (one notification).
//   exits       the protective-exit chase waits the disposition matching interval between re-prices.
#pragma once

#include "engine/engine_context.hpp"

#include <map>
#include <optional>
#include <string>
#include <vector>

namespace gt::engine {

inline constexpr const char* kDispReservedKv = "disposition_reserved_today";

std::optional<broker::DispositionInfo> disposition_info(EngineContext& ctx, const std::string& symbol);
bool disposition_blocks_buy(EngineContext& ctx, const std::string& symbol, Shares quantity);
std::int64_t exit_reprice_cooldown_ms(EngineContext& ctx, const std::string& symbol);

struct ReserveResult {
    bool ok{true};
    std::string message;
    Shares reserved_now;  // shares reserve_stock was asked for by this call
};
ReserveResult ensure_disposition_sell_reserve(EngineContext& ctx, const std::string& symbol, Shares quantity);
struct DispPendingReconcileResult {
    bool resolved{false};
    bool had_pending{false};
    Shares broker_reserved;
    std::string status;   // "none" | "confirmed" | "rejected" | "cleared_prepared" | "cleared_operator" | "still_pending" | "broker_unavailable"
    std::string message;
};
// H24: explicit live-broker reconciliation & operator resolution for stuck disposition pending reserves.
DispPendingReconcileResult reconcile_disposition_pending_reserve(EngineContext& ctx, const std::string& symbol,
                                                                 bool confirm_not_reserved = false);
// M4-Fix-2 P1-21 + P3-01: clean user-facing disposition reserve failure text (no internal SDK identifier).
inline std::string disposition_reserve_failed_text(const std::string& symbol, const std::string& why) {
    return symbol + " 為處置股，賣出前預收券失敗，委託未送出：" + why;
}
std::map<std::string, Shares> load_disp_reserved(EngineContext& ctx);
void save_disp_reserved(EngineContext& ctx, const std::map<std::string, Shares>& m);

// Sets / clears bot.disposition_buy_hold (saved) and emits disposition_buy_hold / disposition_buy_resumed once.
std::optional<EngineEvent> sync_bot_disposition_hold(EngineContext& ctx, storage::BotConfig& bot, bool blocked);
// Monitor step: every TW bot whose symbol needs prepayment for its next buy is switched to exit-only (working BUY
// orders of the bot cancelled, hold set); a bot whose disposition ended resumes buying.
std::vector<EngineEvent> sync_disposition_holds(EngineContext& ctx);

}  // namespace gt::engine
