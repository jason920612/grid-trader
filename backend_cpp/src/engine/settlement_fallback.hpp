// GridTrader route C - Bank-grade ledger-compensated settlement fallback.
//
// When the broker's settlements() endpoint fails (e.g. SinoPac US GTRADE 502 outage or null payload) while
// account_balance(), list_all_trades(), list_positions(), and local SQLite ledger are ALL healthy and consistent,
// this module verifies strict 4-pillar eligibility before allowing read/buy-gate/withdrawable/reconcile/deficit-ack
// (and US prefunded two-probe auto-sync) to compute settled net cash from broker balance + local ledger.
//
// Strict fail-closed invariants:
//   1. FORBIDDEN on malformed non-empty settlement payloads (settlement_payload_malformed == true).
//   2. FORBIDDEN when broker is unhealthy, recovery is incomplete, or any corrupt/Unknown/NeedsReview row exists.
//   3. FORBIDDEN when list_all_trades() fails or reports any untracked working/filled trade, unbooked fill qty,
//      fractional fill, or broker-working vs local-terminal divergence (except verified post-close DAY/ROD orders
//      locally marked Expired whose broker list_trades() row remains Submitted/PartiallyFilled overnight with matching qty).
//   4. FORBIDDEN when list_positions() fails or reports any integer or fractional mismatch vs local holdings.
//   5. FORBIDDEN for non-prefunded (post-settlement, e.g. TW T+2) accounts or when buy_settlements_prefunded lacks total_cash.
//   6. FORBIDDEN during US pre-open T+0 sell credit ambiguity windows (t0_sell > 0) or unexplained buying_power holds.
//   7. Rule 6 active recovery: never marks balance as officially verified; caller keeps 30s settlements() re-probing.
#pragma once

#include "broker/broker_types.hpp"
#include "engine/engine_context.hpp"
#include "engine/reservations.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace gt::engine {

struct PositionMatchResult {
    Json mismatches = Json::array();
    std::size_t checked{0};
};

// Single source of truth for comparing local holdings (bots + manual_positions + custom_etfs) against broker positions,
// including exact fractional remainder detection. Shared by reconcile.cpp and settlement_fallback.cpp.
PositionMatchResult compute_position_mismatches(const std::vector<storage::BotConfig>& bots,
                                                const std::vector<storage::ManualPosition>& manuals,
                                                const std::vector<storage::CustomEtf>& etfs,
                                                const std::vector<broker::BrokerPosition>& positions);

struct SettlementFallbackOptions {
    SettlementFallbackOptions() = default;
    SettlementFallbackOptions(bool fresh_positions, bool fresh_trades,
                              std::optional<bool> pre_matched = std::nullopt,
                              std::size_t pre_checked = 0) noexcept
        : force_fresh_positions(fresh_positions),
          force_fresh_trades(fresh_trades),
          prefetched_positions_matched(pre_matched),
          prefetched_positions_checked(pre_checked) {}

    bool force_fresh_positions{false};
    bool force_fresh_trades{false};
    // Optional pre-fetched position-match verdict from reconcile_positions_unrecorded() to avoid duplicate RPCs.
    std::optional<bool> prefetched_positions_matched;
    std::size_t prefetched_positions_checked{0};
    // Optional pre-fetched broker RPC snapshots collected OUTSIDE LedgerDb::mutex_ (D06-P1-01).
    bool has_prefetched_rpc{false};
    bool prefetched_incomplete_batch{false};
    std::optional<std::int64_t> prefetched_session_gen;
    std::optional<std::vector<broker::BrokerTradeStatus>> prefetched_trades;
    std::optional<std::vector<broker::BrokerPosition>> prefetched_positions;
};

struct SettlementFallbackVerdict {
    bool allowed{false};
    std::size_t positions_checked{0};
    std::size_t trades_checked{0};
    std::string reason;  // empty when allowed; scrubbed diagnostic when blocked
};

SettlementFallbackVerdict evaluate_settlement_fallback(EngineContext& ctx, const broker::BrokerAccountBalance& bal,
                                                       const SettlementFallbackOptions& opt = {});

