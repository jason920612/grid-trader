// GridTrader route C - account ledger, part 3: the order / fill queries the M4-A trading spine needs
// (backend/database.py list_orders_needing_sync, list_recent_order_fills, list_fills_since,
// adjust_order_fills_for_price_correction, delete_order_fills_above, cancel_compensation_orders_for_bot).
// SQL text mirrors database.py; REAL columns travel as fixed point through codec::bind_real / column_real.
#include "storage/execution_order.hpp"
#include "storage/ledger_db_engine.hpp"
#include "storage/idempotency.hpp"
#include "storage/fill_attribution.hpp"

#include "core/text.hpp"
#include "core/civil_time.hpp"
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

template<class Visit>
bool visit_comp_lineage(const QueuedCompensationOrder& item, Visit visit) {
    auto id = item.id;
    for (;;) {
        if (visit("comp_rem_cancelled:" + id)) return true;
        if (!id.ends_with("-rem") && !id.ends_with("-retry")) break;
        id.erase(id.rfind('-'));
    }
    return item.intent_id && !item.intent_id->empty() && visit("comp_rem_cancelled:" + *item.intent_id);
}

}  // namespace

bool comp_lineage_cancelled(LedgerDb& db, const QueuedCompensationOrder& item) {
    return visit_comp_lineage(item, [&](const auto& key) { return db.get_kv(key).has_value(); });
}

void retire_etf_remainder(LedgerDb& db, const QueuedCompensationOrder& item, const std::string& now) {
    if (item.source != CompSource::CustomEtf && !item.custom_etf_id) return;
    visit_comp_lineage(item, [&](const auto& key) {
        db.set_kv(key, "1", now);
        return false;
    });
}

bool cancellable_etf_remainder(LedgerDb& db, const QueuedCompensationOrder& parent) {
    return parent.source == CompSource::CustomEtf && parent.status == core::CompStatus::Failed &&
           (parent.wait_code == "unknown_reconcile" ||
            (parent.wait_code.empty() && parent.resolution_note.find("狀態不明") != std::string::npos)) &&
           !comp_lineage_cancelled(db, parent);
}

void defer_t1_sale(LedgerDb& db, const OrderRecord& order, const std::string& key,
                   const codec::Json& receipt, const std::string& now, const codec::Json& today) {
    if (order.id.empty() || key.empty() || !order.bot_id || order.action != core::Action::Sell ||
        (receipt.is_null() && today.is_null())) return;
    const auto quantity = [](const auto& row) -> std::int64_t {
        return row.is_null() ? 0 : row.at("compensation").at("quantity").template get<std::int64_t>();
    };
    const auto& child = (receipt.is_null() ? today : receipt).at("compensation");
    codec::Json plan{{"order_id", order.id}, {"bot_id", *order.bot_id}, {"symbol", order.symbol},
                     {"key", key}, {"idempotency_key", key}, {"intent_id", key + "|t1"}, {"today_intent_id", key + "|today_rem"},
                     {"target_et_date", child.at("target_et_date")}, {"reason", child.at("reason")},
                     {"order_type", child.at("order_type")}, {"tif", child.at("tif")},
                     {"min_sell_floor_price", child.at("min_sell_floor_price")},
                     {"today_rem_qty", quantity(today)}, {"t1_rem_qty", quantity(receipt)},
                     {"limit_price", codec::raw_to_json(order.limit_price.raw(), Px::kDecimals)},
                     {"today_receipt", today}, {"receipt", receipt}};
    if (order.cycle_count) plan["cycle_count"] = *order.cycle_count;
    db.set_kv("deferred_t1_plan:" + order.id, codec::python_json_dumps(plan), now);
}

