// GridTrader route C - account ledger, part 1: open + migrations, kv / settings, pools, bots, signals, orders,
// fills (see ledger_db.hpp).  SQL text mirrors backend/database.py statement for statement.
#include "storage/execution_order.hpp"
#include "storage/ledger_db.hpp"
#include "storage/fill_attribution.hpp"

#include "core/crypto.hpp"
#include "core/text.hpp"
#include "market/calendar_twse.hpp"
#include "market/session_tw.hpp"
#include "market/session_us.hpp"
#include "storage/codec_bot.hpp"
#include "storage/codec_etf.hpp"
#include "storage/codec_order.hpp"
#include "storage/codec_settings.hpp"
#include "storage/schema.hpp"

#include <sqlite3.h>

#include <algorithm>

namespace gt::storage {
namespace {

constexpr const char* kUpsertKv =
    "\n                INSERT INTO kv_store(key, value, updated_at)\n                VALUES (?, ?, ?)\n"
    "                ON CONFLICT(key) DO UPDATE SET value = excluded.value, updated_at = excluded.updated_at\n"
    "                ";

constexpr const char* kOpenStatuses = "'pending_submit','submitted','partially_filled','cancel_pending','unknown'";
constexpr const char* kReservedStatuses =
    "'pending_submit','submitted','partially_filled','cancel_pending','unknown','needs_review'";

std::string random_hex(std::size_t chars) {
    return core::crypto::hex_encode(core::crypto::random_bytes((chars + 1) / 2)).substr(0, chars);
}

// custom_etfs base_prices_date one-time migration (database.py R3-P2-2) for one row; returns new JSON or nullopt.
std::optional<std::string> migrate_etf_base_date(const std::string& data, const std::string& col_created,
                                                 const std::string& col_updated, core::Market market) {
    auto d = nlohmann::ordered_json::parse(data, nullptr, false);
    if (d.is_discarded() || !d.is_object()) return std::nullopt;
    const auto text_of = [&d](const char* k) -> std::string {
        const auto it = d.find(k);
        return (it != d.end() && it->is_string()) ? std::string(core::text::py_strip(it->get<std::string>())) : "";
    };
    const auto bp = d.find("base_prices");
    const bool has_bp = bp != d.end() && bp->is_object() && !bp->empty();
    if (!has_bp || !text_of("base_prices_date").empty()) return std::nullopt;
    std::string src = text_of("updated_at");
    if (src.empty()) src = std::string(core::text::py_strip(col_updated));
    if (src.empty()) src = text_of("created_at");
    if (src.empty()) src = std::string(core::text::py_strip(col_created));
    static const market::TwseCalendar kCal;
    const std::string inferred = market == core::Market::TW ? market::effective_market_tw_date_from_iso(src, kCal)
                                                            : market::effective_market_et_date_from_iso(src);
    if (inferred.empty()) return std::nullopt;
    d["base_prices_date"] = inferred;
    const auto bpd = d.find("base_prices_dates");
    if (bpd == d.end() || bpd->is_null() || (bpd->is_object() && bpd->empty())) {
        nlohmann::ordered_json dates = nlohmann::ordered_json::object();
        for (const auto& [k, v] : bp->items()) {
            (void)v;
            dates[std::string(core::text::py_strip(core::text::ascii_upper(k)))] = inferred;
        }
        d["base_prices_dates"] = std::move(dates);
    }
    d["base_prices_date_inferred"] = true;
    try {
        return codec::custom_etf_to_text(codec::decode_custom_etf(d));  // CustomETF.model_validate(d).model_dump_json()
    } catch (const std::exception&) {
        return std::nullopt;  // Python: `except Exception: continue`
    }
}

}  // namespace

std::filesystem::path LedgerDb::path_for(const std::filesystem::path& config_db_path, core::BrokerType mode) {
    std::filesystem::path name = config_db_path.stem();
    name += path_from_utf8("_" + std::string(core::to_string(mode)));
    name += config_db_path.extension();
    return config_db_path.parent_path() / name;
}

LedgerDb::LedgerDb(std::filesystem::path path, core::BrokerType mode, OpenMode open_mode, int busy_timeout_ms)
    : path_(std::move(path)), mode_(mode), open_mode_(open_mode) {
    OpenOptions o;
    o.busy_timeout_ms = busy_timeout_ms;
    if (open_mode_ == OpenMode::ReadOnly) {
        if (!std::filesystem::exists(path_)) return;  // empty account, nothing is created
        o.create = false;
        o.wal = false;  // never switch the journal mode of a file we only read
        db_.emplace(SqliteDb::open(path_, o));
        return;
    }
    db_.emplace(SqliteDb::open(path_, o));
    apply_ledger_schema(*db_);
    // R3-P2-2 custom ETF base_prices_date migration (idempotent).
    SqliteTx tx(*db_);
    std::vector<std::pair<std::string, std::string>> updates;
    {
        SqliteStmt st = db_->prepare("SELECT id, data, created_at, updated_at FROM custom_etfs");
        while (st.step()) {
            if (auto fixed = migrate_etf_base_date(st.col_text(1), st.col_text(2), st.col_text(3), core::market_of(mode_))) {
                updates.emplace_back(st.col_text(0), std::move(*fixed));
            }
        }
    }
    for (const auto& [id, data] : updates) {
        db_->prepare("UPDATE custom_etfs SET data = ? WHERE id = ?").bind_text(1, data).bind_text(2, id).run();
    }
    tx.commit();
}

SqliteDb& LedgerDb::db() {
    if (!db_) throw std::runtime_error("ledger " + utf8_path(path_) + " is not available");
    return *db_;
}

void LedgerDb::checkpoint() {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (db_ && !read_only()) db_->checkpoint_passive();
}

void LedgerDb::require_writable(const char* op) const {
    if (open_mode_ == OpenMode::ReadOnly) throw ReadOnlyViolation(std::string("read-only ledger: ") + op);
}

template <class T>
std::vector<T> LedgerDb::query_models(const std::string& sql, const std::vector<std::string>& params,
                                      T (*decode)(const codec::Json&)) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<T> out;
    if (!db_) return out;
    SqliteStmt st = db_->prepare(sql);
    for (std::size_t i = 0; i < params.size(); ++i) st.bind_text(static_cast<int>(i + 1), params[i]);
    while (st.step()) out.push_back(decode(codec::parse_json(st.col_text(0))));
    return out;
}

