// GridTrader route C - M4-A anti-default buying-power hard gate (strategy_engine.py _evaluate_buy_cash_gate,
// _compute_live_balance_bounds, _get_live_broker_balance_cached, _seed_live_balance_cache,
// _get_recent_unsettled_fill_cashflows_usd and the throttled block / recovery alerts).
//
//   local bound   pools.broker_cash - every BUY reservation (reservations.hpp)
//   paper /       local bound only (the simulated pools ARE the money; SinoPac simulation balances are never
//   simulation    consulted)
//   real money    ALSO the live broker balance: effective free = min(local, broker available, broker total) after
//                 skimmed cash, unconfirmed reservations, broker T+1 / T+2 payables AND local BUY fills the broker has
//                 not posted yet (exact per-fill settlement calendars); a confirmed negative balance is $0; an
//                 unverifiable balance / settlement list fails CLOSED in strict mode; a material shortfall
//                 (< -max(tol, 25, 0.1 %)) hard-locks buys (`cash_mismatch`) when block_buy_on_cash_mismatch.
//   buffer        buy_cash_buffer_pct is applied to the required net amount.
// The gate NEVER evaluates a SELL: exits, take-profits and stop-losses always pass (OrderGateway only calls it for
// BUY orders).
#pragma once

#include "engine/engine_context.hpp"
#include "engine/reservations.hpp"
#include "engine/settlement_fallback.hpp"
#include "engine/us_settlement.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace gt::engine {

struct CashGateOptions {
    ReservationExclusions ex;
    bool force_refresh_broker{false};
    bool respect_fail_cache{true};
    std::string symbol;
    bool notify_on_block{false};
    bool read_only{false};
    // M5 hot path: caller (OrderGateway) already computed buy_reservations(ctx, s, ex) on this strand.
    std::optional<BuyReservations> precomputed_reservations;
    // M5-Fix P1-A: a user action whose order origin is an engine leg (the manual one-tap BUY that locks a waiting
    // tranche): its deficit-driven forced refresh is never subject to the internal forced-refresh throttle.
    bool user_initiated{false};
    // Manual Spot / Custom ETF BUY protection: deduct untriggered waiting buy reserve of active bots when
    // settings.protect_active_bot_reserve is enabled (never set for automated bot legs).
    bool reserve_active_bots{false};
};

struct CashGateResult {
    bool allowed{false};
    std::optional<BlockCode> block_code;  // nullopt when allowed
    std::string reason;
    Money required_net;
    Money effective_required;
    Ratio buffer_pct;
    Money local_free;
    std::optional<Money> broker_available;
    std::optional<Money> broker_earmark;
    Money effective_free;
    Money active_bots_waiting;  // untriggered reserve of active bots (inspected when reserve_active_bots is true)
    Money active_bots_reserve;  // amount actually deducted (= active_bots_waiting iff protect_active_bot_reserve)
    bool blocked_only_by_bot_reserve{false};  // true when account cash is sufficient without bot-reserve protection
    std::string balance_source;  // paper | simulated | local_only | live | cached | cached_unverified | unavailable
};

CashGateResult evaluate_buy_cash_gate(EngineContext& ctx, Money required_net, const CashGateOptions& opt = {});

struct TwCombinedPayable {
    // Per-settlement-date union for TW T+2 post-settlement accounts:
    //   statutory:                 sum_d (posted ? max(b_pay[d], max(local_stat[d] - sell[d], 0)) : local_stat[d])
    //   recorded:                  sum_d (posted ? max(b_pay[d], max(local_rec[d] - sell[d], 0))  : local_rec[d])
    //   net_for_reconcile:         per-date reconciled net (broker_net[d] on posted dates, sell - rec on unposted dates)
    //   net_for_reconcile_statutory: V-P0-2 per-date conservative statutory net (min(b_net, sell - stat) on posted dates,
    //                              sell - stat on unposted dates) for acknowledge_cash_deficit without double-deducting
    //                              min(S, B) on netted settlement dates.
    //   unposted_sell_only:        local sell proceeds ONLY on settlement dates NOT already posted in settlement_rows.
    Money statutory;
    Money recorded;
    Money net_for_reconcile;
    Money net_for_reconcile_statutory;
    Money unposted_sell_only;
    bool has_reconcile_net{false};
    bool t0_debit_unconfirmed{false};  // V-P0-01 + V-P1-01: post-10:00 T=0 debit not yet confirmed -> refuse deficit ack
    Money adjusted_broker_payable;
    bool has_adjusted_broker_payable{false};
    Money adjusted_broker_receivable;
    bool has_adjusted_broker_receivable{false};
    Money t0_pending_amount;
    std::string t0_pending_side;  // "pay" | "recv" | ""
    bool t0_before_10{false};
};