void finish_today_leg(LedgerDb& db, const std::string& accepted_id, const std::string& now,
                      const OrderRecord* uncertain_leg, const codec::Json& remaining_receipt) {
    const auto marker = "deferred_t1_plan:" + accepted_id;
    const auto raw = db.get_kv(marker);
    if (!raw) return;
    auto plan = codec::parse_json(*raw);
    if (uncertain_leg && uncertain_leg->id != accepted_id) {
        // Only the accepted leg owns the remaining shares, even in a three-way split.
        plan["order_id"] = uncertain_leg->id;
        plan["last_accepted_order_id"] = accepted_id;
        plan["today_rem_qty"] = plan["t1_rem_qty"] = 0;
        plan["today_receipt"] = plan["receipt"] = nullptr;
        db.set_kv("deferred_t1_plan:" + uncertain_leg->id, codec::python_json_dumps(plan), now);
        return;
    }
    const auto left = remaining_receipt.is_null() ? 0 : remaining_receipt.at("compensation").at("quantity").get<std::int64_t>();
    if (!left && !plan.value("t1_rem_qty", std::int64_t{})) {
        db.delete_kv(marker);
        return;
    }
    plan["today_rem_qty"] = left;
    plan["today_receipt"] = remaining_receipt;
    db.set_kv(marker, codec::python_json_dumps(plan), now);
}

namespace {
QueuedCompensationOrder flat_sale_child(const codec::Json& plan, const BotConfig& bot, const OrderRecord& order,
                                        bool today, Shares qty, const std::string& now) {
    const codec::Reader r(plan, "deferred_t1_plan");
    QueuedCompensationOrder c;
    c.id = "comp-" + order.id + (today ? "-today" : "-t1");
    c.bot_id = bot.id;
    c.bot_name = bot.name;
    c.symbol = bot.symbol;
    c.cycle_count = bot.cycle_count;
    c.source = CompSource::Bot;
    c.action = core::Action::Sell;
    c.leg_type = LegType::ManualBot;
    c.quantity = qty;
    c.order_type = r.en<OrderKind>("order_type", order.order_type);
    c.tif = r.en<TifType>("tif", order.tif);
    c.original_trigger_price = r.dec<Px>("limit_price", order.limit_price);
    c.min_sell_floor_price = r.opt_dec<Px>("min_sell_floor_price");
    c.slippage_limit_pct = bot.slippage_limit_pct;
    if (today) {
        c.target_et_date = order.effective_et_date ? order.effective_et_date : order.submitted_et_date;
        if (!c.target_et_date) {
            const auto stamp = core::parse_iso8601_utc_ms(now, core::NaiveTz::Utc);
            if (!stamp) r.fail("target_et_date", "missing trade date");
            c.target_et_date = core::to_iso(core::to_taipei(*stamp).local.date);
        }
    } else c.target_et_date = r.str("target_et_date");
    if (!core::parse_iso_date(*c.target_et_date)) r.fail("target_et_date", "invalid deferred date");
    c.wait_code = today ? "" : "t1_locked";
    c.reason = today ? "手動賣出首筆已確認，續送剩餘零股" : r.str("reason", "手動賣出，次一交易日 09:00 自動出場");
    c.scheduled_open_tw = today ? "盤中自動補單" : *c.target_et_date + " 09:00";
    c.intent_origin_date = c.target_et_date;
    c.intent_max_days = 30;
    c.created_at = now;
    return c;
}

bool known_sale_intent(LedgerDb& db, const std::string& intent) {
    if (get_idempotency_result(db, intent) || db.get_kv("comp_rem_cancelled:" + intent)) return true;
    auto st = db.db().prepare("SELECT 1 FROM compensation_queue WHERE CASE WHEN json_valid(data) THEN "
                              "json_extract(data, '$.intent_id') = ? END LIMIT 1");
    st.bind_text(1, intent);
    return st.step();
}
}  // namespace

