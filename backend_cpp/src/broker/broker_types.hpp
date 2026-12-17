// GridTrader route C - broker DTOs (backend/brokers/base.py dataclasses), strongly typed and fixed point.
//
//   BrokerOrderRequest   quantity is ALWAYS in single shares (a TW lot is 1,000); price is an OrderPx (already on
//                        the tick grid) for LMT and nullopt for MKT.
//   BrokerOrderResult    status Submitted | Filled | Rejected | Unknown.  Unknown == "may have reached the exchange":
//                        the caller locks the slot and reconciles via sync, it NEVER re-sends.
//   BrokerTradeStatus    BrokerOrderUpdate: status submitted / partially_filled / filled / cancelled / rejected /
//                        unknown (+ status_detail "inactive_pending" for a SinoPac Inactive order).
//   BrokerPosition       yd_quantity is optional: nullopt = unknown (simulation, or a Unit.Share response whose
//                        yd still looks like lots) - never silently 0.
//   BrokerAccountBalance nullopt from the broker when the SDK says Unfetch / Fetching.
#pragma once

#include "core/civil_time.hpp"
#include "core/enums.hpp"
#include "core/fixed.hpp"
#include "core/strong_id.hpp"
#include "storage/domain_models.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gt::broker {

using storage::TifType;

enum class OrderOutcome : std::uint8_t { Submitted, Filled, Rejected, Unknown };
enum class TradeStatus : std::uint8_t { Submitted, PartiallyFilled, Filled, Cancelled, Rejected, Unknown };
// base.py BROKER_ERROR_* (definitely-not-sent codes + the ambiguous outcome_unknown).
enum class BrokerErrorCode : std::uint8_t {
    None, SystemMaintenance, CaExpired, RateLimited, OutcomeUnknown, ClosingAuctionRestricted, BrokerUnhealthy, KillSwitch
};

std::string_view to_string(OrderOutcome v) noexcept;
std::string_view to_string(TradeStatus v) noexcept;
std::string_view to_string(BrokerErrorCode v) noexcept;
bool is_terminal(TradeStatus s) noexcept;  // filled / cancelled / rejected
// Mapping of a broker trade status onto the ledger order status.
core::OrderStatus to_order_status(TradeStatus s) noexcept;

inline constexpr std::string_view kPendingSubmit = "pending_submit";
inline constexpr std::string_view kInactivePending = "inactive_pending";
inline constexpr std::string_view kPartialWithoutFill = "partial_without_fill";

struct BrokerOrderRequest {
    core::Symbol symbol;
    core::Action action{core::Action::Buy};
    core::Shares quantity;
    std::optional<core::OrderPx> limit_price;  // LMT (required) / MKT (nullopt)
    core::OrderType order_type{core::OrderType::Lmt};
    TifType tif{TifType::Day};
    std::string custom_field;  // optional 1..6 ASCII alnum correlation tag (TW orders only; ignored on US)
    [[nodiscard]] core::Px limit_or_zero() const noexcept { return limit_price ? limit_price->px() : core::Px{}; }
};

// Deterministic 6-char ASCII alnum correlation tag derived from OrderRecord.id for Shioaji TW custom_field.
[[nodiscard]] inline std::string tw_order_custom_field(std::string_view order_id) {
    std::string alnum;
    alnum.reserve(order_id.size());
    for (const char c : order_id) {
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) alnum.push_back(c);
    }
    if (alnum.size() > 6) return alnum.substr(alnum.size() - 6);
    return alnum;
}

// M3 P1-8: ATC has two spellings (order_type == OrderType::Atc from parse_legacy_tif, or tif == TifType::Atc).  Every
// broker normalizes at the entry of place_order: either spelling -> tif Atc, and OrderType::Atc -> Lmt (a limit
// order at the close), so the TW "no ATC" refusal and the US "send ATC" path can never be bypassed.
[[nodiscard]] bool is_atc(const BrokerOrderRequest& r) noexcept;
[[nodiscard]] BrokerOrderRequest normalized_atc(BrokerOrderRequest r) noexcept;
// round(gross * pct / 100, 2) with ONE half-even rounding of the exact product (Python round(round(px*q,2)*rate,2)
// on the 2-dp gross; never 1e-4 first and 2 dp second: 618.69 * 0.08 % = 0.494952 -> 0.49, not 0.4950 -> 0.50).
[[nodiscard]] core::Money fee_2dp(core::Money gross, core::Ratio pct);

