// GridTrader route C - M4-A tentative fill price correction (strategy_engine.py _apply_tentative_price_correction).
//
// Shioaji first reports a fill at a TENTATIVE price (order price / last deal) and only later the confirmed average
// from the deal details.  The correction re-prices the whole booked fill exactly: order notional / fees, the
// order_fills chunks (pro rata), cash, and - BUY - the cost basis / average cost of the owner (bot or manual
// position), or - SELL - the realized PnL with the skim rule (a loss never skims principal, a correction never
// claws back more than this order skimmed).  One LedgerDb::atomic() transaction.
#pragma once

#include "broker/broker_types.hpp"
#include "engine/engine_context.hpp"

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gt::engine {

struct CorrectionCapture;

// R7-09 + R8-03 + R8-05: ClassicGrid exact per-level cost basis & per-fill level allocation (zero cross-level bleed!).
using CgFillAllocMap = std::map<std::int64_t, std::map<std::int64_t, std::int64_t>>;  // cum_filled_qty -> {lv_idx -> qty}
void record_cg_init_alloc(EngineContext& ctx, const std::string& order_id, const std::map<std::int64_t, std::int64_t>& alloc);
std::map<std::int64_t, std::int64_t> load_cg_init_alloc(EngineContext& ctx, const std::string& order_id);
void record_cg_sell_alloc(EngineContext& ctx, const std::string& order_id, const std::map<std::int64_t, std::int64_t>& alloc);
std::map<std::int64_t, std::int64_t> load_cg_sell_alloc(EngineContext& ctx, const std::string& order_id);
void record_cg_init_fill_alloc(EngineContext& ctx, const std::string& order_id, Shares cum_qty,
                               const std::map<std::int64_t, std::int64_t>& alloc);
CgFillAllocMap load_cg_init_fill_allocs(EngineContext& ctx, const std::string& order_id);
void record_cg_sell_fill_alloc(EngineContext& ctx, const std::string& order_id, Shares cum_qty,
                               const std::map<std::int64_t, std::int64_t>& alloc);
CgFillAllocMap load_cg_sell_fill_allocs(EngineContext& ctx, const std::string& order_id);
std::map<std::int64_t, Money> load_cg_lv_basis(EngineContext& ctx, const std::string& bot_id);
void save_cg_lv_basis(EngineContext& ctx, const std::string& bot_id, const std::map<std::int64_t, Money>& basis);
// R10-04: structural-edit replay checkpoint (isolates post-edit level indices from pre-edit fill rows).
struct CgEditLevelStart {
    std::int64_t shares{0};
    Money basis;
    Money fee;
};
struct CgEditCheckpoint {
    std::int64_t cycle_count{0};
    std::int64_t cutoff_rowid{0};
    std::map<std::int64_t, CgEditLevelStart> levels;
};
void save_cg_edit_checkpoint(EngineContext& ctx, const std::string& bot_id, std::int64_t cycle_count,
                             std::int64_t cutoff_rowid, const std::vector<storage::ClassicGridLevel>& levels,
                             const std::map<std::int64_t, Money>& lv_basis);
std::optional<CgEditCheckpoint> load_cg_edit_checkpoint(EngineContext& ctx, const std::string& bot_id,
                                                        std::optional<std::int64_t> cycle_count);
void delete_cg_edit_checkpoint(EngineContext& ctx, const std::string& bot_id);
// Select the side of a structural edit containing the corrected order.
std::optional<CgEditCheckpoint> select_cg_fills(EngineContext& ctx, const storage::OrderRecord& order,
    std::vector<storage::LedgerDb::OwnerFillChronRow>& fills, bool& before_edit);
// R10-04: filter ClassicGrid chronological fills to one level after structural edit checkpoint (in classic_grid_trailing.cpp).
std::optional<CgEditLevelStart> filter_cg_level_fills(
    EngineContext& ctx, const storage::OrderRecord& order, std::int64_t lv_idx,
    std::vector<storage::LedgerDb::OwnerFillChronRow>& fills, bool* before_edit = nullptr);
struct FillAmounts {
    Money old_gross;
    Money new_gross;
    Money old_fee;
    Money new_fee;
};
std::optional<CgFillAllocMap> resolve_cg_init_fill_allocs(EngineContext& ctx, const storage::OrderRecord& order,
                                                          const std::map<std::int64_t, std::int64_t>& cg_alloc,
                                                          const std::vector<storage::OrderFill>& pre_rows,
                                                          bool has_per_fill_chunks);
// Signals that the entire correction (including changes to a constituent) must be rolled back.
struct UnreconstructiblePriceCorrRollback {};
struct BuyReplaySplit;
BuyReplaySplit replay_cg_init_level(EngineContext& ctx, const storage::OrderRecord& order, std::int64_t lv_idx,
                                    std::int64_t alloc_sh, Shares lv_end, Money cost_diff, Money gross_diff, Money fee_diff,
                                    const CgFillAllocMap& resolved_fills = {},
                                    const std::map<std::string, FillAmounts>& per_fill_amounts = {});

// P1-07: exact cost of the first `prefix_qty` shares across chronological broker deals[] (avoids applying a combined
// partial-fill cumulative average back onto an already-sold earlier partial fill!).
bool booked_fills_match(const storage::OrderRecord& order, const std::vector<storage::OrderFill>& rows);
bool within_limit(const storage::OrderRecord& order, Px price, Shares qty, std::optional<Money> value = {},
                  std::optional<Money> gross = {}, std::optional<Ratio> exact = {});
bool valid_execution_evidence(EngineContext& ctx, const storage::OrderRecord& order, const broker::BrokerTradeStatus& u);
std::string execution_evidence_error(EngineContext& ctx, const storage::OrderRecord& order, const broker::BrokerTradeStatus& u);
bool valid_deal_evidence(EngineContext& ctx, const storage::OrderRecord& order,
                         const std::vector<broker::BrokerDeal>& deals, std::string_view report_day = {});

struct PrefixDealCost {
    Px avg_price;
    Money exact_cum;    // 4-dp
    Money exact_gross;  // 2-dp
    Ratio exact_avg;
};
std::optional<PrefixDealCost> prefix_deals_cost(const std::vector<broker::BrokerDeal>& deals, Shares prefix_qty);

// P1-07 + R6-P1-03/04/05/06 + R6-P2-01: chronological buy cost replay split shared across Spot, Bots, CustomETF & ETF Bots.
struct BuyReplaySplit {
    Money held_cost_diff;
    Money held_gross_diff;
    Money held_fee_diff;
    Money realized_pnl_diff;
    std::optional<Money> exact_remaining_gross;  // order-independent unrounded-gross avg_cost when full history present
    std::vector<std::pair<std::string, Money>> sell_order_deltas;  // (sell_order_id, realized_pnl_delta)
    bool replayed{false};          // R11-16: true when chronological order_fills were actually replayed
    bool unreconstructible{false}; // R12-11: nonzero opening holdings + intervening sell without transfer checkpoint
};

// R12-01 + R12-11 helpers (implemented in pools.cpp to keep tentative_price.cpp <= 800 lines).
struct OwnerTransferStart {
    std::int64_t shares{0};
    Money gross;
    Money fee;
    bool valid{true};
};
void record_manual_transfer_checkpoint(EngineContext& ctx, const std::string& symbol, Shares post_shares, Money post_basis,
                                       Money post_gross);
void record_bot_transfer_checkpoint(EngineContext& ctx, const std::string& bot_id, std::int64_t cycle_count,
                                    Shares post_shares, Money post_basis, Money post_gross);
std::optional<OwnerTransferStart> apply_owner_transfer_checkpoint(
    EngineContext& ctx, const storage::OrderRecord& order, storage::LedgerDb::OwnerFillScope scope,
    std::vector<storage::LedgerDb::OwnerFillChronRow>& fills);
bool feasible_fill_suffix(const storage::OrderRecord& order, std::int64_t qty, Money cumulative, Money booked);
bool build_confirmed_prefix_overrides(EngineContext& ctx, const storage::OrderRecord& order,
                                      const std::vector<storage::OrderFill>& pre_rows, Money target_cum,
                                      Money target_gross, Money eff_fee,
                                      std::vector<std::pair<Px, Money>>& out_chunk_ov,
                                      std::vector<Money>& out_fee_ov);
bool compute_prefix_aware_prev_targets(EngineContext& ctx, const storage::OrderRecord& order, Shares new_filled,
                                       Money new_total_cum, Money new_total_gross,
                                       std::optional<Money>& prev_cum, std::optional<Money>& prev_gross);

BuyReplaySplit compute_buy_cost_replay(
    EngineContext& ctx, const storage::OrderRecord& order, Shares current_shares, Money cost_diff, Money gross_diff,
    Money fee_diff, storage::LedgerDb::OwnerFillScope scope,
    const std::map<std::string, std::pair<Money, Money>>& per_fill_diffs = {},
    std::optional<std::int64_t> filter_leg_index = std::nullopt,
    const std::map<std::string, FillAmounts>* per_fill_amounts = nullptr);

// C2: exact cumulative fill value (4-dp) & exact direct 2-dp cumulative gross from complete broker deals[].
Money exact_cum_value(const broker::BrokerTradeStatus& upd, Px cum_avg, Shares qty, bool allow_direct_cum);
std::optional<Money> exact_direct_gross(const broker::BrokerTradeStatus& upd, Shares qty);

// R6-P1-01 + M10: updates or preserves live non-TW BUY post_snap on terminal cancel/reject/fill (refreshes submit_mono_ms!).
void update_buy_post_snap_on_terminal(EngineContext& ctx, const storage::OrderRecord& order);

// H14: cross-day & multi-candidate broker_order_id matching (prevents recycled broker IDs from attaching to wrong day).
struct BrokerOrderMatch {
    std::optional<storage::OrderRecord> order;
    bool ambiguous{false};
    bool date_contradiction{false};
    std::vector<storage::OrderRecord> ambiguous_open;
};
BrokerOrderMatch match_broker_order(EngineContext& ctx, const broker::BrokerTradeStatus& upd);
bool broker_order_fields_match(const storage::OrderRecord& o, const broker::BrokerTradeStatus& u, bool tw);
// R12-03: unified affirmative ownership predicate for terminal recognition, quarantine recovery, Kill Switch & rollover.
bool broker_trade_affirmatively_owns_order(EngineContext& ctx, const storage::OrderRecord& o,
                                           const broker::BrokerTradeStatus& u, bool require_proven_day = true);
// R9-07: true when another order owns broker_order_id and is either non-terminal OR cannot be proven to be from a
// strictly different trading day (unified guard for automatic unknown-order recovery & manual adopt/mark_filled).
bool has_conflicting_broker_id_owner(EngineContext& ctx, const std::string& broker_order_id,
                                     const std::string& self_order_id, const std::string& target_date_iso,
                                     std::string* out_conflict_id = nullptr);

// H16: true when complete deals[] slice across >= 2 order_fills rows differs from any booked chunk (even if aggregate sum matches!).
bool deals_diverge_from_order_fills(EngineContext& ctx, const std::string& order_id,
                                    const std::vector<broker::BrokerDeal>& deals);

// H20: returns order IDs belonging to bot/etf (or manual symbol when bot_id empty) that still have
// tentative_fill_price == true or durable deals_gross_pending:<oid> awaiting broker deal confirmation.
std::vector<std::string> pending_price_finalization_orders(
    EngineContext& ctx, const std::optional<std::string>& bot_id, const std::string& symbol = {},
    bool custom_etf_only = false);
void assert_no_pending_price_finalization(EngineContext& ctx, const std::optional<std::string>& bot_id,
                                          const std::string& symbol, bool custom_etf_only, std::string_view owner_zh);

// Helper for H14 ambiguous multi-candidate broker_order_id quarantine (keeps order_updates.cpp <= 800 lines).
std::optional<EngineEvent> quarantine_ambiguous_broker_orders(
    EngineContext& ctx, const std::string& broker_order_id, const std::vector<storage::OrderRecord>& open_cands,
    std::vector<std::function<void()>>* post_commit = nullptr);

// Returns the order_price_corrected event (emitted immediately when emit_now=true; callers composing inside an outer
// LedgerDb::atomic() pass pre-snapshotted settings_in + emit_now=false and emit/touch after outer commit).
std::optional<EngineEvent> apply_tentative_price_correction(
    EngineContext& ctx, storage::OrderRecord& order, Px confirmed_avg_price,
    const storage::AppSettings* settings_in = nullptr, bool emit_now = true,
    std::optional<Money> fee_override = std::nullopt, bool keep_tentative = false,
    std::optional<Money> exact_cum_override = std::nullopt, std::optional<Money> exact_gross_override = std::nullopt,
    const std::vector<broker::BrokerDeal>* deals = nullptr, CorrectionCapture* corr_cap = nullptr,
    bool* out_aborted_unreconstructible = nullptr, bool fee_only = false, std::optional<Ratio> exact_avg = std::nullopt,
    const std::vector<Money>* model_fees = nullptr);

}  // namespace gt::engine
