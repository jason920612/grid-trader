// GridTrader route C - Manual position take-profit / stop-loss / trailing protection plans.
//
// Stored per symbol in LedgerDb kv_store under prefix "pos_prot:" (zero SQLite schema drift, full atomic tx
// participation alongside orders / manual_positions). Evaluated on both the millisecond event path (QuoteBoard ->
// WatcherIndex -> EventDispatcher -> evaluate_symbol) and the 10 s Monitor safety-net cycle.
//
// Key invariants:
//   * Manual spot positions only (strictly decoupled from grid/DCA bots and Custom ETFs).
//   * Active rules NEVER pre-reserve broker shares; at trigger time, order quantity is strictly capped by
//     free_manual_sell_shares(ctx, symbol) (OCO-safe: TP side <= 100% and SL side <= 100%, zero over-selling).
//   * Crash-safe idempotency: before submitting attempt N of rule R, replay_legs("pprot:<rule_id>:<attempt>") is
//     checked so a mid-submit crash relinks the existing order instead of double-selling.
//   * Trigger-grade quote gating matches bot_evaluate.cpp: live/sim US requires us_rth_trigger_ok (ShioajiUs fresh
//     regular-session print, never extended/stale/halted); TW respects RTH, tick size, price limits, disposition
//     sell reservation, and T+0 lock deferral to next trading day's compensation queue.
#pragma once

#include "core/enums.hpp"
#include "engine/engine_context.hpp"
#include "engine/order_gateway.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gt::engine {

inline constexpr std::string_view kPositionProtectionKvPrefix = "pos_prot:";
inline constexpr std::size_t kMaxProtectionRulesPerSymbol = 16;

enum class ProtectionKind : std::uint8_t { TakeProfit, StopLoss, TrailingProfit, TrailingStop };
enum class ProtectionQtyMode : std::uint8_t { Percent, Shares };
enum class ProtectionExecType : std::uint8_t { ProtectiveLmt, Market };
enum class ProtectionStatus : std::uint8_t { Active, Triggered, Filled, Cancelled, Failed };

[[nodiscard]] std::string_view to_string(ProtectionKind k) noexcept;
[[nodiscard]] std::string_view to_string(ProtectionQtyMode m) noexcept;
[[nodiscard]] std::string_view to_string(ProtectionExecType e) noexcept;
[[nodiscard]] std::string_view to_string(ProtectionStatus s) noexcept;

[[nodiscard]] std::optional<ProtectionKind> parse_protection_kind(std::string_view s) noexcept;
[[nodiscard]] std::optional<ProtectionQtyMode> parse_protection_qty_mode(std::string_view s) noexcept;
[[nodiscard]] std::optional<ProtectionExecType> parse_protection_exec_type(std::string_view s) noexcept;
[[nodiscard]] std::optional<ProtectionStatus> parse_protection_status(std::string_view s) noexcept;

[[nodiscard]] bool is_tp_side(ProtectionKind k) noexcept;

struct PositionProtectionRule {
    std::string id;
    ProtectionKind kind{ProtectionKind::TakeProfit};
    std::string label;
    Px trigger_price;          // fixed TP/SL trigger, or current computed trailing stop line
    Px activation_price;       // TrailingProfit only: arms once eval_price >= activation_price (0 = arm immediately)
    Ratio trailing_pct;        // TrailingProfit / TrailingStop drawdown % (e.g. 5.00)
    bool trailing_armed{false};
    Px high_water_mark;        // tracked RTH high while armed
    ProtectionQtyMode qty_mode{ProtectionQtyMode::Percent};
    Ratio qty_pct;             // (0, 100] when qty_mode == Percent
    Shares qty_shares;         // > 0 when qty_mode == Shares
    ProtectionExecType exec_type{ProtectionExecType::ProtectiveLmt};
    Ratio slippage_pct;        // protective limit downward allowance % (0..10)
    ProtectionStatus status{ProtectionStatus::Active};
    std::int64_t trigger_attempt{0};
    std::vector<std::string> linked_order_ids;
    std::optional<std::string> linked_comp_id;
    Shares target_shares;        // intended total shares locked on trigger (handles partial fills / partial TW splits)
    Shares prior_filled_shares;  // cumulative filled shares from earlier attempts before re-arming
    Money prior_filled_value;    // cumulative filled gross value (4dp) from earlier attempts
    Shares filled_shares;        // total filled shares across all attempts
    std::optional<Px> avg_fill_price;
    std::optional<Px> triggered_price;
    std::optional<std::string> triggered_at;
    std::optional<std::string> completed_at;
    std::optional<std::string> next_retry_at;
    std::int64_t consecutive_rejects{0};
    bool chase_reprice_pending{false};
    std::int64_t chase_reprice_count{0};
    std::int64_t plan_generation{0};  // P1-1: isolates active generation from historical Filled rules
    std::string last_error;
    std::string created_at;
    std::string updated_at;
};

struct PositionProtectionPlan {
    std::string symbol;
    Shares base_shares;        // manual position shares snapshot when the plan was saved
    Px base_avg_cost;          // manual position avg cost snapshot when the plan was saved
    std::int64_t plan_generation{0};  // P1-1: increments on new position / rebase
    std::vector<PositionProtectionRule> rules;
    std::string updated_at;
};

[[nodiscard]] Json encode_protection_rule(const PositionProtectionRule& r);
[[nodiscard]] Json encode_protection_plan(const PositionProtectionPlan& p);
[[nodiscard]] std::optional<PositionProtectionPlan> decode_protection_plan(const Json& j);

// Read helpers (strand-safe).
[[nodiscard]] std::vector<PositionProtectionPlan> list_position_protections(EngineContext& ctx);
[[nodiscard]] std::vector<storage::CorruptRow> list_corrupt_position_protections(EngineContext& ctx);
[[nodiscard]] std::optional<PositionProtectionPlan> get_position_protection(EngineContext& ctx, const std::string& symbol);
[[nodiscard]] std::vector<std::string> active_protection_symbols(EngineContext& ctx);

// Mutation helpers (strand-only).
// `body` shape: { rules: [...], allow_immediate_trigger?: bool, clear_history?: bool }
PositionProtectionPlan save_position_protection_plan(EngineContext& ctx, const std::string& symbol, const Json& body);
Json delete_position_protection_plan(EngineContext& ctx, const std::string& symbol, bool clear_history = false);

// Reconcile triggered rules against orders / compensation queue and auto-close active rules when shares == 0.
std::vector<EngineEvent> reconcile_position_protections(EngineContext& ctx, const std::string& only_symbol = {});

// Event-driven & poll-cycle evaluator (strand-only).
std::vector<EngineEvent> evaluate_position_protections(EngineContext& ctx, OrderGateway& gw, const std::string& only_symbol = {});

}  // namespace gt::engine