void resolve_t1_sale(LedgerDb& db, const OrderRecord& order, Shares available, const std::string& now,
                     bool session_expired) {
    const auto marker = "deferred_t1_plan:" + order.id;
    const auto raw = db.get_kv(marker);
    if (!raw) return;
    using core::OrderStatus;
    if (order.user_cancel_requested || order.cancel_attempts || order.status == OrderStatus::CancelPending ||
        order.status == OrderStatus::Rejected || order.reject_category ||
        ((order.status == OrderStatus::Cancelled || order.status == OrderStatus::Expired) && !session_expired)) {
        db.delete_kv(marker);
        return;
    }
    if (!session_expired && order.status != OrderStatus::Submitted && order.status != OrderStatus::PartiallyFilled &&
        order.status != OrderStatus::Filled) return;
    const auto plan = codec::parse_json(*raw);
    const auto key = plan.value("key", plan.value("idempotency_key", std::string{}));
    const auto bot = db.get_bot(order.bot_id.value_or(""));
    if (!bot || bot->custom_etf_id || bot->cycle_count != order.cycle_count || order.action != core::Action::Sell ||
        order.leg_type != LegType::ManualBot || order.symbol != bot->symbol || plan.value("symbol", bot->symbol) != bot->symbol ||
        plan.value("cycle_count", bot->cycle_count) != bot->cycle_count || plan.value("order_id", order.id) != order.id ||
        plan.at("bot_id") != bot->id || key.empty() || db.get_kv("comp_rem_cancelled:" + key) ||
        (order.idempotency_key && order.idempotency_key != key && !order.idempotency_key->starts_with(key + "|twleg|"))) {
        db.delete_kv(marker);
        return;
    }
    auto cached = get_idempotency_result(db, key).value_or(codec::Json{{"kind", "manual_bot"}});
    auto& result = cached["result"];
    if (!result.contains("order")) result["order"] = codec::encode_order(order);
    std::vector<std::pair<QueuedCompensationOrder, codec::Json>> pending;
    for (bool today : {true, false}) {
        // Older plans contain just the T+1 receipt.
        auto receipt = plan.value(today ? "today_receipt" : "receipt", codec::Json(nullptr));
        const auto child = key + (today ? "|today_rem" : "|t1");
        if (known_sale_intent(db, child) || (today && known_sale_intent(db, key + "|today"))) continue;
        const auto qty = plan.value(today ? "today_rem_qty" : "t1_rem_qty", receipt.is_null()
            ? (today ? 0 : plan.value("t1_rem", std::int64_t{})) : receipt.at("compensation").at("quantity").get<std::int64_t>());
        if (qty == 0) continue;
        auto c = receipt.is_null() ? flat_sale_child(plan, *bot, order, today, Shares::of(qty), now)
                                   : codec::decode_comp(receipt.at("compensation"));
        if (db.get_compensation_order(c.id) || db.get_kv("comp_rem_cancelled:" + c.id)) continue;
        if (c.bot_id != order.bot_id || c.symbol != order.symbol || c.cycle_count != bot->cycle_count ||
            c.source != CompSource::Bot || c.action != core::Action::Sell || c.leg_type != LegType::ManualBot ||
            c.status != core::CompStatus::Queued || !c.quantity.is_positive() || c.quantity > available ||
            c.quantity.count() != qty) {
            db.delete_kv(marker);
            return;
        }
        available = available - c.quantity;
        c.intent_id = child;
        c.rolled_order_ids.clear();  // Independent shares, even if an older receipt linked the accepted sale.
        if (receipt.is_null()) receipt = codec::Json{{"event", "compensation_queued"}, {"queued", true}, {"message", c.reason}};
        receipt["compensation"] = codec::encode_comp(c);
        result[today ? "today_queued_quantity" : "t1_queued_quantity"] = c.quantity.count();
        result[today ? "today_compensation" : "t1_compensation"] = receipt.at("compensation");
        pending.emplace_back(std::move(c), std::move(receipt));
    }
    for (const auto& [c, receipt] : pending) {
        db.save_compensation_order(c, now);
        save_idempotency_result(db, *c.intent_id, {{"kind", "manual_bot"}, {"result", receipt}}, now);
    }
    save_idempotency_result(db, key, cached, now);
    db.delete_kv(marker);
}