struct BrokerDeal {
    core::Shares qty;
    core::Px price;
    core::Ratio exact_price;
    std::string seq;
    std::optional<std::int64_t> ts_utc_ms;
    std::size_t orig_idx{0};
    core::Ratio exact_qty{};  // R8-02: exact 8-dp deal quantity (supports US fractional fills summing to whole shares)
};

struct BrokerTradeStatus {
    std::string broker_order_id;
    std::string symbol;
    core::Action action{core::Action::Buy};
    bool has_action{false};  // P1-02: true when broker wire explicitly carried Buy/Sell even if symbol is empty
    TradeStatus status{TradeStatus::Submitted};
    core::Shares order_qty;
    core::Shares filled_qty;  // Observed whole-share floor. A corrupt deals sum cannot raise this above deal_quantity.
    std::optional<core::Px> avg_fill_price;
    std::optional<core::Px> limit_price;
    core::Shares deals_qty;  // Shioaji whole shares with priced executions. Use filled_qty for the observed floor.
    bool price_is_tentative{false};
    bool avg_price_is_fallback{false};  // R11-01: true when avg_fill_price came ONLY from order limit price (not broker avg)
    bool has_fractional_fill{false};
    bool unverified_cancel{false};  // NEW-P0-04: unresolved partial/unverified cancel (never expires or stamps working!)
    bool identity_conflict{false};  // P2-01: native tracker detected contradicting trade identity (zero fill impact!)
    bool deal_conflict{false};      // R7-05: contradictory/corrupt/overflowing deals[] -> quarantine BEFORE booking fills!
    std::optional<core::Ratio> exact_filled_qty;  // If present, the same cumulative floor including fractional shares.
    std::optional<core::Ratio> exact_avg_fill_price;  // TW/US execution average before rounding to the 4-place display price.
    std::optional<core::Money> exact_cum_gross;       // C2: single-rounded 2-dp exact sum(deal_px * deal_qty) when deals cover filled_qty
    std::optional<core::Money> exact_cum_value;       // C2: 4-dp exact sum(deal_px * deal_qty) for cum_filled_value_usd
    std::vector<BrokerDeal> deals;                    // P1-07: chronological per-deal qty & price for interleaved partial fills
    std::string message;
    std::string status_detail;  // "" | "inactive_pending" | "pending_submit" | "partial_without_fill"
    // P1-03: broker trade metadata for strict unknown-order matching
    std::optional<storage::OrderKind> order_type;
    std::optional<TifType> tif;
    std::string custom_field;
    std::optional<std::int64_t> order_datetime_ms;
    std::string trade_date_ymd;  // YYYY-MM-DD fallback from order.trade_date when order_datetime is omitted
    bool cancel_evidence_conflict{false};  // A later cancel report contradicted this observation.
    bool unproven_working{false};  // PendingSubmit, Inactive or an unrecognized broker status.
    bool price_conflict{false};    // Conflicting execution prices for the same fill quantity.
    std::optional<core::Ratio> sdk_deal_avg{};  // Complete US executions rounded as Shioaji reports avg_price (6 dp).
    // Execution evidence is independent of chronological slice availability. All quantities here are shares.
    core::Ratio priced_filled_qty{};  // 8-place sum of identified positive-price executions, never inferred from avg_price.
    std::optional<core::Ratio> deal_min_price{}, deal_max_price{};  // 8-place extrema, even for unordered deals.
    bool unpriced_deals_present{false};  // Unresolved after same-sequence backfills. No official aggregate price.
    bool deal_data_anomaly{false};       // Invalid execution data in this report. Re-evaluate on the next poll.
    // Pre-comparison observation. A transition can be quarantined without losing the candidate for the next poll.
    std::optional<core::Ratio> raw_avg_fill_price{};
    bool price_corroborated{false};  // Two coherent polls for the same dated order and exact cumulative quantity.
    bool no_open_remainder{false};  // Preserve terminal evidence when a price dispute changes status to Unknown.
};

struct BrokerOrderResult {
    std::string broker_order_id;
    OrderOutcome status{OrderOutcome::Rejected};
    std::optional<core::Px> fill_price;
    core::Money notional;  // USD for US brokers, TWD for TW brokers (Python *_usd field names)
    core::Money fee;
    std::string message;
    BrokerErrorCode error_code{BrokerErrorCode::None};
    // Shioaji retains a validated trade echo for every outcome. Presence alone proves neither
    // working status nor a bookable price. A pre-allocation reply may have no broker order ID.
    std::optional<BrokerTradeStatus> initial_trade;
};

