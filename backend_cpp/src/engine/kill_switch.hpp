// GridTrader route C - M4-A dual-layer kill switch (strategy_engine.py set_emergency_kill_latch /
// write_kill_latch_marker / _restore_kill_latch_from_marker_if_present / ensure_kill_latch_persisted /
// release_kill_switch_atomic / is_kill_switch_active):
//
//   layer 1  in-memory latch + monotonic kill epoch: engaging is a nanosecond atomic store, NEVER behind SQLite I/O;
//            every engagement bumps the epoch so a concurrent release can never erase a newer kill.
//   layer 2  persisted: the account ledger's account_settings.kill_switch (SQLite) and, when SQLite cannot be written,
//            the fsynced marker file <config dir>/.emergency_kill_latch_{account}.flag (storage/kill_marker.hpp).
//            A marker found at startup re-engages the latch BEFORE anything else runs and is cleared only once the
//            DB flag reads back true.
//   active   latch || settings flag || DB flag; a DB read error FAILS CLOSED (active).
// Once active, OrderGateway refuses every new BUY and SELL until an explicit unlock (release()).
#pragma once

#include "core/clock.hpp"
#include "core/enums.hpp"
#include "storage/ledger_db.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace gt::engine {

class KillSwitch {
public:
    // marker_dir empty = no file marker (in-memory / test ledgers), exactly like Python's `_is_memory` databases.
    KillSwitch(storage::LedgerDb& db, std::filesystem::path marker_dir, core::BrokerType account,
               const core::IClock& clock);

    // Startup: a marker left by a previous process re-engages the latch (and is migrated into SQLite when possible).
    bool restore_from_marker();
    void restore_persisted_latch();
    // Layer 1 only: latch + epoch++ (lock-free for readers, never touches SQLite).  Returns the new epoch.
    std::uint64_t engage() noexcept;
    // P1-08: atomically engages latch + bumps epoch + writes fsynced marker under state_mutex_ so a concurrent
    // release() can NEVER delete a freshly written kill marker.
    bool engage_and_mark() noexcept;
    // Fallback marker (fsync).  false when there is no marker dir or the write failed.
    bool write_marker();
    struct PersistResult {
        bool ok{true};
        bool newly_persisted{false};
        std::string error;
    };
    // If latched: persist kill_switch=true and VERIFY by read-back (re-write once when a concurrent release
    // overwrote it); clears the marker only after a confirmed read-back.
    PersistResult ensure_persisted();
    // Explicit unlock: DB false, then clear the latch ONLY if no kill happened meanwhile (epoch unchanged); on a race
    // the latch stays engaged, true is written back and EngineError is thrown.
    void release(std::optional<std::uint64_t> expected_epoch = std::nullopt);

    [[nodiscard]] bool latched() const noexcept { return latch_->load(std::memory_order_acquire); }
    [[nodiscard]] std::shared_ptr<const std::atomic<bool>> latch_handle() const noexcept { return latch_; }
    void set_change_listener(std::function<void(bool, std::uint64_t)> fn);
    [[nodiscard]] std::uint64_t notify_seq() const noexcept { return notify_seq_.load(std::memory_order_acquire); }
    [[nodiscard]] std::uint64_t epoch() const noexcept { return epoch_.load(std::memory_order_acquire); }
    // latch || settings flag || DB flag; fails CLOSED when the DB flag cannot be read.
    [[nodiscard]] bool is_active(std::optional<bool> settings_flag = std::nullopt);
    [[nodiscard]] bool marker_present() const;

private:
    void persist(bool active, const std::string& now);
    void clear_marker();
    void clear_marker_locked();
    void notify_listener(bool active, std::uint64_t seq) noexcept;

    storage::LedgerDb& db_;
    std::filesystem::path marker_dir_;
    core::BrokerType account_;
    const core::IClock& clock_;
    std::shared_ptr<std::atomic<bool>> latch_ = std::make_shared<std::atomic<bool>>(false);
    std::atomic<std::uint64_t> epoch_{0};
    std::atomic<std::uint64_t> notify_seq_{0};
    std::mutex state_mutex_;  // pairs (latch, epoch, notify_seq) updates; never held across SQLite I/O
    std::function<void(bool, std::uint64_t)> on_change_;
};

}  // namespace gt::engine
