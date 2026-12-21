// GridTrader route C - M4-B shared grid-bot rules (strategy_engine.py / p0_guards.py / p1_intents.py helpers used by
// every M4-B module): pause / exit-only / back-off predicates, user holds, the Tier 3 stop line, remaining leg
// shares, the quote gates and exact fixed-point price scaling.
//
// Quote gates (fail closed):
//   tradable        paper: price > 0 and not halted.  Broker accounts: a fresh broker / Yahoo quote (never an override,
//                   a TWSE MIS display quote, a static snapshot or a stale print); with require_rth_ready the
//                   quote must carry today's regular-session open (rth_session_ready).
//   exit tradable   tradable, or - RTH, broker account, broker source - an "old" quote while the broker stream is alive
//                   and the contract is today's (locked limit-down / illiquid symbol: exits keep working).
//   eval price      US triggers use the REGULAR-session print only (never extended / overnight ticks); TW the last
//                   trade.
#pragma once

#include "engine/engine_context.hpp"
#include "market/feeds/feed_types.hpp"
#include "market/session_info.hpp"

#include <optional>
#include <string>
#include <vector>

namespace gt::engine {

inline constexpr Ratio kExitSlipPct = Ratio::from_raw(50'000'000);           // 0.5 % (p1_intents.EXIT_SLIP_PCT)
inline constexpr std::int64_t kExitRepriceCooldownMs = 45'000;               // EXIT_REPRICE_COOLDOWN_SEC
inline constexpr std::int64_t kManualIntentMaxDays = 30;                     // MANUAL_INTENT_MAX_DAYS
inline constexpr Ratio kCashDividendMinRatio = Ratio::from_raw(80'000'000);  // CORP_CASH_DIV_MIN_RATIO 0.80

// Bot / compensation status changes through the core::can_transition whitelist (bot: false = refused, unchanged;
// compensation: throws IllegalTransition, rolling an enclosing LedgerDb::atomic() back).
bool bot_transition(storage::BotConfig& b, core::BotStatus to) noexcept;
void comp_transition(storage::QueuedCompensationOrder& c, core::CompStatus to);

[[nodiscard]] bool is_unclear(core::OrderStatus s) noexcept;  // pending_submit / unknown / needs_review / cancel_pending
[[nodiscard]] bool any_unclear(const std::vector<storage::OrderRecord>& orders) noexcept;
[[nodiscard]] bool bot_paused(const storage::BotConfig& b) noexcept;              // is_paused || status == paused
[[nodiscard]] bool is_exit_only_cooldown(const storage::BotConfig& b) noexcept;   // paused by auto_reject_cooldown
// P1-2: ClassicGrid paused while waiting for edit cancels keeps TP/SL exit protection active (event + poll + subs).
[[nodiscard]] bool is_classic_grid_wait_edit_exit_eligible(const storage::BotConfig& b) noexcept;
[[nodiscard]] bool iso_in_future(EngineContext& ctx, const std::optional<std::string>& iso);
[[nodiscard]] bool in_buy_backoff(EngineContext& ctx, const storage::BotConfig& b);
[[nodiscard]] bool in_sell_backoff(EngineContext& ctx, const storage::BotConfig& b);
[[nodiscard]] bool on_user_hold(const std::optional<std::string>& hold_date, const market::MarketSessionInfo& s);
void clear_user_holds(storage::BotConfig& b);
// P0-1 / P0-2: Tier 3 repricing flags (clear_attempts also clears the cooldown; preserve_anchor keeps the anchor).
bool reset_tier3_reprice_state(storage::BotConfig& b, bool clear_attempts, bool preserve_anchor);

// round(trailing_high x (1 - trailing_stop_pct / 100), 2)
[[nodiscard]] Px stop_line(const storage::BotConfig& b);
// p x (1 +/- pct / 100) rounded ONCE to 1e-4 with `mode` (exact rational).
[[nodiscard]] Px scale_pct(Px p, Ratio pct, bool up, core::Round mode = core::Round::HalfEven);
// p x num / den (exact, one rounding).
[[nodiscard]] Px mul_px(Px p, std::int64_t num, std::int64_t den, core::Round mode = core::Round::HalfEven);
// ((a - b) / b) x 100 rounded to 2 dp (0 when b <= 0), as a Ratio percent value.
[[nodiscard]] Ratio pct_diff_2dp(Px a, Px b);

[[nodiscard]] Shares remaining_tranche_shares(EngineContext& ctx, const storage::BotConfig& bot, const storage::TrancheState& tr);
[[nodiscard]] Shares remaining_tier_shares(EngineContext& ctx, const storage::BotConfig& bot, const storage::TakeProfitTierState& t,
                                           const std::string& exclude_order_id = {});
[[nodiscard]] bool has_queued_comp_for_leg(EngineContext& ctx, const std::string& bot_id, core::Action action,
                                           storage::LegType leg_type, std::int64_t leg_index);
// TW whole lots + odd remainder (allow_odd = false keeps whole lots only); US one leg.
[[nodiscard]] std::vector<Shares> tw_legs(EngineContext& ctx, Shares qty, bool allow_odd);
// _first_optimal_leg_qty: TW the largest valid atomic quantity (<= 499 lots or 1..999); US qty.
[[nodiscard]] Shares first_leg_qty(EngineContext& ctx, Shares qty);
[[nodiscard]] storage::TifType default_tif(EngineContext& ctx) noexcept;  // TW ROD, US DAY

std::optional<feeds::Quote> safe_quote(EngineContext& ctx, const std::string& symbol);
[[nodiscard]] std::string quote_market_date(EngineContext& ctx, std::int64_t ts_utc_ms);
[[nodiscard]] bool quote_tradable(EngineContext& ctx, const feeds::Quote& q, bool require_rth_ready);
[[nodiscard]] bool quote_exit_tradable(EngineContext& ctx, const feeds::Quote& q, const market::MarketSessionInfo& s);
[[nodiscard]] bool quote_usable_for_valuation(EngineContext& ctx, const feeds::Quote& q);
[[nodiscard]] bool quote_usable_for_offhours(EngineContext& ctx, const feeds::Quote& q);
// US only: the print is a regular-session, fresh, non-extended tick that may fire a software trigger.  Live / sim:
// source == ShioajiUs (M5-Fix P1-E: never a Yahoo / static fallback) AND session RTH + executable AND
// feeds::quote_trigger_grade (stream tick / fresh verified snapshot, rth_session_ready, !stale, !halted, !simtrade) AND
// quote_tradable(require_rth_ready).  Paper: price > 0 and not halted (unchanged: Yahoo stays trigger-grade).
[[nodiscard]] bool us_rth_trigger_ok(EngineContext& ctx, const feeds::Quote& q, const market::MarketSessionInfo& s);
// M4-Fix-2 P1-13: true for a live / sim US account (the accounts whose trigger STATE is gated by the trigger grade).
[[nodiscard]] bool us_live_trigger_gated(EngineContext& ctx);
// M4-Fix-2 P1-13: the ONE strict trigger-grade flag for trigger STATE transitions (trailing exit armed <-> exiting,
// proximity staging / withdrawal): live / sim US -> us_rth_trigger_ok; TW and paper accounts -> true (unchanged).
[[nodiscard]] bool us_trigger_grade(EngineContext& ctx, const feeds::Quote& q, const market::MarketSessionInfo& s);
// CRO-P1-03: exit/thin-stock counterparts allowing verified same-day US RTH ShioajiUs quotes when broker quote_liveness
// confirms channel health (prevents 61s no-print deadlocks on stop-loss, trailing exit, SL chase, and ETF/manual sells).
[[nodiscard]] bool us_exit_trigger_ok(EngineContext& ctx, const feeds::Quote& q, const market::MarketSessionInfo& s);
[[nodiscard]] bool us_exit_trigger_grade(EngineContext& ctx, const feeds::Quote& q, const market::MarketSessionInfo& s);
// AUD-P1-05: thin-stock US RTH buy trigger (ShioajiUs live stream <= 15m, never Yahoo fallback / extended hours).
[[nodiscard]] bool us_buy_trigger_ok(EngineContext& ctx, const feeds::Quote& q, const market::MarketSessionInfo& s);
[[nodiscard]] bool us_buy_trigger_grade(EngineContext& ctx, const feeds::Quote& q, const market::MarketSessionInfo& s);
[[nodiscard]] bool us_thin_rth_tradable(EngineContext& ctx, const feeds::Quote& q, const market::MarketSessionInfo& s);
// CRO-P1-02: TW 08:30-09:00 pre-open auction accepts LMT+ROD orders before 09:00 first print using today's fresh
// contract reference price (matching comp_exec.cpp), instead of blocking on yesterday's Snapshot.ts.
[[nodiscard]] std::optional<Px> tw_preopen_lmt_reference(EngineContext& ctx, const std::string& sym,
                                                         const feeds::Quote& q, const market::MarketSessionInfo& s);
// D12-F2 (P1-4): TW disposition match-interval aware max quote age (>= 15m; e.g. 25m for 20m auction) and RTH LMT
// reference decoupled from per-symbol last-print timestamp (live L1/L2 BBO or TW fresh contract + open channel proof).
[[nodiscard]] std::int64_t tw_quote_max_age_ms(EngineContext& ctx, const std::string& sym,
                                               const market::MarketSessionInfo& s);
[[nodiscard]] std::optional<Px> rth_lmt_fallback_reference(EngineContext& ctx, const std::string& sym,
                                                           const feeds::Quote& q, const market::MarketSessionInfo& s);

// The leg description used in events ("B1" / "TP2").
[[nodiscard]] std::string leg_name(storage::LegType t, std::int64_t index);
// Throttled emit + push (900 s default) keyed in RuntimeState::notify_last_mono; nullopt when suppressed.
std::optional<EngineEvent> emit_throttled(EngineContext& ctx, const std::string& key, EngineEvent ev,
                                          std::int64_t throttle_ms = 900'000, bool push = true);

}  // namespace gt::engine