struct BrokerPosition {
    std::string symbol;
    core::Shares quantity;
    core::Px avg_price;
    core::Px last_price;
    core::Ratio fractional_quantity;
    std::optional<core::Shares> yd_quantity;
};

struct BrokerSettlement {
    std::string date;
    core::Money amount;  // negative = payable
    std::optional<std::int64_t> t_day;
    std::string currency;

    static bool valid_tw_offset(std::optional<std::int64_t> t) noexcept { return t && *t >= 0 && *t <= 5; }
};

struct BrokerAccountBalance {
    std::string currency = "USD";
    core::Money available_cash;
    std::optional<core::Money> total_cash;
    core::Money pending_settlement;  // receivable - payable
    core::Money pending_payable;
    core::Money pending_receivable;
    std::vector<BrokerSettlement> settlement_rows;  // active per-date settlement rows (e.g. TW T=0/1/2)
    bool settlement_verified{true};
    // True ONLY when the broker returned a non-null settlement payload that failed structural/row parsing
    // (non-array or row missing amount/currency). Ledger-compensated fallback is FORBIDDEN when malformed!
    bool settlement_payload_malformed{false};
    // Scrubbed, human-readable diagnostic reason whenever settlement_verified == false (empty when verified).
    std::string settlement_error;
    // True for prefunded sub-brokerage accounts (e.g. SinoPac US H-account IntlAccountBalance) where `total_cash`
    // (`balance` / upstream TSHK3052 BuyingPower) already deducts executed buys before next-day settlements() lists them.
    bool buy_settlements_prefunded{false};
    std::string raw_status;
    std::string message;

    [[nodiscard]] bool has_unkeyed_tw_settlement() const {
        for (const auto& row : settlement_rows) {
            if (!row.amount.is_zero() && !BrokerSettlement::valid_tw_offset(row.t_day) &&
                !core::parse_iso_date(row.date)) return true;
        }
        return false;
    }
};

struct DispositionInfo {
    std::int64_t level{0};
    std::int64_t match_interval_min{0};
    std::int64_t max_lots_single_order{0};
    std::int64_t max_lots_total_orders{0};
    core::Ratio prepay_ratio;
    bool status_unknown{false};  // P1-20: true when live disposition lookup failed transiently (fail-closed!)
    [[nodiscard]] bool active() const noexcept { return level > 0 || prepay_ratio.is_positive(); }
    // base.py needs_prepay(qty_shares): lots = qty / 1000 (exact rational compare, no float).
    [[nodiscard]] bool needs_prepay(core::Shares qty) const noexcept;
    // H11: separate single-order and cumulative-daily lot checks so daily total never trips single-order cap.
    [[nodiscard]] bool needs_prepay_with_daily(core::Shares single_qty, core::Shares daily_total_qty) const noexcept;
};

struct ReserveStockDetailItem {
    std::string symbol;
    core::Shares shares;
    bool status{false};
    std::string info;
    std::optional<std::int64_t> ts_utc_ms;
};

// P1-03 (Rule 6): explicit structured disposition reserve outcome distinguishing definitely-unsent / explicit
// broker rejection from true outcome_unknown so unsent local refusals NEVER deadlock same-day protective sells!
enum class ReserveOutcomeKind : std::uint8_t {
    Accepted = 0,
    DefinitelyUnsent = 1,
    Rejected = 2,
    OutcomeUnknown = 3,
};

struct ReserveStockOutcome {
    ReserveOutcomeKind kind{ReserveOutcomeKind::DefinitelyUnsent};
    std::string message;
    [[nodiscard]] bool accepted() const noexcept { return kind == ReserveOutcomeKind::Accepted; }
    [[nodiscard]] bool outcome_unknown() const noexcept { return kind == ReserveOutcomeKind::OutcomeUnknown; }
};

// R12-16: structured cancel dispatch state distinguishing definitely-unsent local/pre-RPC refusals from sent/unknown.
enum class CancelDispatchState : std::uint8_t {
    Unsent = 0,
    Dispatched = 1,
    Unknown = 2,
};

struct BrokerCancelOutcome {
    bool ok{false};
    std::string message;
    CancelDispatchState dispatch{CancelDispatchState::Unknown};  // Unsent includes a read-only preflight and a proven SDK refusal.
    core::Shares observed_deal_qty{};
    std::optional<core::Px> observed_avg_price{};
    // Even Unsent can carry a clean first observation. Compare it to the ledger before retrying.
    std::optional<BrokerTradeStatus> observed_trade{};
    bool evidence_conflict{false};  // Excludes an isolated price change on an unsent preflight.
    std::optional<core::Ratio> observed_exact_qty{};  // Maximum cumulative shares, including fractional executions.
    bool has_fractional_observed{false};
    bool price_conflict{false};
    std::optional<core::Ratio> observed_exact_avg_price{};  // Official average at observed_exact_qty, never a limit fallback.
    [[nodiscard]] bool sent_or_unknown() const noexcept { return dispatch != CancelDispatchState::Unsent; }
};

