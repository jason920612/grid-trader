// GridTrader route C - typed dump / restore of the 12 ledger tables (see ledger_rows.hpp).
#include "storage/ledger_rows.hpp"
#include "storage/fill_attribution.hpp"
#include "storage/owner_ledger.hpp"

#include "storage/codec_bot.hpp"
#include "storage/codec_comp.hpp"
#include "storage/codec_etf.hpp"
#include "storage/codec_order.hpp"
#include "storage/codec_settings.hpp"

namespace gt::storage {
namespace {

using codec::column_real;
using codec::parse_json;

Money money_col(const SqliteStmt& st, int col, const char* ctx) {
    return Money::from_raw(column_real(st, col, Money::kDecimals, ctx));
}

}  // namespace

std::map<std::string, std::size_t> TableDump::counts() const {
    return {{"bots", bots.size()},
            {"pending_signals", signals.size()},
            {"orders", orders.size()},
            {"order_fills", fills.size()},
            {"cashflow_ledger", cashflows.size()},
            {"kv_store", kv.size()},
            {"manual_positions", manual_positions.size()},
            {"custom_etfs", custom_etfs.size()},
            {"manual_realized_pnl", manual_pnl.size()},
            {"compensation_queue", comps.size()},
            {"stock_splits", splits.size()},
            {"stock_split_sync", split_syncs.size()}};
}

TableDump dump_tables(SqliteDb& db) {
    TableDump d;
    SqliteTx tx(db, TxMode::Deferred);
    {
        SqliteStmt st = db.prepare("SELECT rowid, id, symbol, status, data, created_at, updated_at FROM bots ORDER BY rowid");
        while (st.step()) {
            d.bots.push_back({st.col_int(0), st.col_text(1), st.col_text(2), st.col_text(3),
                              codec::bot_from_text(st.col_text(4)), st.col_text(5), st.col_text(6)});
        }
    }
    {
        SqliteStmt st = db.prepare("SELECT rowid, id, bot_id, status, data, created_at FROM pending_signals ORDER BY rowid");
        while (st.step()) {
            d.signals.push_back({st.col_int(0), st.col_text(1), st.col_text(2), st.col_text(3),
                                 codec::decode_signal(parse_json(st.col_text(4))), st.col_text(5)});
        }
    }
    {
        SqliteStmt st = db.prepare("SELECT rowid, id, broker_order_id, bot_id, comp_id, symbol, status, notional_usd, "
                                   "data, created_at FROM orders ORDER BY rowid");
        while (st.step()) {
            d.orders.push_back({st.col_int(0), st.col_text(1), st.col_opt_text(2), st.col_opt_text(3), st.col_opt_text(4),
                                st.col_text(5), st.col_text(6), money_col(st, 7, "orders.notional_usd"),
                                codec::order_from_text(st.col_text(8)), st.col_text(9)});
        }
    }
    {
        SqliteStmt st = db.prepare("SELECT rowid, id, order_id, broker_order_id, symbol, action, delta_qty, cum_filled_qty, "
                                   "fill_price, notional_usd, fee_usd, created_at" + attribution_columns(db) + " FROM order_fills ORDER BY rowid");
        while (st.step()) {
            OrderFill f{st.col_text(1), st.col_text(2), st.col_text(3), st.col_text(4), st.col_text(5),
                        Shares::of(st.col_int(6)), Shares::of(st.col_int(7)),
                        Px::from_raw(column_real(st, 8, Px::kDecimals, "order_fills.fill_price")),
                        money_col(st, 9, "order_fills.notional_usd"), read_fill_fee(st, 10),
                        st.col_text(11)};
            read_attribution(st, 12, f);
            d.fills.push_back({st.col_int(0), std::move(f)});
        }
    }
    {
        SqliteStmt st = db.prepare("SELECT rowid, id, bot_id, symbol, data, created_at FROM cashflow_ledger ORDER BY rowid");
        while (st.step()) {
            d.cashflows.push_back({st.col_int(0), st.col_text(1), st.col_text(2), st.col_text(3),
                                   codec::decode_cashflow(parse_json(st.col_text(4))), st.col_text(5)});
        }
    }
    {
        SqliteStmt st = db.prepare("SELECT rowid, key, value, updated_at FROM kv_store ORDER BY rowid");
        while (st.step()) {
            KvRow r{st.col_int(0), {st.col_text(1), st.col_text(2), st.col_text(3)}, std::nullopt};
            if (r.kv.key == "pools") r.pools = codec::pools_from_text(r.kv.value);
            d.kv.push_back(std::move(r));
        }
    }
    {
        SqliteStmt st = db.prepare("SELECT rowid, symbol, data, updated_at FROM manual_positions ORDER BY rowid");
        while (st.step()) {
            d.manual_positions.push_back({st.col_int(0), st.col_text(1),
                                          codec::decode_manual_position(parse_json(st.col_text(2))), st.col_text(3)});
        }
    }
    {
        SqliteStmt st = db.prepare("SELECT rowid, id, ticker, data, created_at, updated_at FROM custom_etfs ORDER BY rowid");
        while (st.step()) {
            d.custom_etfs.push_back({st.col_int(0), st.col_text(1), st.col_text(2), codec::custom_etf_from_text(st.col_text(3)),
                                     st.col_text(4), st.col_text(5)});
        }
    }
    {
        SqliteStmt st = db.prepare(
            "SELECT rowid, id, order_id, symbol, realized_pnl_usd, data, created_at FROM manual_realized_pnl ORDER BY rowid");
        while (st.step()) {
            d.manual_pnl.push_back({st.col_int(0), st.col_text(1), st.col_text(2), st.col_text(3),
                                    money_col(st, 4, "manual_realized_pnl.realized_pnl_usd"),
                                    codec::decode_manual_pnl(parse_json(st.col_text(5))), st.col_text(6)});
        }
    }
    {
        SqliteStmt st = db.prepare("SELECT rowid, id, symbol, status, data, created_at FROM compensation_queue ORDER BY rowid");
        while (st.step()) {
            d.comps.push_back({st.col_int(0), st.col_text(1), st.col_text(2), st.col_text(3),
                               codec::comp_from_text(st.col_text(4)), st.col_text(5)});
        }
    }
    {
        SqliteStmt st = db.prepare("SELECT rowid, symbol, split_date, ratio, updated_at FROM stock_splits ORDER BY rowid");
        while (st.step()) {
            d.splits.push_back({st.col_int(0),
                                {st.col_text(1), st.col_text(2),
                                 Ratio::from_raw(column_real(st, 3, Ratio::kDecimals, "stock_splits.ratio")), st.col_text(4)}});
        }
    }
    {
        SqliteStmt st = db.prepare("SELECT rowid, symbol, synced_et_date, synced_at_utc FROM stock_split_sync ORDER BY rowid");
        while (st.step()) d.split_syncs.push_back({st.col_int(0), {st.col_text(1), st.col_text(2), st.col_text(3)}});
    }
    tx.commit();
    return d;
}

void restore_tables(SqliteDb& db, const TableDump& d) {
    SqliteTx tx(db);
    for (const char* t : {"bots", "pending_signals", "orders", "order_fills", "cashflow_ledger", "kv_store",
                          "manual_positions", "custom_etfs", "manual_realized_pnl", "compensation_queue", "stock_splits",
                          "stock_split_sync"}) {
        db.exec(std::string("DELETE FROM ") + t);
    }
    for (const auto& r : d.bots) {
        db.prepare("INSERT INTO bots(rowid, id, symbol, status, data, created_at, updated_at) VALUES (?, ?, ?, ?, ?, ?, ?)")
            .bind(1, r.rowid).bind_text(2, r.id).bind_text(3, r.symbol).bind_text(4, r.status)
            .bind_text(5, codec::bot_to_text(r.data)).bind_text(6, r.created_at).bind_text(7, r.updated_at).run();
    }
    for (const auto& r : d.signals) {
        db.prepare("INSERT INTO pending_signals(rowid, id, bot_id, status, data, created_at) VALUES (?, ?, ?, ?, ?, ?)")
            .bind(1, r.rowid).bind_text(2, r.id).bind_text(3, r.bot_id).bind_text(4, r.status)
            .bind_text(5, codec::dump_json(codec::encode_signal(r.data))).bind_text(6, r.created_at).run();
    }
    for (const auto& r : d.orders) {
        SqliteStmt st = db.prepare("INSERT INTO orders(rowid, id, broker_order_id, bot_id, comp_id, symbol, status, "
                                   "notional_usd, data, created_at) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
        st.bind(1, r.rowid).bind_text(2, r.id).bind_opt_text(3, r.broker_order_id).bind_opt_text(4, r.bot_id);
        st.bind_opt_text(5, r.comp_id).bind_text(6, r.symbol).bind_text(7, r.status);
        codec::bind_real(st, 8, r.notional_usd.raw(), Money::kDecimals);
        st.bind_text(9, codec::order_to_text(r.data)).bind_text(10, r.created_at).run();
    }
    for (const auto& r : d.fills) {
        const OrderFill& f = r.fill;
        SqliteStmt st = db.prepare("INSERT INTO order_fills(rowid, id, order_id, broker_order_id, symbol, action, delta_qty, "
                                   "cum_filled_qty, fill_price, notional_usd, fee_usd, created_at, owned_qty, excess_qty, "
                                   "excess_cash_delta, deal_seq) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
        st.bind(1, r.rowid).bind_text(2, f.id).bind_text(3, f.order_id).bind_text(4, f.broker_order_id);
        st.bind_text(5, f.symbol).bind_text(6, f.action).bind(7, f.delta_qty.count()).bind(8, f.cum_filled_qty.count());
        codec::bind_real(st, 9, f.fill_price.raw(), Px::kDecimals);
        codec::bind_real(st, 10, f.notional_usd.raw(), Money::kDecimals);
        codec::bind_real(st, 11, f.fee_usd.raw(), Money::kDecimals);
        bind_attribution(st, 13, f);
        st.bind_opt_text(16, f.deal_seq && !f.deal_seq->empty() ? f.deal_seq : std::nullopt);
        st.bind_text(12, f.created_at).run();
        if (db.changes() != 1) throw codec::CodecError("Incomplete order fill restore");
    }
    for (const auto& r : d.cashflows) {
        db.prepare("INSERT INTO cashflow_ledger(rowid, id, bot_id, symbol, data, created_at) VALUES (?, ?, ?, ?, ?, ?)")
            .bind(1, r.rowid).bind_text(2, r.id).bind_text(3, r.bot_id).bind_text(4, r.symbol)
            .bind_text(5, codec::dump_json(codec::encode_cashflow(r.data))).bind_text(6, r.created_at).run();
    }
    for (const auto& r : d.kv) {
        const std::string value = r.pools ? codec::pools_to_text(*r.pools) : r.kv.value;
        db.prepare("INSERT INTO kv_store(rowid, key, value, updated_at) VALUES (?, ?, ?, ?)")
            .bind(1, r.rowid).bind_text(2, r.kv.key).bind_text(3, value).bind_text(4, r.kv.updated_at).run();
    }
    for (const auto& r : d.manual_positions) {
        db.prepare("INSERT INTO manual_positions(rowid, symbol, data, updated_at) VALUES (?, ?, ?, ?)")
            .bind(1, r.rowid).bind_text(2, r.symbol)
            .bind_text(3, codec::dump_json(codec::owner_ledger_json(r.data))).bind_text(4, r.updated_at).run();
    }
    for (const auto& r : d.custom_etfs) {
        db.prepare("INSERT INTO custom_etfs(rowid, id, ticker, data, created_at, updated_at) VALUES (?, ?, ?, ?, ?, ?)")
            .bind(1, r.rowid).bind_text(2, r.id).bind_text(3, r.ticker).bind_text(4, codec::custom_etf_to_text(r.data))
            .bind_text(5, r.created_at).bind_text(6, r.updated_at).run();
    }
    for (const auto& r : d.manual_pnl) {
        SqliteStmt st = db.prepare("INSERT INTO manual_realized_pnl(rowid, id, order_id, symbol, realized_pnl_usd, data, "
                                   "created_at) VALUES (?, ?, ?, ?, ?, ?, ?)");
        st.bind(1, r.rowid).bind_text(2, r.id).bind_text(3, r.order_id).bind_text(4, r.symbol);
        codec::bind_real(st, 5, r.realized_pnl_usd.raw(), Money::kDecimals);
        st.bind_text(6, codec::dump_json(codec::encode_manual_pnl(r.data))).bind_text(7, r.created_at).run();
    }
    for (const auto& r : d.comps) {
        db.prepare("INSERT INTO compensation_queue(rowid, id, symbol, status, data, created_at) VALUES (?, ?, ?, ?, ?, ?)")
            .bind(1, r.rowid).bind_text(2, r.id).bind_text(3, r.symbol).bind_text(4, r.status)
            .bind_text(5, codec::comp_to_text(r.data)).bind_text(6, r.created_at).run();
    }
    for (const auto& r : d.splits) {
        SqliteStmt st = db.prepare("INSERT INTO stock_splits(rowid, symbol, split_date, ratio, updated_at) VALUES (?, ?, ?, ?, ?)");
        st.bind(1, r.rowid).bind_text(2, r.split.symbol).bind_text(3, r.split.split_date);
        codec::bind_real(st, 4, r.split.ratio.raw(), Ratio::kDecimals);
        st.bind_text(5, r.split.updated_at).run();
    }
    for (const auto& r : d.split_syncs) {
        db.prepare("INSERT INTO stock_split_sync(rowid, symbol, synced_et_date, synced_at_utc) VALUES (?, ?, ?, ?)")
            .bind(1, r.rowid).bind_text(2, r.sync.symbol).bind_text(3, r.sync.synced_et_date)
            .bind_text(4, r.sync.synced_at_utc).run();
    }
    tx.commit();
}

}  // namespace gt::storage