// US prefunded settlement helpers moved to us_settlement.hpp.

// D01-P1-02: true if any unabsorbed post_snap BUY entry already has filled shares (full or partial) or is missing in DB.
bool has_unabsorbed_filled_post_snap(EngineContext& ctx);

TwCombinedPayable tw_combined_payable(EngineContext& ctx, const broker::BrokerAccountBalance& bal, Money broker_payable,
                                      bool assume_today_t0_confirmed = false);

// TW reserves the greater of configured fees and statutory settlement commission per exchange order.
Money tw_remaining_buy_reserve(EngineContext& ctx, const storage::OrderRecord& o, Px price,
                               const storage::AppSettings& s, Money* out_gross = nullptr);
Money buy_cash_reserve_net(EngineContext& ctx, Shares qty, Px unit_price, const std::string& symbol,
                           const FeeArgs& fa, const storage::AppSettings& s, Money* out_gross = nullptr);

struct LiveBalanceBounds {
    Money broker_available;
    std::optional<Money> broker_earmark;
    Money effective_free;
    Money effective_broker_total;
    Money cash_diff;
    Money pending_settlement;
    Money effective_payable;
    Money effective_receivable;
};
LiveBalanceBounds compute_live_balance_bounds(const broker::BrokerAccountBalance& b, Money local_free,
                                              Money local_expected_total, Money skimmed, Money all_res, Money unconf_res,
                                              Money recent_buy_fills, Money recent_sell_fills,
                                              std::optional<TwCombinedPayable> tw_payable = std::nullopt,
                                              std::optional<Money> unposted_sell_override = std::nullopt,
                                              Money bp_earmark_headroom = Money{},
                                              std::optional<Money> broker_open_res = std::nullopt,
                                              std::optional<Money> prefunded_payable_override = std::nullopt,
                                              Money stale_expired_bp = Money{},
                                              std::optional<Money> prefunded_receivable_override = std::nullopt,
                                              Money prefunded_t0_receivable = Money{},
                                              Money prefunded_future_payable = Money{},
                                              Money prefunded_future_local_buy = Money{}, TwFeeOverlap tw_overlap = {});

struct DashboardBalanceSnapshot {
    std::optional<Money> broker_available;
    std::optional<Money> effective_free;
};
struct ComputedBalanceEnv {
    LiveBalanceBounds bounds;
    std::optional<std::string> maint_err;
};
std::optional<ComputedBalanceEnv> compute_bounds_for_balance(
    EngineContext& ctx, const storage::AppSettings& s, const broker::BrokerAccountBalance& bal,
    Money local_free, Money local_expected_total, Money skimmed, const BuyReservations& res,
    const ReservationExclusions& ex, Money tol, bool using_settlement_fallback, bool read_only,
    std::optional<Money> precomputed_sell_fills = std::nullopt,
    std::optional<Money> precomputed_buy_fills = std::nullopt,
    const std::map<std::string, Px>* pre_unit_prices = nullptr);
SettlementFallbackOptions prefetch_dashboard_balance_fallback(
    EngineContext& ctx, const storage::AppSettings& s, bool supports_live_balance, bool reservation_degraded);
DashboardBalanceSnapshot evaluate_dashboard_live_balance(
    EngineContext& ctx, const storage::PortfolioSnapshot& snap, const storage::AppSettings& s,
    const BuyReservations& res, bool supports_live_balance, bool reservation_degraded,
    const SettlementFallbackOptions& fb_opt = {}, const std::map<std::string, Px>* pre_unit_prices = nullptr);

