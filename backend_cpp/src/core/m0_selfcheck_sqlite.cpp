// GridTrader route C - M0 self-check: SQLite WAL / BEGIN IMMEDIATE / snapshot / FK / JSON1 / FTS5
// (split out of m0_selfcheck.cpp to keep every source file under the 800-line policy limit).
#include "core/m0_internal.hpp"
#include "core/m0_selfcheck.hpp"

#include <atomic>
#include <memory>
#include <string>
#include <system_error>

#include <sqlite3.h>

namespace gt::m0 {
using namespace detail;
namespace {

// ------------------------------------------------------------------------------------------------- SQLite
struct DbCloser {
    void operator()(sqlite3* db) const noexcept { sqlite3_close_v2(db); }
};
using Db = std::unique_ptr<sqlite3, DbCloser>;
struct StmtCloser {
    void operator()(sqlite3_stmt* s) const noexcept { sqlite3_finalize(s); }
};
using Stmt = std::unique_ptr<sqlite3_stmt, StmtCloser>;
using VoidResult = tl::expected<void, std::string>;

std::string sqlite_error(sqlite3* db, int rc, std::string_view what) {
    return cat(what, ": ", sqlite3_errstr(rc), " [", (db != nullptr ? sqlite3_errmsg(db) : "no connection"), "]");
}

tl::expected<Db, std::string> open_db(const std::string& path) {
    sqlite3* raw = nullptr;
    const int rc = sqlite3_open_v2(path.c_str(), &raw,
                                   SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr);
    Db db(raw);
    if (rc != SQLITE_OK) return fail(sqlite_error(raw, rc, "sqlite3_open_v2"));
    sqlite3_extended_result_codes(raw, 1);
    return db;
}

int exec_rc(sqlite3* db, const char* sql) { return sqlite3_exec(db, sql, nullptr, nullptr, nullptr); }

VoidResult exec(sqlite3* db, const char* sql) {
    const int rc = exec_rc(db, sql);
    if (rc != SQLITE_OK) return fail(sqlite_error(db, rc, sql));
    return {};
}

tl::expected<Stmt, std::string> prepare(sqlite3* db, const char* sql) {
    sqlite3_stmt* raw = nullptr;
    const int rc = sqlite3_prepare_v2(db, sql, -1, &raw, nullptr);
    Stmt stmt(raw);
    if (rc != SQLITE_OK) return fail(sqlite_error(db, rc, sql));
    return stmt;
}

tl::expected<std::int64_t, std::string> query_int(sqlite3* db, const char* sql) {
    auto stmt = prepare(db, sql);
    if (!stmt) return fail(stmt.error());
    const int rc = sqlite3_step(stmt->get());
    if (rc != SQLITE_ROW) return fail(sqlite_error(db, rc, sql));
    return static_cast<std::int64_t>(sqlite3_column_int64(stmt->get(), 0));
}

tl::expected<std::string, std::string> query_text(sqlite3* db, const char* sql) {
    auto stmt = prepare(db, sql);
    if (!stmt) return fail(stmt.error());
    const int rc = sqlite3_step(stmt->get());
    if (rc != SQLITE_ROW) return fail(sqlite_error(db, rc, sql));
    const unsigned char* text = sqlite3_column_text(stmt->get(), 0);
    return text != nullptr ? std::string(reinterpret_cast<const char*>(text)) : std::string();
}

tl::expected<std::int64_t, std::string> expect_int(sqlite3* db, const char* sql, std::int64_t expected,
                                                   std::string_view what) {
    auto v = query_int(db, sql);
    if (!v) return fail(v.error());
    if (*v != expected) return fail(cat(what, ": expected ", expected, ", got ", *v));
    return *v;
}

}  // namespace

// ========================================================================================================
// Self-checks
// ========================================================================================================
Status check_sqlite_wal(const fs::path& work_dir) {
    if (sqlite3_threadsafe() != 1) return fail("sqlite3_threadsafe() != 1 (expected SQLITE_THREADSAFE=1, serialized)");

    std::error_code ec;
    const fs::path dir = work_dir.empty() ? fs::temp_directory_path(ec) : work_dir;
    if (ec) return fail(cat("temp_directory_path: ", ec.message()));
    static std::atomic<int> sequence{0};
    const fs::path db_path = dir / cat("gt_m0_selftest_", current_pid(), "_", sequence.fetch_add(1), "_",
                                       Clock::now().time_since_epoch().count(), ".db");
    struct Cleanup {  // declared before the connections -> runs after they are closed
        fs::path base;
        ~Cleanup() {
            std::error_code e;
            for (const char* suffix : {"", "-wal", "-shm", "-journal"}) {
                fs::path p = base;
                p += suffix;
                fs::remove(p, e);
            }
        }
    } cleanup{db_path};
    const std::string path = utf8_path(db_path);

    auto writer_r = open_db(path);
    if (!writer_r) return fail(writer_r.error());
    Db writer = std::move(*writer_r);
    sqlite3* w = writer.get();
    sqlite3_busy_timeout(w, 2000);

    auto mode = query_text(w, "PRAGMA journal_mode=WAL;");
    if (!mode) return fail(mode.error());
    if (*mode != "wal") return fail(cat("journal_mode=WAL not applied (got '", *mode, "')"));
    if (auto r = expect_int(w, "PRAGMA foreign_keys;", 1, "SQLITE_DEFAULT_FOREIGN_KEYS=1"); !r) return fail(r.error());
    // The connection that switched the file to WAL keeps its FULL default; set NORMAL explicitly (the compile-time
    // SQLITE_DEFAULT_WAL_SYNCHRONOUS=1 applies to connections that *open* a WAL database - verified below).
    if (auto r = exec(w, "PRAGMA synchronous=NORMAL;"); !r) return fail(r.error());
    if (auto r = exec(w,
                      "CREATE TABLE accounts(id INTEGER PRIMARY KEY, name TEXT NOT NULL UNIQUE);"
                      "CREATE TABLE orders(id INTEGER PRIMARY KEY,"
                      "  account_id INTEGER NOT NULL REFERENCES accounts(id),"
                      "  symbol TEXT NOT NULL, price_e4 INTEGER NOT NULL, qty INTEGER NOT NULL,"
                      "  meta TEXT NOT NULL CHECK (json_valid(meta)));"
                      "CREATE VIRTUAL TABLE notes USING fts5(body);");
        !r) {
        return fail(r.error());
    }

    auto reader_r = open_db(path);
    if (!reader_r) return fail(reader_r.error());
    Db reader = std::move(*reader_r);
    if (auto r = expect_int(reader.get(), "PRAGMA synchronous;", 1, "SQLITE_DEFAULT_WAL_SYNCHRONOUS=1 (NORMAL) on WAL open");
        !r) {
        return fail(r.error());
    }
    auto contender_r = open_db(path);
    if (!contender_r) return fail(contender_r.error());
    Db contender = std::move(*contender_r);
    sqlite3_busy_timeout(contender.get(), 0);

    // Reader opens a snapshot before the writer starts.
    if (auto r = exec(reader.get(), "BEGIN;"); !r) return fail(r.error());
    if (auto r = expect_int(reader.get(), "SELECT count(*) FROM orders;", 0, "initial row count"); !r) {
        return fail(r.error());
    }

    if (auto r = exec(w, "BEGIN IMMEDIATE;"); !r) return fail(r.error());
    // WAL allows exactly one writer: a second BEGIN IMMEDIATE must be refused while the lock is held.
    const int busy_rc = exec_rc(contender.get(), "BEGIN IMMEDIATE;");
    if ((busy_rc & 0xFF) != SQLITE_BUSY) {
        return fail(cat("second BEGIN IMMEDIATE returned ", sqlite3_errstr(busy_rc), ", expected SQLITE_BUSY"));
    }

    if (auto r = exec(w, "INSERT INTO accounts(id, name) VALUES (1, 'gt-m0-selftest');"); !r) return fail(r.error());
    auto insert = prepare(w, "INSERT INTO orders(account_id, symbol, price_e4, qty, meta) VALUES (1, ?1, ?2, ?3, ?4);");
    if (!insert) return fail(insert.error());
    constexpr int kRows = 500;
    std::int64_t expected_qty = 0;
    std::int64_t expected_notional = 0;
    for (int i = 0; i < kRows; ++i) {
        const std::int64_t price_e4 = 6'000'000 + static_cast<std::int64_t>(i) * 500;
        const std::int64_t qty = 1 + i % 3;
        expected_qty += qty;
        expected_notional += price_e4 * qty;
        const std::string meta = cat(R"({"grid":{"level":)", i, R"(,"side":"buy"}})");
        sqlite3_stmt* s = insert->get();
        sqlite3_reset(s);
        sqlite3_clear_bindings(s);
        sqlite3_bind_text(s, 1, "2330", 4, SQLITE_STATIC);
        sqlite3_bind_int64(s, 2, price_e4);
        sqlite3_bind_int64(s, 3, qty);
        sqlite3_bind_text(s, 4, meta.c_str(), static_cast<int>(meta.size()), SQLITE_TRANSIENT);
        const int rc = sqlite3_step(s);
        if (rc != SQLITE_DONE) return fail(sqlite_error(w, rc, "INSERT INTO orders"));
    }
    if (auto r = expect_int(reader.get(), "SELECT count(*) FROM orders;", 0, "uncommitted rows visible to reader");
        !r) {
        return fail(r.error());
    }
    if (auto r = exec(w, "COMMIT;"); !r) return fail(r.error());
    // Still inside the old read transaction: snapshot isolation must hide the freshly committed rows.
    if (auto r = expect_int(reader.get(), "SELECT count(*) FROM orders;", 0, "snapshot isolation"); !r) {
        return fail(r.error());
    }
    if (auto r = exec(reader.get(), "COMMIT;"); !r) return fail(r.error());
    if (auto r = expect_int(reader.get(), "SELECT count(*) FROM orders;", kRows, "committed row count"); !r) {
        return fail(r.error());
    }
    if (auto r = expect_int(reader.get(), "SELECT sum(qty) FROM orders;", expected_qty, "sum(qty)"); !r) {
        return fail(r.error());
    }
    if (auto r = expect_int(reader.get(), "SELECT sum(price_e4 * qty) FROM orders;", expected_notional,
                            "sum(price_e4*qty)");
        !r) {
        return fail(r.error());
    }

    const int fk_rc = exec_rc(w, "INSERT INTO orders(account_id, symbol, price_e4, qty, meta) VALUES (999, 'X', 1, 1, '{}');");
    if (fk_rc != SQLITE_CONSTRAINT_FOREIGNKEY) {
        return fail(cat("FK violation returned ", sqlite3_errstr(fk_rc), ", expected SQLITE_CONSTRAINT_FOREIGNKEY"));
    }
    if (auto r = expect_int(w, "SELECT json_extract(meta, '$.grid.level') FROM orders WHERE id = (SELECT max(id) FROM orders);",
                            kRows - 1, "JSON1 json_extract");
        !r) {
        return fail(r.error());
    }
    if (auto r = exec(w,
                      "INSERT INTO notes(body) VALUES ('grid rebalance at level 3'),"
                      " ('take profit on 2330'), ('grid paused for ex-dividend');");
        !r) {
        return fail(r.error());
    }
    if (auto r = expect_int(w, "SELECT count(*) FROM notes WHERE notes MATCH 'grid AND rebalance';", 1, "FTS5 MATCH"); !r) {
        return fail(r.error());
    }
    if (auto r = expect_int(w, "SELECT count(*) FROM notes WHERE notes MATCH 'grid';", 2, "FTS5 MATCH grid"); !r) {
        return fail(r.error());
    }
    if (auto r = expect_int(w, "PRAGMA wal_checkpoint(TRUNCATE);", 0, "wal_checkpoint busy flag"); !r) {
        return fail(r.error());
    }
    return cat("journal_mode=wal fk=1 sync=NORMAL rows=", kRows,
               " 2nd-writer=SQLITE_BUSY snapshot=isolated fk-violation=rejected json1=ok fts5=ok checkpoint=ok");
}

}  // namespace gt::m0
