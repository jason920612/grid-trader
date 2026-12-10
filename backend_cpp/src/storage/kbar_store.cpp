// GridTrader route C - K-bar cache (see kbar_store.hpp).
#include "storage/kbar_store.hpp"

#include "storage/codec_common.hpp"
#include "storage/schema.hpp"

#include <map>

namespace gt::storage {
namespace {

void insert_bar(SqliteDb& db, const std::string& market, const std::string& symbol, const KBar& b) {
    SqliteStmt st = db.prepare(
        "INSERT INTO kbar_history (market, symbol, time, open, high, low, close, volume) VALUES (?, ?, ?, ?, ?, ?, ?, ?)");
    st.bind_text(1, market).bind_text(2, symbol).bind_text(3, b.time);
    codec::bind_real(st, 4, b.open.raw(), Px::kDecimals);
    codec::bind_real(st, 5, b.high.raw(), Px::kDecimals);
    codec::bind_real(st, 6, b.low.raw(), Px::kDecimals);
    codec::bind_real(st, 7, b.close.raw(), Px::kDecimals);
    st.bind(8, b.volume).run();
}

void insert_meta(SqliteDb& db, const KbarMeta& m) {
    db.prepare("INSERT OR REPLACE INTO kbar_history_meta (market, symbol, source, fetched_market_date, fetched_at_utc, "
               "latest_split_date, bar_count) VALUES (?, ?, ?, ?, ?, ?, ?)")
        .bind_text(1, m.market)
        .bind_text(2, m.symbol)
        .bind_text(3, m.source)
        .bind_text(4, m.fetched_market_date)
        .bind_text(5, m.fetched_at_utc)
        .bind_text(6, m.latest_split_date)
        .bind(7, m.bar_count)
        .run();
}

}  // namespace

std::vector<KBar> sanitize_kbars(const std::vector<KBar>& bars) {
    std::map<std::string, KBar> dedup;
    for (const auto& b : bars) {
        if (b.time.size() != 10) continue;
        if (!(b.open.is_positive() && b.high.is_positive() && b.low.is_positive() && b.close.is_positive())) continue;
        KBar c = b;
        c.volume = b.volume < 0 ? 0 : b.volume;
        c.high = core::max_of(core::max_of(b.high, b.open), b.close);
        c.low = core::min_of(core::min_of(b.low, b.open), b.close);
        dedup[c.time] = c;
    }
    std::vector<KBar> out;
    for (auto& [t, b] : dedup) out.push_back(b);
    return out;
}

KbarStore::KbarStore(std::filesystem::path path, OpenMode mode) : path_(std::move(path)), mode_(mode) {
    OpenOptions o;
    o.busy_timeout_ms = 5000;  // sqlite3.connect(timeout=5.0)
    if (mode_ == OpenMode::ReadOnly) {
        if (!std::filesystem::exists(path_)) return;
        o.create = false;
        o.wal = false;
        db_.emplace(SqliteDb::open(path_, o));
        return;
    }
    db_.emplace(SqliteDb::open(path_, o));
    apply_kbar_schema(*db_);
}

SqliteDb& KbarStore::db() {
    if (!db_) throw std::runtime_error("K-bar cache " + utf8_path(path_) + " is not available");
    return *db_;
}

std::optional<KbarSeries> KbarStore::load(const std::string& market, const std::string& symbol) {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (!db_) return std::nullopt;
    SqliteTx tx(*db_, TxMode::Deferred);
    SqliteStmt m = db_->prepare(
        "SELECT source, fetched_market_date, fetched_at_utc, latest_split_date, bar_count FROM kbar_history_meta "
        "WHERE market=? AND symbol=?");
    m.bind_text(1, market).bind_text(2, symbol);
    if (!m.step()) return std::nullopt;
    KbarSeries s;
    s.meta = {market, symbol, m.col_text(0), m.col_text(1), m.col_text(2), m.col_text(3),
              m.is_null(4) ? 0 : m.col_int(4)};
    SqliteStmt st = db_->prepare(
        "SELECT time, open, high, low, close, volume FROM kbar_history WHERE market=? AND symbol=? ORDER BY time ASC");
    st.bind_text(1, market).bind_text(2, symbol);
    while (st.step()) {
        s.bars.push_back({st.col_text(0), Px::from_raw(codec::column_real(st, 1, Px::kDecimals, "open")),
                          Px::from_raw(codec::column_real(st, 2, Px::kDecimals, "high")),
                          Px::from_raw(codec::column_real(st, 3, Px::kDecimals, "low")),
                          Px::from_raw(codec::column_real(st, 4, Px::kDecimals, "close")),
                          st.is_null(5) ? 0 : st.col_int(5)});
    }
    tx.commit();
    return s;
}

void KbarStore::save(const std::string& market, const std::string& symbol, const std::vector<KBar>& bars,
                     const std::string& source, const std::string& fetched_market_date,
                     const std::string& latest_split_date, const std::string& fetched_at_utc) {
    if (mode_ == OpenMode::ReadOnly) throw ReadOnlyViolation("read-only K-bar cache: save");
    const auto clean = sanitize_kbars(bars);
    const std::lock_guard<std::mutex> lock(mutex_);
    SqliteTx tx(db());
    db_->prepare("DELETE FROM kbar_history WHERE market=? AND symbol=?").bind_text(1, market).bind_text(2, symbol).run();
    for (const auto& b : clean) insert_bar(*db_, market, symbol, b);
    insert_meta(*db_, {market, symbol, source, fetched_market_date, fetched_at_utc, latest_split_date,
                       static_cast<std::int64_t>(clean.size())});
    tx.commit();
}

void KbarStore::restore(const KbarSeries& s) {
    if (mode_ == OpenMode::ReadOnly) throw ReadOnlyViolation("read-only K-bar cache: restore");
    const std::lock_guard<std::mutex> lock(mutex_);
    SqliteTx tx(db());
    db_->prepare("DELETE FROM kbar_history WHERE market=? AND symbol=?")
        .bind_text(1, s.meta.market)
        .bind_text(2, s.meta.symbol)
        .run();
    for (const auto& b : s.bars) insert_bar(*db_, s.meta.market, s.meta.symbol, b);
    insert_meta(*db_, s.meta);
    tx.commit();
}

void KbarStore::remove(const std::string& market, const std::string& symbol) {
    if (mode_ == OpenMode::ReadOnly) throw ReadOnlyViolation("read-only K-bar cache: remove");
    const std::lock_guard<std::mutex> lock(mutex_);
    SqliteTx tx(db());
    db_->prepare("DELETE FROM kbar_history WHERE market=? AND symbol=?").bind_text(1, market).bind_text(2, symbol).run();
    db_->prepare("DELETE FROM kbar_history_meta WHERE market=? AND symbol=?").bind_text(1, market).bind_text(2, symbol).run();
    tx.commit();
}

std::vector<KbarMeta> KbarStore::list_meta() {
    const std::lock_guard<std::mutex> lock(mutex_);
    std::vector<KbarMeta> out;
    if (!db_) return out;
    SqliteStmt st = db_->prepare(
        "SELECT market, symbol, source, fetched_market_date, fetched_at_utc, latest_split_date, bar_count "
        "FROM kbar_history_meta ORDER BY market, symbol");
    while (st.step()) {
        out.push_back({st.col_text(0), st.col_text(1), st.col_text(2), st.col_text(3), st.col_text(4), st.col_text(5),
                       st.is_null(6) ? 0 : st.col_int(6)});
    }
    return out;
}

}  // namespace gt::storage