bool is_legacy_independent_split_link(const QueuedCompensationOrder& c, const OrderRecord& orig) {
    if (c.source != CompSource::Bot || c.action != core::Action::Sell || c.leg_type != LegType::ManualBot ||
        c.intent_days_used != 0 || !c.intent_id || !c.id.starts_with("comp-")) return false;
    std::string_view iid = *c.intent_id;
    std::string_view base;
    if (iid.ends_with("|today_rem")) base = iid.substr(0, iid.size() - 10);
    else if (iid.ends_with("|today")) base = iid.substr(0, iid.size() - 6);
    else if (iid.ends_with("|t1")) base = iid.substr(0, iid.size() - 3);
    else return false;
    if (base.empty() || orig.comp_id || orig.closure_cancel_date || orig.bot_id != c.bot_id ||
        orig.symbol != c.symbol || orig.action != core::Action::Sell || orig.leg_type != LegType::ManualBot) return false;
    if (!orig.idempotency_key) return true;
    const std::string& ok = *orig.idempotency_key;
    return ok == base || (ok.size() > base.size() + 7 && ok.starts_with(base) && ok.compare(base.size(), 7, "|twleg|") == 0);
}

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

std::vector<std::string> LedgerDb::filled_broker_ids_on(const std::string& session_day,
                                                        const std::string& cursor, const std::set<std::string>& pushed) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<std::string> ids;
    if (!db_ || session_day.empty()) return ids;
    auto st = db_->prepare(
        "SELECT DISTINCT broker_order_id FROM orders WHERE status='filled' AND broker_order_id <> '' "
        "AND broker_order_id NOT GLOB 'MANUAL-*' AND broker_order_id NOT GLOB 'REJ-*' "
        "AND CASE WHEN json_valid(data) THEN "
        "coalesce(json_extract(data,'$.manually_filled'),0) = 0 AND "
        "coalesce(json_extract(data,'$.manual_fill_reversed'),0) = 0 AND "
        "substr(coalesce(nullif(json_extract(data,'$.effective_et_date'),''), "
        "json_extract(data,'$.submitted_et_date')),1,10) = ? END "
        "ORDER BY broker_order_id IN (SELECT value FROM json_each(?)) DESC, broker_order_id <= ?, broker_order_id LIMIT 128");
    st.bind_text(1, session_day);
    st.bind_text(2, codec::Json(pushed).dump());
    st.bind_text(3, cursor);
    while (st.step()) ids.push_back(st.col_text(0));
    return ids;
}