// ------------------------------------------------------------------------------------------------ kv / settings
std::optional<std::string> LedgerDb::get_kv(const std::string& key) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return std::nullopt;
    SqliteStmt st = db_->prepare("SELECT value FROM kv_store WHERE key = ?");
    st.bind_text(1, key);
    return st.step() ? std::optional<std::string>(st.col_text(0)) : std::nullopt;
}

std::optional<std::pair<std::string, std::string>> LedgerDb::get_kv_with_updated_at(const std::string& key) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return std::nullopt;
    SqliteStmt st = db_->prepare("SELECT value, updated_at FROM kv_store WHERE key = ?");
    st.bind_text(1, key);
    if (!st.step()) return std::nullopt;
    return std::make_pair(st.col_text(0), st.col_text(1));
}

void LedgerDb::set_kv(const std::string& key, const std::string& value, const std::string& now_iso) {
    require_writable("set_kv");
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SqliteTx tx(db());
    db_->prepare(kUpsertKv).bind_text(1, key).bind_text(2, value).bind_text(3, now_iso).run();
    tx.commit();
}

bool LedgerDb::delete_kv(const std::string& key) {
    require_writable("delete_kv");
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SqliteTx tx(db());
    db_->prepare("DELETE FROM kv_store WHERE key = ?").bind_text(1, key).run();
    const bool removed = db_->changes() > 0;
    tx.commit();
    return removed;
}

std::vector<std::pair<std::string, std::string>> LedgerDb::list_kv_prefix(const std::string& prefix) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<std::pair<std::string, std::string>> out;
    if (!db_ || prefix.empty()) return out;
    // exact BYTE prefix (no LIKE: '_' / '%' in a key are literals here; BLOB substr counts bytes), ordered by key
    SqliteStmt st =
        db_->prepare("SELECT key, value FROM kv_store WHERE substr(CAST(key AS BLOB), 1, ?) = CAST(? AS BLOB) ORDER BY key");
    st.bind(1, static_cast<std::int64_t>(prefix.size())).bind_text(2, prefix);
    while (st.step()) out.emplace_back(st.col_text(0), st.col_text(1));
    return out;
}

codec::Json LedgerDb::account_settings_raw() {
    const auto raw = get_kv("account_settings");
    if (!raw) return codec::Json::object();
    auto j = codec::Json::parse(*raw, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        // D06-P1-3: fail closed on corrupt account_settings KV (never silently turn off kill_switch or wipe settings)
        throw codec::CodecError("account_settings KV row is corrupt JSON in " + utf8_path(path_));
    }
    return j;
}

