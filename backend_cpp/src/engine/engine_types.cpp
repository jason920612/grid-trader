// GridTrader route C - M4-A shared engine types (see engine_types.hpp).
#include "engine/engine_types.hpp"
#include "engine/review_resolution.hpp"

#include "core/crypto.hpp"
#include "market/feeds/market_data_provider_synth.hpp"
#include "storage/codec_bot.hpp"
#include "storage/codec_order.hpp"
#include "storage/codec_settings.hpp"

#include <chrono>
#include <mutex>

namespace gt::engine {

namespace {
std::mutex g_log_mutex;
std::shared_ptr<const core::Logger> g_logger;
}  // namespace

void set_engine_logger(std::shared_ptr<const core::Logger> logger) {
    const std::lock_guard<std::mutex> lock(g_log_mutex);
    g_logger = std::move(logger);
}

void log_event(core::LogLevel level, std::string_view event, const std::vector<core::LogField>& fields) {
    std::shared_ptr<const core::Logger> lg;
    {
        const std::lock_guard<std::mutex> lock(g_log_mutex);
        lg = g_logger;
    }
    if (!lg) return;
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count();
    lg->log(static_cast<std::int64_t>(ms), level, event, fields);
}

EngineEvent make_event(std::string type, Json payload) {
    if (!payload.is_object()) payload = Json::object();
    payload["event"] = type;
    return EngineEvent{std::move(type), std::move(payload)};
}

std::string_view to_string(BlockCode c) noexcept {
    switch (c) {
        case BlockCode::KillSwitch: return "kill_switch";
        case BlockCode::InsufficientCash: return "insufficient_cash";
        case BlockCode::BalanceUnavailable: return "balance_unavailable";
        case BlockCode::CashMismatch: return "cash_mismatch";
        case BlockCode::InsufficientShares: return "insufficient_shares";
        case BlockCode::RejectBackoff: return "reject_backoff";
        case BlockCode::MarketClosed: return "market_closed";
        case BlockCode::InvalidOrder: return "invalid_order";
        case BlockCode::PriceBand: return "price_band";
        case BlockCode::BrokerMismatch: return "broker_mismatch";
        case BlockCode::BrokerUnhealthy: return "broker_unhealthy";
        case BlockCode::RecoveryPending: return "recovery_pending";
    }
    return "unknown";
}

bool is_user_initiated(OrderOrigin o) noexcept {
    switch (o) {
        case OrderOrigin::ManualBot:
        case OrderOrigin::Spot: return true;
        case OrderOrigin::BotTranche:
        case OrderOrigin::BotTier:
        case OrderOrigin::Compensation: return false;
    }
    return false;
}

// ------------------------------------------------------------------------------------------- account profile
std::string_view AccountProfile::strict_acct_zh() const noexcept {
    if (core::is_paper(account)) return "";
    return core::is_live(account) ? "實盤" : "券商模擬盤";
}

std::string_view AccountProfile::overdraft_check_zh() const noexcept {
    return simulated_cash ? "請核對模擬資金池（可於錢包調整模擬資金）。" : "請立即核對券商交割款。";
}

std::string_view AccountProfile::broker_check_hint() const noexcept {
    return core::is_live(account) ? "歷史委託與永豐大戶投 App" : "歷史委託";
}

AccountProfile make_profile(core::BrokerType account, core::BrokerType broker) noexcept {
    AccountProfile p;
    p.account = account;
    p.broker = broker;
    p.market = core::market_of(account);
    p.paper = core::is_paper(broker);
    const auto sim = [](core::BrokerType b) { return !core::is_live(b); };  // paper + shioaji simulation accounts
    p.simulated_cash = sim(account) && sim(broker);
    p.live = core::is_live(account);
    switch (broker) {
        case core::BrokerType::ShioajiSim:
        case core::BrokerType::ShioajiLive:
        case core::BrokerType::ShioajiTwSim:
        case core::BrokerType::ShioajiTwLive: p.shioaji = true; break;
        case core::BrokerType::Paper:
        case core::BrokerType::Ibkr:
        case core::BrokerType::PaperTw: p.shioaji = false; break;
    }
    return p;
}

// --------------------------------------------------------------------------------------------- exact rounding
Money r2(Money m) { return core::round_to(m, 2, core::Round::HalfEven); }
Px r2(Px p) { return core::round_to(p, 2, core::Round::HalfEven); }
Money notional_2dp(Px price, Shares qty) { return r2(core::notional(price, qty)); }
Money notional_4dp(Px price, Shares qty) { return core::notional(price, qty); }

Money mul_frac_2dp(Money m, std::int64_t num, std::int64_t den) {
    if (den <= 0) throw std::invalid_argument("mul_frac_2dp: den <= 0");
    // raw (1e-4) * num / (den * 100) = the exact value in cents, rounded once.
    const std::int64_t cents = core::mul_div_or_throw(m.raw(), num, core::checked_mul(den, 100), core::Round::HalfEven);
    return Money::from_raw(core::checked_mul(cents, 100));
}

Money with_pct_2dp(Money m, Ratio pct) {
    // Python float evaluation round(m * (1.0 + pct / 100.0), 2) (emulated binary64): 98953 x 1.015 -> 100437.29, where
    // the exact decimal tie 100437.295 would round to .30.
    using feeds::pyfloat::Binary64;
    const Binary64 factor = Binary64::from_int(1) + Binary64::from_decimal(pct) / Binary64::from_int(100);
    return Money::from_raw(core::checked_mul((Binary64::from_decimal(m) * factor).round_cents(), 100));
}

Money pct_of_2dp(Money m, Ratio pct) { return mul_frac_2dp(m, pct.raw(), 100 * Ratio::kScale); }

Px per_share_2dp(Money total, std::int64_t n) {
    if (n <= 0) n = 1;
    return Px::from_raw(core::checked_mul(core::div_round_or_throw(total.raw(), core::checked_mul(n, 100), core::Round::HalfEven), 100));
}

Px per_share_4dp(Money total, std::int64_t n) {
    if (n <= 0) n = 1;
    return Px::from_raw(core::div_round_or_throw(total.raw(), n, core::Round::HalfEven));
}

Money abs_money(Money m) { return m.is_negative() ? -m : m; }

// ------------------------------------------------------------------------------------------------ formatting
namespace {
std::string group_int(const std::string& digits) {
    std::string out;
    for (std::size_t i = 0; i < digits.size(); ++i) {
        if (i > 0 && (digits.size() - i) % 3 == 0) out.push_back(',');
        out.push_back(digits[i]);
    }
    return out;
}
std::string grouped_fixed(std::int64_t raw, int decimals, int places) {
    std::string s = core::format_scaled_fixed(raw, decimals, places, core::Round::HalfEven);
    const bool neg = !s.empty() && s.front() == '-';
    if (neg) s.erase(0, 1);
    const std::size_t dot = s.find('.');
    const std::string ip = s.substr(0, dot);
    std::string out = (neg ? "-" : "") + group_int(ip);
    if (dot != std::string::npos) out += s.substr(dot);
    if (out == "-0" || out == "-0.00") out.erase(0, 1);
    return out;
}
}  // namespace

std::string fmt2(Money m) { return grouped_fixed(m.raw(), Money::kDecimals, 2); }
std::string fmt2(Px p) { return grouped_fixed(p.raw(), Px::kDecimals, 2); }
std::string fmt0(Money m) { return grouped_fixed(m.raw(), Money::kDecimals, 0); }
std::string fmt4(Px p) { return core::format_scaled_fixed(p.raw(), Px::kDecimals, 4, core::Round::HalfEven); }
std::string signed2(Money m) {
    const std::string s = fmt2(m);
    return (s.front() == '-') ? s : "+" + s;
}
std::string fmt_qty(Shares q) { return core::format_grouped(q.count()); }
std::string fmt_g(Ratio r) { return core::format_python_g(r.raw(), Ratio::kDecimals); }

// ------------------------------------------------------------------------------------------------ ids / enums
std::string new_id(std::string_view prefix, std::size_t hex_chars) {
    const std::string hex = core::crypto::hex_encode(core::crypto::random_bytes((hex_chars + 1) / 2));
    return std::string(prefix) + hex.substr(0, hex_chars);
}

std::string new_order_id() { return new_id("ord-", kOrderIdHexChars); }

core::Tif to_core_tif(storage::TifType t) noexcept {
    switch (t) {
        case storage::TifType::Day:
        case storage::TifType::Atc: return core::Tif::Day;
        case storage::TifType::Rod: return core::Tif::Rod;
        case storage::TifType::Ioc: return core::Tif::Ioc;
        case storage::TifType::Fok: return core::Tif::Fok;
    }
    return core::Tif::Day;
}

core::OrderType to_core_order_type(storage::OrderKind k, storage::TifType t) noexcept {
    switch (k) {
        case storage::OrderKind::Mkt: return core::OrderType::Mkt;
        case storage::OrderKind::Lmt: return t == storage::TifType::Atc ? core::OrderType::Atc : core::OrderType::Lmt;
    }
    return core::OrderType::Lmt;
}

storage::OrderKind to_order_kind(core::OrderType t) noexcept {
    switch (t) {
        case core::OrderType::Mkt: return storage::OrderKind::Mkt;
        case core::OrderType::Lmt:
        case core::OrderType::Atc: return storage::OrderKind::Lmt;
    }
    return storage::OrderKind::Lmt;
}

core::OrderLot tw_lot_for(Shares qty) noexcept {
    return qty.count() < Shares::kTwLot ? core::OrderLot::IntradayOdd : core::OrderLot::Common;
}

bool is_day_tif(storage::TifType t) noexcept {
    switch (t) {
        case storage::TifType::Day:
        case storage::TifType::Atc:
        case storage::TifType::Rod:
        case storage::TifType::Ioc:
        case storage::TifType::Fok: return true;
    }
    return false;
}

void set_status(storage::OrderRecord& o, core::OrderStatus to) {
    if (!core::can_transition(o.status, to)) {
        throw IllegalTransition("order " + o.id + ": illegal status transition " + std::string(core::to_string(o.status)) +
                                " -> " + std::string(core::to_string(to)));
    }
    if (to != core::OrderStatus::NeedsReview) o.review_kind.clear();
    o.status = to;
}

bool set_tranche_status(storage::TrancheState& t, core::TrancheStatus to) noexcept {
    if (!core::can_transition(t.status, to)) return false;
    t.status = to;
    return true;
}

bool set_tier_status(storage::TakeProfitTierState& t, core::TierStatus to) noexcept {
    if (!core::can_transition(t.status, to)) return false;
    t.status = to;
    return true;
}

namespace {
// Only legacy rows lack a running principal. Lifetime fees include past sells, so use them only
// when consistent with the recorded average. Subsequent mutations carry the gross independently.
Money opening_gross(std::optional<Money> pure, Shares shares, Money basis, Px avg, std::optional<Money> fees) {
    if (!shares.is_positive()) return {};
    if (pure) return *pure;
    if (fees && basis > *fees && per_share_2dp(basis - *fees, shares.count()) == avg) return r2(basis - *fees);
    const auto legacy = notional_2dp(avg, shares);
    return basis.is_positive() && legacy > basis && legacy - basis <= Money::from_raw(core::checked_mul(shares.count(), 50))
               ? basis : legacy;
}
}  // namespace

Money held_gross(const storage::BotConfig& b) {
    return opening_gross(b.pure_cost, b.total_shares, b.total_cost_basis, b.avg_cost, b.fees_paid_usd);
}
Money held_gross(const storage::ManualPosition& p) {
    return opening_gross(p.pure_cost, p.shares, p.total_cost_basis, p.avg_cost, std::nullopt);
}
Money held_gross(const storage::EtfConstituent& c) {
    return opening_gross(c.pure_cost, c.shares, c.total_cost_basis, c.avg_cost, c.fees_paid_usd);
}
Money gross_after_sale(Money gross, Shares before, Shares sold) {
    if (sold >= before) return {};
    return r2(gross - mul_frac_2dp(gross, sold.count(), before.count()));
}

Json order_json(const storage::OrderRecord& o) {
    Json row = storage::codec::encode_order(o);
    if ((o.tentative_fill_price || o.pricing_requires_deals) && !row.contains("review_kind")) row["review_kind"] = "tentative_price";
    if (o.manually_filled || o.manual_fill_reversed || o.fee_manually_verified ||
        o.status == core::OrderStatus::NeedsReview || o.status == core::OrderStatus::Unknown ||
        o.status == core::OrderStatus::CancelPending || o.status == core::OrderStatus::PendingSubmit || o.tentative_fill_price) {
        row["review_revision"] = review_revision(o);
        row["fee_manually_verified"] = o.fee_manually_verified;
    }
    return row;
}
Json bot_json(const storage::BotConfig& b) { return storage::codec::encode_bot(b); }
Json pools_json(const storage::AccountPools& p) { return storage::codec::encode_pools(p); }
Json money_json(Money m) { return storage::codec::raw_to_json(m.raw(), Money::kDecimals); }
Json px_json(Px p) { return storage::codec::raw_to_json(p.raw(), Px::kDecimals); }

}  // namespace gt::engine
