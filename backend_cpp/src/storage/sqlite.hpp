// GridTrader route C - RAII wrappers over the vendored SQLite amalgamation (gt_sqlite3).
//
//   SqliteDb    one connection. open() sets busy_timeout (default 8000 ms). File-backed WAL connections
//               use journal_mode=WAL, synchronous=FULL and wal_autocheckpoint=1000. Foreign keys are enabled.
//   SqliteStmt  prepared statement; text / int64 / NULL binds and reads.  REAL columns are deliberately NOT
//               accessible here (no binary float outside src/storage/codec_*): see codec_common.hpp.
//   SqliteTx    `BEGIN IMMEDIATE` (writers) or `BEGIN` (readers) with the Python retry policy
//               (_begin_immediate_with_retry): up to 3 attempts on SQLITE_BUSY / SQLITE_LOCKED with exponential
//               back-off 30 / 80 / 150 ms inside one 24 s budget; ROLLBACK on destruction unless committed.
//               REENTRANT (red-team P1-6): the connection tracks a transaction depth.  Only the OUTERMOST scope
//               issues BEGIN / COMMIT / ROLLBACK; a nested SqliteTx joins the open transaction (no second BEGIN),
//               its commit() only closes the scope, and a nested scope that ends WITHOUT commit (exception, early
//               exit) marks the whole transaction rollback-only: the outermost commit() then rolls back and
//               throws, so a half-done multi-step write can never be committed.  A write (IMMEDIATE) scope may not
//               nest inside a read (DEFERRED) transaction (std::logic_error).
//   atomic(fn)  SqliteDb::atomic / LedgerDb::atomic: run fn inside one such transaction (commit on return, full
//               rollback on any exception); every ledger method called inside fn shares that single transaction.
//
// Paths are always handed to SQLite as UTF-8 (the repository lives under a CJK directory on Windows).
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

struct sqlite3;
struct sqlite3_stmt;

namespace gt::storage {

class SqliteError : public std::runtime_error {
public:
    SqliteError(int code, const std::string& what) : std::runtime_error(what), code_(code) {}
    [[nodiscard]] int code() const noexcept { return code_; }
    [[nodiscard]] bool busy() const noexcept;  // SQLITE_BUSY / SQLITE_LOCKED (primary code)

private:
    int code_;
};

// UTF-8 bytes of a filesystem path (never the ANSI code page).
std::string utf8_path(const std::filesystem::path& p);
std::filesystem::path path_from_utf8(std::string_view utf8);

struct OpenOptions {
    bool create = true;          // false: the file must already exist (SQLITE_CANTOPEN otherwise)
    int busy_timeout_ms = 8000;  // backend/database.py PRAGMA busy_timeout = 8000
    bool wal = true;             // journal_mode=WAL + synchronous=FULL + wal_autocheckpoint=1000 (":memory:" ignores it)
};

struct LedgerStamp {
    std::int64_t total_changes{0};
    std::int64_t data_version{0};
    bool valid{false};
    bool operator==(const LedgerStamp&) const noexcept = default;
};

class SqliteStmt;
class SqliteTx;
class ScopedBusyTimeout;
enum class TxMode : std::uint8_t { Immediate, Deferred };

class SqliteDb {
public:
    static SqliteDb open(const std::filesystem::path& path, const OpenOptions& options = {});
    static SqliteDb open_memory();
    SqliteDb(SqliteDb&& other) noexcept;
    SqliteDb& operator=(SqliteDb&& other) noexcept;
    SqliteDb(const SqliteDb&) = delete;
    SqliteDb& operator=(const SqliteDb&) = delete;
    ~SqliteDb();

    void exec(std::string_view sql);  // one or more statements, no result rows
    [[nodiscard]] SqliteStmt prepare(std::string_view sql);
    [[nodiscard]] std::int64_t changes() const noexcept;
    [[nodiscard]] LedgerStamp mutation_stamp();
    [[nodiscard]] int busy_timeout_ms() const noexcept { return busy_timeout_ms_; }
    int set_busy_timeout_ms(int ms) noexcept;
    [[nodiscard]] bool in_transaction() const noexcept;
    // PRAGMA wal_checkpoint(PASSIVE): copies committed WAL frames into the database without blocking anybody.
    // Returns {log frames, checkpointed frames} (-1, -1 when the database is not in WAL mode).
    std::pair<int, int> checkpoint_passive();
    [[nodiscard]] std::string pragma_text(std::string_view name);  // e.g. "journal_mode"
    [[nodiscard]] sqlite3* handle() const noexcept { return db_; }
    [[nodiscard]] const std::string& path() const noexcept { return path_; }