bool LedgerDb::kill_switch_flag() {
    const codec::Json a = account_settings_raw();
    const auto it = a.find("kill_switch");
    if (it == a.end()) return false;
    // Python bool(parsed["kill_switch"]): truthiness of any JSON value
    if (it->is_boolean()) return it->get<bool>();
    if (it->is_number_integer()) return it->get<std::int64_t>() != 0;
    if (it->is_number_float()) {  // bool(0.0) is False; compared textually (no binary float outside codec_*)
        const std::string s = it->dump();
        return s != "0.0" && s != "-0.0";
    }
    if (it->is_string()) return !it->get_ref<const std::string&>().empty();
    if (it->is_null()) return false;
    return !it->empty();
}

bool LedgerDb::set_kill_switch_only(bool enabled, const std::string& now_iso) {
    require_writable("set_kill_switch_only");
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SqliteTx tx(db());
    codec::Json payload = account_settings_raw();
    payload["kill_switch"] = enabled;
    payload["broker_type"] = std::string(core::to_string(mode_));
    payload["shioaji_simulation"] = codec::is_shioaji_sim_account(mode_);
    db_->prepare(kUpsertKv).bind_text(1, "account_settings").bind_text(2, codec::python_json_dumps(payload)).bind_text(3, now_iso).run();
    tx.commit();
    return enabled;
}

