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
    const auto open_safe = ctx.db().list_open_orders_safe();
    const auto review_safe = ctx.db().list_needs_review_orders_safe();
    const auto bots_safe = ctx.db().list_bots_safe();
    const auto manual_safe = ctx.db().list_manual_positions_safe();
    const auto etfs_safe = ctx.db().list_custom_etfs_safe();
    s->open_orders = open_safe.valid;
    s->needs_review = review_safe.valid;
    s->bots = bots_safe.valid;
    s->manual_positions = manual_safe.valid;
    s->custom_etfs = etfs_safe.valid;
    s->position_protections = list_position_protections(ctx);
    s->corrupt_protection_plans = list_corrupt_position_protections(ctx);
    std::size_t corrupt_total = open_safe.corrupt.size() + review_safe.corrupt.size() + bots_safe.corrupt.size() +
                                manual_safe.corrupt.size() + etfs_safe.corrupt.size() + s->corrupt_protection_plans.size();
    bool degraded = corrupt_total > 0;
    std::string reason = degraded ? ("detect corrupt ledger rows: " + std::to_string(corrupt_total)) : std::string();
    s->kill_latched = ctx.kill().latched();
    s->kill_switch_active = ctx.kill().is_active(settings.kill_switch);
    s->recovery_complete = ctx.recovery_complete();
    try {
        s->kill_flag_persisted = ctx.db().kill_switch_flag();
    } catch (const std::exception&) {
        s->kill_flag_persisted = false;  // fail closed: a latched account stays monitored
        s->kill_flag_unknown = true;     // R8-28: preserve unknown state so UI never renders kill_switch=off!
        s->kill_switch_active = true;
    }
    s->queued_compensations = 0;
    try {
        const auto comps_all = ctx.db().list_compensation_orders_safe();
        corrupt_total += comps_all.corrupt.size();
        if (!comps_all.corrupt.empty()) {
            degraded = true;
            if (reason.empty()) reason = "corrupt compensation rows: " + std::to_string(comps_all.corrupt.size());
        }
        for (const auto& c : comps_all.valid) {
            if (c.status == core::CompStatus::Queued) ++s->queued_compensations;
        }
    } catch (const std::exception& e) {
        s->queued_compensations = 1;
        degraded = true;
        if (reason.empty()) reason = e.what();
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
    } catch (const std::exception& e) {
        s->reserved_buy = Money{};
        s->unconfirmed_buy = Money{};
        s->free_local_cash = Money{};
        degraded = true;
        if (reason.empty()) reason = e.what();
    }
    s->last_cash_report = ctx.last_cash_report().json;
    try {
        s->dashboard = build_dashboard_view(ctx);
        if (s->dashboard.reservation_degraded) {
            degraded = true;
            if (reason.empty()) reason = "dashboard reservation degraded";
        }
    } catch (const std::exception& e) {
        degraded = true;
        if (reason.empty()) reason = e.what();
        s->dashboard.account = s->account;
        s->dashboard.market = s->market;
        s->dashboard.pools = s->pools;
        s->dashboard.open_orders = static_cast<std::int64_t>(s->open_orders.size());
        s->dashboard.needs_review = static_cast<std::int64_t>(s->needs_review.size());
        s->dashboard.queued_intents = static_cast<std::int64_t>(s->queued_compensations);
        s->dashboard.kill_switch = s->kill_switch_active;
        s->dashboard.free_cash = Money{};
        s->dashboard.reservation_degraded = true;
        s->dashboard.notices.push_back("⚠️ 儀表板快照組建異常，請檢查資料庫損毀紀錄");
    }
    try {
        s->ledger_stamp = ctx.db().mutation_stamp();
    } catch (const std::exception&) {
        s->ledger_stamp = {};
    }
    s->snapshot_degraded = degraded;
    s->snapshot_degraded_reason = std::move(reason);
    return s;
}

}  // namespace gt::engine
