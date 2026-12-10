// GridTrader route C - M4-A per-account immutable read snapshot (see account_snapshot.hpp).
#include "engine/account_snapshot.hpp"

#include "engine/account_manager.hpp"
#include "engine/reservations.hpp"

namespace gt::engine {

SnapshotCell::SnapshotCell() { publish(std::make_shared<const AccountSnapshot>()); }

#if defined(__cpp_lib_atomic_shared_ptr) && __cpp_lib_atomic_shared_ptr >= 201711L
void SnapshotCell::publish(std::shared_ptr<const AccountSnapshot> s) noexcept { ptr_.store(std::move(s), std::memory_order_release); }
std::shared_ptr<const AccountSnapshot> SnapshotCell::load() const noexcept { return ptr_.load(std::memory_order_acquire); }
#else
void SnapshotCell::publish(std::shared_ptr<const AccountSnapshot> s) noexcept {
    while (guard_.test_and_set(std::memory_order_acquire)) {
    }
    ptr_.swap(s);
    guard_.clear(std::memory_order_release);
    // the previous snapshot (now in `s`) is released outside the guard
}
std::shared_ptr<const AccountSnapshot> SnapshotCell::load() const noexcept {
    while (guard_.test_and_set(std::memory_order_acquire)) {
    }
    std::shared_ptr<const AccountSnapshot> copy = ptr_;
    guard_.clear(std::memory_order_release);
    return copy;
}
#endif

std::shared_ptr<const AccountSnapshot> build_snapshot(EngineContext& ctx, std::uint64_t version) {
    auto s = std::make_shared<AccountSnapshot>();
    const storage::AppSettings settings = ctx.settings();
    s->version = version;
    s->published_utc_ms = ctx.now_ms();
    s->account = ctx.account();
    s->market = ctx.market();
    s->pools = ctx.pools();
    s->open_orders = ctx.db().list_open_orders_safe().valid;
    s->needs_review = ctx.db().list_needs_review_orders_safe().valid;
    s->bots = ctx.db().list_bots_safe().valid;
    s->manual_positions = ctx.db().list_manual_positions_safe().valid;
    s->kill_latched = ctx.kill().latched();
    s->kill_switch_active = ctx.kill().is_active(settings.kill_switch);
    s->recovery_complete = ctx.recovery_complete();
    try {
        s->kill_flag_persisted = ctx.db().kill_switch_flag();
    } catch (const std::exception&) {
        s->kill_flag_persisted = false;  // fail closed: a latched account stays monitored
    }
    s->queued_compensations = 0;
    try {
        s->queued_compensations = ctx.db().list_compensation_orders_safe(std::string("queued")).valid.size();
    } catch (const std::exception&) {
        s->queued_compensations = 1;
    }
    s->background_monitored = account_monitored_on_strand(ctx, false);
    try {
        const bool conn = ctx.broker().get_status().connected;
        s->broker_connected = conn;
        s->broker_live_connected = conn;
        s->broker_healthy = ctx.broker().is_healthy();
    } catch (const std::exception&) {
        s->broker_connected = true;
        s->broker_live_connected = false;
        s->broker_healthy = false;
    }
    try {
        const BuyReservations r = buy_reservations(ctx, settings, {}, true);
        s->reserved_buy = r.all;
        s->unconfirmed_buy = r.unconfirmed;
        s->free_local_cash = r2(max_money(s->pools.broker_cash_usd - r.all, Money{}));
    } catch (const std::exception&) {
        s->reserved_buy = Money{};
        s->unconfirmed_buy = Money{};
        s->free_local_cash = Money{};
    }
    s->last_cash_report = ctx.last_cash_report().json;
    s->dashboard = build_dashboard_view(ctx);
    return s;
}

}  // namespace gt::engine