// -------------------------------------------------------------------------------------------------------- pools
bool LedgerDb::is_unfunded_blank_shioaji_sim(const AccountPools& p) {
    if (!codec::is_shioaji_sim_account(mode_) || p.balance_confirmed == true) return false;
    const Money cent = Money::from_raw(100);
    const auto abs_m = [](Money m) { return m.is_negative() ? -m : m; };
    if (abs_m(p.broker_cash_usd) > cent || abs_m(p.sgov_parked_usd) > cent || abs_m(p.skimmed_cash_pool_usd) > cent) {
        return false;
    }
    if (abs_m(p.emergency_cash_usd) > cent && abs_m(p.emergency_cash_usd - Money::from_units(23'127)) > cent) return false;
    if (!db_) return true;
    for (const auto t : {"bots", "pending_signals", "orders", "order_fills", "cashflow_ledger", "manual_positions",
                         "manual_realized_pnl", "compensation_queue", "custom_etfs"}) {
        SqliteStmt st = db_->prepare(std::string("SELECT 1 FROM ") + t + " LIMIT 1");
        if (st.step()) return false;
    }
    return true;
}

AccountPools LedgerDb::load_or_init_pools(const std::string& now_iso) {
    const auto raw = get_kv("pools");
    AccountPools pools;
    if (!raw) {
        pools = codec::default_pools_for_account(mode_);
    } else {
        pools = codec::pools_from_text(*raw);
        if (!is_unfunded_blank_shioaji_sim(pools)) return pools;
        const AccountPools seed = codec::default_pools_for_account(mode_);
        pools.version = std::max<std::int64_t>(pools.version, 1) + 1;
        pools.total_capital_usd = seed.total_capital_usd;
        pools.emergency_cash_usd = seed.emergency_cash_usd;
        pools.broker_cash_usd = seed.broker_cash_usd;
        pools.balance_confirmed = true;
    }
    if (!read_only() && db_) {
        db_->prepare(kUpsertKv).bind_text(1, "pools").bind_text(2, codec::pools_to_text(pools)).bind_text(3, now_iso).run();
    }
    return pools;
}

AccountPools LedgerDb::get_pools(const std::string& now_iso) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (read_only() || !db_) return load_or_init_pools(now_iso);
    // M5 hot path: skip BEGIN IMMEDIATE write tx once pools are already initialized in kv_store.
    if (const auto raw = get_kv("pools")) {
        AccountPools pools = codec::pools_from_text(*raw);
        if (!is_unfunded_blank_shioaji_sim(pools)) return pools;
    }
    SqliteTx tx(*db_);
    AccountPools p = load_or_init_pools(now_iso);
    tx.commit();
    return p;
}

AccountPools LedgerDb::save_pools(AccountPools pools, std::optional<std::int64_t> expected_version,
                                  std::optional<bool> confirm_balance, const std::string& now_iso) {
    require_writable("save_pools");
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SqliteTx tx(db());
    const auto raw = get_kv("pools");
    const std::optional<AccountPools> cur = raw ? std::optional<AccountPools>(codec::pools_from_text(*raw)) : std::nullopt;
    if (expected_version) {
        const std::int64_t cur_ver = cur ? cur->version : 1;
        if (cur_ver != *expected_version) {
            throw std::invalid_argument("資金池已被成交或同步更新（版本 " + std::to_string(cur_ver) + " != " +
                                        std::to_string(*expected_version) + "），請重新整理後再修改");
        }
    }
    if (confirm_balance == true) {
        pools.balance_confirmed = true;
    } else if (confirm_balance == false) {
        pools.balance_confirmed = false;
    } else if (!codec::is_simulation_account(mode_) && !pools.balance_confirmed.has_value()) {
        if (codec::is_pools_unconfirmed(cur ? *cur : pools, false)) pools.balance_confirmed = false;
    }
    pools.version = std::max<std::int64_t>(pools.version, 1) + 1;
    db_->prepare(kUpsertKv).bind_text(1, "pools").bind_text(2, codec::pools_to_text(pools)).bind_text(3, now_iso).run();
    tx.commit();
    return pools;
}

// --------------------------------------------------------------------------------------------------------- bots
std::vector<BotConfig> LedgerDb::list_bots() {
    return query_models<BotConfig>("SELECT data FROM bots ORDER BY created_at DESC", {}, codec::decode_bot);
}

BotConfig LedgerDb::decode_bot_cached(const std::string& id, std::string text) {
    if (const auto it = bot_memo_.find(id); it != bot_memo_.end() && it->second.first == text) return it->second.second;
    BotConfig b = codec::bot_from_text(text);  // a corrupt row throws: nothing is memoized
    bot_memo_[id] = std::make_pair(std::move(text), b);
    return b;
}

SafeList<BotConfig> LedgerDb::list_bots_safe() {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SafeList<BotConfig> out;
    if (!db_) return out;
    SqliteStmt st = db_->prepare("SELECT id, symbol, status, data FROM bots ORDER BY created_at DESC");
    while (st.step()) {
        const std::string id = st.col_text(0);
        try {
            out.valid.push_back(decode_bot_cached(id, st.col_text(3)));
        } catch (const std::exception& e) {
            bot_memo_.erase(id);
            out.corrupt.push_back({"bots", id, st.col_text(1), st.col_text(2), e.what()});
        }
    }
    return out;
}

std::optional<BotConfig> LedgerDb::get_bot(const std::string& id) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return std::nullopt;
    SqliteStmt st = db_->prepare("SELECT data FROM bots WHERE id = ?");
    st.bind_text(1, id);
    if (!st.step()) return std::nullopt;
    return decode_bot_cached(id, st.col_text(0));  // throws on a corrupt row, exactly like the uncached decode
}

BotConfig LedgerDb::save_bot(BotConfig bot, const std::string& now_iso) {
    require_writable("save_bot");
    if (bot.created_at.empty()) bot.created_at = now_iso;
    bot.updated_at = now_iso;
    std::string data = codec::bot_to_text(bot);
    BotConfig decoded = codec::bot_from_text(data);  // never persist a row our Pydantic mirror would reject
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SqliteTx tx(db());
    db_->prepare("INSERT INTO bots(id, symbol, status, data, created_at, updated_at) VALUES (?, ?, ?, ?, ?, ?) "
                 "ON CONFLICT(id) DO UPDATE SET symbol = excluded.symbol, status = excluded.status, "
                 "data = excluded.data, updated_at = excluded.updated_at")
        .bind_text(1, bot.id)
        .bind_text(2, bot.symbol)
        .bind_text(3, core::to_string(bot.status))
        .bind_text(4, data)
        .bind_text(5, bot.created_at)
        .bind_text(6, bot.updated_at)
        .run();
    tx.commit();
    // M5: the validation decode IS what the next read of this exact text returns (memo keyed by the text, so a row
    // rolled back by an enclosing transaction is simply decoded again on read)
    bot_memo_[bot.id] = std::make_pair(std::move(data), std::move(decoded));
    return bot;
}

bool LedgerDb::delete_bot(const std::string& id) {
    require_writable("delete_bot");
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SqliteTx tx(db());
    db_->prepare("DELETE FROM bots WHERE id = ?").bind_text(1, id).run();
    const bool removed = db_->changes() > 0;
    tx.commit();
    bot_memo_.erase(id);
    return removed;
}

// ---------------------------------------------------------------------------------------------- pending signals
std::vector<PendingSignal> LedgerDb::list_signals(const std::optional<std::string>& status) {
    if (status && !status->empty()) {
        return query_models<PendingSignal>(
            "SELECT data FROM pending_signals WHERE status = ? ORDER BY created_at DESC", {*status}, codec::decode_signal);
    }
    return query_models<PendingSignal>("SELECT data FROM pending_signals ORDER BY created_at DESC LIMIT 100", {},
                                       codec::decode_signal);
}

PendingSignal LedgerDb::save_signal(const PendingSignal& s) {
    require_writable("save_signal");
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SqliteTx tx(db());
    db_->prepare("INSERT INTO pending_signals(id, bot_id, status, data, created_at) VALUES (?, ?, ?, ?, ?) "
                 "ON CONFLICT(id) DO UPDATE SET status = excluded.status, data = excluded.data")
        .bind_text(1, s.id)
        .bind_text(2, s.bot_id)
        .bind_text(3, enum_name(s.status))
        .bind_text(4, codec::dump_json(codec::encode_signal(s)))
        .bind_text(5, s.created_at)
        .run();
    tx.commit();
    return s;
}

std::int64_t LedgerDb::expire_legacy_pending_signals(const std::string& now_iso) {
    require_writable("expire_legacy_pending_signals");
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SqliteTx tx(db());
    std::vector<std::pair<std::string, std::string>> rows;
    {
        SqliteStmt st = db_->prepare("SELECT id, data FROM pending_signals WHERE status = 'pending'");
        while (st.step()) rows.emplace_back(st.col_text(0), st.col_text(1));
    }
    for (auto& [id, data] : rows) {
        auto j = codec::Json::parse(data, nullptr, false);
        if (!j.is_discarded() && j.is_object()) {  // unreadable rows are expired as-is (Python parity)
            j["status"] = "expired";
            j["resolved_at"] = now_iso;
            data = codec::python_json_dumps(j);
        }
        db_->prepare("UPDATE pending_signals SET status = 'expired', data = ? WHERE id = ?").bind_text(1, data).bind_text(2, id).run();
    }
    tx.commit();
    return static_cast<std::int64_t>(rows.size());
}

SafeList<OrderRecord> LedgerDb::query_orders_safe(const std::string& sql, const std::vector<std::string>& params) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SafeList<OrderRecord> out;
    if (!db_) return out;
    SqliteStmt st = db_->prepare(sql);
    for (std::size_t i = 0; i < params.size(); ++i) st.bind_text(static_cast<int>(i + 1), params[i]);
    while (st.step()) {
        const std::string id = st.col_text(0);
        try {
            out.valid.push_back(codec::decode_order(codec::parse_json(st.col_text(3))));
        } catch (const std::exception& e) {
            out.corrupt.push_back({"orders", id, st.col_text(1), st.col_text(2), e.what()});
        }
    }
    return out;
}

