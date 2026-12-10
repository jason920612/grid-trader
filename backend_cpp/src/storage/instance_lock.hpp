// GridTrader route C - M4-Fix-2 P1-20: single-instance lock on a data directory.
//
//   file      <data_dir>/.gridtrader.lock (created if missing, never deleted: unlinking a lock file races a
//             concurrent opener on POSIX).  The content is diagnostic only ("pid=<n>\n").
//   windows   CreateFileW (wide path - CJK directories work; the handle is not inheritable) +
//             LockFileEx(LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY) on byte 0.
//   posix     open(O_RDWR | O_CREAT | O_CLOEXEC, 0600) + flock(LOCK_EX | LOCK_NB): the lock belongs to the open
//             file description, so a second acquire in the SAME process fails too (unlike fcntl locks).
//   lifetime  RAII + movable: the lock is released (unlock + close) by release(), the destructor or process exit
//             (the OS drops it even after a crash - no stale-lock clean-up is ever needed).
// AppServer acquires it BEFORE opening any ledger; a second live engine on the same data dir is refused with
// InstanceLockBusy and no side effect besides the (shared) lock file itself.
// M5-Fix P1-F  the Python backend never takes this lock, so acquire() then ALSO refuses (lock released, InstanceLockBusy
//           "另一程序 (PID=...) 正佔用此資料目錄的資料庫...") a directory whose engine DB files - grid_trader.db,
//           grid_trader_*.db and market_kbar_cache.sqlite3 (Python closes the ledgers between operations but keeps
//           this K-bar cache connection open for its whole lifetime) - ANOTHER live process holds open:
//             linux    /proc/<pid>/fd/* compared by (st_dev, st_ino), this pid skipped; processes of another user
//                      (EACCES) cannot be seen
//             windows  CreateFileW share-mode-0 probe (closed at once); on ERROR_SHARING_VIOLATION the kernel lists
//                      the holders (NtQueryInformationFile FileProcessIdsUsingFileInformation): this process alone
//                      (an in-process engine restart) does not count, an unknown holder list refuses
//             other    no probe (no portable open-file listing)
//           A start-time check only: nothing stays exclusive, so --readonly viewers (which take no lock) and sqlite3
//           backup tools keep working next to a running engine - but one that holds a DB at that instant refuses it.
#pragma once

#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>

namespace gt::storage {

// Another process (or another live InstanceLock of this process) holds the directory.
class InstanceLockBusy : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class InstanceLock {
public:
    InstanceLock() noexcept = default;  // holds nothing
    ~InstanceLock();
    InstanceLock(InstanceLock&& o) noexcept;
    InstanceLock& operator=(InstanceLock&& o) noexcept;
    InstanceLock(const InstanceLock&) = delete;
    InstanceLock& operator=(const InstanceLock&) = delete;

    // Creates data_dir if needed, then takes the exclusive lock without waiting.  Throws InstanceLockBusy when
    // the directory is already locked or (M5-Fix P1-F) another process holds one of its engine DBs open,
    // std::runtime_error on any other I/O failure.
    static InstanceLock acquire(const std::filesystem::path& data_dir);

    void release() noexcept;
    [[nodiscard]] bool held() const noexcept { return native_ != kNone; }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

    static constexpr const char* kFileName = ".gridtrader.lock";

private:
    static constexpr std::intptr_t kNone = -1;  // INVALID_HANDLE_VALUE / fd -1
    std::intptr_t native_{kNone};               // Windows HANDLE or POSIX fd
    std::filesystem::path path_;
};

}  // namespace gt::storage
