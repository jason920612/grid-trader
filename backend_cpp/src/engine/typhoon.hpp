// GridTrader route C - M4-B Taiwan typhoon / unexpected exchange closure guard (p0_guards.py open facts:
// _apply_market_open_facts / _update_tw_market_open_facts / _register_tw_market_closure / _recover_tw_market_closure /
// _roll_forward_queued_reservations / _restore_reservations_rolled_by_closure / _cancel_working_orders_for_closure /
// _record_closure_roll, market_hours.decide_tw_market_open_state).
//
// Open facts beat the static calendar (live / broker-simulation TW accounts whose broker reports open evidence):
//   gate      08:30-09:00 an order may rest only once today's contract refresh is seen; 09:00-13:30 nothing executes
//             until today's open is CONFIRMED (a real tick after 09:00 or a snapshot showing today's volume): a typhoon
//             day looks like RTH on the calendar.  Applied as the EngineContext session overlay (state only, no I/O).
//   closed    registered ONLY with a HEALTHY broker AND an explicit "no trade today" market-activity probe after 09:05
//             (decide_tw_market_open_state): a disconnected / restarting broker never closes a real trading day.  Then
//             the day is an observed closure (shared calendar: no trading AND no settlement, T+2 skips it), every
//             queued reservation is rolled - untouched - to the next real trading day (recorded for an undo), and every
//             order sent for that day is cancelled (manual intents are re-queued only once the cancel is terminal,
//             without consuming an intent day: intents.hpp roll_closure_cancelled_order).
//   paused    while today's open is not confirmed (pending) or the day is closed, the session close-out does NOT expire
//             that day's orders and no intent day is consumed (closeout_paused_for).
//   undo      a closure observed by mistake (broker outage / restart) is reverted the moment a real print or a snapshot
//             proves trading: calendar restored, the rolled reservations put back on today (only those still queued for
//             the date the closure moved them to), the session executes again.
#pragma once

#include "core/civil_time.hpp"
#include "engine/engine_context.hpp"

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace gt::engine {

inline constexpr const char* kObservedClosuresKv = "observed_twse_closures";
inline constexpr const char* kClosureRolledKvPrefix = "tw_closure_rolled:";
// M4-Fix-2 P1-15: the observed open / closure of every recent Taipei date {"YYYY-MM-DD": "open"|"closed"} (newest
// kTwOpenFactsKeep dates), so a restart after 13:30 still knows today WAS a confirmed open day.
inline constexpr const char* kTwOpenFactsKv = "tw_open_facts";
inline constexpr std::size_t kTwOpenFactsKeep = 60;

// Live / sim TW account whose broker can report open evidence (paper never).
bool tw_open_facts_applicable(EngineContext& ctx);
// Installs the session overlay + loads this ledger's persisted observed closures into the shared calendar.
void install_typhoon_guard(EngineContext& ctx);
// The overlay itself (state only): pre-open needs today's contract refresh, RTH needs today's confirmed open.
void apply_market_open_facts(EngineContext& ctx, market::MarketSessionInfo& session);

bool is_observed_closure(EngineContext& ctx, const core::CivilDate& d);
// Monitor step: refresh the open evidence, decide open / closed / pending, register or revert a closure.
std::vector<EngineEvent> update_tw_market_open_facts(EngineContext& ctx);
std::vector<EngineEvent> register_tw_market_closure(EngineContext& ctx, const core::CivilDate& day, const std::string& why);
std::vector<EngineEvent> recover_tw_market_closure(EngineContext& ctx, const core::CivilDate& day, const std::string& why);

// (rolled count, next trading date ISO)
std::pair<std::int64_t, std::string> roll_forward_queued_reservations(EngineContext& ctx, const core::CivilDate& closed_day);
std::int64_t restore_reservations_rolled_by_closure(EngineContext& ctx, const core::CivilDate& day);
std::pair<std::vector<EngineEvent>, std::int64_t> cancel_working_orders_for_closure(EngineContext& ctx, const core::CivilDate& day);
void record_closure_roll(EngineContext& ctx, const core::CivilDate& day, const std::string& comp_id, const std::string& prev_target,
                         const std::string& prev_scheduled, const std::string& next_iso);
core::CivilDate next_tw_trading_date(EngineContext& ctx, const core::CivilDate& after);
// True while the session close-out must not expire orders of `session_date` (open not confirmed / closure).
// M4-Fix-2 P1-15: once the session is over (>= 13:30 Taipei) a date with NO open / closed record but with this
// ledger's broker-accepted working orders or fills of that date is confirmed open (recorded + persisted), so the
// close-out runs and resting legs (incl. a Tier-3 exit) are never left to vanish into NeedsReview the next morning.
bool closeout_paused_for(EngineContext& ctx, const core::CivilDate& session_date);
// The ledger evidence above: a fill booked for `day`, or a working order the broker accepted for `day`.
bool ledger_shows_tw_session_activity(EngineContext& ctx, const core::CivilDate& day);

}  // namespace gt::engine
