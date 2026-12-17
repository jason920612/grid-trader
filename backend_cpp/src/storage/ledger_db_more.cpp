// GridTrader route C - account ledger, part 2: cashflow ledger, manual positions / realized PnL, compensation
// queue, custom ETFs and the single-transaction portfolio snapshot (see ledger_db.hpp).
#include "storage/owner_ledger.hpp"
#include "storage/ledger_db.hpp"

#include "core/text.hpp"
#include "storage/codec_comp.hpp"
#include "storage/codec_etf.hpp"
#include "storage/codec_order.hpp"
#include "storage/codec_settings.hpp"

#include <algorithm>

namespace gt::storage {
namespace {

std::string upper_strip(std::string_view s) { return std::string(core::text::py_strip(core::text::ascii_upper(s))); }

}  // namespace

// ------------------------------------------------------------------------------------------- cashflow ledger
std::vector<CashflowEntry> LedgerDb::list_ledger(std::int64_t limit) {
    return query_models<CashflowEntry>(
        "SELECT data FROM cashflow_ledger ORDER BY created_at DESC LIMIT " + std::to_string(limit), {},
        codec::decode_cashflow);
}

std::int64_t LedgerDb::max_ledger_rowid() {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    auto s = db_->prepare("SELECT COALESCE(MAX(rowid), 0) FROM cashflow_ledger");
    return s.step() ? s.col_int(0) : 0;
}

std::vector<CashflowEntry> LedgerDb::list_ledger_after_rowid(std::int64_t after_rowid) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    auto s = db_->prepare("SELECT data FROM cashflow_ledger WHERE rowid > ? ORDER BY rowid ASC");
    s.bind(1, after_rowid);
    std::vector<CashflowEntry> out;
    while (s.step()) out.push_back(codec::decode_cashflow(codec::parse_json(s.col_text(0))));
    return out;
}

CashflowEntry LedgerDb::save_ledger_entry(const CashflowEntry& e) {
    require_writable("save_ledger_entry");
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SqliteTx tx(db());
    db_->prepare("INSERT INTO cashflow_ledger(id, bot_id, symbol, data, created_at) VALUES (?, ?, ?, ?, ?)")
        .bind_text(1, e.id)
        .bind_text(2, e.bot_id)
        .bind_text(3, e.symbol)
        .bind_text(4, codec::dump_json(codec::encode_cashflow(e)))
        .bind_text(5, e.created_at)
        .run();
    tx.commit();
    return e;
}

// ------------------------------------------------------------------------------------------ manual positions
std::vector<ManualPosition> LedgerDb::list_manual_positions() {
    return query_models<ManualPosition>("SELECT data FROM manual_positions ORDER BY symbol ASC", {},
                                        codec::decode_manual_position);
}

SafeList<ManualPosition> LedgerDb::list_manual_positions_safe() {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SafeList<ManualPosition> out;
    if (!db_) return out;
    SqliteStmt st = db_->prepare("SELECT symbol, data FROM manual_positions ORDER BY symbol ASC");
    while (st.step()) {
        try {
            out.valid.push_back(codec::decode_manual_position(codec::parse_json(st.col_text(1))));
        } catch (const std::exception& e) {
            out.corrupt.push_back({"manual_positions", st.col_text(0), st.col_text(0), "", e.what()});
        }
    }
    return out;
}

std::optional<ManualPosition> LedgerDb::get_manual_position(const std::string& symbol) {
    auto v = query_models<ManualPosition>("SELECT data FROM manual_positions WHERE symbol = ?", {upper_strip(symbol)},
                                          codec::decode_manual_position);
    return v.empty() ? std::nullopt : std::optional<ManualPosition>(std::move(v.front()));
}

ManualPosition LedgerDb::save_manual_position(ManualPosition p, const std::string& now_iso) {
    require_writable("save_manual_position");
    p.symbol = upper_strip(p.symbol);
    p.updated_at = now_iso;
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SqliteTx tx(db());
    db_->prepare("INSERT INTO manual_positions(symbol, data, updated_at) VALUES (?, ?, ?) "
                 "ON CONFLICT(symbol) DO UPDATE SET data = excluded.data, updated_at = excluded.updated_at")
        .bind_text(1, p.symbol)
        .bind_text(2, codec::dump_json(codec::owner_ledger_json(p)))
        .bind_text(3, p.updated_at)
        .run();
    tx.commit();
    return p;
}

