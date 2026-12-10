// GridTrader route C - account ledger, part 3: the order / fill queries the M4-A trading spine needs
// (backend/database.py list_orders_needing_sync, list_recent_order_fills, list_fills_since,
// adjust_order_fills_for_price_correction, delete_order_fills_above, cancel_compensation_orders_for_bot).
// SQL text mirrors database.py; REAL columns travel as fixed point through codec::bind_real / column_real.
#include "storage/ledger_db.hpp"

#include "core/text.hpp"
#include "storage/codec_order.hpp"

namespace gt::storage {
namespace {

constexpr const char* kReservedStatusList =
    "'pending_submit','submitted','partially_filled','cancel_pending','unknown','needs_review'";

// round(total * part / whole, 2) with ONE half-even rounding of the exact quotient (raw in 1e-4 units).
Money share_2dp(Money total, std::int64_t part, std::int64_t whole) {
    const std::int64_t cents = core::mul_div_or_throw(total.raw(), part, core::checked_mul(whole, 100), core::Round::HalfEven);
    return Money::from_raw(core::checked_mul(cents, 100));
}

std::optional<std::string> opt_col(const SqliteStmt& st, int col) { return st.col_opt_text(col); }

}  // namespace

std::vector<OrderRecord> LedgerDb::list_orders_needing_sync(const std::string& cutoff_iso) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<OrderRecord> out;
    if (!db_) return out;
    // V-P1-11: strict CASE WHEN json_valid(data) guarantees sqlite3 never parses malformed JSON in WHERE!
    SqliteStmt st = db_->prepare(
        std::string("SELECT data FROM orders WHERE status IN (") + kReservedStatusList +
        ") OR (CASE WHEN json_valid(data) THEN json_extract(data, '$.tentative_fill_price') END) IN (1, 'true') OR "
        "(status IN ('cancelled', 'rejected', 'expired') AND broker_order_id != '' AND "
        "COALESCE(CASE WHEN json_valid(data) THEN json_extract(data, '$.updated_at') END, created_at) >= ?) "
        "ORDER BY created_at ASC");
    st.bind_text(1, cutoff_iso);
    while (st.step()) out.push_back(codec::decode_order(codec::parse_json(st.col_text(0))));
    return out;
}

SafeList<OrderRecord> LedgerDb::list_orders_needing_sync_safe(const std::string& cutoff_iso) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SafeList<OrderRecord> out;
    if (!db_) return out;
    // V-P1-11: include NOT json_valid(data) so malformed rows reach C++ try/catch and surface in out.corrupt!
    SqliteStmt st = db_->prepare(
        std::string("SELECT id, symbol, status, data FROM orders WHERE status IN (") + kReservedStatusList +
        ") OR NOT json_valid(data) OR (CASE WHEN json_valid(data) THEN json_extract(data, '$.tentative_fill_price') END) IN (1, 'true') OR "
        "(status IN ('cancelled', 'rejected', 'expired') AND broker_order_id != '' AND "
        "COALESCE(CASE WHEN json_valid(data) THEN json_extract(data, '$.updated_at') END, created_at) >= ?) "
        "ORDER BY created_at ASC");
    st.bind_text(1, cutoff_iso);
    while (st.step()) {
        try {
            out.valid.push_back(codec::decode_order(codec::parse_json(st.col_text(3))));
        } catch (const std::exception& e) {
            out.corrupt.push_back({"orders", st.col_text(0), st.col_text(1), st.col_text(2), e.what()});
        }
    }
    return out;
}

std::vector<LedgerDb::RecentFillRow> LedgerDb::list_recent_order_fills(const std::string& since_iso) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<RecentFillRow> out;
    if (!db_) return out;
    SqliteStmt st = db_->prepare(
        "SELECT f.order_id, f.action, f.notional_usd, f.fee_usd, f.created_at, f.delta_qty, "
        "CASE WHEN json_valid(o.data) THEN json_extract(o.data, '$.effective_et_date') END, "
        "CASE WHEN json_valid(o.data) THEN json_extract(o.data, '$.submitted_et_date') END "
        "FROM order_fills f LEFT JOIN orders o ON o.id = f.order_id "
        "WHERE f.created_at >= ? ORDER BY f.created_at DESC");
    st.bind_text(1, since_iso);
    while (st.step()) {
        RecentFillRow r;
        r.order_id = st.col_text(0);
        r.action = core::text::ascii_upper(st.col_text(1));
        r.notional_usd = st.is_null(2) ? Money{} : Money::from_raw(codec::column_real(st, 2, Money::kDecimals, "order_fills.notional_usd"));
        r.fee_usd = st.is_null(3) ? Money{} : Money::from_raw(codec::column_real(st, 3, Money::kDecimals, "order_fills.fee_usd"));
        r.created_at = st.col_text(4);
        r.delta_qty = st.is_null(5) ? Shares{} : Shares::of(st.col_int(5));
        std::string sess = st.col_text(6);
        if (sess.empty()) sess = st.col_text(7);
        r.session_date = sess.substr(0, 10);
        out.push_back(std::move(r));
    }
    return out;
}