std::vector<LedgerDb::RecentFillRow> LedgerDb::list_recent_order_fills(const std::string& since_iso) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<RecentFillRow> out;
    if (!db_) return out;
    SqliteStmt st = db_->prepare(
        "SELECT f.order_id, f.action, f.notional_usd, f.fee_usd, f.created_at, f.delta_qty, "
        "CASE WHEN json_valid(o.data) THEN json_extract(o.data, '$.effective_et_date') END, "
        "CASE WHEN json_valid(o.data) THEN json_extract(o.data, '$.submitted_et_date') END, "
        "CASE WHEN json_valid(o.data) THEN json_extract(o.data, '$.quantity') END, "
        "CASE WHEN f.broker_order_id <> '' THEN 'broker:' || f.broker_order_id ELSE 'fill:' || f.id END "
        "FROM order_fills f LEFT JOIN orders o ON o.id = f.order_id "
        "WHERE f.created_at >= ? ORDER BY f.created_at DESC");
    st.bind_text(1, since_iso);
    while (st.step()) {
        RecentFillRow r;
        r.order_id = st.col_text(0);
        r.action = core::text::ascii_upper(st.col_text(1));
        r.notional_usd = st.is_null(2) ? Money{} : Money::from_raw(codec::column_real(st, 2, Money::kDecimals, "order_fills.notional_usd"));
        r.fee_usd = read_fill_fee(st, 3);
        r.created_at = st.col_text(4);
        r.delta_qty = st.is_null(5) ? Shares{} : Shares::of(st.col_int(5));
        std::string sess = st.col_text(6);
        if (sess.empty()) sess = st.col_text(7);
        r.session_date = sess.substr(0, 10);
        if (!st.is_null(8)) r.order_qty = Shares::of(st.col_int(8));
        if (r.order_id.empty()) r.fallback_id = st.col_text(9);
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

std::vector<LedgerDb::FeeSlice> LedgerDb::monthly_fee_slices(const std::string& year_month) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<FeeSlice> rows;
    if (!db_) return rows;
    const bool has_seq = db_->prepare("SELECT 1 FROM pragma_table_info('order_fills') WHERE name='deal_seq'").step();
    const std::string seq_expr = has_seq ? "NULLIF(deal_seq,'')" : "NULL";
    // Keep legacy opening balances in the quota, but never synthesize an editable execution.
    auto st = db_->prepare(
        "SELECT order_id,id,notional_usd,created_at,rowid AS sequence," + seq_expr + " FROM order_fills "
        "WHERE substr(created_at,1,7)=?1 UNION ALL "
        "SELECT id,'',notional_usd,created_at,0,NULL FROM orders o WHERE status IN ('filled','partially_filled') "
        "AND substr(created_at,1,7)=?1 AND NOT EXISTS (SELECT 1 FROM order_fills f WHERE f.order_id=o.id) "
        "ORDER BY sequence");
    st.bind_text(1, year_month);
    while (st.step()) rows.push_back({st.col_text(0), st.col_text(1),
        Money::from_raw(codec::column_real(st, 2, Money::kDecimals, "notional_usd")),
        st.col_text(3), st.col_opt_text(5)});
    sort_executions(rows);
    return rows;
}

static void refresh_excess(SqliteDb& db, const char* predicate, const std::string& key) {
    auto rows = db.prepare(std::string("SELECT id,delta_qty,excess_qty,notional_usd,fee_usd FROM order_fills WHERE excess_qty>0 AND ") + predicate);
    rows.bind_text(1, key);
    while (rows.step()) {
        OrderFill f;
        f.delta_qty = Shares::of(rows.col_int(1));
        f.excess_qty = Shares::of(rows.col_int(2));
        f.notional_usd = Money::from_raw(codec::column_real(rows, 3, Money::kDecimals, "notional_usd"));
        f.fee_usd = read_fill_fee(rows, 4);
        db.prepare("UPDATE order_fills SET excess_cash_delta=? WHERE id=?")
            .bind(1, excess_net(f).raw()).bind_text(2, rows.col_text(0)).run();
        if (db.changes() != 1) throw codec::CodecError("Missing excess execution");
    }
}