// ------------------------------------------------------------------------------------------------------ orders
namespace {
// LIMIT applies only to the recent window. One predicate also returns unresolved
// history, with each order appearing once even when it belongs to both sets.
const std::string kOrderWindow =
    " FROM orders WHERE id IN (SELECT id FROM orders ORDER BY created_at DESC, rowid DESC LIMIT ?) "
    "OR status IN (" + std::string(kReservedStatuses) + ") "
    "OR (CASE WHEN json_valid(data) THEN json_extract(data, '$.tentative_fill_price') END) IN (1,'true') "
    "ORDER BY created_at DESC, rowid DESC";
}

std::vector<OrderRecord> LedgerDb::list_orders(std::int64_t limit) {
    return list_recent_and_unresolved_orders(limit);
}

std::vector<OrderRecord> LedgerDb::list_recent_and_unresolved_orders(std::int64_t limit) {
    return query_models<OrderRecord>(std::string("SELECT data") + kOrderWindow,
                                     {std::to_string(limit)}, codec::decode_order);
}

SafeList<OrderRecord> LedgerDb::list_orders_safe(std::int64_t limit) {
    return query_orders_safe(std::string("SELECT id, symbol, status, data") + kOrderWindow, {std::to_string(limit)});
}

std::vector<OrderRecord> LedgerDb::list_open_orders() {
    return query_models<OrderRecord>(std::string("SELECT data FROM orders WHERE status IN (") + kOpenStatuses +
                                         ") ORDER BY created_at ASC",
                                     {}, codec::decode_order);
}

SafeList<OrderRecord> LedgerDb::list_open_orders_safe() {
    return query_orders_safe(
        std::string("SELECT id, symbol, status, data FROM orders WHERE status IN (") + kOpenStatuses + ") ORDER BY created_at ASC", {});
}

namespace {
std::string reserved_filter(bool include_unbooked) {
    // Either cumulative observation can retain a terminal order. Invalid observations must retain the lock.
    static const std::string base = std::string(" FROM orders WHERE status IN (") + kReservedStatuses + ")";
    static const std::string exposure = base + R"sql(
        OR id IN (
            SELECT o.id FROM kv_store k JOIN orders o ON o.id = substr(k.key, instr(k.key, ':') + 1)
            WHERE (k.key GLOB 'cancel_observed_qty:*' OR k.key GLOB 'cancel_observed_qty_e8:*')
              AND o.status IN ('cancelled','expired','rejected','filled')
              AND CASE WHEN k.value IS NULL OR k.value = '' OR k.value GLOB '*[^0-9]*' THEN 1
                       WHEN json_valid(o.data) THEN
                    CAST(k.value AS INTEGER) > COALESCE(CAST(json_extract(o.data, '$.filled_quantity') AS INTEGER), 0)
                        * CASE WHEN k.key GLOB 'cancel_observed_qty_e8:*' THEN )sql" +
        std::to_string(core::Ratio::kScale) + " ELSE 1 END ELSE 1 END)";
    return (include_unbooked ? exposure : base) + " ORDER BY created_at ASC";
}
}  // namespace

