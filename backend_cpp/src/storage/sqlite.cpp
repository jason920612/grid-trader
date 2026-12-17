// GridTrader route C - SQLite RAII wrappers (see sqlite.hpp).
#include "storage/sqlite.hpp"

#include <algorithm>
#include <chrono>
#include <thread>

#include <sqlite3.h>
#if !defined(_WIN32)
#include <sys/stat.h>
#endif

namespace gt::storage {
namespace {

std::string errmsg(sqlite3* db, int rc) {
    std::string m = db != nullptr ? sqlite3_errmsg(db) : sqlite3_errstr(rc);
    return m + " (sqlite rc " + std::to_string(rc) + ")";
}

}  // namespace

bool SqliteError::busy() const noexcept {
    const int primary = code_ & 0xFF;
    return primary == SQLITE_BUSY || primary == SQLITE_LOCKED;
}

std::string utf8_path(const std::filesystem::path& p) {
    const std::u8string u = p.u8string();
    return std::string(u.begin(), u.end());
}

std::filesystem::path path_from_utf8(std::string_view utf8) {
    return std::filesystem::path(std::u8string(utf8.begin(), utf8.end()));
}

// ------------------------------------------------------------------------------------------------- SqliteDb
SqliteDb SqliteDb::open(const std::filesystem::path& path, const OpenOptions& options) {
    const std::string p = utf8_path(path);
    sqlite3* db = nullptr;
    int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX;
    if (options.create) flags |= SQLITE_OPEN_CREATE;
    const int rc = sqlite3_open_v2(p.c_str(), &db, flags, nullptr);
    if (rc != SQLITE_OK) {
        const std::string msg = "sqlite open " + p + ": " + errmsg(db, rc);
        sqlite3_close(db);
        throw SqliteError(rc, msg);
    }
    SqliteDb out(db, p, options.busy_timeout_ms);
    sqlite3_extended_result_codes(db, 1);
    sqlite3_busy_timeout(db, options.busy_timeout_ms);
    if (options.wal && p != ":memory:") {
        out.exec("PRAGMA journal_mode = WAL");
        // D06-P1-2: FULL synchronous + bounded autocheckpoint for power-loss ACID durability on orders & kill switch
        out.exec("PRAGMA synchronous = FULL");
        out.exec("PRAGMA wal_autocheckpoint = 1000");
    }
#if !defined(_WIN32)
    if (options.create && p != ":memory:") {
        // Wave 0 P0-5: enforce owner-only 0600 permissions on SQLite DB and WAL/SHM sidecars on POSIX.
        (void)::chmod(p.c_str(), 0600);
        (void)::chmod((p + "-wal").c_str(), 0600);
        (void)::chmod((p + "-shm").c_str(), 0600);
    }
#endif
    out.exec("PRAGMA foreign_keys = ON");
    return out;
}

SqliteDb SqliteDb::open_memory() {
    OpenOptions o;
    o.wal = false;
    return open(std::filesystem::path(":memory:"), o);
}

SqliteDb::SqliteDb(SqliteDb&& other) noexcept
    : db_(other.db_),
      path_(std::move(other.path_)),
      busy_timeout_ms_(other.busy_timeout_ms_),
      tx_depth_(other.tx_depth_),
      tx_rollback_only_(other.tx_rollback_only_),
      tx_mode_(other.tx_mode_) {
    other.db_ = nullptr;
    other.tx_depth_ = 0;
    other.tx_rollback_only_ = false;
}

SqliteDb& SqliteDb::operator=(SqliteDb&& other) noexcept {
    if (this != &other) {
        if (db_ != nullptr) sqlite3_close_v2(db_);
        db_ = other.db_;
        path_ = std::move(other.path_);
        busy_timeout_ms_ = other.busy_timeout_ms_;
        tx_depth_ = other.tx_depth_;
        tx_rollback_only_ = other.tx_rollback_only_;
        tx_mode_ = other.tx_mode_;
        other.db_ = nullptr;
        other.tx_depth_ = 0;
        other.tx_rollback_only_ = false;
    }
    return *this;
}

SqliteDb::~SqliteDb() {
    if (db_ != nullptr) sqlite3_close_v2(db_);
}

void SqliteDb::fail(int rc, std::string_view what) const {
    throw SqliteError(rc, std::string(what) + ": " + errmsg(db_, rc));
}

thread_local ScopedReadDeadline* ScopedReadDeadline::active_ = nullptr;

ScopedReadDeadline::ScopedReadDeadline(SqliteDb& db, std::int64_t deadline, std::function<std::int64_t()> now)
    : previous_(active_), db_(db), saved_ms_(db.busy_timeout_ms()), deadline_(deadline), now_(std::move(now)) {
    active_ = this;
}

ScopedReadDeadline::~ScopedReadDeadline() {
    active_ = previous_;
    db_.set_busy_timeout_ms(saved_ms_);
}

void ScopedReadDeadline::refresh(sqlite3* db) {
    for (auto* scope = active_; scope != nullptr; scope = scope->previous_) {
        if (scope->db_.handle() != db) continue;
        const auto remaining = scope->deadline_ - scope->now_();
        if (remaining <= 0) throw SqliteError(SQLITE_BUSY, "read deadline expired");
        const auto ms = std::min(scope->saved_ms_, static_cast<int>(std::clamp<std::int64_t>(remaining, 1, 50)));
        if (scope->db_.busy_timeout_ms() != ms) scope->db_.set_busy_timeout_ms(ms);
        return;
    }
}

void SqliteDb::exec(std::string_view sql) {
    // Rollback must always be possible, even after a timed-out read transaction.
    if (sql != "ROLLBACK") ScopedReadDeadline::refresh(db_);
    const std::string s(sql);
    char* err = nullptr;
    const int rc = sqlite3_exec(db_, s.c_str(), nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        const std::string m = err != nullptr ? err : sqlite3_errstr(rc);
        sqlite3_free(err);
        throw SqliteError(sqlite3_extended_errcode(db_), "sqlite exec: " + m);
    }
}

SqliteStmt SqliteDb::prepare(std::string_view sql) {
    ScopedReadDeadline::refresh(db_);
    sqlite3_stmt* st = nullptr;
    const int rc = sqlite3_prepare_v2(db_, sql.data(), static_cast<int>(sql.size()), &st, nullptr);
    if (rc != SQLITE_OK) fail(rc, "sqlite prepare");
    return SqliteStmt(db_, st);
}

std::int64_t SqliteDb::changes() const noexcept { return sqlite3_changes64(db_); }

LedgerStamp SqliteDb::mutation_stamp() {
    if (db_ == nullptr) return {};
    const std::int64_t tc = static_cast<std::int64_t>(sqlite3_total_changes64(db_));
    SqliteStmt dv = prepare("PRAGMA data_version");
    const std::int64_t ver = dv.step() ? dv.col_int(0) : -1;
    return LedgerStamp{tc, ver, ver >= 0};
}

int SqliteDb::set_busy_timeout_ms(int ms) noexcept {
    const int prev = busy_timeout_ms_;
    const int clamped = ms < 0 ? 0 : ms;
    busy_timeout_ms_ = clamped;
    if (db_ != nullptr) sqlite3_busy_timeout(db_, clamped);
    return prev;
}

bool SqliteDb::in_transaction() const noexcept { return sqlite3_get_autocommit(db_) == 0; }

std::pair<int, int> SqliteDb::checkpoint_passive() {
    int log = -1;
    int done = -1;
    const int rc = sqlite3_wal_checkpoint_v2(db_, nullptr, SQLITE_CHECKPOINT_PASSIVE, &log, &done);
    if (rc != SQLITE_OK && (rc & 0xFF) != SQLITE_BUSY) fail(rc, "sqlite wal_checkpoint(PASSIVE)");
    return {log, done};
}

std::string SqliteDb::pragma_text(std::string_view name) {
    SqliteStmt st = prepare("PRAGMA " + std::string(name));
    return st.step() ? st.col_text(0) : std::string();
}

// ----------------------------------------------------------------------------------------------- SqliteStmt
SqliteStmt::SqliteStmt(SqliteStmt&& other) noexcept : db_(other.db_), stmt_(other.stmt_) { other.stmt_ = nullptr; }

SqliteStmt& SqliteStmt::operator=(SqliteStmt&& other) noexcept {
    if (this != &other) {
        if (stmt_ != nullptr) sqlite3_finalize(stmt_);
        db_ = other.db_;
        stmt_ = other.stmt_;
        other.stmt_ = nullptr;
    }
    return *this;
}

SqliteStmt::~SqliteStmt() {
    if (stmt_ != nullptr) sqlite3_finalize(stmt_);
}

void SqliteStmt::check_bind(int rc, int index) const {
    if (rc != SQLITE_OK) throw SqliteError(rc, "sqlite bind #" + std::to_string(index) + ": " + errmsg(db_, rc));
}

SqliteStmt& SqliteStmt::bind(int index, std::int64_t value) {
    check_bind(sqlite3_bind_int64(stmt_, index, static_cast<sqlite3_int64>(value)), index);
    return *this;
}

SqliteStmt& SqliteStmt::bind_text(int index, std::string_view value) {
    check_bind(sqlite3_bind_text64(stmt_, index, value.data(), static_cast<sqlite3_uint64>(value.size()),
                                   SQLITE_TRANSIENT, SQLITE_UTF8),
               index);
    return *this;
}

SqliteStmt& SqliteStmt::bind_null(int index) {
    check_bind(sqlite3_bind_null(stmt_, index), index);
    return *this;
}

SqliteStmt& SqliteStmt::bind_opt_text(int index, const std::optional<std::string>& value) {
    return value ? bind_text(index, *value) : bind_null(index);
}

bool SqliteStmt::step() {
    ScopedReadDeadline::refresh(db_);
    const int rc = sqlite3_step(stmt_);
    if (rc == SQLITE_ROW) return true;
    if (rc == SQLITE_DONE) return false;
    throw SqliteError(sqlite3_extended_errcode(db_), "sqlite step: " + errmsg(db_, rc));
}

void SqliteStmt::run() {
    while (step()) {
    }
}

void SqliteStmt::reset() {
    sqlite3_reset(stmt_);
    sqlite3_clear_bindings(stmt_);
}

int SqliteStmt::column_count() const noexcept { return sqlite3_column_count(stmt_); }
bool SqliteStmt::is_null(int col) const noexcept { return sqlite3_column_type(stmt_, col) == SQLITE_NULL; }
int SqliteStmt::column_type(int col) const noexcept { return sqlite3_column_type(stmt_, col); }

std::int64_t SqliteStmt::col_int(int col) const {
    const int t = sqlite3_column_type(stmt_, col);
    if (t != SQLITE_INTEGER) {
        throw SqliteError(SQLITE_MISMATCH, "sqlite column " + std::to_string(col) + " is not an INTEGER (type " +
                                               std::to_string(t) + ")");
    }
    return static_cast<std::int64_t>(sqlite3_column_int64(stmt_, col));
}

std::string SqliteStmt::col_text(int col) const {
    const auto* p = sqlite3_column_text(stmt_, col);
    if (p == nullptr) return {};
    return std::string(reinterpret_cast<const char*>(p), static_cast<std::size_t>(sqlite3_column_bytes(stmt_, col)));
}

std::optional<std::string> SqliteStmt::col_opt_text(int col) const {
    if (is_null(col)) return std::nullopt;
    return col_text(col);
}

// ------------------------------------------------------------------------------------------------- SqliteTx
SqliteTx::SqliteTx(SqliteDb& db, TxMode mode, RetryPolicy policy) : db_(db) {
    if (db_.tx_depth_ > 0) {  // P1-6: join the open transaction (no second BEGIN)
        if (mode == TxMode::Immediate && db_.tx_mode_ == TxMode::Deferred) {
            throw std::logic_error("sqlite: a write (IMMEDIATE) scope cannot nest inside a read (DEFERRED) transaction");
        }
        ++db_.tx_depth_;
        nested_ = true;
        open_ = true;
        return;
    }
    const auto start = std::chrono::steady_clock::now();
    const auto budget = std::chrono::milliseconds(policy.total_budget_ms < 1000 ? 1000 : policy.total_budget_ms);
    const char* sql = mode == TxMode::Immediate ? "BEGIN IMMEDIATE" : "BEGIN";
    for (int attempt = 0;; ++attempt) {
        attempts_ = attempt + 1;
        try {
            db_.exec(sql);
            open_ = true;
            db_.tx_depth_ = 1;
            db_.tx_mode_ = mode;
            db_.tx_rollback_only_ = false;
            return;
        } catch (const SqliteError& e) {
            const auto remaining = budget - (std::chrono::steady_clock::now() - start);
            if (!e.busy() || attempt >= policy.max_attempts - 1 || remaining <= std::chrono::milliseconds(50)) throw;
            const std::size_t k = static_cast<std::size_t>(attempt) < policy.delays_ms.size()
                                      ? static_cast<std::size_t>(attempt)
                                      : policy.delays_ms.size() - 1;
            auto delay = std::chrono::milliseconds(policy.delays_ms[k]);
            if (delay > remaining) delay = std::chrono::duration_cast<std::chrono::milliseconds>(remaining);
            std::this_thread::sleep_for(delay);
        }
    }
}

void SqliteDb::on_after_commit(std::function<void()> fn) {
    if (!fn) return;
    if (tx_depth_ <= 0 && !in_transaction()) {
        fn();
        return;
    }
    after_commit_hooks_.push_back(std::move(fn));
}

bool SqliteDb::try_savepoint(const std::function<bool()>& operation) {
    if (tx_depth_ < 1 || tx_rollback_only_ || tx_mode_ != TxMode::Immediate)
        throw std::logic_error("savepoint requires a healthy write transaction");
    const auto hooks = after_commit_hooks_.size();
    exec("SAVEPOINT gt_optional_write");
    const bool keep = operation();
    if (!keep) {
        exec("ROLLBACK TO gt_optional_write");
        after_commit_hooks_.resize(hooks);
        tx_rollback_only_ = false;
    }
    exec("RELEASE gt_optional_write");
    return keep;
}

void SqliteTx::commit() {
    if (!open_) return;
    if (nested_) {  // the outermost scope commits
        open_ = false;
        --db_.tx_depth_;
        return;
    }
    if (db_.tx_rollback_only_) {  // a nested scope failed: never commit a half-done multi-step write
        open_ = false;
        db_.tx_depth_ = 0;
        db_.tx_rollback_only_ = false;
        db_.after_commit_hooks_.clear();
        if (db_.in_transaction()) db_.exec("ROLLBACK");
        throw SqliteError(SQLITE_ABORT, "sqlite: transaction rolled back (a nested scope ended without commit)");
    }
    db_.exec("COMMIT");  // throws on failure: the scope stays open and the destructor rolls back
    open_ = false;
    db_.tx_depth_ = 0;
    auto hooks = std::move(db_.after_commit_hooks_);
    db_.after_commit_hooks_.clear();
    for (auto& fn : hooks) {
        try { fn(); } catch (...) {}
    }
}

SqliteTx::~SqliteTx() {
    if (!open_) return;
    if (nested_) {  // ended without commit (exception / early exit): the whole transaction is poisoned
        --db_.tx_depth_;
        db_.tx_rollback_only_ = true;
        return;
    }
    db_.tx_depth_ = 0;
    db_.tx_rollback_only_ = false;
    db_.after_commit_hooks_.clear();
    if (db_.in_transaction()) {
        try {
            db_.exec("ROLLBACK");
        } catch (...) {  // never throw from a destructor; the connection rolls back on close anyway
        }
    }
}

}  // namespace gt::storage