// Detects bank-maintenance zeroed balance responses (available == 0 && total == 0) that contradict either:
//   (a) non-trivial local cash (> max(tol, $25)) or unsettled buy obligations (> tol) when !settlement_verified, OR
//   (b) broker-confirmed non-zero pending buy payable (> tol) on a prefunded account when settlement_verified == true.
std::optional<std::string> detect_suspected_zero_balance_maintenance(EngineContext& ctx,
                                                                     const broker::BrokerAccountBalance& bal,
                                                                     Money local_cash,
                                                                     Money verified_or_unsettled_payable,
                                                                     Money tol);

// Updates BalanceCache + emits throttled Warn: settlement_unverified for suspected bank-maintenance 0.00 responses so
// monitor.cpp maintains 30s Rule 6 recovery probing and clears cleanly once the bank API restores real balances.
void mark_zero_balance_maintenance_unverified(EngineContext& ctx, const broker::BrokerAccountBalance& bal,
                                              const std::string& reason);

// CRO-P3-01: Checks whether a settlement_verified == true balance is a 0.00/0.00 bank-maintenance contradiction
// BEFORE seed_live_balance_cache / absorb_post_snap_from_balance can run on avail=0.00.
std::optional<std::string> reject_verified_zero_balance_maintenance(EngineContext& ctx,
                                                                      const broker::BrokerAccountBalance& bal);

// Unified post-eval gate shared across cash_gate, cash_withdrawable, and cash_sync: validates Criterion (b) when
// settlement_verified == true, or check_us_fallback_hold_within_tol when using_fallback == true.
std::optional<std::string> validate_balance_maintenance_or_fallback_hold(
    EngineContext& ctx, const storage::AppSettings& s, const broker::BrokerAccountBalance& bal, Money local_cash,
    Money verified_payable, Money effective_payable, Money unposted_sell, const ReservationExclusions& cur_ex,
    const BuyReservations& cur_res, Money tol, bool using_fallback, bool read_only = false);

// Shared verified statutory BP earmark for overnight post-close Expired DAY/ROD BUY orders that SinoPac still
// lists as Submitted/PartiallyFilled in list_all_trades(). Returns 0 immediately when no excess earmark gap
// exists or when broker trades do not confirm a 1:1 match. Cached up to 60s per (session_gen, bal_gen).
Money us_verified_stale_expired_buy_earmark(EngineContext& ctx, const storage::AppSettings& s,
                                            const broker::BrokerAccountBalance& bal, Money broker_open_res,
                                            Money pending_sell_credit = Money{});

// SinoPac US H-account 0.15% statutory earmark headroom across at-broker open BUYs AND all unsettled US BUY fills
// (settle > today NY includes limit_price spread; settle == today NY pre-open grants fee-rate diff on filled cost only).
Money us_unsettled_buy_bp_headroom(EngineContext& ctx, const storage::AppSettings& s,
                                   const ReservationExclusions& ex = {});

// Symmetric unexplained buying_power divergence on US prefunded accounts during settlement fallback:
//   max(raw_tot + sell_credit - raw_avail - (broker_open + effective_payable + unsettled_bp_headroom), 0)
//   and max(raw_avail - (raw_tot + sell_credit), 0).
// Catches both external buy/loss holds AND external unrecorded sell credits.
Money us_fallback_unexplained_hold(EngineContext& ctx, const storage::AppSettings& s, const BuyReservations& full_res,
                                   const broker::BrokerAccountBalance& bal, Money effective_payable,
                                   Money sell_credit = Money{});

// Shared hard gate for buy_cash_gate, compute_safe_withdrawable, and build_cash_report when in settlement fallback:
// computes full (un-excluded) reservations if `cur_ex` excluded anything, computes sell_credit = receivable +
// unposted_sell, and enforces us_fallback_unexplained_hold(...) <= tol. Clears settlement_fallback_active and returns
// a human-readable diagnostic message on violation.
std::optional<std::string> check_us_fallback_hold_within_tol(EngineContext& ctx, const storage::AppSettings& s,
                                                             const broker::BrokerAccountBalance& bal,
                                                             Money effective_payable, Money unposted_sell,
                                                             const ReservationExclusions& cur_ex,
                                                             const BuyReservations& cur_res, Money tol,
                                                             bool read_only = false);

}  // namespace gt::engine
