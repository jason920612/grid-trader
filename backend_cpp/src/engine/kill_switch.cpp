// GridTrader route C - M4-A dual-layer kill switch (see kill_switch.hpp).
#include "engine/kill_switch.hpp"

#include "core/civil_time.hpp"
#include "engine/engine_types.hpp"
#include "storage/kill_marker.hpp"

namespace gt::engine {

KillSwitch::KillSwitch(storage::LedgerDb& db, std::filesystem::path marker_dir, core::BrokerType account,
                       const core::IClock& clock)
    : db_(db), marker_dir_(std::move(marker_dir)), account_(account), clock_(clock) {}

std::uint64_t KillSwitch::engage() noexcept {
    const std::lock_guard<std::mutex> lock(state_mutex_);
    latch_.store(true, std::memory_order_release);
    return epoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
}

bool KillSwitch::engage_and_mark() noexcept {
    const std::lock_guard<std::mutex> lock(state_mutex_);
    latch_.store(true, std::memory_order_release);
    epoch_.fetch_add(1, std::memory_order_acq_rel);
    if (marker_dir_.empty()) return false;
    try {
        return storage::write_kill_marker(marker_dir_, account_, core::format_iso_utc(clock_.now_utc_ms()));
    } catch (...) {
        return false;
    }
}

bool KillSwitch::marker_present() const {
    if (marker_dir_.empty()) return false;
    return storage::kill_marker_present(marker_dir_, account_);
}

bool KillSwitch::write_marker() {
    const std::lock_guard<std::mutex> lock(state_mutex_);
    if (marker_dir_.empty()) return false;
    return storage::write_kill_marker(marker_dir_, account_, core::format_iso_utc(clock_.now_utc_ms()));
}

void KillSwitch::clear_marker_locked() {
    if (marker_dir_.empty()) return;
    try {
        storage::clear_kill_marker(marker_dir_, account_);
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Warn, "kill_marker_clear_failed", {{"error", std::string(e.what())}});
    }
}

void KillSwitch::clear_marker() {
    const std::lock_guard<std::mutex> lock(state_mutex_);
    clear_marker_locked();
}

bool KillSwitch::restore_from_marker() {
    if (!marker_present()) return false;
    engage();
    log_event(core::LogLevel::Error, "kill_latch_marker_restored", {{"account", core::to_string(account_)}});
    try {
        db_.set_kill_switch_only(true, core::format_iso_utc(clock_.now_utc_ms()));
        if (db_.kill_switch_flag()) {
            db_.checkpoint();  // D06-P1-2: WAL is already fsync'd under synchronous=FULL; best-effort fold before clear
            clear_marker();
        }
    } catch (const std::exception& e) {
        // latch + marker retained: the account stays killed until SQLite accepts the flag
        log_event(core::LogLevel::Error, "kill_latch_marker_migration_failed", {{"error", std::string(e.what())}});
    }
    return true;
}

KillSwitch::PersistResult KillSwitch::ensure_persisted() {
    PersistResult r;
    if (!latched()) return r;
    try {
        const std::string now = core::format_iso_utc(clock_.now_utc_ms());
        const bool already = db_.kill_switch_flag();
        if (!already) db_.set_kill_switch_only(true, now);
        bool confirmed = db_.kill_switch_flag();
        if (latched() && !confirmed) {  // a concurrent release wrote false right after our write
            db_.set_kill_switch_only(true, now);
            confirmed = db_.kill_switch_flag();
        }
        if (latched() && !confirmed) {
            r.ok = false;
            r.error = "寫入急停旗標後回讀驗證仍為 False";
            return r;
        }
        db_.checkpoint();
        clear_marker();
        r.newly_persisted = !already && confirmed;
    } catch (const std::exception& e) {
        r.ok = false;
        r.error = e.what();
    }
    return r;
}

void KillSwitch::release() {
    std::uint64_t epoch_before = 0;
    {
        const std::lock_guard<std::mutex> lock(state_mutex_);
        epoch_before = epoch_.load(std::memory_order_acquire);
    }
    const std::string now = core::format_iso_utc(clock_.now_utc_ms());
    db_.set_kill_switch_only(false, now);  // outside the state lock: a concurrent kill never stalls
    bool raced = false;
    {
        const std::lock_guard<std::mutex> lock(state_mutex_);
        if (epoch_.load(std::memory_order_acquire) != epoch_before) {
            latch_.store(true, std::memory_order_release);
            raced = true;
        } else {
            latch_.store(false, std::memory_order_release);
            // P1-08: clear marker INSIDE state_mutex_ after confirming epoch_ unchanged so a concurrent
            // engage_and_mark() can NEVER have its new marker deleted by an in-flight release().
            clear_marker_locked();
        }
    }
    if (raced) {
        try {
            db_.set_kill_switch_only(true, now);
        } catch (const std::exception& e) {
            log_event(core::LogLevel::Error, "kill_restore_after_race_failed", {{"error", std::string(e.what())}});
        }
        throw EngineError("解除急停過程中偵測到新的緊急急停指令，已優先維持急停鎖定！");
    }
}

bool KillSwitch::is_active(std::optional<bool> settings_flag) {
    if (latched()) return true;
    if (settings_flag.value_or(false)) return true;
    try {
        return db_.kill_switch_flag();
    } catch (const std::exception& e) {
        // M4-Fix-1 P2-1: fail CLOSED when the persisted flag is unverifiable - a settings snapshot saying "off" is
        // exactly the stale value that cannot be trusted while SQLite errors (Python returned it: fail OPEN)
        log_event(core::LogLevel::Error, "kill_switch_read_failed", {{"error", std::string(e.what())}});
        return true;
    }
}

}  // namespace gt::engine