std::vector<OrderRecord> LedgerDb::list_reserved_orders(bool include_unbooked) {
    return query_models<OrderRecord>("SELECT data" + reserved_filter(include_unbooked), {}, codec::decode_order);
}

SafeList<OrderRecord> LedgerDb::list_reserved_orders_safe(bool include_unbooked) {
    return query_orders_safe("SELECT id, symbol, status, data" + reserved_filter(include_unbooked), {});
}

std::vector<OrderRecord> LedgerDb::list_needs_review_orders(const std::optional<std::string>& bot_id) {
    if (bot_id && !bot_id->empty()) {
        return query_models<OrderRecord>(
            "SELECT data FROM orders WHERE status = 'needs_review' AND bot_id = ? ORDER BY created_at ASC", {*bot_id},
            codec::decode_order);
    }
    return query_models<OrderRecord>("SELECT data FROM orders WHERE status = 'needs_review' ORDER BY created_at ASC",
                                     {}, codec::decode_order);
}

SafeList<OrderRecord> LedgerDb::list_needs_review_orders_safe(const std::optional<std::string>& bot_id) {
    if (bot_id && !bot_id->empty()) {
        return query_orders_safe(
            "SELECT id, symbol, status, data FROM orders WHERE status = 'needs_review' AND bot_id = ? ORDER BY created_at ASC", {*bot_id});
    }
    return query_orders_safe("SELECT id, symbol, status, data FROM orders WHERE status = 'needs_review' ORDER BY created_at ASC", {});
}

namespace {
std::optional<OrderRecord> first(std::vector<OrderRecord> v) {
    return v.empty() ? std::nullopt : std::optional<OrderRecord>(std::move(v.front()));
}
}  // namespace

std::optional<OrderRecord> LedgerDb::get_order_by_id(const std::string& id) {
    if (id.empty()) return std::nullopt;
    return first(query_models<OrderRecord>("SELECT data FROM orders WHERE id = ? LIMIT 1", {id}, codec::decode_order));
}

std::optional<OrderRecord> LedgerDb::get_order_by_broker_id(const std::string& broker_order_id) {
    if (broker_order_id.empty()) return std::nullopt;
    return first(query_models<OrderRecord>(
        "SELECT data FROM orders WHERE broker_order_id = ? ORDER BY created_at DESC, rowid DESC LIMIT 1",
        {broker_order_id}, codec::decode_order));
}

std::vector<OrderRecord> LedgerDb::list_orders_by_broker_id(const std::string& broker_order_id) {
    if (broker_order_id.empty()) return {};
    return query_models<OrderRecord>(
        "SELECT data FROM orders WHERE broker_order_id = ? ORDER BY created_at DESC, rowid DESC",
        {broker_order_id}, codec::decode_order);
}

std::optional<OrderRecord> LedgerDb::find_order_by_comp_id(const std::string& comp_id) {
    if (comp_id.empty()) return std::nullopt;
    return first(query_models<OrderRecord>("SELECT data FROM orders WHERE comp_id = ? ORDER BY created_at DESC LIMIT 1",
                                           {comp_id}, codec::decode_order));
}

std::optional<OrderRecord> LedgerDb::find_order_by_idempotency_key(const std::string& key) {
    const std::string clean(core::text::py_strip(key));
    if (clean.empty()) return std::nullopt;
    // D06-P1-4 + V-P1-11: CASE WHEN json_valid(data) guarantees sqlite3 never calls json_extract on malformed JSON
    // regardless of query-planner conjunct ordering, while preserving exact Python/C++ orders schema parity.
    return first(query_models<OrderRecord>(
        "SELECT data FROM orders WHERE (CASE WHEN json_valid(data) THEN json_extract(data, '$.idempotency_key') END) = ? "
        "ORDER BY created_at DESC LIMIT 1",
        {clean}, codec::decode_order));
}