void LedgerDb::adjust_order_fills_for_price_correction(const std::string& order_id, Px new_avg_price,
                                                       Money new_total_notional, Money new_total_fee,
                                                       const std::vector<std::pair<Px, Money>>& per_chunk_override,
                                                       const std::vector<Money>& per_chunk_fee_override, bool fee_only) {
    require_writable("adjust_order_fills_for_price_correction");
    if (new_total_fee.is_negative() || std::any_of(per_chunk_fee_override.begin(), per_chunk_fee_override.end(),
            [](Money fee) { return fee.is_negative(); })) throw std::invalid_argument("fee_usd must be >= 0");
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SqliteTx tx(db());
    std::vector<std::pair<std::string, std::int64_t>> rows;
    for (const auto& f : list_order_fills(order_id)) rows.emplace_back(f.id, f.delta_qty.count());
    std::int64_t total_q = 0;
    for (const auto& r : rows) total_q = core::checked_add(total_q, r.second);
    if (rows.empty()) {
        const auto o = get_order_by_id(order_id);
        if (o && o->filled_quantity.is_positive() && !o->legacy_without_fills)
            throw codec::CodecError("Missing booked executions for price correction");
    } else if (total_q <= 0) {
        throw codec::CodecError("Invalid booked execution quantity");
    } else {
        const Money tot_n = core::round_to(new_total_notional, 2, core::Round::HalfEven);
        const Money tot_f = core::round_to(new_total_fee, 2, core::Round::HalfEven);
        bool use_override = per_chunk_override.size() == rows.size();
        if (use_override) {
            Money sum_ov;
            for (std::size_t i = 0; i + 1 < rows.size(); ++i) {
                const Money c = core::round_to(per_chunk_override[i].second, 2, core::Round::HalfEven);
                if (c.is_negative()) { use_override = false; break; }
                sum_ov = core::round_to(sum_ov + c, 2, core::Round::HalfEven);
            }
            if (use_override && sum_ov > tot_n) use_override = false;
        }
        bool use_fee_ov = per_chunk_fee_override.size() == rows.size();
        if (use_fee_ov) {
            Money sum_fov;
            for (std::size_t i = 0; i + 1 < rows.size(); ++i) {
                const Money c = core::round_to(per_chunk_fee_override[i], 2, core::Round::HalfEven);
                if (c.is_negative()) { use_fee_ov = false; break; }
                sum_fov = core::round_to(sum_fov + c, 2, core::Round::HalfEven);
            }
            if (use_fee_ov && sum_fov > tot_f) use_fee_ov = false;
        }
        std::int64_t cum_q = 0;
        Money booked_n;
        Money booked_f;
        for (std::size_t i = 0; i < rows.size(); ++i) {
            cum_q = core::checked_add(cum_q, rows[i].second);
            Money f_part;
            if (use_fee_ov) {
                f_part = (i + 1 == rows.size()) ? core::round_to(tot_f - booked_f, 2, core::Round::HalfEven)
                                                : core::round_to(per_chunk_fee_override[i], 2, core::Round::HalfEven);
                booked_f = core::round_to(booked_f + f_part, 2, core::Round::HalfEven);
            } else {
                const Money target_f = (i + 1 == rows.size()) ? tot_f : share_2dp(tot_f, cum_q, total_q);
                f_part = core::round_to(target_f - booked_f, 2, core::Round::HalfEven);
                booked_f = target_f;
            }
            if (fee_only) {
                SqliteStmt up = db_->prepare("UPDATE order_fills SET fee_usd = ? WHERE id = ?");
                codec::bind_real(up, 1, f_part.raw(), Money::kDecimals);
                up.bind_text(2, rows[i].first).run();
                continue;
            }
            const Px row_px = per_chunk_override.size() == rows.size() ? per_chunk_override[i].first : new_avg_price;
            Money n_part;
            if (use_override) {
                n_part = (i + 1 == rows.size()) ? core::round_to(tot_n - booked_n, 2, core::Round::HalfEven)
                                                : core::round_to(per_chunk_override[i].second, 2, core::Round::HalfEven);
                booked_n = core::round_to(booked_n + n_part, 2, core::Round::HalfEven);
            } else {
                const Money target_n = (i + 1 == rows.size()) ? tot_n : share_2dp(tot_n, cum_q, total_q);
                n_part = core::round_to(target_n - booked_n, 2, core::Round::HalfEven);
                booked_n = target_n;
            }
            SqliteStmt up = db_->prepare("UPDATE order_fills SET fill_price = ?, notional_usd = ?, fee_usd = ? WHERE id = ?");
            codec::bind_real(up, 1, row_px.raw(), Px::kDecimals);
            codec::bind_real(up, 2, n_part.raw(), Money::kDecimals);
            codec::bind_real(up, 3, f_part.raw(), Money::kDecimals);
            up.bind_text(4, rows[i].first).run();
        }
    }
    refresh_excess(*db_, "order_id=?", order_id);
    tx.commit();
}

std::int64_t LedgerDb::max_order_fill_rowid() {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return 0;
    SqliteStmt st = db_->prepare("SELECT COALESCE(MAX(rowid), 0) FROM order_fills");
    return st.step() ? st.col_int(0) : 0;
}

