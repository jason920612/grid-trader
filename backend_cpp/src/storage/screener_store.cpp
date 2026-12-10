// GridTrader route C - Phase 2 stock universe & financial screener cache (see screener_store.hpp).
#include "storage/screener_store.hpp"

#include "core/text.hpp"

#include <algorithm>
#include <utility>

namespace gt::storage {
namespace {

const char* market_str(core::Market m) noexcept { return m == core::Market::TW ? "TW" : "US"; }

void bind_opt_i64(SqliteStmt& st, int idx, const std::optional<std::int64_t>& v) {
    if (v) st.bind(idx, *v);
    else st.bind_null(idx);
}

std::optional<std::int64_t> col_opt_i64(SqliteStmt& st, int col) {
    return st.is_null(col) ? std::nullopt : std::optional<std::int64_t>(st.col_int(col));
}

ScreenerStock read_row(SqliteStmt& st) {
    ScreenerStock r;
    r.market = st.col_text(0) == "TW" ? core::Market::TW : core::Market::US;
    r.symbol = st.col_text(1);
    r.name = st.col_text(2);
    r.name_en = st.col_text(3);
    r.sector = st.col_text(4);
    r.asset_type = st.col_text(5);
    r.exchange = st.col_text(6);
    r.price_raw = col_opt_i64(st, 7);
    r.change_pct_bp = col_opt_i64(st, 8);
    r.high_52w_raw = col_opt_i64(st, 9);
    r.drawdown_52w_bp = col_opt_i64(st, 10);
    r.pe_bp = col_opt_i64(st, 11);
    r.pb_bp = col_opt_i64(st, 12);
    r.dividend_yield_bp = col_opt_i64(st, 13);
    r.revenue_yoy_bp = col_opt_i64(st, 14);
    r.gross_margin_bp = col_opt_i64(st, 15);
    r.roe_bp = col_opt_i64(st, 16);
    r.market_cap_m = col_opt_i64(st, 17);
    r.volume = col_opt_i64(st, 18);
    r.updated_at = st.col_text(19);
    return r;
}

void apply_schema(SqliteDb& db) {
    db.exec(R"SQL(
        CREATE TABLE IF NOT EXISTS screener_stocks (
            market TEXT NOT NULL,
            symbol TEXT NOT NULL,
            name TEXT NOT NULL DEFAULT '',
            name_en TEXT NOT NULL DEFAULT '',
            sector TEXT NOT NULL DEFAULT '',
            asset_type TEXT NOT NULL DEFAULT 'stock',
            exchange TEXT NOT NULL DEFAULT '',
            price_raw INTEGER,
            change_pct_bp INTEGER,
            high_52w_raw INTEGER,
            drawdown_52w_bp INTEGER,
            pe_bp INTEGER,
            pb_bp INTEGER,
            dividend_yield_bp INTEGER,
            revenue_yoy_bp INTEGER,
            gross_margin_bp INTEGER,
            roe_bp INTEGER,
            market_cap_m INTEGER,
            volume INTEGER,
            updated_at TEXT NOT NULL DEFAULT '',
            PRIMARY KEY (market, symbol)
        );
        CREATE INDEX IF NOT EXISTS idx_screener_market_sector ON screener_stocks (market, sector);
        CREATE INDEX IF NOT EXISTS idx_screener_market_mcap ON screener_stocks (market, market_cap_m DESC);
        CREATE INDEX IF NOT EXISTS idx_screener_market_type ON screener_stocks (market, asset_type);
        CREATE TABLE IF NOT EXISTS screener_meta (
            key TEXT PRIMARY KEY,
            value TEXT NOT NULL DEFAULT '',
            updated_at TEXT NOT NULL DEFAULT ''
        );
    )SQL");
}

struct BindVal {
    bool is_text{false};
    std::string text;
    std::int64_t num{0};
};

std::string escape_like(std::string_view raw) {
    std::string out;
    out.reserve(raw.size() + 4);
    for (const char c : raw) {
        if (c == '\\' || c == '%' || c == '_') out.push_back('\\');
        out.push_back(c);
    }
    return out;
}

std::string order_clause(const std::string& sort_by, const std::string& sort_dir) {
    const bool asc = core::text::ascii_lower(sort_dir) == "asc";
    const char* dir = asc ? "ASC" : "DESC";
    if (sort_by == "symbol") return std::string("symbol ") + dir;
    const char* col = "market_cap_m";
    if (sort_by == "market_cap" || sort_by == "market_cap_m") col = "market_cap_m";
    else if (sort_by == "change_pct") col = "change_pct_bp";
    else if (sort_by == "drawdown_52w") col = "drawdown_52w_bp";
    else if (sort_by == "pe") col = "pe_bp";
    else if (sort_by == "pb") col = "pb_bp";
    else if (sort_by == "dividend_yield") col = "dividend_yield_bp";
    else if (sort_by == "revenue_yoy") col = "revenue_yoy_bp";
    else if (sort_by == "gross_margin") col = "gross_margin_bp";
    else if (sort_by == "roe") col = "roe_bp";
    else if (sort_by == "volume") col = "volume";
    else if (sort_by == "price") col = "price_raw";
    return std::string("CASE WHEN ") + col + " IS NULL THEN 1 ELSE 0 END ASC, " + col + " " + dir + ", symbol ASC";
}

// Apply built-in preset thresholds without overriding explicit user-supplied bounds.
ScreenerQuery resolve_preset(ScreenerQuery q) {
    const std::string p = core::text::ascii_lower(core::text::py_strip(q.preset));
    if (p.empty() || p == "all") return q;
    const bool tw = q.market == core::Market::TW;
    if (p == "high_yield") {
        if (!q.yield_min_bp) q.yield_min_bp = tw ? 450 : 280;  // TW >= 4.5%, US >= 2.8%
        if (!q.pe_max_bp) q.pe_max_bp = tw ? 2000 : 2400;
        if (!q.pe_min_bp) q.pe_min_bp = 1;
        if (q.sort_by == "market_cap") q.sort_by = "dividend_yield";
    } else if (p == "high_growth_tech") {
        if (!q.rev_yoy_min_bp) q.rev_yoy_min_bp = 1500;       // >= 15%
        if (!q.gross_margin_min_bp) q.gross_margin_min_bp = tw ? 2500 : 4000;
        if (q.asset_type.empty() || q.asset_type == "all") q.asset_type = "stock";
        if (q.sort_by == "market_cap") q.sort_by = "revenue_yoy";
    } else if (p == "deep_dip_quality") {
        if (!q.roe_min_bp) q.roe_min_bp = 1200;               // ROE >= 12%
        if (!q.drawdown_max_bp) q.drawdown_max_bp = -1200;    // >= 12% off 52W high
        if (q.sort_by == "market_cap") {
            q.sort_by = "drawdown_52w";
            q.sort_dir = "asc";
        }
    } else if (p == "quality_moat") {
        if (!q.roe_min_bp) q.roe_min_bp = 1800;               // ROE >= 18%
        if (!q.gross_margin_min_bp) q.gross_margin_min_bp = tw ? 3000 : 4000;
        if (q.asset_type.empty() || q.asset_type == "all") q.asset_type = "stock";
        if (q.sort_by == "market_cap") q.sort_by = "roe";
    } else if (p == "popular_core") {
        if (!q.market_cap_min_m) q.market_cap_min_m = tw ? 50'000 : 50'000;  // TW >= 500億 TWD, US >= $50B
    }
    return q;
}

}  // namespace

ScreenerStore::ScreenerStore(std::filesystem::path path)
    : path_(std::move(path)), db_(SqliteDb::open(path_, OpenOptions{true, 5000, true})) {
    apply_schema(db_);
}

void ScreenerStore::seed_if_missing(core::Market market, const std::vector<ScreenerStock>& rows, const std::string& now_iso) {
    if (rows.empty()) return;
    const std::lock_guard<std::mutex> lock(mutex_);
    const char* m = market_str(market);
    db_.atomic([&] {
        SqliteStmt st = db_.prepare(
            "INSERT OR IGNORE INTO screener_stocks "
            "(market, symbol, name, name_en, sector, asset_type, exchange, price_raw, change_pct_bp, high_52w_raw, "
            " drawdown_52w_bp, pe_bp, pb_bp, dividend_yield_bp, revenue_yoy_bp, gross_margin_bp, roe_bp, market_cap_m, "
            " volume, updated_at) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
        for (const auto& r : rows) {
            if (r.symbol.empty()) continue;
            st.reset();
            st.bind_text(1, m)
                .bind_text(2, r.symbol)
                .bind_text(3, r.name)
                .bind_text(4, r.name_en)
                .bind_text(5, r.sector)
                .bind_text(6, r.asset_type.empty() ? "stock" : r.asset_type)
                .bind_text(7, r.exchange);
            bind_opt_i64(st, 8, r.price_raw);
            bind_opt_i64(st, 9, r.change_pct_bp);
            bind_opt_i64(st, 10, r.high_52w_raw);
            bind_opt_i64(st, 11, r.drawdown_52w_bp);
            bind_opt_i64(st, 12, r.pe_bp);
            bind_opt_i64(st, 13, r.pb_bp);
            bind_opt_i64(st, 14, r.dividend_yield_bp);
            bind_opt_i64(st, 15, r.revenue_yoy_bp);
            bind_opt_i64(st, 16, r.gross_margin_bp);
            bind_opt_i64(st, 17, r.roe_bp);
            bind_opt_i64(st, 18, r.market_cap_m);
            bind_opt_i64(st, 19, r.volume);
            st.bind_text(20, r.updated_at.empty() ? now_iso : r.updated_at).run();
        }
    });
}

void ScreenerStore::upsert_batch(core::Market market, const std::vector<ScreenerStock>& rows, const std::string& now_iso,
                                 ScreenerRefreshMask mask) {
    if (rows.empty()) return;
    const std::lock_guard<std::mutex> lock(mutex_);
    const char* m = market_str(market);
    const auto col_expr = [](const char* col, bool overwrite) {
        return overwrite ? (std::string(" ") + col + " = excluded." + col + ", ")
                         : (std::string(" ") + col + " = COALESCE(excluded." + col + ", screener_stocks." + col + "), ");
    };
    const std::string sql =
        "INSERT INTO screener_stocks "
        "(market, symbol, name, name_en, sector, asset_type, exchange, price_raw, change_pct_bp, high_52w_raw, "
        " drawdown_52w_bp, pe_bp, pb_bp, dividend_yield_bp, revenue_yoy_bp, gross_margin_bp, roe_bp, market_cap_m, "
        " volume, updated_at) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?) "
        "ON CONFLICT(market, symbol) DO UPDATE SET "
        " name = CASE WHEN excluded.name != '' THEN excluded.name ELSE screener_stocks.name END, "
        " name_en = CASE WHEN excluded.name_en != '' THEN excluded.name_en ELSE screener_stocks.name_en END, "
        " sector = CASE WHEN excluded.sector != '' AND excluded.sector != '其他' THEN excluded.sector ELSE screener_stocks.sector END, "
        " asset_type = CASE WHEN excluded.asset_type != '' THEN excluded.asset_type ELSE screener_stocks.asset_type END, "
        " exchange = CASE WHEN excluded.exchange != '' THEN excluded.exchange ELSE screener_stocks.exchange END, " +
        col_expr("price_raw", mask.price_vol) + col_expr("change_pct_bp", mask.price_vol) +
        col_expr("high_52w_raw", mask.drawdown_52w) + col_expr("drawdown_52w_bp", mask.drawdown_52w) +
        col_expr("pe_bp", mask.valuation) + col_expr("pb_bp", mask.valuation) +
        col_expr("dividend_yield_bp", mask.valuation) + col_expr("revenue_yoy_bp", mask.growth_margin) +
        col_expr("gross_margin_bp", mask.growth_margin) + col_expr("roe_bp", mask.valuation) +
        col_expr("market_cap_m", mask.price_vol) + col_expr("volume", mask.price_vol) +
        " updated_at = excluded.updated_at";
    db_.atomic([&] {
        SqliteStmt st = db_.prepare(sql);
        for (const auto& r : rows) {
            if (r.symbol.empty()) continue;
            st.reset();
            st.bind_text(1, m)
                .bind_text(2, r.symbol)
                .bind_text(3, r.name)
                .bind_text(4, r.name_en)
                .bind_text(5, r.sector)
                .bind_text(6, r.asset_type.empty() ? "stock" : r.asset_type)
                .bind_text(7, r.exchange);
            bind_opt_i64(st, 8, r.price_raw);
            bind_opt_i64(st, 9, r.change_pct_bp);
            bind_opt_i64(st, 10, r.high_52w_raw);
            bind_opt_i64(st, 11, r.drawdown_52w_bp);
            bind_opt_i64(st, 12, r.pe_bp);
            bind_opt_i64(st, 13, r.pb_bp);
            bind_opt_i64(st, 14, r.dividend_yield_bp);
            bind_opt_i64(st, 15, r.revenue_yoy_bp);
            bind_opt_i64(st, 16, r.gross_margin_bp);
            bind_opt_i64(st, 17, r.roe_bp);
            bind_opt_i64(st, 18, r.market_cap_m);
            bind_opt_i64(st, 19, r.volume);
            st.bind_text(20, r.updated_at.empty() ? now_iso : r.updated_at).run();
        }
    });
}

void ScreenerStore::patch_financials(core::Market market, const std::vector<ScreenerStock>& rows, const std::string& now_iso) {
    if (rows.empty()) return;
    const std::lock_guard<std::mutex> lock(mutex_);
    const char* m = market_str(market);
    db_.atomic([&] {
        SqliteStmt st = db_.prepare(
            "UPDATE screener_stocks SET "
            " revenue_yoy_bp = COALESCE(?, revenue_yoy_bp), "
            " gross_margin_bp = COALESCE(?, gross_margin_bp), "
            " roe_bp = COALESCE(?, roe_bp), "
            " high_52w_raw = COALESCE(?, high_52w_raw), "
            " drawdown_52w_bp = COALESCE(?, drawdown_52w_bp), "
            " updated_at = ? "
            "WHERE market = ? AND symbol = ?");
        for (const auto& r : rows) {
            st.reset();
            bind_opt_i64(st, 1, r.revenue_yoy_bp);
            bind_opt_i64(st, 2, r.gross_margin_bp);
            bind_opt_i64(st, 3, r.roe_bp);
            bind_opt_i64(st, 4, r.high_52w_raw);
            bind_opt_i64(st, 5, r.drawdown_52w_bp);
            st.bind_text(6, now_iso).bind_text(7, m).bind_text(8, r.symbol).run();
        }
    });
}

ScreenerPage ScreenerStore::query(const ScreenerQuery& raw_q) {
    const ScreenerQuery q = resolve_preset(raw_q);
    const std::lock_guard<std::mutex> lock(mutex_);
    std::string where = "WHERE market = ?";
    std::vector<BindVal> binds;
    binds.push_back({true, market_str(q.market), 0});

    const std::string text_q = std::string(core::text::py_strip(q.q));
    if (!text_q.empty()) {
        where += " AND (UPPER(symbol) LIKE ? ESCAPE '\\' OR UPPER(name) LIKE ? ESCAPE '\\' "
                 "OR UPPER(name_en) LIKE ? ESCAPE '\\' OR UPPER(sector) LIKE ? ESCAPE '\\')";
        const std::string pat = "%" + escape_like(core::text::ascii_upper(text_q)) + "%";
        for (int i = 0; i < 4; ++i) binds.push_back({true, pat, 0});
    }
    const std::string sec = std::string(core::text::py_strip(q.sector));
    if (!sec.empty() && core::text::ascii_lower(sec) != "all") {
        if (sec == "其他") {
            where += " AND (sector = '其他' OR (sector = '' AND asset_type != 'etf'))";
        } else {
            where += " AND sector = ?";
            binds.push_back({true, sec, 0});
        }
    }
    const std::string atype = core::text::ascii_lower(core::text::py_strip(q.asset_type));
    if (atype == "stock" || atype == "etf") {
        where += " AND asset_type = ?";
        binds.push_back({true, atype, 0});
    }
    if (q.only_watchlist) {
        if (q.watchlist_symbols.empty()) return ScreenerPage{0, {}};
        where += " AND symbol IN (";
        for (std::size_t i = 0; i < q.watchlist_symbols.size(); ++i) {
            if (i > 0) where += ",";
            where += "?";
            binds.push_back({true, q.watchlist_symbols[i], 0});
        }
        where += ")";
    }
    const auto add_ge = [&](const char* col, const std::optional<std::int64_t>& v) {
        if (!v) return;
        where += std::string(" AND ") + col + " IS NOT NULL AND " + col + " >= ?";
        binds.push_back({false, {}, *v});
    };
    const auto add_le = [&](const char* col, const std::optional<std::int64_t>& v) {
        if (!v) return;
        where += std::string(" AND ") + col + " IS NOT NULL AND " + col + " <= ?";
        binds.push_back({false, {}, *v});
    };
    add_ge("pe_bp", q.pe_min_bp);
    add_le("pe_bp", q.pe_max_bp);
    add_ge("pb_bp", q.pb_min_bp);
    add_le("pb_bp", q.pb_max_bp);
    add_ge("dividend_yield_bp", q.yield_min_bp);
    add_le("dividend_yield_bp", q.yield_max_bp);
    add_ge("revenue_yoy_bp", q.rev_yoy_min_bp);
    add_ge("gross_margin_bp", q.gross_margin_min_bp);
    add_ge("roe_bp", q.roe_min_bp);
    add_ge("market_cap_m", q.market_cap_min_m);
    add_le("drawdown_52w_bp", q.drawdown_max_bp);
    add_ge("change_pct_bp", q.change_min_bp);
    add_le("change_pct_bp", q.change_max_bp);

    const auto bind_all = [&](SqliteStmt& st) {
        for (std::size_t i = 0; i < binds.size(); ++i) {
            const int idx = static_cast<int>(i + 1);
            if (binds[i].is_text) st.bind_text(idx, binds[i].text);
            else st.bind(idx, binds[i].num);
        }
    };

    ScreenerPage page;
    {
        SqliteStmt cst = db_.prepare("SELECT COUNT(*) FROM screener_stocks " + where);
        bind_all(cst);
        if (cst.step()) page.total = cst.col_int(0);
    }

    const int lim = std::clamp(q.limit, 1, 200);
    const int off = std::max(q.offset, 0);
    const std::string sql =
        "SELECT market, symbol, name, name_en, sector, asset_type, exchange, price_raw, change_pct_bp, high_52w_raw, "
        " drawdown_52w_bp, pe_bp, pb_bp, dividend_yield_bp, revenue_yoy_bp, gross_margin_bp, roe_bp, market_cap_m, "
        " volume, updated_at FROM screener_stocks " +
        where + " ORDER BY " + order_clause(q.sort_by, q.sort_dir) + " LIMIT ? OFFSET ?";
    SqliteStmt st = db_.prepare(sql);
    bind_all(st);
    const int base = static_cast<int>(binds.size());
    st.bind(base + 1, lim).bind(base + 2, off);
    while (st.step()) page.items.push_back(read_row(st));
    return page;
}

std::vector<ScreenerSectorCount> ScreenerStore::list_sectors(core::Market market) {
    const std::lock_guard<std::mutex> lock(mutex_);
    std::vector<ScreenerSectorCount> out;
    SqliteStmt st = db_.prepare(
        "SELECT CASE WHEN sector != '' THEN sector WHEN asset_type = 'etf' THEN 'ETF' ELSE '其他' END AS sec, "
        "COUNT(*) AS cnt FROM screener_stocks WHERE market = ? "
        "GROUP BY sec ORDER BY cnt DESC, sec ASC");
    st.bind_text(1, market_str(market));
    while (st.step()) out.push_back({st.col_text(0), st.col_int(1)});
    return out;
}

std::optional<ScreenerStock> ScreenerStore::find_one(core::Market market, const std::string& symbol) {
    const std::string sym = core::text::ascii_upper(core::text::py_strip(symbol));
    if (sym.empty()) return std::nullopt;
    const std::lock_guard<std::mutex> lock(mutex_);
    SqliteStmt st = db_.prepare(
        "SELECT market, symbol, name, name_en, sector, asset_type, exchange, price_raw, change_pct_bp, high_52w_raw, "
        " drawdown_52w_bp, pe_bp, pb_bp, dividend_yield_bp, revenue_yoy_bp, gross_margin_bp, roe_bp, market_cap_m, "
        " volume, updated_at FROM screener_stocks WHERE market = ? AND symbol = ?");
    st.bind_text(1, market_str(market)).bind_text(2, sym);
    if (st.step()) return read_row(st);
    return std::nullopt;
}

std::vector<std::string> ScreenerStore::list_symbols(core::Market market, int limit, bool stocks_only) {
    const std::lock_guard<std::mutex> lock(mutex_);
    std::string sql =
        "SELECT symbol FROM screener_stocks WHERE market = ?" +
        std::string(stocks_only ? " AND asset_type = 'stock'" : "") +
        " ORDER BY CASE WHEN market_cap_m IS NULL THEN 1 ELSE 0 END ASC, market_cap_m DESC, symbol ASC";
    if (limit > 0) sql += " LIMIT ?";
    SqliteStmt st = db_.prepare(sql);
    st.bind_text(1, market_str(market));
    if (limit > 0) st.bind(2, limit);
    std::vector<std::string> out;
    while (st.step()) out.push_back(st.col_text(0));
    return out;
}

ScreenerMeta ScreenerStore::get_meta(core::Market market) {
    const std::lock_guard<std::mutex> lock(mutex_);
    const std::string m(market_str(market));
    ScreenerMeta meta;
    {
        SqliteStmt st = db_.prepare("SELECT COUNT(*) FROM screener_stocks WHERE market = ?");
        st.bind_text(1, m);
        if (st.step()) meta.count = st.col_int(0);
    }
    const auto read_kv = [&](const std::string& k) -> std::string {
        SqliteStmt st = db_.prepare("SELECT value FROM screener_meta WHERE key = ?");
        st.bind_text(1, k);
        return st.step() ? st.col_text(0) : std::string();
    };
    meta.last_refresh = read_kv("last_refresh_" + m);
    meta.last_error = read_kv("last_error_" + m);
    return meta;
}

void ScreenerStore::set_meta(core::Market market, const std::string& last_refresh, const std::string& last_error,
                             const std::string& now_iso) {
    const std::lock_guard<std::mutex> lock(mutex_);
    const std::string m(market_str(market));
    db_.atomic([&] {
        SqliteStmt st = db_.prepare("INSERT OR REPLACE INTO screener_meta (key, value, updated_at) VALUES (?, ?, ?)");
        if (!last_refresh.empty()) {
            st.reset();
            st.bind_text(1, "last_refresh_" + m).bind_text(2, last_refresh).bind_text(3, now_iso).run();
        }
        st.reset();
        st.bind_text(1, "last_error_" + m).bind_text(2, last_error).bind_text(3, now_iso).run();
    });
}

void ScreenerStore::checkpoint() {
    const std::lock_guard<std::mutex> lock(mutex_);
    (void)db_.checkpoint_passive();
}

}  // namespace gt::storage