struct QuoteLiveness {
    bool stream_alive{false};
    std::optional<std::int64_t> stream_age_ms;
    bool symbol_session_today{false};
    std::string message;
};

struct MarketOpenEvidence {
    std::string tw_date;
    bool contract_fresh_today{false};
    bool real_tick_after_open{false};
};

struct OddLotQuote {
    std::string symbol;
    std::optional<core::Px> ask1;
    std::optional<core::Px> bid1;
    std::optional<core::Px> last;
    std::int64_t ask1_volume{0};
    std::int64_t bid1_volume{0};
    std::optional<std::int64_t> book_age_ms;
    std::optional<std::int64_t> trade_age_ms;
};

struct BestBidAsk {
    std::optional<core::Px> bid1;
    std::optional<core::Px> ask1;
    std::optional<std::int64_t> book_age_ms;
};

struct LiveBookLevel {
    core::Px price;
    std::int64_t volume{0};
    std::int64_t diff_volume{0};
    friend bool operator==(const LiveBookLevel&, const LiveBookLevel&) = default;
};

struct LiveBookEvent {
    std::string symbol;
    bool intraday_odd{false};
    std::uint8_t depth_levels{1};  // 5 for TW L2, 1 for US L1 BBO / snapshot
    std::vector<LiveBookLevel> bids;
    std::vector<LiveBookLevel> asks;
    std::int64_t ts_utc_ms{0};
    bool stale{false};
    std::string session;  // "" | "regular" | "pre" | "after" | "overnight"
    std::string source;   // "shioaji_tw_l2" | "shioaji_us_l1" | "snapshot"
};

struct LiveTradeEvent {
    std::string symbol;
    bool intraday_odd{false};
    core::Px price;
    std::int64_t volume{0};
    std::int64_t ts_utc_ms{0};
    std::int8_t tick_type{0};  // 1 = outer/buy-initiated, 2 = inner/sell-initiated, 0 = neutral
    std::optional<std::int64_t> bid_side_total_vol;
    std::optional<std::int64_t> ask_side_total_vol;
    std::string session;
};

struct ApiUsage {
    std::int64_t connections{0};
    std::int64_t bytes{0};
    std::int64_t limit_bytes{0};
    std::int64_t remaining_bytes{0};
};

struct QuotaStats {
    std::int64_t snapshot_requests{0};
    std::int64_t snapshot_symbols_requested{0};
    std::int64_t free_quote_requests{0};
    std::int64_t browse_cache_hits{0};
    std::int64_t quiet_hold_hits{0};
    bool quote_quiet_mode{false};
};

struct BrokerConnectionStatus {
    core::BrokerType broker_type{core::BrokerType::Paper};
    bool connected{false};
    std::string account_id;
    std::string mode_label;
    bool shioaji_installed{false};
    bool supports_us_subbrokerage{true};
    bool degraded{false};
    bool quote_fallback_active{false};
    std::string message;
    core::Market market{core::Market::US};
    std::string currency = "USD";
    std::int64_t subscribed_count{0};
    std::int64_t subscription_limit{150};
    std::optional<ApiUsage> usage;
    QuotaStats quota;
    std::optional<std::string> ca_expire_at;  // Taipei ISO date
    std::optional<std::int64_t> ca_days_left;
    bool ca_expiry_warning{false};
    bool ca_expired{false};
    bool maintenance_window{false};
};

// shioaji_common.ca_status_fields: days_left = floor((exp - now) / 1 day); warning at <= 30 days or expired.
struct CaStatus {
    std::optional<std::string> expire_at;
    std::optional<std::int64_t> days_left;
    bool warning{false};
    bool expired{false};
};
inline constexpr std::int64_t kCaExpiryWarningDays = 30;
CaStatus ca_status_fields(std::optional<std::int64_t> expire_utc_ms, bool expired_flag, std::int64_t now_utc_ms);

// "1,234.50" (Python f"{x:,.2f}") and "1,234" (f"{n:,}").
std::string fmt_money2(core::Px v);
std::string fmt_qty(core::Shares q);

}  // namespace gt::broker