std::vector<LedgerDb::FillOwnerRow> LedgerDb::list_fills_since(const std::string& since_iso,
                                                               const std::optional<std::string>& action) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<FillOwnerRow> out;
    if (!db_) return out;
    std::string sql =
        "SELECT f.order_id, f.symbol, f.action, f.delta_qty, f.created_at, o.bot_id, "
        "CASE WHEN json_valid(o.data) THEN json_extract(o.data, '$.leg_type') END, "
        "CASE WHEN json_valid(o.data) THEN json_extract(o.data, '$.custom_etf_id') END, "
        "CASE WHEN json_valid(o.data) THEN json_extract(o.data, '$.effective_et_date') END, "
        "CASE WHEN json_valid(o.data) THEN json_extract(o.data, '$.submitted_et_date') END "
        "FROM order_fills f JOIN orders o ON o.id = f.order_id WHERE f.created_at >= ?";
    const bool by_action = action.has_value() && !action->empty();
    if (by_action) sql += " AND f.action = ?";
    SqliteStmt st = db_->prepare(sql);
    st.bind_text(1, since_iso);
    if (by_action) st.bind_text(2, *action);
    while (st.step()) {
        FillOwnerRow r;
        r.order_id = st.col_text(0);
        r.symbol = core::text::ascii_upper(st.col_text(1));
        r.action = st.col_text(2);
        r.qty = Shares::of(st.is_null(3) ? 0 : st.col_int(3));
        r.created_at = st.col_text(4);
        r.bot_id = opt_col(st, 5);
        r.leg_type = opt_col(st, 6);
        r.custom_etf_id = opt_col(st, 7);
        std::string sess = st.col_text(8);
        if (sess.empty()) sess = st.col_text(9);
        r.session_date = sess.substr(0, 10);
        out.push_back(std::move(r));
    }
    return out;
}

void LedgerDb::adjust_order_fills_for_price_correction(const std::string& order_id, Px new_avg_price,
                                                       Money new_total_notional, Money new_total_fee) {
    require_writable("adjust_order_fills_for_price_correction");
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SqliteTx tx(db());
    std::vector<std::pair<std::string, std::int64_t>> rows;
    {
        SqliteStmt st = db_->prepare("SELECT id, delta_qty FROM order_fills WHERE order_id = ? ORDER BY cum_filled_qty ASC");
        st.bind_text(1, order_id);
        while (st.step()) rows.emplace_back(st.col_text(0), st.col_int(1));
    }
    std::int64_t total_q = 0;
    for (const auto& r : rows) total_q = core::checked_add(total_q, r.second);
    if (!rows.empty() && total_q > 0) {
        Money booked_n;
        Money booked_f;
        for (std::size_t i = 0; i < rows.size(); ++i) {
            Money n_part;
            Money f_part;
            if (i + 1 == rows.size()) {
                n_part = core::round_to(new_total_notional - booked_n, 2, core::Round::HalfEven);
                f_part = core::round_to(new_total_fee - booked_f, 2, core::Round::HalfEven);
            } else {
                n_part = share_2dp(new_total_notional, rows[i].second, total_q);
                f_part = share_2dp(new_total_fee, rows[i].second, total_q);
                booked_n += n_part;
                booked_f += f_part;
            }
            SqliteStmt up = db_->prepare("UPDATE order_fills SET fill_price = ?, notional_usd = ?, fee_usd = ? WHERE id = ?");
            codec::bind_real(up, 1, new_avg_price.raw(), Px::kDecimals);
            codec::bind_real(up, 2, n_part.raw(), Money::kDecimals);
            codec::bind_real(up, 3, f_part.raw(), Money::kDecimals);
            up.bind_text(4, rows[i].first).run();
        }
    }
    tx.commit();
}

std::int64_t LedgerDb::delete_order_fills_above(const std::string& order_id, Shares prev_cum_qty) {
    require_writable("delete_order_fills_above");
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SqliteTx tx(db());
    db_->prepare("DELETE FROM order_fills WHERE order_id = ? AND cum_filled_qty > ?")
        .bind_text(1, order_id)
        .bind(2, prev_cum_qty.count())
        .run();
    const std::int64_t n = db_->changes();
    tx.commit();
    return n;
}