// (unsettled BUY net, unsettled SELL net) from order_fills on the exact settlement calendars (paper: 0 / 0).
std::pair<Money, Money> recent_unsettled_fill_cashflows(EngineContext& ctx, std::int64_t buy_extra_business_days = 0,
                                                        std::int64_t buy_extra_calendar_days = 0);

// M5-Fix P1-A (eval_mode = event re-evaluates a cash-blocked BUY on every tick of its symbol):
//   throttle  an engine-internal forced refresh (the cash-deficit / shortfall self-recovery) reaches the broker at most
//             once per kForcedRefreshThrottleMs; inside the window it is an ordinary cached read (30 s TTL + 10 s fail
//             cache: a cache miss still fetches).  A user-initiated refresh (force_refresh_broker) is never throttled.
//   back-off  an engine-originated tranche BUY this gate refused (insufficient_cash / balance_unavailable /
//             cash_mismatch) is not re-submitted for kCashBlockBackoffMs per (bot id, tranche index): no gateway call,
//             no order_blocked event, no broker call.  Cleared at once by invalidate_live_balance_cache (pool patch /
//             withdraw / broker-reported fills and cancels / cash sync) and by every pool write (EngineContext::
//             save_pools: every fill).  Manual one-tap buys and compensations are never backed off.
inline constexpr std::int64_t kForcedRefreshThrottleMs = 10'000;
inline constexpr std::int64_t kCashBlockBackoffMs = 10'000;
[[nodiscard]] bool is_cash_block(BlockCode code) noexcept;
void note_cash_block_backoff(EngineContext& ctx, const std::string& bot_id, std::int64_t leg_index);
[[nodiscard]] bool cash_block_backoff_active(EngineContext& ctx, const std::string& bot_id, std::int64_t leg_index);
void clear_cash_block_backoff(EngineContext& ctx) noexcept;

// Live balance (cached 30 s; failures cached 10 s; an unverified-settlement balance is returned but never cached as
// verified).  Second = source label.  throttle_force: the force is engine-internal (M5-Fix P1-A throttle above).
std::pair<std::optional<broker::BrokerAccountBalance>, std::string> live_balance_cached(EngineContext& ctx, bool force_refresh,
                                                                                         bool read_only,
                                                                                         bool respect_fail_cache,
                                                                                         bool throttle_force = false);
void seed_live_balance_cache(EngineContext& ctx, const broker::BrokerAccountBalance& bal,
                             std::optional<std::uint64_t> expected_gen, bool read_only);
// Absorbs post_snap BUY reservations against observed buying_power drop / earmark increase without marking
// settlements as verified (used by both seed_live_balance_cache and ledger-compensated fallback mode).
void absorb_post_snap_from_balance(EngineContext& ctx, const broker::BrokerAccountBalance& bal);
// Logs structured settlement_unverified (Warn), settlement_fallback_active (Info), and settlement_verified_recovered.
void note_settlement_verification(EngineContext& ctx, const broker::BrokerAccountBalance& bal,
                                  bool fallback_active = false, const std::string& fallback_blocked_reason = {},
                                  std::size_t fallback_positions_checked = 0, std::size_t fallback_trades_checked = 0);
// Also clears the M5-Fix P1-A cash-block back-off (a pool / fill / cancel change may free cash).
void invalidate_live_balance_cache(EngineContext& ctx, bool clear_post_snap = false);
bool supports_live_balance_check(EngineContext& ctx);
bool has_active_cash_deficit_mismatch(EngineContext& ctx);

// Alerts (buy_blocked_insufficient_cash 600 s throttle per symbol:code, buy_cash_recovered 60 s throttle).
void emit_buy_cash_blocked_throttled(EngineContext& ctx, const std::string& symbol, const std::string& reason,
                                     BlockCode code, Money required_net);
void maybe_emit_buy_cash_recovered(EngineContext& ctx, const CashGateResult& gate, const std::string& symbol);
void check_cash_block_recovery_after_pool_change(EngineContext& ctx);
// Called after releasing local BUY reservations (e.g. cancelling queued buy comps): wakes cash-deferred legs /
// clears cash-block backoff and immediately checks whether an active cash_block alert can auto-clear.
void notify_local_buy_reservation_released(EngineContext& ctx) noexcept;

}  // namespace gt::engine