OrderRecord LedgerDb::save_order(const OrderRecord& o, bool keep_deferred_t1) {
    require_writable("save_order");
    const std::string data = codec::order_to_text(o);
    (void)codec::order_from_text(data);
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SqliteTx tx(db());
    SqliteStmt st = db_->prepare(
        "INSERT INTO orders(id, broker_order_id, bot_id, comp_id, symbol, status, notional_usd, data, created_at) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?) "
        "ON CONFLICT(id) DO UPDATE SET broker_order_id = excluded.broker_order_id, comp_id = excluded.comp_id, "
        "status = excluded.status, notional_usd = excluded.notional_usd, data = excluded.data");
    st.bind_text(1, o.id).bind_text(2, o.broker_order_id).bind_opt_text(3, o.bot_id).bind_opt_text(4, o.comp_id);
    st.bind_text(5, o.symbol).bind_text(6, core::to_string(o.status));
    codec::bind_real(st, 7, o.notional_usd.raw(), Money::kDecimals);
    st.bind_text(8, data).bind_text(9, o.created_at).run();
    if (!keep_deferred_t1 && o.leg_type == LegType::ManualBot && o.action == core::Action::Sell &&
        (o.user_cancel_requested || o.cancel_attempts || o.status == core::OrderStatus::CancelPending ||
         o.status == core::OrderStatus::Cancelled || o.status == core::OrderStatus::Rejected || o.status == core::OrderStatus::Expired))
        delete_kv("deferred_t1_plan:" + o.id);
    tx.commit();
    return o;
}

bool LedgerDb::delete_order(const std::string& id) {
    require_writable("delete_order");
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SqliteTx tx(db());
    db_->prepare("DELETE FROM orders WHERE id = ? AND status = 'pending_submit'").bind_text(1, id).run();
    const bool removed = db_->changes() > 0;
    if (removed) delete_kv("deferred_t1_plan:" + id);
    tx.commit();
    return removed;
}

bool LedgerDb::record_order_fill(const OrderFill& f) {
    require_writable("record_order_fill");
    if (f.fee_usd.is_negative()) throw std::invalid_argument("fee_usd must be >= 0");
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SqliteTx tx(db());
    SqliteStmt st = db_->prepare(
        "INSERT INTO order_fills(id, order_id, broker_order_id, symbol, action, delta_qty, cum_filled_qty, "
        "fill_price, notional_usd, fee_usd, created_at, owned_qty, excess_qty, excess_cash_delta, deal_seq) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?) "
        "ON CONFLICT(order_id, cum_filled_qty) DO NOTHING");
    st.bind_text(1, f.id.empty() ? "fill-" + random_hex(10) : f.id).bind_text(2, f.order_id);
    st.bind_text(3, f.broker_order_id).bind_text(4, f.symbol).bind_text(5, f.action);
    st.bind(6, f.delta_qty.count()).bind(7, f.cum_filled_qty.count());
    codec::bind_real(st, 8, f.fill_price.raw(), Px::kDecimals);  // round(fill_price, 4): Px is exact at 4 dp
    codec::bind_real(st, 9, core::round_to(f.notional_usd, 2, core::Round::HalfEven).raw(), Money::kDecimals);
    codec::bind_real(st, 10, core::round_to(f.fee_usd, 2, core::Round::HalfEven).raw(), Money::kDecimals);
    bind_attribution(st, 12, f);
    st.bind_opt_text(15, f.deal_seq && !f.deal_seq->empty() ? f.deal_seq : std::nullopt);
    st.bind_text(11, f.created_at).run();
    const bool inserted = db_->changes() == 1;
    if (!inserted && !db_->prepare("SELECT 1 FROM order_fills WHERE order_id=? AND cum_filled_qty=?")
                           .bind_text(1, f.order_id).bind(2, f.cum_filled_qty.count()).step())
        throw SqliteError(SQLITE_CONSTRAINT, "Fill insert did not write an execution");
    tx.commit();
    return inserted;
}

std::vector<OrderFill> LedgerDb::list_order_fills(const std::string& order_id) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<OrderFill> out;
    if (!db_) return out;
    SqliteStmt st = db_->prepare(
        "SELECT id, order_id, broker_order_id, symbol, action, delta_qty, cum_filled_qty, fill_price, notional_usd, "
        "fee_usd, created_at" + attribution_columns(*db_) +
        " FROM order_fills WHERE order_id = ? ORDER BY cum_filled_qty ASC, rowid ASC");
    st.bind_text(1, order_id);
    while (st.step()) {
        OrderFill f{st.col_text(0), st.col_text(1), st.col_text(2), st.col_text(3), st.col_text(4),
                    Shares::of(st.col_int(5)), Shares::of(st.col_int(6)),
                    Px::from_raw(codec::column_real(st, 7, Px::kDecimals, "order_fills.fill_price")),
                    Money::from_raw(codec::column_real(st, 8, Money::kDecimals, "order_fills.notional_usd")),
                    read_fill_fee(st, 9), st.col_text(10)};
        read_attribution(st, 11, f);
        out.push_back(std::move(f));
    }
    return out;
}

