// GridTrader route C - M4-Fix-2 P1-20 single-instance data-dir lock (see instance_lock.hpp).
#include "storage/instance_lock.hpp"

#include "storage/sqlite.hpp"

#include <system_error>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <optional>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#if defined(__linux__)
#include <cstdlib>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#endif
#endif

namespace gt::storage {
namespace {

std::string busy_message(const std::filesystem::path& dir, const std::filesystem::path& lock) {
    return "data directory " + utf8_path(dir) + " is already in use by another GridTrader engine (lock " + utf8_path(lock) +
           " is held); refusing to start a second engine on the same ledgers";
}

#if defined(_WIN32) || defined(__linux__)
// M5-Fix P1-F: the engine DB files of a data directory - exact names only (a connection's -wal / -shm / -journal side
// files and backup copies never match).  Python keeps market_kbar_cache.sqlite3 open while it runs.
std::vector<std::filesystem::path> engine_db_files(const std::filesystem::path& dir) {
    std::vector<std::filesystem::path> out;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code type_ec;
        if (!it->is_regular_file(type_ec)) continue;
        const std::string name = utf8_path(it->path().filename());
        const bool ledger = name.size() > 15 && name.rfind("grid_trader_", 0) == 0 && name.compare(name.size() - 3, 3, ".db") == 0;
        if (ledger || name == "grid_trader.db" || name == "market_kbar_cache.sqlite3") out.push_back(it->path());
    }
    return out;
}

std::string db_busy_message(const std::string& pids, const std::filesystem::path& file) {
    return "另一程序" + (pids.empty() ? std::string() : " (PID=" + pids + ") ") +
           "正佔用此資料目錄的資料庫，請先停止 Python 或既有 GridTrader 服務（" + utf8_path(file) + "）";
}
#endif

}  // namespace

InstanceLock::~InstanceLock() { release(); }

InstanceLock::InstanceLock(InstanceLock&& o) noexcept : native_(std::exchange(o.native_, kNone)), path_(std::move(o.path_)) {}

InstanceLock& InstanceLock::operator=(InstanceLock&& o) noexcept {
    if (this != &o) {
        release();
        native_ = std::exchange(o.native_, kNone);
        path_ = std::move(o.path_);
    }
    return *this;
}

#if defined(_WIN32)

