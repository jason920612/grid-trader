// GridTrader route C - M4-A trading spine: shared engine types.
//
//   EngineEvent / EventSink / NotificationCallback   the strategy_engine `_emit` / `_push_notifications` hooks
//                                  (wired to the WebSocket broadcast and the Telegram notifier in M4-C)
//   GateBlocked                    a DEFINITELY-NOT-SENT refusal (kill switch, cash gate, guards, back-off): nothing
//                                  reached the broker, the caller may retry later (Python _KillSwitchBlockedOrder /
//                                  _InsufficientFundsBlockedOrder)
//   EngineError                    a user / state error (Python ValueError -> HTTP 400)
//   AccountProfile                 market semantics + Phase 20 wording of ONE account: TW accounts never show US
//                                  wording ("$", 美元, T+1, 美東) and US accounts never show TW wording; paper is a
//                                  local simulation ("模擬撮合"), never a broker; simulated cash is never a real 交割戶.
// Every amount is fixed point (Money / Px / Shares / Ratio); the helpers below round exactly once (half-even on the
// exact decimal value: Python's round() of the binary float differs only on exact ties - the documented golden
// known-difference class).
#pragma once

#include "core/enums.hpp"
#include "core/fixed.hpp"
#include "core/log.hpp"
#include "storage/codec_common.hpp"
#include "storage/domain_models.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace gt::engine {

// Structured diagnostics (NDJSON via core::Logger; secret keys redacted).  No logger installed = silent.
void set_engine_logger(std::shared_ptr<const core::Logger> logger);
void log_event(core::LogLevel level, std::string_view event, const std::vector<core::LogField>& fields = {});

using core::Money;
using core::Px;
using core::Ratio;
using core::Shares;
using Json = storage::codec::Json;

// ------------------------------------------------------------------------------------------------------- events
struct EngineEvent {
    std::string type;  // "order_submitted", "order_filled", "order_unknown", ...
    Json payload;      // always an object carrying "event": type
};
using EventSink = std::function<void(const EngineEvent&)>;
using NotificationCallback = std::function<void(const std::vector<EngineEvent>&)>;
EngineEvent make_event(std::string type, Json payload = Json::object());

// ------------------------------------------------------------------------------------------------------ errors
enum class BlockCode : std::uint8_t {
    KillSwitch,          // kill latch / DB kill switch
    InsufficientCash,    // anti-default cash gate
    BalanceUnavailable,  // live balance / settlements cannot be verified (strict mode)
    CashMismatch,        // broker cash materially below the local ledger
    InsufficientShares,  // SELL beyond the free (unreserved, T+0 / T+1 checked) shares
    RejectBackoff,       // repeated broker rejections of the same (symbol, side, category)
    MarketClosed,        // the session cannot execute now (caller queues the intent)
    InvalidOrder,        // lot / tick / order type / TIF rules
    PriceBand,           // outside today's TW limit band
    BrokerMismatch,      // broker adapter != ledger account (P0-7)
    BrokerUnhealthy,     // live broker disconnected / degraded (never counted as a rejection)
    RecoveryPending,     // startup recovery has not reconciled PendingSubmit rows yet
};
std::string_view to_string(BlockCode c) noexcept;

class GateBlocked : public std::runtime_error {
public:
    GateBlocked(BlockCode code, const std::string& message) : std::runtime_error(message), code_(code) {}
    [[nodiscard]] BlockCode code() const noexcept { return code_; }

private:
    BlockCode code_;
};

class EngineError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Optimistic-concurrency / stale-state conflict (mapped to HTTP 409 Conflict by API routes).
class ConflictError : public EngineError {
public:
    using EngineError::EngineError;
};

// An order / leg status change the whitelist (core::can_transition) refuses.  Thrown inside LedgerDb::atomic(), it
// rolls the whole multi-step write back.
class IllegalTransition : public std::logic_error {
public:
    using std::logic_error::logic_error;
};

// Who asked for an order: automated origins honour every reject back-off; user-initiated ones only the
// account-wide categories (rate limit / maintenance / CA expiry).
enum class OrderOrigin : std::uint8_t { BotTranche, BotTier, ManualBot, Spot, Compensation };
[[nodiscard]] bool is_user_initiated(OrderOrigin o) noexcept;

// ------------------------------------------------------------------------------------------- account profile
struct AccountProfile {
    core::BrokerType account{core::BrokerType::Paper};  // ledger (active_mode)
    core::BrokerType broker{core::BrokerType::Paper};   // adapter
    core::Market market{core::Market::US};
    bool paper{true};           // in-process paper broker (paper / paper_tw)
    bool simulated_cash{true};  // ledger AND broker are simulation accounts: local pools ARE the money
    bool live{false};           // real money (shioaji_live / shioaji_tw_live / ibkr)
    bool shioaji{false};        // SinoPac adapter (sim or live)

