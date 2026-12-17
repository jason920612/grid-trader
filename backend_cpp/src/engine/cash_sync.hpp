// GridTrader route C - M4-A settlement cash reconciliation & broker cash sync (the cash half of
// strategy_engine.py reconcile_positions, _apply_verified_broker_balance_sync_locked, apply_broker_cash_sync,
// sync_broker_balance_to_pools).
//
//   report  broker total (+ T+1 / T+2 net pending settlement) vs local broker cash + skimmed pool; the adjusted diff
//           credits unposted local SELL fills and debits unposted local BUY fills on the exact settlement calendars;
//           `unverified` settlements never produce a false mismatch (the balance is kept as unverified for the gate).
//   auto    the local cash is aligned to the broker ONLY with auto_sync_broker_cash (or a brand-new empty live
//           account) AND zero open / needs_review orders AND verified settlements AND zero pending payables /
//           receivables AND zero unsettled local fills.
//   manual  sync refuses while orders are open, settlements are unverified / pending, or local fills are unposted;
//           an UPWARD sync additionally waits +1 business day + 10 calendar days after the last local BUY fill.
#pragma once

#include "broker/broker_types.hpp"
#include "engine/engine_context.hpp"

#include <cstdint>
#include <optional>
#include <string>

namespace gt::engine {

// Builds (and stores in ctx.last_cash_report()) the cash report; may auto-sync the pools.
CashReport build_cash_report(EngineContext& ctx, const storage::AppSettings& s, std::size_t open_orders,
                             std::size_t needs_review,
                             std::optional<bool> prefetched_positions_matched = std::nullopt,
                             std::size_t prefetched_positions_checked = 0);
Json apply_verified_balance_sync(EngineContext& ctx, const broker::BrokerAccountBalance& bal,
                                 std::optional<std::uint64_t> expected_gen, bool allow_confirm_if_other_pools_zero,
                                 bool manual_bank_sync, bool confirm_tw_t0_settled = false);
Json apply_broker_cash_sync(EngineContext& ctx, bool confirm_tw_t0_settled = false);
Json sync_broker_balance_to_pools(EngineContext& ctx, bool confirm_tw_t0_settled = false);
// Read-only safe withdrawable bank cash (deducting payables, open buy reservations, and separately showing bot reserves).
Json compute_safe_withdrawable(EngineContext& ctx, bool force_refresh = false);
// Strictly downward live cash alignment when broker net cash < local expected (e.g. external bank withdrawal).
Json acknowledge_cash_deficit(EngineContext& ctx, const std::string& reason, bool reduce_total_capital,
                              const std::string& idempotency_key, bool deduct_skimmed_first = false,
                              bool* out_replayed = nullptr, std::vector<EngineEvent>* out_synced_events = nullptr,
                              bool confirm_tw_t0_settled = false);
// TW monthly-rebate T+2 fee-gap state & consumption (implemented in tw_fee_rebates.cpp).
struct TwFeeRebateState {
    std::map<std::string, Money> budget_by_date;
    std::map<std::string, Money> absorbed_by_date;
    bool kv_corrupt{false};
};
TwFeeRebateState load_tw_fee_rebate_state(EngineContext& ctx, const storage::AppSettings& s,
                                          const broker::BrokerAccountBalance* bal = nullptr, bool past_only = false);
void mark_past_tw_fee_rebates_absorbed(EngineContext& ctx, const storage::AppSettings& s);
bool consume_tw_fee_rebate_budget(EngineContext& ctx, Money shortfall, const TwFeeRebateState& st);
// D01-P2-04: consume up to `downward_alignment` from TW live monthly-rebate absorption budget inside an active DB txn.
void mark_tw_fee_rebate_absorbed_up_to(EngineContext& ctx, const storage::AppSettings& s, Money downward_alignment);
// Shared resting-order sync & TW T=0 settlement confirmation helpers (implemented in tw_settlement.cpp).
struct RestingSyncPolicy {
    bool allow_safe_sell{false};
    bool allow_safe_buy{false};
};
RestingSyncPolicy resting_sync_policy(EngineContext& ctx, const broker::BrokerAccountBalance& bal);
bool tw_resting_sync_allowed(const EngineContext& ctx, const broker::BrokerAccountBalance& bal);
bool is_tw_resting_order_safe(const storage::OrderRecord& o);
bool is_tw_resting_order_safe(EngineContext& ctx, const storage::OrderRecord& o);
bool has_blocking_post_snap(EngineContext& ctx, bool allow_tw_resting, const std::vector<storage::OrderRecord>& open_orders,
                            std::string* out_detail = nullptr);
bool recheck_tw_resting_orders_after_balance(EngineContext& ctx, const broker::BrokerAccountBalance& bal,
                                             std::uint64_t gen_before, std::string* out_err = nullptr);
bool validate_tw_t0_manual_confirm(EngineContext& ctx, const broker::BrokerAccountBalance& bal,
                                   std::string* out_err = nullptr);
bool confirm_tw_t0_settlement_manually(EngineContext& ctx, const broker::BrokerAccountBalance& bal,
                                       std::string* out_err = nullptr);
Money tw_local_fee_gap(EngineContext& ctx, const storage::AppSettings& s, const std::string& exclude = {});
Money tw_unabsorbed_fee_rebate_headroom(EngineContext& ctx, const storage::AppSettings& s,
                                        const broker::BrokerAccountBalance* bal = nullptr);
std::string tw_t0_unconfirmed_message(const EngineContext& ctx, bool for_deficit_ack);

}  // namespace gt::engine