namespace {

// M5-Fix P1-F: the ids of the processes OTHER than this one that hold `file` open, as the kernel lists them
// (NtQueryInformationFile + FileProcessIdsUsingFileInformation = 47, resolved from ntdll at run time: no import
// library).  nullopt = the list is unavailable (the caller then fails closed).
std::optional<std::vector<unsigned long long>> other_holders(const std::filesystem::path& file) {
    using QueryFn = LONG(NTAPI*)(HANDLE, void*, void*, ULONG, int);
    struct IoStatusBlock {
        ULONG_PTR status_or_pointer;
        ULONG_PTR information;
    };
    const HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
    const auto query = ntdll == nullptr ? nullptr : reinterpret_cast<QueryFn>(::GetProcAddress(ntdll, "NtQueryInformationFile"));
    if (query == nullptr) return std::nullopt;
    // FILE_READ_ATTRIBUTES alone never takes part in the share-mode checks
    HANDLE h = ::CreateFileW(file.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return std::nullopt;
    // FILE_PROCESS_IDS_USING_FILE_INFORMATION = {ULONG count; ULONG_PTR ids[]}: the ids start at the 2nd ULONG_PTR
    std::vector<ULONG_PTR> buf(256, 0);
    LONG rc = -1;
    for (int attempt = 0; attempt < 4; ++attempt) {
        IoStatusBlock io{};
        rc = query(h, &io, buf.data(), static_cast<ULONG>(buf.size() * sizeof(ULONG_PTR)), 47);
        if (static_cast<unsigned long>(rc) != 0xC0000004UL) break;  // STATUS_INFO_LENGTH_MISMATCH: grow, retry
        buf.assign(buf.size() * 8, 0);
    }
    (void)::CloseHandle(h);
    if (rc < 0) return std::nullopt;
    const std::size_t n = std::min<std::size_t>(static_cast<ULONG>(buf[0]), buf.size() - 1);
    const ULONG_PTR self = ::GetCurrentProcessId();
    std::vector<unsigned long long> out;
    for (std::size_t i = 1; i <= n; ++i) {
        if (buf[i] != self) out.push_back(buf[i]);
    }
    return out;
}

// M5-Fix P1-F: an exclusive-share probe of every engine DB file (closed at once).  A sharing violation is a holder;
// it is refused unless the kernel lists this process alone (an in-process engine restart, e.g. a stopped AppServer
// still alive); an unknown holder list refuses (fail closed).
void refuse_if_db_held_elsewhere(const std::filesystem::path& data_dir) {
    for (const auto& f : engine_db_files(data_dir)) {
        HANDLE h = ::CreateFileW(f.c_str(), GENERIC_READ | GENERIC_WRITE, 0 /* exclusive share */, nullptr, OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            (void)::CloseHandle(h);  // nobody has it open
            continue;
        }
        if (::GetLastError() != ERROR_SHARING_VIOLATION) continue;  // vanished / no access: the DataStore reports it
        const auto others = other_holders(f);
        if (others && others->empty()) continue;
        std::string pids;
        if (others) {
            for (const auto p : *others) pids += (pids.empty() ? "" : ", ") + std::to_string(p);
        }
        throw InstanceLockBusy(db_busy_message(pids, f));
    }
}

}  // namespace

InstanceLock InstanceLock::acquire(const std::filesystem::path& data_dir) {
    std::error_code ec;
    std::filesystem::create_directories(data_dir, ec);
    if (ec) throw std::runtime_error("cannot create data directory " + utf8_path(data_dir) + ": " + ec.message());
    InstanceLock l;
    l.path_ = data_dir / kFileName;
    // not inheritable (no SECURITY_ATTRIBUTES): a spawned sidecar never keeps the lock alive
    HANDLE h = ::CreateFileW(l.path_.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD err = ::GetLastError();
        throw std::runtime_error("cannot open lock file " + utf8_path(l.path_) + ": Win32 error " + std::to_string(err));
    }
    OVERLAPPED ov{};
    if (::LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov) == 0) {
        const DWORD err = ::GetLastError();
        ::CloseHandle(h);
        if (err == ERROR_LOCK_VIOLATION || err == ERROR_IO_PENDING) throw InstanceLockBusy(busy_message(data_dir, l.path_));
        throw std::runtime_error("cannot lock " + utf8_path(l.path_) + ": Win32 error " + std::to_string(err));
    }
    l.native_ = reinterpret_cast<std::intptr_t>(h);
    refuse_if_db_held_elsewhere(data_dir);  // M5-Fix P1-F: a throw releases the lock (~InstanceLock of `l`)
    // diagnostics only (best effort): which process holds the directory
    const std::string pid = "pid=" + std::to_string(::GetCurrentProcessId()) + "\n";
    LARGE_INTEGER zero{};
    DWORD written = 0;
    if (::SetFilePointerEx(h, zero, nullptr, FILE_BEGIN) != 0 && ::SetEndOfFile(h) != 0) {
        (void)::WriteFile(h, pid.data(), static_cast<DWORD>(pid.size()), &written, nullptr);
    }
    return l;
}

void InstanceLock::release() noexcept {
    if (native_ == kNone) return;
    HANDLE h = reinterpret_cast<HANDLE>(native_);
    native_ = kNone;
    OVERLAPPED ov{};
    (void)::UnlockFileEx(h, 0, 1, 0, &ov);
    (void)::CloseHandle(h);
}

#else

