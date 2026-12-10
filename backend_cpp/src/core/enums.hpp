// GridTrader route C - domain enumerations, their JSON strings (identical to backend/models.py and the engine's
// Python literals) and the state-transition whitelists.
//
// Every switch over these enums lists every enumerator explicitly (no `default:`), so adding an enumerator is a
// compile error (MSVC /we4061 /we4062, clang/gcc -Wswitch-enum -Werror) until every mapping handles it.
#pragma once

#include <array>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string_view>

namespace gt::core {

enum class Market : std::uint8_t { US, TW };
enum class BrokerType : std::uint8_t { Paper, ShioajiSim, ShioajiLive, Ibkr, PaperTw, ShioajiTwSim, ShioajiTwLive };
enum class Action : std::uint8_t { Buy, Sell };
enum class OrderType : std::uint8_t { Lmt, Mkt, Atc };
enum class Tif : std::uint8_t { Day, Rod, Ioc, Fok };
enum class OrderLot : std::uint8_t { Common, IntradayOdd };
enum class OrderStatus : std::uint8_t {
    PendingSubmit, Submitted, PartiallyFilled, CancelPending, Filled, Cancelled, Rejected, Unknown, NeedsReview, Expired
};
enum class TrancheStatus : std::uint8_t {
    Waiting, Staged, Submitted, CancelPending, Unknown, PendingApproval, Filled, Skipped
};
enum class TierStatus : std::uint8_t {
    Waiting, Staged, Submitted, CancelPending, Unknown, Armed, Exiting, PendingApproval, Filled
};
enum class CompStatus : std::uint8_t {
    Queued, Processing, RestingLimit, Executed, ConvertedToSignal, CancelledGapChase, CancelledGapDrop,
    ExpiredUnfilled, CancelledUser, Failed
};
enum class BotStatus : std::uint8_t { Monitoring, Holding, Trailing, Paused };
enum class RejectCategory : std::uint8_t {
    MarketClosed, OutOfPriceBand, InsufficientSellableQty, CashOrQuotaLimit, DispositionPrepayRequired, CaExpired,
    RateLimited, SystemMaintenance, Other
};
enum class SessionCode : std::uint8_t {
    Rth, RthOpenBuffer, PreMarket, AfterHours, Overnight23h, SettlementPause, Weekend, Holiday
};
enum class CorpActionKind : std::uint8_t { CashDividend, Rights, Unknown };
enum class EvalMode : std::uint8_t { Poll10s, Event };

// ---------------------------------------------------------------------------------------------------------
// JSON strings
// ---------------------------------------------------------------------------------------------------------
std::string_view to_string(Market v) noexcept;
std::string_view to_string(BrokerType v) noexcept;
std::string_view to_string(Action v) noexcept;
std::string_view to_string(OrderType v) noexcept;
std::string_view to_string(Tif v) noexcept;
std::string_view to_string(OrderLot v) noexcept;
std::string_view to_string(OrderStatus v) noexcept;
std::string_view to_string(TrancheStatus v) noexcept;
std::string_view to_string(TierStatus v) noexcept;
std::string_view to_string(CompStatus v) noexcept;
std::string_view to_string(BotStatus v) noexcept;
std::string_view to_string(RejectCategory v) noexcept;
std::string_view to_string(SessionCode v) noexcept;
std::string_view to_string(CorpActionKind v) noexcept;
std::string_view to_string(EvalMode v) noexcept;

// Shioaji wire spelling of an action ("Buy" / "Sell").
std::string_view to_shioaji_string(Action v) noexcept;

template <class E>
struct EnumValues;
#define GT_ENUM_VALUES(E, ...)                                                       \
    template <>                                                                      \
    struct EnumValues<E> {                                                           \
        static constexpr std::array all{__VA_ARGS__};                                \
    }
GT_ENUM_VALUES(Market, Market::US, Market::TW);
GT_ENUM_VALUES(BrokerType, BrokerType::Paper, BrokerType::ShioajiSim, BrokerType::ShioajiLive, BrokerType::Ibkr,
               BrokerType::PaperTw, BrokerType::ShioajiTwSim, BrokerType::ShioajiTwLive);
GT_ENUM_VALUES(Action, Action::Buy, Action::Sell);
GT_ENUM_VALUES(OrderType, OrderType::Lmt, OrderType::Mkt, OrderType::Atc);
GT_ENUM_VALUES(Tif, Tif::Day, Tif::Rod, Tif::Ioc, Tif::Fok);
GT_ENUM_VALUES(OrderLot, OrderLot::Common, OrderLot::IntradayOdd);
GT_ENUM_VALUES(OrderStatus, OrderStatus::PendingSubmit, OrderStatus::Submitted, OrderStatus::PartiallyFilled,
               OrderStatus::CancelPending, OrderStatus::Filled, OrderStatus::Cancelled, OrderStatus::Rejected,
               OrderStatus::Unknown, OrderStatus::NeedsReview, OrderStatus::Expired);
GT_ENUM_VALUES(TrancheStatus, TrancheStatus::Waiting, TrancheStatus::Staged, TrancheStatus::Submitted,
               TrancheStatus::CancelPending, TrancheStatus::Unknown, TrancheStatus::PendingApproval,
               TrancheStatus::Filled, TrancheStatus::Skipped);
GT_ENUM_VALUES(TierStatus, TierStatus::Waiting, TierStatus::Staged, TierStatus::Submitted, TierStatus::CancelPending,
               TierStatus::Unknown, TierStatus::Armed, TierStatus::Exiting, TierStatus::PendingApproval,
               TierStatus::Filled);
GT_ENUM_VALUES(CompStatus, CompStatus::Queued, CompStatus::Processing, CompStatus::RestingLimit, CompStatus::Executed,
               CompStatus::ConvertedToSignal, CompStatus::CancelledGapChase, CompStatus::CancelledGapDrop,
               CompStatus::ExpiredUnfilled, CompStatus::CancelledUser, CompStatus::Failed);
GT_ENUM_VALUES(BotStatus, BotStatus::Monitoring, BotStatus::Holding, BotStatus::Trailing, BotStatus::Paused);
GT_ENUM_VALUES(RejectCategory, RejectCategory::MarketClosed, RejectCategory::OutOfPriceBand,
               RejectCategory::InsufficientSellableQty, RejectCategory::CashOrQuotaLimit,
               RejectCategory::DispositionPrepayRequired, RejectCategory::CaExpired, RejectCategory::RateLimited,
               RejectCategory::SystemMaintenance, RejectCategory::Other);
GT_ENUM_VALUES(SessionCode, SessionCode::Rth, SessionCode::RthOpenBuffer, SessionCode::PreMarket,
               SessionCode::AfterHours, SessionCode::Overnight23h, SessionCode::SettlementPause, SessionCode::Weekend,
               SessionCode::Holiday);
GT_ENUM_VALUES(CorpActionKind, CorpActionKind::CashDividend, CorpActionKind::Rights, CorpActionKind::Unknown);
GT_ENUM_VALUES(EvalMode, EvalMode::Poll10s, EvalMode::Event);
#undef GT_ENUM_VALUES

static_assert(EnumValues<BrokerType>::all.size() == 7 && EnumValues<OrderStatus>::all.size() == 10 &&
              EnumValues<TrancheStatus>::all.size() == 8 && EnumValues<TierStatus>::all.size() == 9 &&
              EnumValues<CompStatus>::all.size() == 10 && EnumValues<BotStatus>::all.size() == 4 &&
              EnumValues<RejectCategory>::all.size() == 9 && EnumValues<SessionCode>::all.size() == 8);

// Exact (case-sensitive) inverse of to_string.
template <class E>
std::optional<E> parse_enum(std::string_view text) noexcept {
    for (const E e : EnumValues<E>::all) {
        if (to_string(e) == text) return e;
    }
    return std::nullopt;
}

// Python TifType ("DAY","ATC","ROD","IOC","FOK"): "ATC" is an order type at the close (DAY validity).
struct LegacyTif {
    OrderType order_type;
    Tif tif;
};
std::optional<LegacyTif> parse_legacy_tif(std::string_view text, OrderType base = OrderType::Lmt) noexcept;

Market market_of(BrokerType b) noexcept;
bool is_live(BrokerType b) noexcept;   // real money (shioaji_live / shioaji_tw_live / ibkr)
bool is_paper(BrokerType b) noexcept;  // in-process paper broker
bool is_terminal(OrderStatus s) noexcept;

// ---------------------------------------------------------------------------------------------------------
// State-transition whitelists.  Re-asserting the current state (from == to) is always allowed (idempotent
// broker reports).  OrderStatus follows strategy_engine.py's late-fill recovery (P0-3): a fill that arrives
// after a local cancelled / rejected / expired / needs_review verdict is still settled.
//
// Out-of-range values (a corrupted byte, a bad static_cast) never reach a shift: every enumerator index is
// checked against EnumValues<E>::all (dense 0..N-1, N <= 32, enforced below) first, so no transition test can
// shift by >= 32 bits (undefined behaviour) and an unknown value is never a valid source or target.
// ---------------------------------------------------------------------------------------------------------
template <class E>
constexpr bool is_known_enum(E e) noexcept {
    return static_cast<std::size_t>(e) < EnumValues<E>::all.size();
}

namespace detail {
template <class E>
constexpr bool dense_and_fits_32() noexcept {
    for (std::size_t i = 0; i < EnumValues<E>::all.size(); ++i) {
        if (static_cast<std::size_t>(EnumValues<E>::all[i]) != i) return false;
    }
    return EnumValues<E>::all.size() <= 32;
}
template <class E>
constexpr std::uint32_t bit(E e) noexcept {
    return is_known_enum(e) ? (std::uint32_t{1} << static_cast<unsigned>(e)) : 0U;
}
template <class E>
constexpr std::uint32_t bits(std::initializer_list<E> es) noexcept {
    std::uint32_t m = 0;
    for (const E e : es) m |= bit(e);
    return m;
}
}  // namespace detail

static_assert(detail::dense_and_fits_32<OrderStatus>() && detail::dense_and_fits_32<TrancheStatus>() &&
              detail::dense_and_fits_32<TierStatus>() && detail::dense_and_fits_32<CompStatus>() &&
              detail::dense_and_fits_32<BotStatus>());

constexpr std::uint32_t allowed_targets(OrderStatus from) noexcept {
    using S = OrderStatus;
    switch (from) {
        case S::PendingSubmit:
            return detail::bits({S::Submitted, S::PartiallyFilled, S::CancelPending, S::Filled, S::Cancelled,
                                 S::Rejected, S::Unknown, S::NeedsReview, S::Expired});
        case S::Submitted:
            return detail::bits({S::PartiallyFilled, S::CancelPending, S::Filled, S::Cancelled, S::Rejected,
                                 S::Unknown, S::NeedsReview, S::Expired});
        case S::PartiallyFilled:  // red-team P1-1: a broker "Failed" verdict on a partly filled order -> rejected
            return detail::bits({S::CancelPending, S::Filled, S::Cancelled, S::Rejected, S::Unknown, S::NeedsReview,
                                 S::Expired});
        case S::CancelPending:  // red-team P1-1: the exchange rejects the order before the cancel lands
            return detail::bits({S::Submitted, S::PartiallyFilled, S::Filled, S::Cancelled, S::Rejected, S::Unknown,
                                 S::NeedsReview, S::Expired});
        case S::Unknown:
            return detail::bits({S::Submitted, S::PartiallyFilled, S::CancelPending, S::Filled, S::Cancelled,
                                 S::Rejected, S::NeedsReview, S::Expired});
        case S::NeedsReview:  // red-team P1-1: sync finds the reviewed order still working at the broker
                              // M2 red-team P1-5: emergency cancel / kill-all must be able to cancel it
            return detail::bits({S::Submitted, S::PartiallyFilled, S::CancelPending, S::Filled, S::Cancelled,
                                 S::Rejected, S::Unknown, S::Expired});
        case S::Cancelled:
            return detail::bits({S::PartiallyFilled, S::Filled, S::NeedsReview});
        case S::Rejected:
        case S::Expired:
            return detail::bits({S::PartiallyFilled, S::Filled, S::Cancelled, S::NeedsReview});
        case S::Filled:
            return detail::bits({S::NeedsReview});
    }
    return 0;
}

constexpr std::uint32_t allowed_targets(TrancheStatus from) noexcept {
    using S = TrancheStatus;
    switch (from) {
        case S::Waiting:
            return detail::bits({S::Staged, S::Submitted, S::Unknown, S::Filled, S::Skipped});
        case S::Staged:
            return detail::bits({S::Waiting, S::Submitted, S::CancelPending, S::Unknown, S::Filled});
        case S::Submitted:
            return detail::bits({S::Waiting, S::CancelPending, S::Unknown, S::Filled});
        case S::CancelPending:
            return detail::bits({S::Waiting, S::Submitted, S::Unknown, S::Filled});
        case S::Unknown:
            return detail::bits({S::Waiting, S::Staged, S::Submitted, S::CancelPending, S::Filled});
        case S::Filled:  // new cycle; M2 red-team P1-5: a manual fill reversal (成交沖正) re-opens it as unknown
            return detail::bits({S::Waiting, S::Unknown});
        case S::PendingApproval:  // legacy rows: healed back to waiting on load
        case S::Skipped:
            return detail::bits({S::Waiting});
    }
    return 0;
}

constexpr std::uint32_t allowed_targets(TierStatus from) noexcept {
    using S = TierStatus;
    switch (from) {
        case S::Waiting:
            return detail::bits({S::Staged, S::Submitted, S::Unknown, S::Armed, S::Exiting, S::Filled});
        case S::Staged:
            return detail::bits({S::Waiting, S::Submitted, S::CancelPending, S::Unknown, S::Armed, S::Filled});
        case S::Submitted:
            return detail::bits({S::Waiting, S::CancelPending, S::Unknown, S::Armed, S::Exiting, S::Filled});
        case S::CancelPending:
            return detail::bits({S::Waiting, S::Submitted, S::Unknown, S::Armed, S::Exiting, S::Filled});
        case S::Unknown:
            return detail::bits({S::Waiting, S::Staged, S::Submitted, S::CancelPending, S::Armed, S::Exiting,
                                 S::Filled});
        case S::Armed:
            return detail::bits({S::Waiting, S::Staged, S::Submitted, S::Unknown, S::Exiting, S::Filled});
        case S::Exiting:
            return detail::bits({S::Waiting, S::Submitted, S::CancelPending, S::Unknown, S::Armed, S::Filled});
        case S::PendingApproval:
            return detail::bits({S::Waiting});
        case S::Filled:  // P1-11: unsold shares re-arm the trailing tier; M2 P1-5: manual fill reversal -> unknown
            return detail::bits({S::Waiting, S::Armed, S::Unknown});
    }
    return 0;
}

constexpr std::uint32_t allowed_targets(CompStatus from) noexcept {
    using S = CompStatus;
    switch (from) {
        case S::Queued:
            return detail::bits({S::Processing, S::Executed, S::ExpiredUnfilled, S::CancelledUser, S::Failed});
        case S::Processing:  // red-team P1-10: temporary rejections re-queue the intent
            return detail::bits({S::Queued, S::Executed, S::ExpiredUnfilled, S::CancelledUser, S::Failed});
        case S::RestingLimit:  // legacy rows migrate back to queued; red-team P1-1: the user may cancel one first;
                               // M2 red-team P1-5: an unrecoverable legacy row is closed as failed
            return detail::bits({S::Queued, S::CancelledUser, S::Failed});
        case S::Executed:
        case S::ConvertedToSignal:
        case S::CancelledGapChase:
        case S::CancelledGapDrop:
        case S::ExpiredUnfilled:
        case S::CancelledUser:
            return 0;
        case S::Failed:  // proactive broker API reconciliation of unknown-outcome comps once order fate is confirmed
            return detail::bits({S::Executed});
    }
    return 0;
}

constexpr std::uint32_t allowed_targets(BotStatus from) noexcept {
    using S = BotStatus;
    switch (from) {
        case S::Monitoring:
        case S::Holding:
        case S::Trailing:
        case S::Paused:
            return detail::bits({S::Monitoring, S::Holding, S::Trailing, S::Paused});
    }
    return 0;
}

template <class E>
constexpr bool can_transition(E from, E to) noexcept {
    if (!is_known_enum(from) || !is_known_enum(to)) return false;  // never shift by an out-of-range index
    return from == to || (allowed_targets(from) & detail::bit(to)) != 0U;
}

static_assert(can_transition(OrderStatus::Submitted, OrderStatus::Filled));
static_assert(can_transition(OrderStatus::Cancelled, OrderStatus::Filled));  // late fill recovery
static_assert(!can_transition(OrderStatus::Filled, OrderStatus::Cancelled));
static_assert(!can_transition(CompStatus::Executed, CompStatus::Queued));
// red-team P1-1: the four legal transitions the Python engine performs
static_assert(can_transition(OrderStatus::CancelPending, OrderStatus::Rejected));
static_assert(can_transition(OrderStatus::PartiallyFilled, OrderStatus::Rejected));
static_assert(can_transition(OrderStatus::NeedsReview, OrderStatus::Submitted));
static_assert(can_transition(CompStatus::RestingLimit, CompStatus::CancelledUser));
// M2 red-team P1-5: emergency cancel of a reviewed order, manual fill reversal, failed legacy resting row
static_assert(can_transition(OrderStatus::NeedsReview, OrderStatus::CancelPending));
static_assert(can_transition(TrancheStatus::Filled, TrancheStatus::Unknown));
static_assert(can_transition(TierStatus::Filled, TierStatus::Unknown));
static_assert(can_transition(CompStatus::RestingLimit, CompStatus::Failed));
static_assert(can_transition(CompStatus::Failed, CompStatus::Executed));
static_assert(!can_transition(CompStatus::Failed, CompStatus::Queued));
static_assert(!can_transition(OrderStatus::Filled, OrderStatus::CancelPending));
static_assert(!can_transition(TrancheStatus::Skipped, TrancheStatus::Unknown));
// red-team P2-6: out-of-range values are rejected, never shifted
static_assert(!can_transition(static_cast<OrderStatus>(200), OrderStatus::Filled));
static_assert(!can_transition(OrderStatus::Submitted, static_cast<OrderStatus>(32)));
static_assert(!can_transition(static_cast<CompStatus>(40), static_cast<CompStatus>(40)));

}  // namespace gt::core
