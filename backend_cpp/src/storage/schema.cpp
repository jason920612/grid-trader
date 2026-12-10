// GridTrader route C - SQLite schema (see schema.hpp).  DDL text copied verbatim (indentation included).
#include "storage/schema.hpp"

#include <set>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace gt::storage {
namespace {

constexpr std::string_view kLedgerDdl = R"SQL(
                CREATE TABLE IF NOT EXISTS bots (
                    id TEXT PRIMARY KEY,
                    symbol TEXT NOT NULL,
                    status TEXT NOT NULL,
                    data TEXT NOT NULL,
                    created_at TEXT NOT NULL,
                    updated_at TEXT NOT NULL
                );

                CREATE TABLE IF NOT EXISTS pending_signals (
                    id TEXT PRIMARY KEY,
                    bot_id TEXT NOT NULL,
                    status TEXT NOT NULL,
                    data TEXT NOT NULL,
                    created_at TEXT NOT NULL
                );

                CREATE TABLE IF NOT EXISTS orders (
                    id TEXT PRIMARY KEY,
                    broker_order_id TEXT,
                    bot_id TEXT,
                    comp_id TEXT,
                    symbol TEXT NOT NULL,
                    status TEXT NOT NULL,
                    notional_usd REAL NOT NULL,
                    data TEXT NOT NULL,
                    created_at TEXT NOT NULL
                );

                CREATE TABLE IF NOT EXISTS order_fills (
                    id TEXT PRIMARY KEY,
                    order_id TEXT NOT NULL,
                    broker_order_id TEXT NOT NULL,
                    symbol TEXT NOT NULL,
                    action TEXT NOT NULL,
                    delta_qty INTEGER NOT NULL,
                    cum_filled_qty INTEGER NOT NULL,
                    fill_price REAL NOT NULL,
                    notional_usd REAL NOT NULL,
                    fee_usd REAL NOT NULL,
                    created_at TEXT NOT NULL,
                    UNIQUE(order_id, cum_filled_qty)
                );

                CREATE TABLE IF NOT EXISTS cashflow_ledger (
                    id TEXT PRIMARY KEY,
                    bot_id TEXT NOT NULL,
                    symbol TEXT NOT NULL,
                    data TEXT NOT NULL,
                    created_at TEXT NOT NULL
                );

                CREATE TABLE IF NOT EXISTS kv_store (
                    key TEXT PRIMARY KEY,
                    value TEXT NOT NULL,
                    updated_at TEXT NOT NULL
                );

                CREATE TABLE IF NOT EXISTS manual_positions (
                    symbol TEXT PRIMARY KEY,
                    data TEXT NOT NULL,
                    updated_at TEXT NOT NULL
                );

                CREATE TABLE IF NOT EXISTS custom_etfs (
                    id TEXT PRIMARY KEY,
                    ticker TEXT NOT NULL,
                    data TEXT NOT NULL,
                    created_at TEXT NOT NULL,
                    updated_at TEXT NOT NULL
                );

                CREATE TABLE IF NOT EXISTS manual_realized_pnl (
                    id TEXT PRIMARY KEY,
                    order_id TEXT NOT NULL,
                    symbol TEXT NOT NULL,
                    realized_pnl_usd REAL NOT NULL,
                    data TEXT NOT NULL,
                    created_at TEXT NOT NULL
                );

                CREATE TABLE IF NOT EXISTS compensation_queue (
                    id TEXT PRIMARY KEY,
                    symbol TEXT NOT NULL,
                    status TEXT NOT NULL,
                    data TEXT NOT NULL,
                    created_at TEXT NOT NULL
                );

                CREATE TABLE IF NOT EXISTS stock_splits (
                    symbol TEXT NOT NULL,
                    split_date TEXT NOT NULL,
                    ratio REAL NOT NULL,
                    updated_at TEXT NOT NULL,
                    PRIMARY KEY (symbol, split_date)
                );

                CREATE TABLE IF NOT EXISTS stock_split_sync (
                    symbol TEXT PRIMARY KEY,
                    synced_et_date TEXT NOT NULL,
                    synced_at_utc TEXT NOT NULL
                );
                )SQL";

constexpr std::string_view kKbarHistoryDdl = R"SQL(CREATE TABLE IF NOT EXISTS kbar_history (
                    market TEXT NOT NULL,
                    symbol TEXT NOT NULL,
                    time TEXT NOT NULL,
                    open REAL NOT NULL,
                    high REAL NOT NULL,
                    low REAL NOT NULL,
                    close REAL NOT NULL,
                    volume INTEGER NOT NULL DEFAULT 0,
                    PRIMARY KEY (market, symbol, time)
                ))SQL";