void LedgerDb::delete_manual_position(const std::string& symbol) {
    require_writable("delete_manual_position");
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SqliteTx tx(db());
    db_->prepare("DELETE FROM manual_positions WHERE symbol = ?").bind_text(1, upper_strip(symbol)).run();
    tx.commit();
}

ManualRealizedPnl LedgerDb::save_manual_realized_pnl(const ManualRealizedPnl& e) {
    require_writable("save_manual_realized_pnl");
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SqliteTx tx(db());
    SqliteStmt st = db_->prepare(
        "INSERT INTO manual_realized_pnl(id, order_id, symbol, realized_pnl_usd, data, created_at) VALUES (?, ?, ?, ?, ?, ?)");
    st.bind_text(1, e.id).bind_text(2, e.order_id).bind_text(3, upper_strip(e.symbol));
    codec::bind_real(st, 4, core::round_to(e.realized_pnl_usd, 2, core::Round::HalfEven).raw(), Money::kDecimals);
    st.bind_text(5, codec::dump_json(codec::encode_manual_pnl(e))).bind_text(6, e.created_at).run();
    tx.commit();
    return e;
}

// Pre-upgrade sale IDs were random. Preserve those rows, including their original timestamps.
void LedgerDb::restate_manual_sales(const std::vector<ManualRealizedPnl>& sales) {
    require_writable("restate_manual_sales");
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SqliteTx tx(db());
    std::map<std::string, std::vector<ManualRealizedPnl>> prior;
    for (auto row : sales) {
        if (!prior.contains(row.order_id)) {
            auto& group = prior[row.order_id];
            auto st = db_->prepare("SELECT data FROM manual_realized_pnl WHERE order_id=? ORDER BY rowid");
            st.bind_text(1, row.order_id);
            while (st.step()) {
                auto old = codec::decode_manual_pnl(codec::parse_json(st.col_text(0)));
                if (old.shares_sold.is_positive()) group.push_back(std::move(old));
                else if (old.shares_sold.count() < 0 && !group.empty()) group.pop_back();
            }
        }
        auto& group = prior.at(row.order_id);
        auto it = std::find_if(group.begin(), group.end(), [&](const auto& old) { return old.id == row.id; });
        if (it == group.end()) it = group.begin();
        if (it == group.end()) {
            save_manual_realized_pnl(row);
            continue;
        }
        row.id = it->id;
        row.created_at = it->created_at;
        const auto updated = codec::encode_manual_pnl(row);
        const bool changed = updated != codec::encode_manual_pnl(*it);
        group.erase(it);
        if (!changed) continue;
        auto st = db_->prepare("UPDATE manual_realized_pnl SET realized_pnl_usd=?,data=? WHERE id=? AND order_id=?");
        codec::bind_real(st, 1, row.realized_pnl_usd.raw(), Money::kDecimals);
        st.bind_text(2, codec::dump_json(updated)).bind_text(3, row.id).bind_text(4, row.order_id).run();
        if (db_->changes() != 1) throw codec::CodecError("Missing manual sale");
    }
    tx.commit();
}

Money LedgerDb::total_manual_realized_pnl() {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    Money total;
    if (!db_) return total;
    SqliteStmt st = db_->prepare("SELECT realized_pnl_usd FROM manual_realized_pnl");
    while (st.step()) total += Money::from_raw(codec::column_real(st, 0, Money::kDecimals, "realized_pnl_usd"));
    return core::round_to(total, 2, core::Round::HalfEven);
}

Money LedgerDb::archived_custom_etf_realized_pnl() {
    const auto raw = get_kv("archived_custom_etf_realized_pnl_usd");
    if (!raw || raw->empty()) return Money{};
    const auto m = core::parse_money(core::text::py_strip(*raw), core::Round::HalfEven);
    // D06-P2-3: Fail-Closed on corrupt archived PnL KV so delete_custom_etf never silently zeroes historical PnL!
    if (!m) throw codec::CodecError("corrupt archived_custom_etf_realized_pnl_usd KV");
    return core::round_to(*m, 2, core::Round::HalfEven);
}