Money LedgerDb::monthly_traded_volume(const std::string& ym_in, const std::optional<std::string>& exclude,
                                      const std::optional<std::string>& as_of_order_id) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    Money total;
    if (!db_) return total;
    const bool has_as_of = as_of_order_id.has_value() && !as_of_order_id->empty();
    std::string ym = ym_in;
    std::optional<std::string> ref_ts;
    if (has_as_of) {
        const auto fills = list_order_fills(*as_of_order_id);
        if (!fills.empty()) {
            ym = fills.front().created_at.substr(0, 7);
            for (const auto& row : monthly_fee_slices(ym)) {
                if (row.fill_id == fills.front().id) break;
                if (row.order_id != exclude.value_or("")) total += row.gross;
            }
            return core::round_to(total, 2, core::Round::HalfEven);
        }
        auto q = db_->prepare("SELECT created_at FROM orders WHERE id = ?");
        q.bind_text(1, *as_of_order_id);
        if (q.step() && !q.col_text(0).empty()) {
            ref_ts = q.col_text(0);
            if (ref_ts->size() >= 7) ym = ref_ts->substr(0, 7);
        }
    }
    // M5: the exact memo (see VolumeMemo) - only outside a transaction and without point-in-time filter
    const bool memo_ok = !db_->in_transaction() && !has_as_of;
    std::int64_t changes = -1;
    std::int64_t version = -1;
    if (memo_ok) {
        changes = static_cast<std::int64_t>(sqlite3_total_changes64(db_->handle()));
        SqliteStmt dv = db_->prepare("PRAGMA data_version");
        version = dv.step() ? dv.col_int(0) : -1;
        if (volume_memo_ && volume_memo_->changes == changes && volume_memo_->data_version == version &&
            volume_memo_->year_month == ym && volume_memo_->exclude == exclude) {
            return volume_memo_->total;
        }
    }
    const std::string ex = exclude.value_or("");
    const bool has_ex = exclude.has_value() && !ex.empty();
    {
        std::string fills_sql = "SELECT notional_usd FROM order_fills WHERE substr(created_at, 1, 7) = ?";
        if (has_ex) fills_sql += " AND order_id != ?";
        if (ref_ts) {
            fills_sql += " AND created_at < ?";
        }
        SqliteStmt st = db_->prepare(fills_sql);
        int idx = 1;
        st.bind_text(idx++, ym);
        if (has_ex) st.bind_text(idx++, ex);
        if (ref_ts) {
            st.bind_text(idx++, *ref_ts);
        }
        while (st.step()) total += Money::from_raw(codec::column_real(st, 0, Money::kDecimals, "notional_usd"));
    }
    {
        std::string legacy_sql =
            "SELECT notional_usd FROM orders WHERE status IN ('filled', 'partially_filled') AND "
            "substr(created_at, 1, 7) = ?";
        if (has_ex) legacy_sql += " AND id != ?";
        if (ref_ts) legacy_sql += " AND created_at < ?";
        legacy_sql += " AND id NOT IN (SELECT DISTINCT order_id FROM order_fills)";
        SqliteStmt st = db_->prepare(legacy_sql);
        int idx = 1;
        st.bind_text(idx++, ym);
        if (has_ex) st.bind_text(idx++, ex);
        if (ref_ts) st.bind_text(idx++, *ref_ts);
        while (st.step()) total += Money::from_raw(codec::column_real(st, 0, Money::kDecimals, "notional_usd"));
    }
    total = core::round_to(total, 2, core::Round::HalfEven);
    if (memo_ok && version >= 0) volume_memo_ = VolumeMemo{changes, version, ym, exclude, total};
    return total;
}

}  // namespace gt::storage

namespace gt::storage {
// query_models is used by ledger_db_more.cpp too.
template std::vector<CashflowEntry> LedgerDb::query_models<CashflowEntry>(const std::string&, const std::vector<std::string>&,
                                                                          CashflowEntry (*)(const codec::Json&));
template std::vector<ManualPosition> LedgerDb::query_models<ManualPosition>(const std::string&,
                                                                            const std::vector<std::string>&,
                                                                            ManualPosition (*)(const codec::Json&));
template std::vector<QueuedCompensationOrder> LedgerDb::query_models<QueuedCompensationOrder>(
    const std::string&, const std::vector<std::string>&, QueuedCompensationOrder (*)(const codec::Json&));
template std::vector<CustomEtf> LedgerDb::query_models<CustomEtf>(const std::string&, const std::vector<std::string>&,
                                                                  CustomEtf (*)(const codec::Json&));
}  // namespace gt::storage
