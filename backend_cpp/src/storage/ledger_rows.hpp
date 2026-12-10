// GridTrader route C - complete typed dump / restore of the 12 ledger tables (config DB or account ledger).
//
// Every JSON `data` column is decoded through the Pydantic-compatible codecs into the strongly typed models and
// encoded back on restore; REAL columns travel as fixed point; TEXT / INTEGER / NULL envelope columns and rowids
// are preserved exactly.  kv 'pools' is decoded / re-encoded through the PoolAllocation codec; other kv values are
// opaque strings.  Used by tools/gt_db_roundtrip.cpp (tools/parity/db_roundtrip.py) to prove that a C++
// read-everything / write-everything pass loses nothing Python can observe.
#pragma once

#include "storage/domain_models.hpp"
#include "storage/sqlite.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace gt::storage {

struct BotRow { std::int64_t rowid; std::string id, symbol, status; BotConfig data; std::string created_at, updated_at; };
struct SignalRow { std::int64_t rowid; std::string id, bot_id, status; PendingSignal data; std::string created_at; };
struct OrderRow {
    std::int64_t rowid;
    std::string id;
    std::optional<std::string> broker_order_id, bot_id, comp_id;
    std::string symbol, status;
    Money notional_usd;
    OrderRecord data;
    std::string created_at;
};
struct FillRow { std::int64_t rowid; OrderFill fill; };
struct CashflowRow { std::int64_t rowid; std::string id, bot_id, symbol; CashflowEntry data; std::string created_at; };
struct KvRow { std::int64_t rowid; KvEntry kv; std::optional<AccountPools> pools; };
struct ManualPositionRow { std::int64_t rowid; std::string symbol; ManualPosition data; std::string updated_at; };
struct CustomEtfRow { std::int64_t rowid; std::string id, ticker; CustomEtf data; std::string created_at, updated_at; };
struct ManualPnlRow {
    std::int64_t rowid;
    std::string id, order_id, symbol;
    Money realized_pnl_usd;
    ManualRealizedPnl data;
    std::string created_at;
};
struct CompRow { std::int64_t rowid; std::string id, symbol, status; QueuedCompensationOrder data; std::string created_at; };
struct SplitRow { std::int64_t rowid; StockSplit split; };
struct SplitSyncRow { std::int64_t rowid; StockSplitSync sync; };

struct TableDump {
    std::vector<BotRow> bots;
    std::vector<SignalRow> signals;
    std::vector<OrderRow> orders;
    std::vector<FillRow> fills;
    std::vector<CashflowRow> cashflows;
    std::vector<KvRow> kv;
    std::vector<ManualPositionRow> manual_positions;
    std::vector<CustomEtfRow> custom_etfs;
    std::vector<ManualPnlRow> manual_pnl;
    std::vector<CompRow> comps;
    std::vector<SplitRow> splits;
    std::vector<SplitSyncRow> split_syncs;
    [[nodiscard]] std::map<std::string, std::size_t> counts() const;
};

TableDump dump_tables(SqliteDb& db);              // throws (CodecError / SqliteError) on any unreadable row
void restore_tables(SqliteDb& db, const TableDump& dump);  // one BEGIN IMMEDIATE: delete all, insert all

}  // namespace gt::storage