// ---------------------------------------------------------------------------------------- compensation queue
std::vector<QueuedCompensationOrder> LedgerDb::list_compensation_orders_by_basket(const std::string& basket_id) {
    if (basket_id.empty()) return {};
    // Include finished siblings at any age. A malformed row must not silently free basket budget.
    return query_models<QueuedCompensationOrder>(
        "SELECT data FROM compensation_queue WHERE CASE WHEN json_valid(data) THEN "
        "json_extract(data, '$.etf_basket_id') = ? ELSE 1 END ORDER BY created_at, id",
        {basket_id}, codec::decode_comp);
}

std::vector<QueuedCompensationOrder> LedgerDb::list_compensation_orders(const std::optional<std::string>& status,
                                                                        std::int64_t limit) {
    // V-15: enforce Fail-Closed contract matching all other non-_safe LedgerDb APIs (throw CodecError on corrupt rows!)
    auto safe = list_compensation_orders_safe(status, limit);
    if (!safe.corrupt.empty()) {
        throw codec::CodecError("compensation_queue has corrupt row (" + safe.corrupt.front().id + "): " +
                                safe.corrupt.front().error);
    }
    return safe.valid;
}

SafeList<QueuedCompensationOrder> LedgerDb::list_compensation_orders_safe(const std::optional<std::string>& status,
                                                                          std::int64_t limit) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SafeList<QueuedCompensationOrder> out;
    if (!db_) return out;
    const auto collect = [&out](SqliteStmt& st) {
        while (st.step()) {
            try {
                out.valid.push_back(codec::comp_from_text(st.col_text(3)));
            } catch (const std::exception& e) {
                out.corrupt.push_back({"compensation_queue", st.col_text(0), st.col_text(1), st.col_text(2), e.what()});
            }
        }
    };
    if (status && !status->empty()) {
        SqliteStmt st = db_->prepare(
            "SELECT id, symbol, status, data FROM compensation_queue WHERE status = ? ORDER BY created_at DESC");
        st.bind_text(1, *status);
        collect(st);
        return out;
    }
    // red-team P1-17: every live intent first, NEVER truncated; then the latest `limit` finished rows.
    SqliteStmt active = db_->prepare(
        "SELECT id, symbol, status, data FROM compensation_queue WHERE status IN ('queued', 'processing', 'resting_limit') "
        "ORDER BY created_at DESC");
    collect(active);
    SqliteStmt done = db_->prepare(
        "SELECT id, symbol, status, data FROM compensation_queue WHERE status NOT IN ('queued', 'processing', 'resting_limit') "
        "ORDER BY created_at DESC LIMIT ?");
    done.bind(1, std::max<std::int64_t>(limit, 0));
    collect(done);
    return out;
}

std::optional<QueuedCompensationOrder> LedgerDb::get_compensation_order(const std::string& id) {
    auto v = query_models<QueuedCompensationOrder>("SELECT data FROM compensation_queue WHERE id = ?", {id},
                                                   codec::decode_comp);
    return v.empty() ? std::nullopt : std::optional<QueuedCompensationOrder>(std::move(v.front()));
}

bool LedgerDb::claim_compensation_order(const std::string& id, core::CompStatus expected) {
    require_writable("claim_compensation_order");
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SqliteTx tx(db());
    std::string data;
    {
        SqliteStmt st = db_->prepare("SELECT data FROM compensation_queue WHERE id = ? AND status = ?");
        st.bind_text(1, id).bind_text(2, core::to_string(expected));
        if (!st.step()) {
            st.reset();
            tx.commit();  // nothing written; a clean scope exit never poisons an enclosing atomic() (P1-6)
            return false;
        }
        data = st.col_text(0);
    }
    auto item = codec::comp_from_text(data);
    item.status = core::CompStatus::Processing;
    item.cash_deferred = false;  // D01-P2-2: clear deferral flag when claimed into Processing
    item.wait_code.clear();      // V-P1-07: clear stale wait_code ("cash_wait") so non-cash retries honor backoff
    db_->prepare("UPDATE compensation_queue SET status = 'processing', data = ? WHERE id = ? AND status = ?")
        .bind_text(1, codec::comp_to_text(item))
        .bind_text(2, id)
        .bind_text(3, core::to_string(expected))
        .run();
    const bool ok = db_->changes() == 1;
    tx.commit();
    return ok;
}