    [[nodiscard]] bool tw() const noexcept { return market == core::Market::TW; }
    [[nodiscard]] std::string_view currency() const noexcept { return tw() ? "TWD" : "USD"; }
    [[nodiscard]] std::string_view cur() const noexcept { return tw() ? "NT$" : "$"; }
    [[nodiscard]] std::string_view ccy_zh() const noexcept { return tw() ? "台幣" : "美元"; }
    [[nodiscard]] std::string_view settle_label() const noexcept { return tw() ? "T+2" : "T+1"; }
    [[nodiscard]] std::string_view market_zh() const noexcept { return tw() ? "台股" : "美股"; }
    [[nodiscard]] std::string_view trading_day_zh() const noexcept { return tw() ? "台北交易日" : "美東交易日"; }
    [[nodiscard]] std::string_view pool_zh() const noexcept { return simulated_cash ? "模擬交割戶" : "交割戶"; }
    [[nodiscard]] std::string_view broker_zh() const noexcept { return paper ? "模擬撮合" : "券商"; }
    [[nodiscard]] std::string_view strict_acct_zh() const noexcept;
    [[nodiscard]] std::string_view overdraft_check_zh() const noexcept;
    [[nodiscard]] std::string_view broker_check_hint() const noexcept;
};
AccountProfile make_profile(core::BrokerType account, core::BrokerType broker) noexcept;

// --------------------------------------------------------------------------------------------- exact rounding
Money r2(Money m);                                     // round(x, 2)
Px r2(Px p);                                           // round(px, 2)
Money notional_2dp(Px price, Shares qty);              // round(qty * price, 2)
Money notional_4dp(Px price, Shares qty);              // round(qty * price, 4) (exact: Px * shares)
// round(m * num / den, 2) with ONE rounding of the exact rational (den > 0).
Money mul_frac_2dp(Money m, std::int64_t num, std::int64_t den);
// round(m * (1 + pct / 100), 2) for a percent Ratio (buffers, skim ratios).
Money with_pct_2dp(Money m, Ratio pct);
Money pct_of_2dp(Money m, Ratio pct);                  // round(m * pct / 100, 2)
// round(raw_value / n, 2) for a Money total spread over n shares (avg cost); n > 0.
Px per_share_2dp(Money total, std::int64_t n);
Px per_share_4dp(Money total, std::int64_t n);
Money abs_money(Money m);
[[nodiscard]] inline Money max_money(Money a, Money b) { return a < b ? b : a; }
[[nodiscard]] inline Money min_money(Money a, Money b) { return b < a ? b : a; }
[[nodiscard]] inline Shares max_shares(Shares a, Shares b) { return a < b ? b : a; }
[[nodiscard]] inline Shares min_shares(Shares a, Shares b) { return b < a ? b : a; }
[[nodiscard]] inline Shares remaining(const storage::OrderRecord& o) {
    return max_shares(o.quantity - o.filled_quantity, Shares{});
}
inline constexpr Money kCent = Money::from_raw(100);  // 0.01

// ------------------------------------------------------------------------------------------------ formatting
std::string fmt2(Money m);                 // f"{x:,.2f}"
std::string fmt2(Px p);
std::string fmt0(Money m);                 // f"{x:,.0f}"
std::string fmt4(Px p);                    // f"{x:.4f}"
std::string signed2(Money m);              // f"{x:+,.2f}"
std::string fmt_qty(Shares q);             // f"{n:,}"
std::string fmt_g(Ratio r);                // f"{x:g}"

// ------------------------------------------------------------------------------------------------ ids / enums
std::string new_id(std::string_view prefix, std::size_t hex_chars);  // prefix + N lowercase CSPRNG hex (uuid4().hex[:N])
// M4-Fix-1 P2-4: order ids are "ord-" + 24 lowercase hex = 96 CSPRNG bits (Python's "ord-" + 8 hex is guessable).
inline constexpr std::size_t kOrderIdHexChars = 24;
std::string new_order_id();
core::Tif to_core_tif(storage::TifType t) noexcept;                  // ATC is a DAY order at the close
core::OrderType to_core_order_type(storage::OrderKind k, storage::TifType t) noexcept;
storage::OrderKind to_order_kind(core::OrderType t) noexcept;        // Atc -> Lmt
core::OrderLot tw_lot_for(Shares qty) noexcept;                      // < 1000 -> IntradayOdd
bool is_day_tif(storage::TifType t) noexcept;                        // DAY ATC ROD IOC FOK (all of them)

// Order status change through the whitelist; throws IllegalTransition (rolls the enclosing atomic() back).
void set_status(storage::OrderRecord& o, core::OrderStatus to);
// Leg status changes: an illegal leg transition is skipped (false) - fills must never be blocked by leg cosmetics.
bool set_tranche_status(storage::TrancheState& t, core::TrancheStatus to) noexcept;
bool set_tier_status(storage::TakeProfitTierState& t, core::TierStatus to) noexcept;

Money held_gross(const storage::BotConfig& bot);
Money held_gross(const storage::ManualPosition& pos);
Money held_gross(const storage::EtfConstituent& row);
Money gross_after_sale(Money gross, Shares before, Shares sold);
Json order_json(const storage::OrderRecord& o);
Json bot_json(const storage::BotConfig& b);
Json pools_json(const storage::AccountPools& p);
Json money_json(Money m);   // JSON number with 2..4 decimals (Python float)
Json px_json(Px p);

}  // namespace gt::engine
