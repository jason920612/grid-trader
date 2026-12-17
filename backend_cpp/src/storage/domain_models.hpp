// GridTrader route C - strongly typed mirrors of the persisted Pydantic models (backend/models.py).
//
// Field names, defaults and optionality follow the Python models exactly; every Python `float` is a fixed-point
// type (no binary float):  prices -> Px (1e-4), amounts -> Money (1e-4), percentages / ratios / weights /
// fractional quantities / per-share fee rates / minute counts -> Ratio (1e-8, a generic 8-decimal value), share
// counts -> Shares, Literal[...] -> enum class.  The JSON <-> struct conversion lives in codec_*.cpp.
#pragma once

#include "core/crypto.hpp"
#include "core/enums.hpp"
#include "core/fixed.hpp"

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gt::storage {

using core::Money;
using core::Px;
using core::Ratio;
using core::Shares;

// ------------------------------------------------------------------------------------- storage Literal enums
enum class StrategyType : std::uint8_t { WideGrid, CoreDca, ClassicGrid };
enum class ClassicGridMode : std::uint8_t { Arithmetic, Geometric };
enum class ExecutionMode : std::uint8_t { FullAuto };
enum class AnchorMode : std::uint8_t { DeepDip, SwingHigh };
enum class ColorScheme : std::uint8_t { Us, Tw };
enum class Currency : std::uint8_t { Usd, Twd };
enum class TifType : std::uint8_t { Day, Atc, Rod, Ioc, Fok };   // models.TifType (ATC included)
enum class OrderKind : std::uint8_t { Lmt, Mkt };                 // Literal["LMT", "MKT"]
enum class LegType : std::uint8_t { Tranche, TpTier, Spot, ManualBot, CustomEtf };
enum class CompSource : std::uint8_t { Bot, Spot, CustomEtf };
enum class CapMode : std::uint8_t { Fixed, RefPlusPct, BestOpen };
enum class EtfTradeAction : std::uint8_t { Buy, Sell, Rebalance };
enum class SignalLegType : std::uint8_t { Tranche, TpTier, Manual };
enum class SignalStatus : std::uint8_t { Pending, Approved, Dismissed, Expired };

// Wire names, index = enumerator value (dense 0..N-1).
template <class E>
struct EnumNames;
template <>
struct EnumNames<StrategyType> { static constexpr std::array<std::string_view, 3> names{"wide_grid", "core_dca", "classic_grid"}; };
template <>
struct EnumNames<ClassicGridMode> { static constexpr std::array<std::string_view, 2> names{"arithmetic", "geometric"}; };
template <>
struct EnumNames<ExecutionMode> { static constexpr std::array<std::string_view, 1> names{"full_auto"}; };
template <>
struct EnumNames<AnchorMode> { static constexpr std::array<std::string_view, 2> names{"deep_dip", "swing_high"}; };
template <>
struct EnumNames<ColorScheme> { static constexpr std::array<std::string_view, 2> names{"us", "tw"}; };
template <>
struct EnumNames<Currency> { static constexpr std::array<std::string_view, 2> names{"USD", "TWD"}; };
template <>
struct EnumNames<TifType> { static constexpr std::array<std::string_view, 5> names{"DAY", "ATC", "ROD", "IOC", "FOK"}; };
template <>
struct EnumNames<OrderKind> { static constexpr std::array<std::string_view, 2> names{"LMT", "MKT"}; };
template <>
struct EnumNames<LegType> {
    static constexpr std::array<std::string_view, 5> names{"tranche", "tp_tier", "spot", "manual_bot", "custom_etf"};
};
template <>
struct EnumNames<CompSource> { static constexpr std::array<std::string_view, 3> names{"bot", "spot", "custom_etf"}; };
template <>
struct EnumNames<CapMode> { static constexpr std::array<std::string_view, 3> names{"fixed", "ref_plus_pct", "best_open"}; };
template <>
struct EnumNames<EtfTradeAction> { static constexpr std::array<std::string_view, 3> names{"BUY", "SELL", "REBALANCE"}; };
template <>
struct EnumNames<SignalLegType> { static constexpr std::array<std::string_view, 3> names{"tranche", "tp_tier", "manual"}; };
template <>
struct EnumNames<SignalStatus> {
    static constexpr std::array<std::string_view, 4> names{"pending", "approved", "dismissed", "expired"};
};

template <class E>
constexpr std::string_view enum_name(E e) noexcept {
    const auto i = static_cast<std::size_t>(e);
    return i < EnumNames<E>::names.size() ? EnumNames<E>::names[i] : std::string_view();
}
template <class E>
constexpr std::optional<E> enum_from(std::string_view s) noexcept {
    for (std::size_t i = 0; i < EnumNames<E>::names.size(); ++i) {
        if (EnumNames<E>::names[i] == s) return static_cast<E>(i);
    }
    return std::nullopt;
}

// ----------------------------------------------------------------------------------------------- bot models
struct EtfBasketLeg {
    std::string symbol;
    std::string name_zh;
    Ratio target_weight_pct;
    Px est_price;
    Money est_cost_usd;
    Shares planned_shares;
    Shares filled_shares;
    Money filled_value_usd;
    std::int64_t attempts{0};
    std::string last_error;
    std::string halt_reason;
    std::optional<std::string> user_hold_date;
};

struct TrancheState {
    std::int64_t index{0};
    Ratio weight_pct;
    Ratio drop_pct;
    Px trigger_price;
    Money allocated_usd;
    Shares planned_shares;
    Shares filled_shares;
    std::optional<Px> fill_price;
    std::optional<std::string> filled_at;
    std::optional<std::string> staged_order_id;
    std::optional<std::string> staged_at;
    std::optional<Ratio> distance_pct;
    std::optional<std::string> user_hold_date;
    std::optional<Ratio> immediate_cap_pct;
    std::optional<Px> immediate_anchor_price;
    std::optional<std::string> immediate_anchor_date;
    std::vector<EtfBasketLeg> etf_legs;
    std::optional<std::string> etf_basket_id;
    std::optional<std::string> etf_fired_date;
    std::optional<Px> etf_fired_nav;
    core::TrancheStatus status{core::TrancheStatus::Waiting};
};

struct TakeProfitTierState {
    std::int64_t tier{0};
    std::string label;
    std::optional<Ratio> target_profit_pct;
    std::optional<Ratio> trailing_drop_pct;
    Ratio sell_ratio_pct;
    Shares planned_shares;
    std::optional<Px> target_price;
    Shares filled_shares;
    std::optional<Px> fill_price;
    std::optional<std::string> filled_at;
    std::optional<std::string> staged_order_id;
    std::optional<std::string> staged_at;
    std::optional<Ratio> distance_pct;
    std::int64_t reprice_attempts{0};
    std::optional<Px> reprice_anchor_price;
    bool pending_reprice{false};
    std::optional<std::string> reprice_et_date;
    std::optional<std::string> reprice_cooldown_until;
    std::optional<std::string> user_hold_date;
    bool exit_active{false};
    std::vector<EtfBasketLeg> etf_legs;
    std::optional<std::string> etf_basket_id;
    std::optional<std::string> etf_fired_date;
    std::optional<Px> etf_fired_nav;
    core::TierStatus status{core::TierStatus::Waiting};
};

// CustomETFConstituent (target_weight_pct in [0.01, 100]) and BotETFConstituent ([0, 100]) share one layout.
struct EtfConstituent {
    std::string symbol;
    std::string name_zh;
    std::string role;
    Ratio target_weight_pct;
    Shares shares;
    Px avg_cost;
    Money total_cost_basis;
    Money realized_pnl_usd;
    Money fees_paid_usd;
    std::optional<Money> pure_cost{};  // Remaining gross principal, before fees. Absent on legacy rows.
};

struct ClassicGridLevel {
    std::int64_t index{0};
    Px buy_price;
    Px sell_price;
    Shares holding_shares;
    Px entry_price;
    Money entry_fee_usd;
    std::optional<std::string> active_buy_order_id;
    std::optional<std::string> active_sell_order_id;
    std::int64_t completed_cycles{0};
};

struct ClassicGridConfig {
    Px lower_price;
    Px upper_price;
    std::int64_t grid_count{10};
    ClassicGridMode grid_mode{ClassicGridMode::Arithmetic};
    std::optional<Px> trigger_price;
    bool trigger_direction_down{true};
    bool trigger_activated{true};
    std::optional<Px> take_profit_price;
    std::optional<Px> stop_loss_price;
    bool initial_buy_enabled{true};
    bool initial_buy_done{false};
    bool trailing_up_enabled{false};
    std::optional<Px> trailing_up_cap_price;
    std::int64_t trailing_up_count{0};
    Shares per_grid_shares;
    std::vector<Px> grid_prices;
    std::vector<ClassicGridLevel> levels;
    Money realized_grid_profit_usd;
    Money extracted_profit_usd;
    std::int64_t completed_arbitrage_count{0};
    bool exit_active{false};
    std::string exit_reason;
};

struct BotConfig {
    std::string id;
    std::string name;
    std::string symbol;
    StrategyType strategy_type{StrategyType::WideGrid};
    ExecutionMode execution_mode{ExecutionMode::FullAuto};
    AnchorMode anchor_mode{AnchorMode::DeepDip};
    core::BrokerType broker_mode{core::BrokerType::Paper};
    core::BotStatus status{core::BotStatus::Monitoring};
    bool is_paused{false};
    bool buy_paused{false};
    Money budget_usd;  // required, > 0
    std::vector<Ratio> tranche_weights{Ratio::from_units(25), Ratio::from_units(31), Ratio::from_units(44)};
    std::vector<Ratio> buy_drops_pct{Ratio::from_units(0), Ratio::from_units(10), Ratio::from_units(20)};
    Ratio tp1_pct = Ratio::from_units(18);
    Ratio tp2_pct = Ratio::from_units(30);
    Ratio trailing_stop_pct = Ratio::from_units(9);
    Ratio skim_ratio_pct = Ratio::from_units(70);
    Ratio slippage_limit_pct = Ratio::from_raw(30'000'000);  // 0.3
    bool auto_reset_cycle{true};
    Px reference_high;
    std::optional<Px> t1_anchor_price;
    Shares total_shares;
    Px avg_cost;
    Money total_cost_basis;
    Px trailing_high_price;
    bool trailing_armed{false};
    std::int64_t cycle_count{1};
    Money realized_profit_usd;
    Money skimmed_profit_usd;
    Money fees_paid_usd;
    std::int64_t consecutive_rejects{0};
    std::optional<std::string> reject_backoff_until;
    std::string last_reject_reason;
    std::string last_reject_category;
    std::int64_t sell_consecutive_rejects{0};
    std::optional<std::string> sell_reject_backoff_until;
    std::optional<std::string> pause_reason;
    std::optional<std::string> auto_resume_at;
    std::int64_t auto_recovery_attempts{0};
    bool disposition_buy_hold{false};
    std::optional<std::string> buy_pause_reason;
    std::string corporate_action_note;
    std::vector<TrancheState> tranches;
    std::vector<TakeProfitTierState> tp_tiers;
    std::optional<std::string> idempotency_key;
    std::optional<std::string> custom_etf_id;
    std::vector<EtfConstituent> etf_constituents;
    std::optional<ClassicGridConfig> classic_grid;
    std::string created_at;
    std::string updated_at;
    std::optional<Money> pure_cost{};  // Remaining gross principal, before fees. Absent on legacy rows.
};

// --------------------------------------------------------------------------------------------- order models
struct OrderRecord {
    std::string id;
    std::string broker_order_id;
    core::BrokerType broker_type{core::BrokerType::Paper};
    std::optional<std::string> bot_id;
    std::optional<std::string> bot_name;
    std::optional<LegType> leg_type;
    std::int64_t leg_index{0};
    std::optional<std::int64_t> cycle_count;
    std::optional<std::string> comp_id;
    std::optional<std::string> etf_basket_id;
    std::optional<std::string> custom_etf_id;
    std::optional<std::string> idempotency_key;
    std::string symbol;
    core::Action action{core::Action::Buy};
    OrderKind order_type{OrderKind::Lmt};
    TifType tif{TifType::Day};
    Shares quantity;
    Shares filled_quantity;
    Money cum_filled_value_usd;
    Money booked_fee_usd;
    Money booked_realized_profit_usd;
    Money booked_skimmed_profit_usd;
    Px limit_price;
    std::optional<Px> fill_price;
    bool tentative_fill_price{false};
    bool pricing_requires_deals{false};
    std::string review_kind;
    std::optional<core::RejectCategory> reject_category{};
    bool fee_manually_verified{false};
    bool legacy_without_fills{false};  // Set only for imported orders predating the execution ledger.
    bool manually_filled{false};
    bool manual_fill_reversed{false};
    std::optional<std::string> manual_fill_snapshot_json;
    Money notional_usd;
    Money fee_usd;
    core::OrderStatus status{core::OrderStatus::PendingSubmit};
    std::optional<std::string> submitted_et_date;
    std::optional<std::string> effective_et_date;
    std::int64_t reprice_attempts{0};
    std::optional<std::string> last_reprice_at;
    bool mkt_reprice_requested{false};
    bool mkt_reprice_done{false};
    std::optional<Px> mkt_reprice_anchor_price;
    std::int64_t cancel_attempts{0};
    std::optional<std::string> last_cancel_error;
    std::optional<std::string> next_cancel_retry_at;
    std::optional<std::string> last_cancel_alert_at;
    std::optional<Ratio> last_fractional_qty;
    std::optional<Ratio> acknowledged_fractional_qty;
    bool user_cancel_requested{false};
    std::optional<std::string> closure_cancel_date;
    std::optional<std::string> intent_closure_rolled;
    std::string note;
    std::string created_at;
    std::optional<std::string> updated_at;
};

// order_fills row (no Pydantic model: plain columns; REAL columns rounded by Python to 4 / 2 / 2 decimals).
struct OrderFill {
    std::string id;
    std::string order_id;
    std::string broker_order_id;
    std::string symbol;
    std::string action;
    Shares delta_qty;
    Shares cum_filled_qty;
    Px fill_price;
    Money notional_usd;
    Money fee_usd;
    std::string created_at;
    // Legacy rows have no attribution. New sell executions retain the actual allocation at booking.
    std::optional<Shares> owned_qty{};
    Shares excess_qty{};
    Money excess_cash_delta{};
    std::optional<std::string> deal_seq{};
};

struct CashflowEntry {
    std::string id;
    std::string bot_id;
    std::string bot_name;
    std::string symbol;
    std::int64_t cycle_count{0};
    std::string tier_label;
    Shares shares_sold;
    Px avg_cost;
    Px sell_price;
    Money gross_proceeds_usd;
    Money fee_usd;
    Money realized_profit_usd;
    Money principal_returned_usd;
    Money profit_skimmed_usd;
    Money profit_compounded_usd;
    std::string created_at;
};

struct ManualPosition {
    std::string symbol;
    Shares shares;
    Px avg_cost;
    Money total_cost_basis;
    Money realized_pnl_usd;
    std::string updated_at;
    std::optional<Money> pure_cost{};  // Remaining gross principal, before fees. Absent on legacy rows.
};

struct ManualRealizedPnl {
    std::string id;
    std::string order_id;
    std::string symbol;
    Shares shares_sold;
    Px avg_cost;
    Px sell_price;
    Money gross_proceeds_usd;
    Money fee_usd;
    Money realized_pnl_usd;
    std::string created_at;
};

struct PendingSignal {
    std::string id;
    std::string bot_id;
    std::string bot_name;
    std::string symbol;
    core::Action action{core::Action::Buy};
    SignalLegType leg_type{SignalLegType::Tranche};
    std::int64_t leg_index{0};
    std::optional<std::int64_t> cycle_count;
    std::string reason;
    Shares quantity;
    Px trigger_price;
    Px limit_price;
    Money estimated_notional;
    Money estimated_fee;
    Money taf_fee_usd;
    Money sec_fee_usd;
    Money tax_usd;
    Money total_fees_usd;
    Money net_settlement_usd;
    Currency currency{Currency::Usd};
    std::optional<std::string> monthly_quota_warning;
    SignalStatus status{SignalStatus::Pending};
    std::string created_at;
    std::optional<std::string> expires_at;
    std::optional<std::string> resolved_at;
};

// ------------------------------------------------------------------------------------- compensation queue
struct QueuedCompensationOrder {
    std::string id;
    CompSource source{CompSource::Spot};
    std::optional<std::string> bot_id;
    std::optional<std::string> bot_name;
    std::string symbol;
    core::Action action{core::Action::Buy};
    OrderKind order_type{OrderKind::Lmt};
    LegType leg_type{LegType::Spot};
    std::int64_t leg_index{0};
    std::optional<std::int64_t> cycle_count;
    std::optional<std::string> etf_basket_id;
    std::optional<std::string> intent_id;
    std::int64_t intent_days_used{0};
    std::int64_t intent_max_days{0};
    std::optional<std::string> intent_origin_date;
    CapMode cap_mode{CapMode::Fixed};
    std::string wait_code;
    std::optional<EtfTradeAction> etf_trade_action;
    std::optional<std::string> custom_etf_id;
    std::vector<std::string> rolled_order_ids;
    bool is_gap_fill{false};
    std::int64_t retry_count{0};
    std::optional<std::string> next_retry_at;
    bool is_trailing_stop{false};
    Shares quantity;
    std::optional<Shares> planned_exec_qty;
    Money budget_cap_usd;
    std::optional<Money> basket_budget_usd{};
    Px original_trigger_price;
    Ratio max_chase_pct = Ratio::from_units(2);
    Ratio max_drop_pct = Ratio::from_units(2);
    std::optional<Px> max_buy_limit_price;
    std::optional<Px> min_sell_floor_price;
    std::optional<Px> resting_limit_price;
    bool rested_during_real_rth{false};
    std::optional<std::string> rested_et_date;
    bool cash_deferred{false};
    Ratio slippage_limit_pct = Ratio::from_raw(30'000'000);  // 0.3
    TifType tif{TifType::Day};
    ExecutionMode execution_mode{ExecutionMode::FullAuto};
    std::string reason;
    std::string note;
    std::string queued_session = "pre_market";
    std::string scheduled_open_tw;
    std::optional<std::string> target_et_date;
    core::CompStatus status{core::CompStatus::Queued};
    std::string resolution_note;
    std::string created_at;
    std::optional<std::string> resolved_at;
};

// --------------------------------------------------------------------------------------------- custom ETFs
struct CustomEtf {
    std::string id;
    std::string ticker;
    std::string name;
    std::string theme_id = "custom";
    std::string theme_label = "自訂主題";
    std::string bipartisan_thesis;
    core::BrokerType broker_mode{core::BrokerType::Paper};
    Ratio slippage_limit_pct = Ratio::from_raw(35'000'000);  // 0.35
    std::vector<EtfConstituent> constituents;
    Px base_nav = Px::from_units(100);
    std::map<std::string, Px> base_prices;  // dict[str, float]; insertion order is irrelevant (JSON object)
    std::string base_prices_date;
    std::map<std::string, std::string> base_prices_dates;
    std::map<std::string, std::string> base_prices_sources;
    bool base_prices_date_inferred{false};
    Money realized_pnl_usd;
    Money fees_paid_usd;
    std::optional<std::string> idempotency_key;
    std::string created_at;
    std::string updated_at;
};

// ------------------------------------------------------------------------------------- pools and settings
struct AccountPools {  // models.PoolAllocation
    std::int64_t version{1};
    // D06-P1-8: default-constructed pools are strictly zero (paper/sim seed cash is assigned ONLY in default_pools_for_account)
    Money total_capital_usd;
    Ratio core_stock_target_pct = Ratio::from_units(20);
    Ratio emergency_reserve_target_pct = Ratio::from_units(30);
    Ratio wide_grid_target_pct = Ratio::from_units(50);
    Money emergency_cash_usd;
    Money broker_cash_usd;
    Money skimmed_cash_pool_usd;
    Money sgov_parked_usd;
    std::optional<bool> balance_confirmed;
};

struct AppSettings {
    core::BrokerType broker_type{core::BrokerType::Paper};
    std::string account_label;
    ColorScheme color_scheme{ColorScheme::Us};
    bool kill_switch{false};
    Ratio fee_rate_pct = Ratio::from_raw(8'000'000);                  // 0.08
    Money monthly_fee_cap_usd = Money::from_units(50'000);
    Ratio overflow_fee_rate_pct = Ratio::from_units(1);
    Money overflow_min_fee_usd;
    Ratio taf_fee_per_share_usd = Ratio::from_raw(16'600);           // 0.000166
    Money taf_max_fee_usd = Money::from_raw(83'000);                  // 8.30
    Ratio sec_fee_rate_per_million;
    Ratio tw_fee_discount = Ratio::from_raw(20'000'000);              // 0.2
    Money tw_odd_lot_min_fee_twd = Money::from_units(1);
    Money tw_common_lot_min_fee_twd = Money::from_units(20);
    Ratio tw_stock_tax_rate_pct = Ratio::from_raw(30'000'000);        // 0.3
    Ratio tw_etf_tax_rate_pct = Ratio::from_raw(10'000'000);          // 0.1
    Currency default_currency{Currency::Usd};
    std::int64_t open_buffer_minutes{2};
    Ratio max_buy_gap_chase_pct = Ratio::from_units(2);
    Ratio max_sell_gap_drop_pct = Ratio::from_units(2);
    bool protect_sell_avg_cost{true};
    bool enforce_rth_in_paper{false};
    Ratio proximity_stage_pct = Ratio::from_raw(80'000'000);          // 0.8
    Ratio proximity_withdraw_pct = Ratio::from_units(2);
    Ratio approach_alert_pct = Ratio::from_raw(250'000'000);          // 2.5
    bool velocity_guard_enabled{false};
    Ratio velocity_threshold_pct = Ratio::from_raw(250'000'000);      // 2.5
    Ratio velocity_window_minutes = Ratio::from_units(5);
    Ratio velocity_reversal_pct = Ratio::from_raw(60'000'000);        // 0.6
    Ratio velocity_cooldown_minutes = Ratio::from_units(3);
    std::int64_t reconcile_interval_minutes{5};
    Money cash_reconcile_tolerance_usd = Money::from_units(1);
    bool auto_sync_broker_cash{false};
    bool strict_live_balance_check{true};
    bool block_buy_on_cash_mismatch{true};
    bool protect_active_bot_reserve{true};
    Ratio buy_cash_buffer_pct;
    std::string shioaji_api_key;
    std::string shioaji_secret_key;
    std::string shioaji_ca_path;
    std::string shioaji_ca_password;
    std::string shioaji_person_id;
    bool shioaji_simulation{true};
    std::string telegram_bot_token;
    std::string telegram_chat_id;
    std::string access_pin;
    std::string access_pin_hash;

    AppSettings() = default;
    AppSettings(const AppSettings&) = default;
    AppSettings& operator=(const AppSettings&) = default;
    AppSettings(AppSettings&&) noexcept = default;
    AppSettings& operator=(AppSettings&&) noexcept = default;
    ~AppSettings() {
        core::crypto::secure_zero(shioaji_api_key);
        core::crypto::secure_zero(shioaji_secret_key);
        core::crypto::secure_zero(shioaji_ca_password);
        core::crypto::secure_zero(shioaji_person_id);
        core::crypto::secure_zero(telegram_bot_token);
        core::crypto::secure_zero(access_pin);
        core::crypto::secure_zero(access_pin_hash);
    }
};

struct StockSplit {
    std::string symbol;
    std::string split_date;
    Ratio ratio;
    std::string updated_at;
};

struct StockSplitSync {
    std::string symbol;
    std::string synced_et_date;
    std::string synced_at_utc;
};

struct KBar {
    std::string time;
    Px open;
    Px high;
    Px low;
    Px close;
    std::int64_t volume{0};
};

struct KvEntry {
    std::string key;
    std::string value;
    std::string updated_at;
};

}  // namespace gt::storage