bool LedgerDb::update_order_fill_amounts(const std::string& fill_id, Px fill_price, Money notional_usd, Money fee_usd) {
    require_writable("update_order_fill_amounts");
    if (fee_usd.is_negative()) throw std::invalid_argument("fee_usd must be >= 0");
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SqliteTx tx(db());
    SqliteStmt up = db_->prepare("UPDATE order_fills SET fill_price = ?, notional_usd = ?, fee_usd = ? WHERE id = ?");
    codec::bind_real(up, 1, fill_price.raw(), Px::kDecimals);
    codec::bind_real(up, 2, notional_usd.raw(), Money::kDecimals);
    codec::bind_real(up, 3, fee_usd.raw(), Money::kDecimals);
    up.bind_text(4, fill_id).run();
    const bool ok = db_->changes() == 1;
    if (ok) refresh_excess(*db_, "id=?", fill_id);
    tx.commit();
    return ok;
}

std::vector<LedgerDb::OwnerFillChronRow> LedgerDb::list_owner_fills_chronological(
    const std::string& symbol, const std::optional<std::string>& bot_id, std::optional<std::int64_t> cycle_count,
    OwnerFillScope scope) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<OwnerFillChronRow> out;
    if (!db_) return out;
    const std::string sym = core::text::ascii_upper(core::text::py_strip(symbol));
    const std::string extra = std::string(", f.created_at, f.fill_price, f.delta_qty, ") +
        (db_->prepare("SELECT 1 FROM pragma_table_info('order_fills') WHERE name='deal_seq'").step()
            ? "NULLIF(f.deal_seq,'') " : "NULL ");
    const std::string owned = db_->prepare("SELECT 1 FROM pragma_table_info('order_fills') WHERE name='owned_qty'").step()
        ? "COALESCE(f.owned_qty, f.delta_qty)" : "f.delta_qty";
    // A reversed manual append may still have a real broker-filled prefix.
    const std::string active =
        " AND CASE WHEN NOT json_valid(o.data) THEN 1 WHEN json_extract(o.data, '$.manual_fill_reversed') = 1 "
        "THEN f.cum_filled_qty <= COALESCE(json_extract(o.data, '$.filled_quantity'),0) ELSE 1 END ";
    if (scope == OwnerFillScope::ManualSpot || !bot_id || bot_id->empty()) {
        SqliteStmt st = db_->prepare(
            "SELECT f.id, f.order_id, f.action, " + owned + ", f.notional_usd, f.fee_usd, o.bot_id, "
            "CASE WHEN json_valid(o.data) THEN json_extract(o.data, '$.leg_type') END, f.cum_filled_qty, f.rowid" + extra +
            "FROM order_fills f JOIN orders o ON o.id = f.order_id "
            "WHERE UPPER(f.symbol) = ?" + active + "ORDER BY f.rowid");
        st.bind_text(1, sym);
        while (st.step()) {
            const std::string bid = st.col_text(6);
            const std::string lt = core::text::ascii_lower(st.col_text(7));
            if (!bid.empty() && lt != "spot") continue;
            out.push_back({st.col_text(0), st.col_text(1), core::text::ascii_upper(st.col_text(2)),
                           Shares::of(st.is_null(3) ? 0 : st.col_int(3)),
                           Money::from_raw(codec::column_real(st, 4, Money::kDecimals, "notional_usd")),
                           read_fill_fee(st, 5), std::nullopt,
                           Shares::of(st.is_null(8) ? 0 : st.col_int(8)), st.col_int(9), st.col_text(10), st.col_opt_text(13),
                           Px::from_raw(codec::column_real(st, 11, Px::kDecimals, "fill_price")), Shares::of(st.col_int(12))});
        }
        sort_executions(out);
        return out;
    }
    const bool filter_sym = (scope == OwnerFillScope::CustomEtf || scope == OwnerFillScope::EtfBotConstituent);
    std::string sql =
        "SELECT f.id, f.order_id, f.action, " + owned + ", f.notional_usd, f.fee_usd, "
        "CASE WHEN json_valid(o.data) THEN json_extract(o.data, '$.leg_type') END, "
        "CASE WHEN json_valid(o.data) THEN json_extract(o.data, '$.cycle_count') END, "
        "CASE WHEN json_valid(o.data) THEN json_extract(o.data, '$.leg_index') END, f.cum_filled_qty, f.rowid" + extra +
        "FROM order_fills f JOIN orders o ON o.id = f.order_id "
        "WHERE o.bot_id = ?";
    if (filter_sym) sql += " AND UPPER(f.symbol) = ?";
    sql += active + "ORDER BY f.rowid";
    SqliteStmt st = db_->prepare(sql);
    st.bind_text(1, *bot_id);
    if (filter_sym) st.bind_text(2, sym);
    while (st.step()) {
        const std::string lt = core::text::ascii_lower(st.col_text(6));
        if (scope == OwnerFillScope::CustomEtf) {
            if (lt != "custom_etf") continue;
        } else {
            if (lt == "spot" || lt == "custom_etf") continue;
            if (cycle_count && !st.is_null(7) && st.col_int(7) != *cycle_count) continue;
        }
        const std::optional<std::int64_t> lidx = st.is_null(8) ? std::nullopt : std::optional<std::int64_t>(st.col_int(8));
        out.push_back({st.col_text(0), st.col_text(1), core::text::ascii_upper(st.col_text(2)),
                       Shares::of(st.is_null(3) ? 0 : st.col_int(3)),
                       Money::from_raw(codec::column_real(st, 4, Money::kDecimals, "notional_usd")),
                       read_fill_fee(st, 5), lidx,
                       Shares::of(st.is_null(9) ? 0 : st.col_int(9)), st.col_int(10), st.col_text(11), st.col_opt_text(14),
                       Px::from_raw(codec::column_real(st, 12, Px::kDecimals, "fill_price")), Shares::of(st.col_int(13))});
    }
    sort_executions(out);
    return out;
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
    for (auto& row : list_compensation_orders_safe(std::string("processing")).valid)
        if (row.source == CompSource::CustomEtf || row.custom_etf_id) active.push_back(std::move(row));
    if (leg_type == LegType::CustomEtf) {
        // Keep dispatched orders under reconciliation. Only retire the parent's
        // unsent quantity, without inflating the number of cancelled queue rows.
        for (auto& parent : list_compensation_orders_safe(std::string("failed")).valid) {
            if (parent.bot_id != bot_id || (action && parent.action != *action) ||
                (leg_index && parent.leg_index != *leg_index)) continue;
            if (!cancellable_etf_remainder(*this, parent)) continue;
            retire_etf_remainder(*this, parent, now_iso);
            // The user cancelled only the unsent remainder. Reconcile the original
            // request against the legs already submitted, even if their ACK was lost.
            Shares attempted;
            for (const auto& leg : find_orders_by_comp_id(parent.id)) {
                if (leg.bot_id == parent.bot_id && leg.symbol == parent.symbol && leg.action == parent.action &&
                    leg.status != core::OrderStatus::Rejected) attempted = attempted + leg.quantity;
            }
            const auto target = parent.planned_exec_qty.value_or(parent.quantity);
            if (attempted.is_positive() && attempted < target) {
                parent.planned_exec_qty = attempted;
                save_compensation_order(parent, now_iso);
            }
        }
    }
    std::int64_t cnt = 0;
    for (auto& item : active) {
        if (item.bot_id.value_or("") != bot_id) continue;
        if (action && item.action != *action) continue;
        if (leg_type && item.leg_type != *leg_type) continue;
        if (leg_index && item.leg_index != *leg_index) continue;
        if (!core::can_transition(item.status, core::CompStatus::CancelledUser)) continue;
        retire_etf_remainder(*this, item, now_iso);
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