std::int64_t LedgerDb::cancel_compensation_orders_for_bot(const std::string& bot_id, const std::string& note,
                                                          const std::string& now_iso,
                                                          const std::optional<core::Action>& action,
                                                          const std::optional<LegType>& leg_type,
                                                          const std::optional<std::int64_t>& leg_index) {
    require_writable("cancel_compensation_orders_for_bot");
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SqliteTx tx(db());
    // P1-3: use _safe queries so a single unrelated corrupt compensation row NEVER rolls back healthy bot fills/cancels!
    auto active = list_compensation_orders_safe(std::string("queued")).valid;
    auto resting = list_compensation_orders_safe(std::string("resting_limit")).valid;
    active.insert(active.end(), resting.begin(), resting.end());
    std::int64_t cnt = 0;
    for (auto& item : active) {
        if (item.bot_id.value_or("") != bot_id) continue;
        if (action && item.action != *action) continue;
        if (leg_type && item.leg_type != *leg_type) continue;
        if (leg_index && item.leg_index != *leg_index) continue;
        if (!core::can_transition(item.status, core::CompStatus::CancelledUser)) continue;
        item.status = core::CompStatus::CancelledUser;
        item.resolution_note = note;
        item.resolved_at = now_iso;
        save_compensation_order(item, now_iso);
        ++cnt;
    }
    tx.commit();
    return cnt;
}

std::vector<OrderRecord> LedgerDb::find_orders_by_idempotency_prefix(const std::string& prefix) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<OrderRecord> out;
    const std::string clean(core::text::py_strip(prefix));
    if (!db_ || clean.empty()) return out;
    std::string escaped;
    for (const char c : clean) {
        if (c == '\\' || c == '%' || c == '_') escaped.push_back('\\');
        escaped.push_back(c);
    }
    escaped.push_back('%');
    SqliteStmt st = db_->prepare(
        "SELECT data FROM orders WHERE (CASE WHEN json_valid(data) THEN json_extract(data, '$.idempotency_key') END) LIKE ? ESCAPE '\\' "
        "ORDER BY created_at ASC");
    st.bind_text(1, escaped);
    while (st.step()) out.push_back(codec::decode_order(codec::parse_json(st.col_text(0))));
    return out;
}

std::vector<OrderRecord> LedgerDb::find_orders_by_comp_id(const std::string& comp_id) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<OrderRecord> out;
    if (!db_ || comp_id.empty()) return out;
    SqliteStmt st = db_->prepare("SELECT data FROM orders WHERE comp_id = ? ORDER BY created_at ASC");
    st.bind_text(1, comp_id);
    while (st.step()) out.push_back(codec::decode_order(codec::parse_json(st.col_text(0))));
    return out;
}

std::vector<OrderRecord> LedgerDb::list_orders_by_etf_basket(const std::string& basket_id) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<OrderRecord> out;
    if (!db_ || basket_id.empty()) return out;
    SqliteStmt st = db_->prepare(
        "SELECT data FROM orders WHERE (CASE WHEN json_valid(data) THEN json_extract(data, '$.etf_basket_id') END) = ? "
        "ORDER BY created_at ASC");
    st.bind_text(1, basket_id);
    while (st.step()) out.push_back(codec::decode_order(codec::parse_json(st.col_text(0))));
    return out;
}

std::int64_t LedgerDb::count_later_orders(const std::optional<std::string>& bot_id, const std::string& symbol_upper,
                                          const std::string& exclude_order_id, const std::string& since_iso, bool etf_only) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_ || since_iso.empty()) return 0;
    std::string sql = "SELECT COUNT(*) FROM orders WHERE id != ? AND created_at >= ?";
    std::vector<std::string> params{exclude_order_id, since_iso};
    if (bot_id && !bot_id->empty()) {
        sql += " AND bot_id = ?";
        params.push_back(*bot_id);
        if (etf_only) {
            sql += " AND (CASE WHEN json_valid(data) THEN json_extract(data, '$.leg_type') END) = 'custom_etf'";
        }
    } else {
        sql += " AND (bot_id IS NULL OR bot_id = '' OR (CASE WHEN json_valid(data) THEN json_extract(data, '$.leg_type') END) = 'spot')";
    }
    if (!symbol_upper.empty()) {
        sql += " AND UPPER(TRIM(symbol)) = ?";
        params.push_back(symbol_upper);
    }
    SqliteStmt st = db_->prepare(sql);
    for (std::size_t i = 0; i < params.size(); ++i) st.bind_text(static_cast<int>(i + 1), params[i]);
    return st.step() ? st.col_int(0) : 0;
}

Money LedgerDb::add_archived_custom_etf_realized_pnl(Money delta, const std::string& now_iso) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    Money next;
    atomic([&] {
        next = core::round_to(archived_custom_etf_realized_pnl() + delta, 2, core::Round::HalfEven);
        set_kv("archived_custom_etf_realized_pnl_usd",
               core::format_scaled_fixed(next.raw(), Money::kDecimals, 2, core::Round::HalfEven), now_iso);
    });
    return next;
}

}  // namespace gt::storage