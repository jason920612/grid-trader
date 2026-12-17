// GridTrader route C - M4-A dual-layer kill switch (see kill_switch.hpp).
#include "engine/kill_switch.hpp"

#include "core/civil_time.hpp"
#include "engine/engine_types.hpp"
#include "storage/kill_marker.hpp"

#include <charconv>
#include <limits>

namespace gt::engine {

KillSwitch::KillSwitch(storage::LedgerDb& db, std::filesystem::path marker_dir, core::BrokerType account,
                       const core::IClock& clock)
    : db_(db), marker_dir_(std::move(marker_dir)), account_(account), clock_(clock) {
    if (const auto raw = db_.get_kv("kill_switch_generation")) {
        std::uint64_t generation{};
        const auto* end = raw->data() + raw->size();
        const auto result = std::from_chars(raw->data(), end, generation);
        if (result.ec != std::errc{} || result.ptr != end || generation == std::numeric_limits<std::uint64_t>::max())
            throw EngineError("急停代次資料異常，無法安全恢復委託");
        epoch_.store(generation, std::memory_order_release);
    }
}

// Do not take the SQLite lock on the emergency latch path. Commit the generation
// with its flag, including when a latch is released before the normal flush.
void KillSwitch::persist(bool active, const std::string& now) {
    db_.atomic([&] {
        db_.set_kv("kill_switch_generation", std::to_string(epoch()), now);
        db_.set_kill_switch_only(active, now);
    });
}

void KillSwitch::set_change_listener(std::function<void(bool, std::uint64_t)> fn) {
    const std::lock_guard<std::mutex> lock(state_mutex_);
    on_change_ = std::move(fn);
}

void KillSwitch::notify_listener(bool active, std::uint64_t seq) noexcept {
    std::function<void(bool, std::uint64_t)> cb;
    {
        const std::lock_guard<std::mutex> lock(state_mutex_);
        cb = on_change_;
    }
    if (cb) {
        try {
            cb(active, seq);
        } catch (...) {
        }
    }
}

std::uint64_t KillSwitch::engage() noexcept {
    std::uint64_t ep = 0;
    std::uint64_t seq = 0;
    {
        const std::lock_guard<std::mutex> lock(state_mutex_);
        latch_->store(true, std::memory_order_release);
        ep = epoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
        seq = notify_seq_.fetch_add(1, std::memory_order_acq_rel) + 1;
    }
    notify_listener(true, seq);
    return ep;
}

bool KillSwitch::engage_and_mark() noexcept {
    // H03 + M01 + AG-P2-1: latch + notify transport IMMEDIATELY BEFORE slow disk fsync; guard marker write by epoch!
    std::uint64_t my_epoch = 0;
    std::uint64_t seq = 0;
    {
        const std::lock_guard<std::mutex> lock(state_mutex_);
        latch_->store(true, std::memory_order_release);
        my_epoch = epoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
        seq = notify_seq_.fetch_add(1, std::memory_order_acq_rel) + 1;
    }
    notify_listener(true, seq);
    bool marked = false;
    {
        const std::lock_guard<std::mutex> lock(state_mutex_);
        if (!marker_dir_.empty() && latch_->load(std::memory_order_acquire) &&
            epoch_.load(std::memory_order_acquire) == my_epoch) {
            try {
                marked = storage::write_kill_marker(marker_dir_, account_, core::format_iso_utc(clock_.now_utc_ms()));
            } catch (...) {
                marked = false;
            }
        }
    }
    return marked;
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

void KillSwitch::restore_persisted_latch() {
    // A restart is not a new emergency stop. Legacy flags without a generation still invalidate old baskets.
    std::uint64_t seq;
    {
        const std::lock_guard<std::mutex> lock(state_mutex_);
        if (latched()) return;
        if (!epoch()) epoch_.store(1, std::memory_order_release);
        latch_->store(true, std::memory_order_release);
        seq = notify_seq_.fetch_add(1, std::memory_order_acq_rel) + 1;
    }
    notify_listener(true, seq);
}
bool KillSwitch::restore_from_marker() {
    if (!marker_present()) return false;
    engage();
    log_event(core::LogLevel::Error, "kill_latch_marker_restored", {{"account", core::to_string(account_)}});
    try {
        persist(true, core::format_iso_utc(clock_.now_utc_ms()));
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
        if (!already || db_.get_kv("kill_switch_generation") != std::to_string(epoch())) persist(true, now);
        bool confirmed = db_.kill_switch_flag();
        if (latched() && !confirmed) {  // a concurrent release wrote false right after our write
            persist(true, now);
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

void KillSwitch::release(std::optional<std::uint64_t> expected_epoch) {
    std::uint64_t epoch_before = 0;
    {
        const std::lock_guard<std::mutex> lock(state_mutex_);
        const std::uint64_t cur = epoch_.load(std::memory_order_acquire);
        // H02: if HTTP captured an older epoch and a newer kill engaged while queued, refuse unlock BEFORE touching DB!
        if (expected_epoch && cur != *expected_epoch) {
            throw EngineError("解除急停請求已過期（期間收到新的緊急急停指令），已優先維持急停鎖定！");
        }
        epoch_before = cur;
    }
    const std::string now = core::format_iso_utc(clock_.now_utc_ms());
    persist(false, now);  // outside the state lock: a concurrent kill never stalls
    bool raced = false;
    std::uint64_t seq = 0;
    {
        const std::lock_guard<std::mutex> lock(state_mutex_);
        if (epoch_.load(std::memory_order_acquire) != epoch_before) {
            latch_->store(true, std::memory_order_release);
            seq = notify_seq_.fetch_add(1, std::memory_order_acq_rel) + 1;
            raced = true;
        } else {
            latch_->store(false, std::memory_order_release);
            seq = notify_seq_.fetch_add(1, std::memory_order_acq_rel) + 1;
            // P1-08: clear marker INSIDE state_mutex_ after confirming epoch_ unchanged so a concurrent
            // engage_and_mark() can NEVER have its new marker deleted by an in-flight release().
            clear_marker_locked();
        }
    }
    if (raced) {
        notify_listener(true, seq);
        try {
            persist(true, now);
        } catch (const std::exception& e) {
            log_event(core::LogLevel::Error, "kill_restore_after_race_failed", {{"error", std::string(e.what())}});
        }
        throw EngineError("解除急停過程中偵測到新的緊急急停指令，已優先維持急停鎖定！");
    }
    notify_listener(false, seq);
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
