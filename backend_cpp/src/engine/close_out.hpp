// GridTrader route C - M4-A session close-out & vanished orders (p0_guards.py _order_session_date /
// _order_session_closed / _expire_order_after_close / _run_session_closeout / _closeout_on_cancel_request /
// _detect_intraday_vanish and the cross-day rollover check of sync_broker_orders).
//
//   close-out   a DAY / ROD order whose own regular session closed 120 s ago (and which existed before that close)
//               is force-synced; a still-working one (submitted / partially filled / unknown at the broker) is
//               closed locally as `expired` (filled part kept, the rest unlocked) - never next-day needs_review.
//               An order ABSENT from the healthy broker list is never expired: no proof of "unfilled at close".
//   vanish      a same-session working order missing from >= 3 healthy polls over >= 120 s -> needs_review (locked);
//               a working order from a previous trading day the broker no longer lists -> needs_review.
//   Nothing here ever cancels or deletes an unresolved order.
#pragma once

#include "broker/broker_types.hpp"
#include "engine/engine_context.hpp"
#include "engine/order_cancel.hpp"

#include <map>
#include <optional>
#include <string>
#include <vector>

namespace gt::engine {

inline constexpr std::int64_t kSessionCloseGraceMs = 120'000;
inline constexpr int kIntradayVanishMinPolls = 3;
inline constexpr std::int64_t kIntradayVanishMinMs = 120'000;

std::optional<core::CivilDate> order_session_date(EngineContext& ctx, const storage::OrderRecord& o);
bool order_session_closed(EngineContext& ctx, const storage::OrderRecord& o);
// M5-Fix P1-B: a needs_review SELL of a bot's Tier-3 exit leg (tp_tier 3) whose own session is a PREVIOUS market day.
// Every TIF is a day order, so it is dead at the broker - only whether it filled before it died is unknown.  Such a
// row never turns an active exit `unknown` and never blocks the protective exit as an "unclear" sibling; the shares
// it might have sold are released only against the broker's verified yd (reservations.hpp free_bot_sell_shares).
bool stale_exit_review_row(EngineContext& ctx, const storage::OrderRecord& o);
EngineEvent expire_order_after_close(EngineContext& ctx, storage::OrderRecord& o, const std::string& broker_note);
std::vector<EngineEvent> run_session_closeout(EngineContext& ctx);
// After the close a cancel request verifies + expires instead (confirmed, pending, failed); nullopt = not applicable.
std::optional<CancelResult> closeout_on_cancel_request(EngineContext& ctx, const storage::OrderRecord& rec);
std::optional<EngineEvent> detect_intraday_vanish(EngineContext& ctx, storage::OrderRecord& o, bool present, bool same_session);
// Step 3 of sync_broker_orders: vanish detection + cross-day rollover needs_review + stale tentative finalisation.
std::vector<EngineEvent> detect_vanished_orders(EngineContext& ctx,
                                                const std::map<std::string, broker::BrokerTradeStatus>& updates);
std::vector<EngineEvent> detect_vanished_orders_multi(
    EngineContext& ctx, const std::map<std::string, std::vector<broker::BrokerTradeStatus>>& updates_multi);

}  // namespace gt::engine