constexpr std::string_view kKbarMetaDdl = R"SQL(CREATE TABLE IF NOT EXISTS kbar_history_meta (
                    market TEXT NOT NULL,
                    symbol TEXT NOT NULL,
                    source TEXT NOT NULL,
                    fetched_market_date TEXT NOT NULL,
                    fetched_at_utc TEXT NOT NULL,
                    latest_split_date TEXT NOT NULL DEFAULT '',
                    bar_count INTEGER NOT NULL DEFAULT 0,
                    PRIMARY KEY (market, symbol)
                ))SQL";

std::set<std::string> table_columns(SqliteDb& db, std::string_view table) {
    std::set<std::string> cols;
    SqliteStmt st = db.prepare("PRAGMA table_info(" + std::string(table) + ")");
    while (st.step()) cols.insert(st.col_text(1));
    return cols;
}

}  // namespace

std::string_view ledger_ddl() noexcept { return kLedgerDdl; }

void apply_ledger_schema(SqliteDb& db) {
    db.exec(kLedgerDdl);
    SqliteTx tx(db);
    const auto cols = table_columns(db, "orders");
    if (cols.count("broker_order_id") == 0) db.exec("ALTER TABLE orders ADD COLUMN broker_order_id TEXT");
    if (cols.count("comp_id") == 0) db.exec("ALTER TABLE orders ADD COLUMN comp_id TEXT");
    db.exec("CREATE INDEX IF NOT EXISTS idx_orders_broker_id ON orders(broker_order_id)");
    db.exec("CREATE INDEX IF NOT EXISTS idx_orders_comp_id ON orders(comp_id)");
    db.exec("CREATE INDEX IF NOT EXISTS idx_order_fills_month ON order_fills(created_at)");
    db.exec("CREATE INDEX IF NOT EXISTS idx_order_fills_order ON order_fills(order_id)");
    // Backfill broker_order_id & comp_id from valid JSON payloads (D06-P2-4; malformed historical rows skipped safely).
    std::vector<std::pair<std::string, std::string>> fixes;
    std::vector<std::pair<std::string, std::string>> comp_fixes;
    {
        SqliteStmt st = db.prepare(
            "SELECT id, data, broker_order_id, comp_id FROM orders "
            "WHERE broker_order_id IS NULL OR broker_order_id = '' OR comp_id IS NULL OR comp_id = ''");
        while (st.step()) {
            const auto doc = nlohmann::json::parse(st.col_text(1), nullptr, false);
            if (doc.is_discarded() || !doc.is_object()) continue;
            const std::string oid = st.col_text(0);
            if (st.is_null(2) || st.col_text(2).empty()) {
                const auto it = doc.find("broker_order_id");
                if (it != doc.end() && it->is_string() && !it->get<std::string>().empty()) {
                    fixes.emplace_back(oid, it->get<std::string>());
                }
            }
            if (st.is_null(3) || st.col_text(3).empty()) {
                const auto it = doc.find("comp_id");
                if (it != doc.end() && it->is_string() && !it->get<std::string>().empty()) {
                    comp_fixes.emplace_back(oid, it->get<std::string>());
                }
            }
        }
    }
    for (const auto& [id, bid] : fixes) {
        SqliteStmt up = db.prepare("UPDATE orders SET broker_order_id = ? WHERE id = ?");
        up.bind_text(1, bid).bind_text(2, id).run();
    }
    for (const auto& [id, cid] : comp_fixes) {
        SqliteStmt up = db.prepare("UPDATE orders SET comp_id = ? WHERE id = ?");
        up.bind_text(1, cid).bind_text(2, id).run();
    }
    tx.commit();
}

void apply_kbar_schema(SqliteDb& db) {
    db.exec(kKbarHistoryDdl);
    db.exec(kKbarMetaDdl);
}

bool has_ledger_schema(SqliteDb& db) {
    std::set<std::string> names;
    SqliteStmt st = db.prepare("SELECT name FROM sqlite_master WHERE type IN ('table', 'index')");
    while (st.step()) names.insert(st.col_text(0));
    for (const auto t : kLedgerTables) {
        if (names.count(std::string(t)) == 0) return false;
    }
    for (const auto i : kLedgerIndexes) {
        if (names.count(std::string(i)) == 0) return false;
    }
    return true;
}

}  // namespace gt::storage
