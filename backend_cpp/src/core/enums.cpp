// GridTrader route C - enum <-> JSON string mappings (see enums.hpp).  Exhaustive switches, no `default:`.
#include "core/enums.hpp"

namespace gt::core {

std::string_view to_string(Market v) noexcept {
    switch (v) {
        case Market::US: return "US";
        case Market::TW: return "TW";
    }
    return "";
}

std::string_view to_string(BrokerType v) noexcept {
    switch (v) {
        case BrokerType::Paper: return "paper";
        case BrokerType::ShioajiSim: return "shioaji_sim";
        case BrokerType::ShioajiLive: return "shioaji_live";
        case BrokerType::Ibkr: return "ibkr";
        case BrokerType::PaperTw: return "paper_tw";
        case BrokerType::ShioajiTwSim: return "shioaji_tw_sim";
        case BrokerType::ShioajiTwLive: return "shioaji_tw_live";
    }
    return "";
}

std::string_view to_string(Action v) noexcept {
    switch (v) {
        case Action::Buy: return "BUY";
        case Action::Sell: return "SELL";
    }
    return "";
}

std::string_view to_shioaji_string(Action v) noexcept {
    switch (v) {
        case Action::Buy: return "Buy";
        case Action::Sell: return "Sell";
    }
    return "";
}

std::string_view to_string(OrderType v) noexcept {
    switch (v) {
        case OrderType::Lmt: return "LMT";
        case OrderType::Mkt: return "MKT";
        case OrderType::Atc: return "ATC";
    }
    return "";
}

std::string_view to_string(Tif v) noexcept {
    switch (v) {
        case Tif::Day: return "DAY";
        case Tif::Rod: return "ROD";
        case Tif::Ioc: return "IOC";
        case Tif::Fok: return "FOK";
    }
    return "";
}

std::string_view to_string(OrderLot v) noexcept {
    switch (v) {
        case OrderLot::Common: return "Common";
        case OrderLot::IntradayOdd: return "IntradayOdd";
    }
    return "";
}

std::string_view to_string(OrderStatus v) noexcept {
    switch (v) {
        case OrderStatus::PendingSubmit: return "pending_submit";
        case OrderStatus::Submitted: return "submitted";
        case OrderStatus::PartiallyFilled: return "partially_filled";
        case OrderStatus::CancelPending: return "cancel_pending";
        case OrderStatus::Filled: return "filled";
        case OrderStatus::Cancelled: return "cancelled";
        case OrderStatus::Rejected: return "rejected";
        case OrderStatus::Unknown: return "unknown";
        case OrderStatus::NeedsReview: return "needs_review";
        case OrderStatus::Expired: return "expired";
    }
    return "";
}

std::string_view to_string(TrancheStatus v) noexcept {
    switch (v) {
        case TrancheStatus::Waiting: return "waiting";
        case TrancheStatus::Staged: return "staged";
        case TrancheStatus::Submitted: return "submitted";
        case TrancheStatus::CancelPending: return "cancel_pending";
        case TrancheStatus::Unknown: return "unknown";
        case TrancheStatus::PendingApproval: return "pending_approval";
        case TrancheStatus::Filled: return "filled";
        case TrancheStatus::Skipped: return "skipped";
    }
    return "";
}

std::string_view to_string(TierStatus v) noexcept {
    switch (v) {
        case TierStatus::Waiting: return "waiting";
        case TierStatus::Staged: return "staged";
        case TierStatus::Submitted: return "submitted";
        case TierStatus::CancelPending: return "cancel_pending";
        case TierStatus::Unknown: return "unknown";
        case TierStatus::Armed: return "armed";
        case TierStatus::Exiting: return "exiting";
        case TierStatus::PendingApproval: return "pending_approval";
        case TierStatus::Filled: return "filled";
    }
    return "";
}

std::string_view to_string(CompStatus v) noexcept {
    switch (v) {
        case CompStatus::Queued: return "queued";
        case CompStatus::Processing: return "processing";
        case CompStatus::RestingLimit: return "resting_limit";
        case CompStatus::Executed: return "executed";
        case CompStatus::ConvertedToSignal: return "converted_to_signal";
        case CompStatus::CancelledGapChase: return "cancelled_gap_chase";
        case CompStatus::CancelledGapDrop: return "cancelled_gap_drop";
        case CompStatus::ExpiredUnfilled: return "expired_unfilled";
        case CompStatus::CancelledUser: return "cancelled_user";
        case CompStatus::Failed: return "failed";
    }
    return "";
}

std::string_view to_string(BotStatus v) noexcept {
    switch (v) {
        case BotStatus::Monitoring: return "monitoring";
        case BotStatus::Holding: return "holding";
        case BotStatus::Trailing: return "trailing";
        case BotStatus::Paused: return "paused";
    }
    return "";
}

std::string_view to_string(RejectCategory v) noexcept {
    switch (v) {
        case RejectCategory::MarketClosed: return "market_closed";
        case RejectCategory::OutOfPriceBand: return "out_of_price_band";
        case RejectCategory::InsufficientSellableQty: return "insufficient_sellable_qty";
        case RejectCategory::CashOrQuotaLimit: return "cash_or_quota_limit";
        case RejectCategory::DispositionPrepayRequired: return "disposition_prepay_required";
        case RejectCategory::CaExpired: return "ca_expired";
        case RejectCategory::RateLimited: return "rate_limited";
        case RejectCategory::SystemMaintenance: return "system_maintenance";
        case RejectCategory::Other: return "other";
    }
    return "";
}

std::string_view to_string(SessionCode v) noexcept {
    switch (v) {
        case SessionCode::Rth: return "rth";
        case SessionCode::RthOpenBuffer: return "rth_open_buffer";
        case SessionCode::PreMarket: return "pre_market";
        case SessionCode::AfterHours: return "after_hours";
        case SessionCode::Overnight23h: return "overnight_23h";
        case SessionCode::SettlementPause: return "settlement_pause";
        case SessionCode::Weekend: return "weekend";
        case SessionCode::Holiday: return "holiday";
    }
    return "";
}

std::string_view to_string(CorpActionKind v) noexcept {
    switch (v) {
        case CorpActionKind::CashDividend: return "cash_dividend";
        case CorpActionKind::Rights: return "rights";
        case CorpActionKind::Unknown: return "unknown";
    }
    return "";
}

std::string_view to_string(EvalMode v) noexcept {
    switch (v) {
        case EvalMode::Poll10s: return "poll_10s";
        case EvalMode::Event: return "event";
    }
    return "";
}

std::optional<LegacyTif> parse_legacy_tif(std::string_view text, OrderType base) noexcept {
    if (text == "ATC") return LegacyTif{OrderType::Atc, Tif::Day};
    const auto tif = parse_enum<Tif>(text);
    if (!tif) return std::nullopt;
    return LegacyTif{base, *tif};
}

Market market_of(BrokerType b) noexcept {
    switch (b) {
        case BrokerType::Paper:
        case BrokerType::ShioajiSim:
        case BrokerType::ShioajiLive:
        case BrokerType::Ibkr:
            return Market::US;
        case BrokerType::PaperTw:
        case BrokerType::ShioajiTwSim:
        case BrokerType::ShioajiTwLive:
            return Market::TW;
    }
    return Market::US;
}

bool is_live(BrokerType b) noexcept {
    switch (b) {
        case BrokerType::ShioajiLive:
        case BrokerType::ShioajiTwLive:
        case BrokerType::Ibkr:
            return true;
        case BrokerType::Paper:
        case BrokerType::ShioajiSim:
        case BrokerType::PaperTw:
        case BrokerType::ShioajiTwSim:
            return false;
    }
    return false;
}

bool is_paper(BrokerType b) noexcept {
    switch (b) {
        case BrokerType::Paper:
        case BrokerType::PaperTw:
            return true;
        case BrokerType::ShioajiSim:
        case BrokerType::ShioajiLive:
        case BrokerType::Ibkr:
        case BrokerType::ShioajiTwSim:
        case BrokerType::ShioajiTwLive:
            return false;
    }
    return false;
}

bool is_terminal(OrderStatus s) noexcept {
    switch (s) {
        case OrderStatus::Filled:
        case OrderStatus::Cancelled:
        case OrderStatus::Rejected:
        case OrderStatus::Expired:
            return true;
        case OrderStatus::PendingSubmit:
        case OrderStatus::Submitted:
        case OrderStatus::PartiallyFilled:
        case OrderStatus::CancelPending:
        case OrderStatus::Unknown:
        case OrderStatus::NeedsReview:
            return false;
    }
    return false;
}

}  // namespace gt::core