    // Reentrant transaction scope (P1-6): fn() runs inside ONE transaction (the outermost scope commits; any
    // exception rolls everything back).  Returns fn()'s result.  Defined below SqliteTx.
    template <class F>
    decltype(auto) atomic(F&& fn, TxMode mode = TxMode::Immediate);
    // Number of open SqliteTx scopes on this connection (0 = autocommit).
    [[nodiscard]] int tx_depth() const noexcept { return tx_depth_; }
    [[nodiscard]] bool tx_rollback_only() const noexcept { return tx_rollback_only_; }
    // R12-21: run fn immediately when autocommit, or defer until outermost SqliteTx commits (discarded on rollback!).
    void on_after_commit(std::function<void()> fn);
    // Only an explicitly declined operation can roll back locally. Exceptions abort the outer transaction.
    bool try_savepoint(const std::function<bool()>& operation);

private:
    friend class SqliteTx;
    SqliteDb(sqlite3* db, std::string path, int busy_timeout_ms) noexcept
        : db_(db), path_(std::move(path)), busy_timeout_ms_(busy_timeout_ms) {}
    [[noreturn]] void fail(int rc, std::string_view what) const;
    sqlite3* db_{nullptr};
    std::string path_;
    int busy_timeout_ms_{8000};
    int tx_depth_{0};
    bool tx_rollback_only_{false};
    TxMode tx_mode_{TxMode::Immediate};
    std::vector<std::function<void()>> after_commit_hooks_;
};

// R11-22: RAII guard that temporarily tightens sqlite3_busy_timeout on a locked connection and restores it before unlock.
class ScopedBusyTimeout {
public:
    ScopedBusyTimeout() noexcept = default;
    ScopedBusyTimeout(SqliteDb* db, int timeout_ms) noexcept : db_(db) {
        if (db_ != nullptr) prev_ms_ = db_->set_busy_timeout_ms(timeout_ms);
    }
    ScopedBusyTimeout(ScopedBusyTimeout&& other) noexcept : db_(other.db_), prev_ms_(other.prev_ms_) {
        other.db_ = nullptr;
    }
    ScopedBusyTimeout& operator=(ScopedBusyTimeout&& other) noexcept {
        if (this != &other) {
            reset();
            db_ = other.db_;
            prev_ms_ = other.prev_ms_;
            other.db_ = nullptr;
        }
        return *this;
    }
    ScopedBusyTimeout(const ScopedBusyTimeout&) = delete;
    ScopedBusyTimeout& operator=(const ScopedBusyTimeout&) = delete;
    ~ScopedBusyTimeout() { reset(); }
    void reset() noexcept {
        if (db_ != nullptr) {
            (void)db_->set_busy_timeout_ms(prev_ms_);
            db_ = nullptr;
        }
    }

private:
    SqliteDb* db_{nullptr};
    int prev_ms_{8000};
};

// Scoped to a connection already locked by the reader. Nested helpers can issue
// several statements, so each prepare/step must use the same absolute deadline.
class ScopedReadDeadline {
public:
    ScopedReadDeadline(SqliteDb& db, std::int64_t deadline, std::function<std::int64_t()> now);
    ~ScopedReadDeadline();
    ScopedReadDeadline(const ScopedReadDeadline&) = delete;
    ScopedReadDeadline& operator=(const ScopedReadDeadline&) = delete;
    static void refresh(sqlite3* db);

private:
    static thread_local ScopedReadDeadline* active_;
    ScopedReadDeadline* previous_;
    SqliteDb& db_;
    int saved_ms_;
    std::int64_t deadline_;
    std::function<std::int64_t()> now_;
};

class SqliteStmt {
public:
    SqliteStmt(SqliteStmt&& other) noexcept;
    SqliteStmt& operator=(SqliteStmt&& other) noexcept;
    SqliteStmt(const SqliteStmt&) = delete;
    SqliteStmt& operator=(const SqliteStmt&) = delete;
    ~SqliteStmt();

    // 1-based parameter indexes (SQLite convention).
    SqliteStmt& bind(int index, std::int64_t value);
    SqliteStmt& bind_text(int index, std::string_view value);
    SqliteStmt& bind_null(int index);
    SqliteStmt& bind_opt_text(int index, const std::optional<std::string>& value);
    // true = a row is available, false = done.  Throws SqliteError on failure.
    bool step();
    void run();  // step() to completion, ignoring rows
    void reset();

    // 0-based column indexes.
    [[nodiscard]] int column_count() const noexcept;
    [[nodiscard]] bool is_null(int col) const noexcept;
    [[nodiscard]] int column_type(int col) const noexcept;  // SQLITE_INTEGER / FLOAT / TEXT / BLOB / NULL
    [[nodiscard]] std::int64_t col_int(int col) const;      // INTEGER only (a REAL / TEXT value throws)
    [[nodiscard]] std::string col_text(int col) const;      // TEXT (or NULL -> "")
    [[nodiscard]] std::optional<std::string> col_opt_text(int col) const;
    [[nodiscard]] sqlite3_stmt* raw() const noexcept { return stmt_; }

private:
    friend class SqliteDb;
    SqliteStmt(sqlite3* db, sqlite3_stmt* stmt) noexcept : db_(db), stmt_(stmt) {}
    void check_bind(int rc, int index) const;
    sqlite3* db_{nullptr};
    sqlite3_stmt* stmt_{nullptr};
};

struct RetryPolicy {
    int max_attempts = 3;
    std::array<int, 3> delays_ms{30, 80, 150};
    int total_budget_ms = 24'000;
};

class SqliteTx {
public:
    explicit SqliteTx(SqliteDb& db, TxMode mode = TxMode::Immediate, RetryPolicy policy = {});
    SqliteTx(const SqliteTx&) = delete;
    SqliteTx& operator=(const SqliteTx&) = delete;
    ~SqliteTx();
    // Outermost scope: COMMIT (or, when a nested scope failed, ROLLBACK + throw SqliteError).  Nested: closes the
    // scope only; the outermost scope decides.
    void commit();
    [[nodiscard]] int attempts() const noexcept { return attempts_; }
    [[nodiscard]] bool nested() const noexcept { return nested_; }

private:
    SqliteDb& db_;
    bool open_{false};
    bool nested_{false};
    int attempts_{0};
};

template <class F>
decltype(auto) SqliteDb::atomic(F&& fn, TxMode mode) {
    SqliteTx tx(*this, mode);
    if constexpr (std::is_void_v<std::invoke_result_t<F&>>) {
        fn();
        tx.commit();
    } else {
        auto result = fn();
        tx.commit();
        return result;
    }
}

}  // namespace gt::storage