QueuedCompensationOrder LedgerDb::save_compensation_order(QueuedCompensationOrder c, const std::string& now_iso) {
    require_writable("save_compensation_order");
    if (c.created_at.empty()) c.created_at = now_iso;
    const std::string data = codec::comp_to_text(c);
    (void)codec::comp_from_text(data);
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SqliteTx tx(db());
    db_->prepare("INSERT INTO compensation_queue(id, symbol, status, data, created_at) VALUES (?, ?, ?, ?, ?) "
                 "ON CONFLICT(id) DO UPDATE SET status = excluded.status, data = excluded.data")
        .bind_text(1, c.id)
        .bind_text(2, c.symbol)
        .bind_text(3, core::to_string(c.status))
        .bind_text(4, data)
        .bind_text(5, c.created_at)
        .run();
    tx.commit();
    return c;
}

bool LedgerDb::update_compensation_order_if_status(const QueuedCompensationOrder& c, core::CompStatus expected) {
    require_writable("update_compensation_order_if_status");
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SqliteTx tx(db());
    db_->prepare("UPDATE compensation_queue SET status = ?, data = ? WHERE id = ? AND status = ?")
        .bind_text(1, core::to_string(c.status))
        .bind_text(2, codec::comp_to_text(c))
        .bind_text(3, c.id)
        .bind_text(4, core::to_string(expected))
        .run();
    const bool ok = db_->changes() == 1;
    tx.commit();
    return ok;
}

std::vector<QueuedCompensationOrder> LedgerDb::migrate_legacy_resting_compensations(bool paper_broker,
                                                                                    core::Market market) {
    require_writable("migrate_legacy_resting_compensations");
    std::vector<QueuedCompensationOrder> migrated;
    // P1-3: use _safe so one corrupt resting_limit row never aborts startup migration of healthy rows.
    for (auto item : list_compensation_orders_safe(std::string("resting_limit")).valid) {
        // float(item.resting_limit_price or item.original_trigger_price or 0.0): `or` skips None AND 0.0
        Px locked;
        if (item.resting_limit_price && !item.resting_limit_price->is_zero()) {
            locked = *item.resting_limit_price;
        } else if (!item.original_trigger_price.is_zero()) {
            locked = item.original_trigger_price;
        }
        if (item.action == core::Action::Sell && locked.is_positive()) {
            item.min_sell_floor_price = core::max_of(item.min_sell_floor_price.value_or(Px{}), locked);
            item.original_trigger_price = locked;
        } else if (item.action == core::Action::Buy && locked.is_positive()) {
            const bool has_cap = item.max_buy_limit_price && !item.max_buy_limit_price->is_zero();
            item.max_buy_limit_price = has_cap ? core::min_of(*item.max_buy_limit_price, locked) : locked;
        }
        item.status = core::CompStatus::Queued;
        item.resting_limit_price.reset();
        item.rested_during_real_rth = false;
        item.rested_et_date.reset();
        item.wait_code = "gap_wait";
        item.resolution_note = std::string("舊版軟體鎖價單已轉為") + (paper_broker ? "模擬" : "真實") +
                               "限價單，於每個交易日" + (market == core::Market::TW ? "08:30 起以 ROD" : "開盤後") +
                               "掛在鎖定價位續等成交";
        if (update_compensation_order_if_status(item, core::CompStatus::RestingLimit)) migrated.push_back(item);
    }
    return migrated;
}

// --------------------------------------------------------------------------------------------- custom ETFs
std::vector<CustomEtf> LedgerDb::list_custom_etfs() {
    return query_models<CustomEtf>("SELECT data FROM custom_etfs ORDER BY created_at DESC", {}, codec::decode_custom_etf);
}