namespace {

#if defined(__linux__)
// M5-Fix P1-F: the pid of ANOTHER live process holding one of `files` open (0 = none seen): every /proc/<pid>/fd/*
// is resolved with stat() and compared by (st_dev, st_ino).  Our own pid is skipped, and so are processes we may not
// inspect (another user's: EACCES) or that exit during the scan.
long other_holder_pid(const std::vector<std::filesystem::path>& files, std::filesystem::path& which) {
    struct Key {
        dev_t dev;
        ino_t ino;
        std::size_t idx;
    };
    std::vector<Key> keys;
    for (std::size_t i = 0; i < files.size(); ++i) {
        struct stat st {};
        if (::stat(files[i].c_str(), &st) == 0) keys.push_back(Key{st.st_dev, st.st_ino, i});
    }
    if (keys.empty()) return 0;
    DIR* proc = ::opendir("/proc");
    if (proc == nullptr) return 0;  // no procfs: nothing can be inspected
    const long self = static_cast<long>(::getpid());
    long found = 0;
    for (const dirent* e = ::readdir(proc); e != nullptr && found == 0; e = ::readdir(proc)) {
        char* end = nullptr;
        const long pid = std::strtol(e->d_name, &end, 10);
        if (end == e->d_name || *end != '\0' || pid <= 0 || pid == self) continue;
        const std::string fd_dir = std::string("/proc/") + e->d_name + "/fd";
        DIR* fds = ::opendir(fd_dir.c_str());
        if (fds == nullptr) continue;  // EACCES (another user's process) / ENOENT (it just exited)
        for (const dirent* f = ::readdir(fds); f != nullptr && found == 0; f = ::readdir(fds)) {
            if (f->d_name[0] == '.') continue;
            struct stat st {};
            if (::stat((fd_dir + "/" + f->d_name).c_str(), &st) != 0) continue;  // closed meanwhile
            for (const Key& k : keys) {
                if (st.st_dev == k.dev && st.st_ino == k.ino) {
                    found = pid;
                    which = files[k.idx];
                    break;
                }
            }
        }
        (void)::closedir(fds);
    }
    (void)::closedir(proc);
    return found;
}
#endif

void refuse_if_db_held_elsewhere(const std::filesystem::path& data_dir) {
#if defined(__linux__)
    std::filesystem::path which;
    const long pid = other_holder_pid(engine_db_files(data_dir), which);
    if (pid != 0) throw InstanceLockBusy(db_busy_message(std::to_string(pid), which));
#else
    (void)data_dir;  // other POSIX systems: no portable open-file listing - the lock file alone guards the directory
#endif
}

}  // namespace

InstanceLock InstanceLock::acquire(const std::filesystem::path& data_dir) {
    std::error_code ec;
    std::filesystem::create_directories(data_dir, ec);
    if (ec) throw std::runtime_error("cannot create data directory " + utf8_path(data_dir) + ": " + ec.message());
    InstanceLock l;
    l.path_ = data_dir / kFileName;
    int fd = -1;
    do {
        fd = ::open(l.path_.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        const int err = errno;
        throw std::runtime_error("cannot open lock file " + utf8_path(l.path_) + ": " + std::generic_category().message(err));
    }
    int rc = 0;
    do {
        rc = ::flock(fd, LOCK_EX | LOCK_NB);
    } while (rc != 0 && errno == EINTR);
    if (rc != 0) {
        const int err = errno;
        (void)::close(fd);
        if (err == EWOULDBLOCK || err == EAGAIN) throw InstanceLockBusy(busy_message(data_dir, l.path_));
        throw std::runtime_error("cannot lock " + utf8_path(l.path_) + ": " + std::generic_category().message(err));
    }
    l.native_ = static_cast<std::intptr_t>(fd);
    refuse_if_db_held_elsewhere(data_dir);  // M5-Fix P1-F: a throw releases the lock (~InstanceLock of `l`)
    // diagnostics only (best effort): which process holds the directory
    const std::string pid = "pid=" + std::to_string(static_cast<long long>(::getpid())) + "\n";
    if (::ftruncate(fd, 0) == 0) {
        const ssize_t n = ::pwrite(fd, pid.data(), pid.size(), 0);
        (void)n;
    }
    return l;
}

void InstanceLock::release() noexcept {
    if (native_ == kNone) return;
    const int fd = static_cast<int>(native_);
    native_ = kNone;
    (void)::flock(fd, LOCK_UN);
    (void)::close(fd);
}

#endif

}  // namespace gt::storage
