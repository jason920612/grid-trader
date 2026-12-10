// GridTrader route C - SQLite schema, byte-for-byte the DDL of the Python backend:
//
//   ledger / config DB  backend/database.py:820-921 (_init_schema_for): 12 tables (bots, pending_signals, orders,
//                       order_fills [UNIQUE(order_id, cum_filled_qty)], cashflow_ledger, kv_store,
//                       manual_positions, custom_etfs, manual_realized_pnl, compensation_queue, stock_splits,
//                       stock_split_sync) + the orders column migrations + 4 indexes.  The same schema is created in
//                       the global config DB (grid_trader.db) and in every grid_trader_{account}.db, exactly like
//                       Python.
//   K-bar cache         backend/brokers/free_market_data.py:77-101 (KBarHistoryStore): kbar_history,
//                       kbar_history_meta in market_kbar_cache.sqlite3.
//
// The statement texts keep Python's indentation so sqlite_master.sql is identical for C++- and Python-created
// files (verified by tools/parity/db_roundtrip.py).
#pragma once

#include "storage/sqlite.hpp"

#include <array>
#include <string_view>

namespace gt::storage {

inline constexpr std::array<std::string_view, 12> kLedgerTables{
    "bots", "pending_signals", "orders", "order_fills", "cashflow_ledger", "kv_store", "manual_positions",
    "custom_etfs", "manual_realized_pnl", "compensation_queue", "stock_splits", "stock_split_sync"};
inline constexpr std::array<std::string_view, 4> kLedgerIndexes{
    "idx_orders_broker_id", "idx_orders_comp_id", "idx_order_fills_month", "idx_order_fills_order"};
inline constexpr std::array<std::string_view, 2> kKbarTables{"kbar_history", "kbar_history_meta"};
// database.py _TRADING_TABLES (paper migration / "has never traded" checks)
inline constexpr std::array<std::string_view, 8> kTradingTables{
    "bots", "pending_signals", "orders", "order_fills", "cashflow_ledger", "manual_positions", "manual_realized_pnl",
    "compensation_queue"};

// The executescript() text of _init_schema_for (12 CREATE TABLE IF NOT EXISTS statements).
std::string_view ledger_ddl() noexcept;

// _init_schema_for minus its data migrations: WAL pragmas are applied by SqliteDb::open; then the 12 tables, then in
// one BEGIN IMMEDIATE: ALTER TABLE orders ADD COLUMN broker_order_id / comp_id when missing (pre-v2 files), the
// 4 indexes and the broker_order_id backfill from the JSON payload.  The custom-ETF base_prices_date migration needs
// the codecs and lives in ledger_db.cpp.
void apply_ledger_schema(SqliteDb& db);

// KBarHistoryStore.__init__ DDL.
void apply_kbar_schema(SqliteDb& db);

// true when every table / index above exists (read-only check).
bool has_ledger_schema(SqliteDb& db);

}  // namespace gt::storage