SafeList<CustomEtf> LedgerDb::list_custom_etfs_safe() {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SafeList<CustomEtf> out;
    if (!db_) return out;
    SqliteStmt st = db_->prepare("SELECT id, ticker, data FROM custom_etfs ORDER BY created_at DESC");
    while (st.step()) {
        try {
            out.valid.push_back(codec::custom_etf_from_text(st.col_text(2)));
        } catch (const std::exception& e) {
            out.corrupt.push_back({"custom_etfs", st.col_text(0), st.col_text(1), "", e.what()});
        }
    }
    return out;
}

std::optional<CustomEtf> LedgerDb::get_custom_etf(const std::string& id) {
    auto v = query_models<CustomEtf>("SELECT data FROM custom_etfs WHERE id = ?", {id}, codec::decode_custom_etf);
    return v.empty() ? std::nullopt : std::optional<CustomEtf>(std::move(v.front()));
}

CustomEtf LedgerDb::save_custom_etf(CustomEtf e, const std::string& now_iso) {
    require_writable("save_custom_etf");
    if (e.created_at.empty()) e.created_at = now_iso;
    e.updated_at = now_iso;
    const std::string data = codec::custom_etf_to_text(e);
    (void)codec::custom_etf_from_text(data);  // P0-1: round-trip validate BEFORE writing
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SqliteTx tx(db());
    db_->prepare("INSERT INTO custom_etfs(id, ticker, data, created_at, updated_at) VALUES (?, ?, ?, ?, ?) "
                 "ON CONFLICT(id) DO UPDATE SET ticker = excluded.ticker, data = excluded.data, "
                 "updated_at = excluded.updated_at")
        .bind_text(1, e.id)
        .bind_text(2, e.ticker)
        .bind_text(3, data)
        .bind_text(4, e.created_at)
        .bind_text(5, e.updated_at)
        .run();
    tx.commit();
    return e;
}

bool LedgerDb::delete_custom_etf(const std::string& id) {
    require_writable("delete_custom_etf");
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SqliteTx tx(db());
    db_->prepare("DELETE FROM custom_etfs WHERE id = ?").bind_text(1, id).run();
    const bool removed = db_->changes() > 0;
    tx.commit();
    return removed;
}

LedgerStamp LedgerDb::mutation_stamp() {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return LedgerStamp{0, 0, true};
    return db_->mutation_stamp();
}

PortfolioSnapshot LedgerDb::portfolio_snapshot_readonly(const std::string& now_iso) {
    (void)now_iso;
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    PortfolioSnapshot s;
    if (!db_) {
        s.pools = codec::default_pools_for_account(mode_);
        return s;
    }
    SqliteTx tx(*db_, TxMode::Deferred, RetryPolicy{1, {0, 0, 0}, 0});
    if (const auto raw = get_kv("pools")) {
        s.pools = codec::pools_from_text(*raw);
        if (is_unfunded_blank_shioaji_sim(s.pools)) {
            const AccountPools seed = codec::default_pools_for_account(mode_);
            s.pools.version = std::max<std::int64_t>(s.pools.version, 1) + 1;
            s.pools.total_capital_usd = seed.total_capital_usd;
            s.pools.emergency_cash_usd = seed.emergency_cash_usd;
            s.pools.broker_cash_usd = seed.broker_cash_usd;
            s.pools.balance_confirmed = true;
        }
    } else {
        s.pools = codec::default_pools_for_account(mode_);
    }
    s.bots = list_bots_safe();
    s.manual_positions = list_manual_positions_safe();
    s.custom_etfs = list_custom_etfs_safe();
    tx.commit();
    return s;
}

PortfolioSnapshot LedgerDb::portfolio_snapshot(const std::string& now_iso) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    PortfolioSnapshot s;
    if (!db_) {
        s.pools = codec::default_pools_for_account(mode_);
        return s;
    }
    SqliteTx tx(*db_, read_only() ? TxMode::Deferred : TxMode::Immediate);  // one MVCC snapshot
    s.pools = load_or_init_pools(now_iso);
    s.bots = list_bots_safe();
    s.manual_positions = list_manual_positions_safe();
    s.custom_etfs = list_custom_etfs_safe();
    tx.commit();
    return s;
}

}  // namespace gt::storage
