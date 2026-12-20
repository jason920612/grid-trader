// GridTrader route C - one account ledger grid_trader_{account}.db, a port of the per-account half of
// backend/database.py `Database` (same SQL, same ordering, same LIMITs, same JSON payloads):
//
//   kv_store (pools, account_settings, idem:*, archived_custom_etf_realized_pnl_usd, ...), bots, pending_signals,
//   orders, order_fills (UNIQUE(order_id, cum_filled_qty) dedupe), cashflow_ledger, manual_positions,
//   manual_realized_pnl, compensation_queue, custom_etfs.
//
// Rules carried over verbatim:
//   * simulated starting cash is an ALLOW-LIST (paper, shioaji_sim, paper_tw, shioaji_tw_sim); any other account
//     starts at 0 / unconfirmed (default_pools_for_account), and a blank never-traded Shioaji SIMULATION ledger
//     is funded once (_is_unfunded_blank_shioaji_sim);
//   * list_compensation_orders(status = none) returns EVERY active row (queued / processing / legacy resting_limit)
//     untruncated, followed by the latest `limit` finished rows (red-team P1-17);
//   * legacy migrations: semi_auto -> full_auto and pending_approval unlock happen on decode (codec_bot/comp);
//     resting_limit -> queued is migrate_legacy_resting_compensations() (evaluate_resting_compensation_orders).
//
// Read-only instances (OpenMode::ReadOnly) never create, migrate or write: a missing file reads as an empty account
// and get_pools() returns the account default without persisting it.  Every write method throws in that mode.
#pragma once

#include "core/enums.hpp"
#include "storage/codec_common.hpp"
#include "storage/domain_models.hpp"
#include "storage/sqlite.hpp"

#include <chrono>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace gt::storage {

enum class OpenMode : std::uint8_t { ReadWrite, ReadOnly };

struct CorruptRow {
    std::string table;
    std::string id;
    std::string label;  // symbol / ticker
    std::string status;
    std::string error;
};

template <class T>
struct SafeList {
    std::vector<T> valid;
    std::vector<CorruptRow> corrupt;
};

struct PortfolioSnapshot {
    AccountPools pools;
    SafeList<BotConfig> bots;
    SafeList<ManualPosition> manual_positions;
    SafeList<CustomEtf> custom_etfs;
};

class ReadOnlyViolation : public std::logic_error {
public:
    using std::logic_error::logic_error;
};

class LedgerDb {
public:
    // database.py _ledger_path_for: "{stem}_{mode}{suffix}" next to the config DB.
    static std::filesystem::path path_for(const std::filesystem::path& config_db_path, core::BrokerType mode);

    LedgerDb(std::filesystem::path path, core::BrokerType mode, OpenMode open_mode = OpenMode::ReadWrite,
             int busy_timeout_ms = 8000);

    using Mutex = std::recursive_timed_mutex;
    [[nodiscard]] core::BrokerType mode() const noexcept { return mode_; }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
    [[nodiscard]] bool available() const noexcept { return db_.has_value(); }
    [[nodiscard]] bool read_only() const noexcept { return open_mode_ == OpenMode::ReadOnly; }
    // R7-30 + R8-25: acquire LedgerDb::mutex_ non-blockingly and hold across bounded read (zero TOCTOU race!).
    [[nodiscard]] std::unique_lock<Mutex> try_lock_guard() noexcept {
        return std::unique_lock<Mutex>(mutex_, std::try_to_lock);
    }
    [[nodiscard]] std::unique_lock<Mutex> try_lock_for_guard(std::int64_t timeout_ms) noexcept {
        if (timeout_ms <= 0) return try_lock_guard();
        return std::unique_lock<Mutex>(mutex_, std::chrono::milliseconds(timeout_ms));
    }
    [[nodiscard]] bool try_lock_available() noexcept {
        auto lk = try_lock_guard();
        return lk.owns_lock();
    }
    SqliteDb& db();  // throws when !available()
    [[nodiscard]] LedgerStamp mutation_stamp();
    void checkpoint();

    // Red-team P1-6: one atomic multi-step write.  fn() runs under the ledger lock inside ONE `BEGIN IMMEDIATE`
    // transaction; every LedgerDb method it calls joins that transaction (reentrant SqliteTx, no second BEGIN).
    // Commit when fn returns; ANY exception (or a nested scope that ended without commit) rolls back everything,
    // e.g. a fill settlement (fill + order + pools + bot + idempotency) lands completely or not at all.
    template <class F>
    decltype(auto) atomic(F&& fn) {
        require_writable("atomic");
        const std::lock_guard<Mutex> lock(mutex_);
        return db().atomic(std::forward<F>(fn), TxMode::Immediate);
    }

    // ------------------------------------------------------------------------------------------- kv / settings
    std::optional<std::string> get_kv(const std::string& key);
    std::optional<std::pair<std::string, std::string>> get_kv_with_updated_at(const std::string& key);
    void set_kv(const std::string& key, const std::string& value, const std::string& now_iso);
    // M5-Fix: engine-private bookkeeping keys (never read by the Python backend).  delete_kv: true when a row was removed.
    bool delete_kv(const std::string& key);
    std::vector<std::pair<std::string, std::string>> list_kv_prefix(const std::string& prefix);  // (key, value), by key
    codec::Json account_settings_raw();  // kv 'account_settings' as an object ({} when absent / unreadable)
    bool kill_switch_flag();             // get_kill_switch_flag
    bool set_kill_switch_only(bool enabled, const std::string& now_iso);

    // ------------------------------------------------------------------------------------------------- pools
    AccountPools get_pools(const std::string& now_iso);
    AccountPools save_pools(AccountPools pools, std::optional<std::int64_t> expected_version,
                            std::optional<bool> confirm_balance, const std::string& now_iso);

    // -------------------------------------------------------------------------------------------------- bots
    std::vector<BotConfig> list_bots();
    SafeList<BotConfig> list_bots_safe();
    std::optional<BotConfig> get_bot(const std::string& id);
    BotConfig save_bot(BotConfig bot, const std::string& now_iso);
    bool delete_bot(const std::string& id);

    // --------------------------------------------------------------------------------------- pending signals
    std::vector<PendingSignal> list_signals(const std::optional<std::string>& status = {});
    PendingSignal save_signal(const PendingSignal& s);
    std::int64_t expire_legacy_pending_signals(const std::string& now_iso);

    // ------------------------------------------------------------------------------------------------ orders
    std::vector<OrderRecord> list_orders(std::int64_t limit = 200);
    // The history limit never excludes reserved orders or unconfirmed executions.
    std::vector<OrderRecord> list_recent_and_unresolved_orders(std::int64_t limit = 200);
    SafeList<OrderRecord> list_orders_safe(std::int64_t limit = 200);
    std::vector<OrderRecord> list_open_orders();
    SafeList<OrderRecord> list_open_orders_safe();
    // Only cash/share calculations include terminal reports awaiting settlement in the local ledger.
    std::vector<OrderRecord> list_reserved_orders(bool include_unbooked = false);
    SafeList<OrderRecord> list_reserved_orders_safe(bool include_unbooked = false);
    std::vector<OrderRecord> list_needs_review_orders(const std::optional<std::string>& bot_id = {});
    SafeList<OrderRecord> list_needs_review_orders_safe(const std::optional<std::string>& bot_id = {});
    std::optional<OrderRecord> get_order_by_id(const std::string& id);
    std::optional<OrderRecord> get_order_by_broker_id(const std::string& broker_order_id);
    std::vector<OrderRecord> list_orders_by_broker_id(const std::string& broker_order_id);
    std::optional<OrderRecord> find_order_by_comp_id(const std::string& comp_id);
    std::optional<OrderRecord> find_order_by_idempotency_key(const std::string& key);
    OrderRecord save_order(const OrderRecord& o, bool keep_deferred_t1 = false);
    bool delete_order(const std::string& id);  // pending_submit only
    bool record_order_fill(const OrderFill& f);  // false when (order_id, cum_filled_qty) was already settled
    std::vector<OrderFill> list_order_fills(const std::string& order_id);
    struct FeeSlice {
        std::string order_id, fill_id;
        Money gross;
        std::string created_at;
        std::optional<std::string> deal_seq{};
    };
    std::vector<FeeSlice> monthly_fee_slices(const std::string& year_month);
    Money monthly_traded_volume(const std::string& year_month, const std::optional<std::string>& exclude_order_id = {},
                                const std::optional<std::string>& as_of_order_id = {});

    // ------------------------------------------------------------------------------------ cashflow / manual
    std::vector<CashflowEntry> list_ledger(std::int64_t limit = 200);
    std::int64_t max_ledger_rowid();
    std::vector<CashflowEntry> list_ledger_after_rowid(std::int64_t after_rowid);
    CashflowEntry save_ledger_entry(const CashflowEntry& e);
    std::vector<ManualPosition> list_manual_positions();
    SafeList<ManualPosition> list_manual_positions_safe();
    std::optional<ManualPosition> get_manual_position(const std::string& symbol);
    ManualPosition save_manual_position(ManualPosition p, const std::string& now_iso);
    void delete_manual_position(const std::string& symbol);
    ManualRealizedPnl save_manual_realized_pnl(const ManualRealizedPnl& e);
    void restate_manual_sales(const std::vector<ManualRealizedPnl>& sales);
    Money total_manual_realized_pnl();
    Money archived_custom_etf_realized_pnl();

    // ------------------------------------------------------------------------------------ compensation queue
    std::vector<QueuedCompensationOrder> list_compensation_orders_by_basket(const std::string& basket_id);
    std::vector<QueuedCompensationOrder> list_compensation_orders(const std::optional<std::string>& status = {},
                                                                  std::int64_t limit = 100);
    SafeList<QueuedCompensationOrder> list_compensation_orders_safe(const std::optional<std::string>& status = {},
                                                                    std::int64_t limit = 100);
    std::optional<QueuedCompensationOrder> get_compensation_order(const std::string& id);
    bool claim_compensation_order(const std::string& id, core::CompStatus expected);
    QueuedCompensationOrder save_compensation_order(QueuedCompensationOrder c, const std::string& now_iso);
    bool update_compensation_order_if_status(const QueuedCompensationOrder& c, core::CompStatus expected);
    // strategy_engine.evaluate_resting_compensation_orders data migration; returns the migrated rows.
    std::vector<QueuedCompensationOrder> migrate_legacy_resting_compensations(bool paper_broker, core::Market market);

    // ------------------------------------------------------------------------------------------- custom ETFs
    std::vector<CustomEtf> list_custom_etfs();
    SafeList<CustomEtf> list_custom_etfs_safe();
    std::optional<CustomEtf> get_custom_etf(const std::string& id);
    CustomEtf save_custom_etf(CustomEtf e, const std::string& now_iso);
    bool delete_custom_etf(const std::string& id);

    // get_portfolio_valuation_snapshot: pools + bots + manual positions + custom ETFs in ONE transaction.
    // R11-22: non-mutating, single-attempt DEFERRED MVCC snapshot for bounded HTTP reads (never takes BEGIN IMMEDIATE).
    PortfolioSnapshot portfolio_snapshot_readonly(const std::string& now_iso);
    PortfolioSnapshot portfolio_snapshot(const std::string& now_iso);

    // ------------------------------------------------------------------- M4-A engine helpers (ledger_db_engine.cpp)
    // list_orders_needing_sync: reserved statuses + tentative fill price + cancelled / rejected / expired orders
    // with a broker id updated at/after `cutoff_iso` (Python: now - 5 days), oldest first, never truncated.
    std::vector<OrderRecord> list_orders_needing_sync(const std::string& cutoff_iso);
    // One bounded page, with same-day push hints before the rotating cursor.
    std::vector<std::string> filled_broker_ids_on(const std::string& session_day, const std::string& cursor = {},
                                                  const std::set<std::string>& pushed = {});
    SafeList<OrderRecord> list_orders_needing_sync_safe(const std::string& cutoff_iso);
    struct RecentFillRow {
        std::string order_id;
        std::string action;  // upper-case
        Money notional_usd;
        Money fee_usd;
        std::string created_at;
        Shares delta_qty;
        std::string session_date;
        Shares order_qty{};
        std::string fallback_id;  // orders.effective_et_date or submitted_et_date (YYYY-MM-DD), "" when absent
    };
    std::vector<RecentFillRow> list_recent_order_fills(const std::string& since_iso);  // newest first
    struct FillOwnerRow {
        std::string order_id;
        std::string symbol;  // upper-case
        std::string action;
        Shares qty;
        std::string created_at;
        std::optional<std::string> bot_id;
        std::optional<std::string> leg_type;
        std::optional<std::string> custom_etf_id;
        std::string session_date;  // effective_et_date or submitted_et_date (10 chars), "" when absent
    };
    std::vector<FillOwnerRow> list_fills_since(const std::string& since_iso, const std::optional<std::string>& action = {});
    // Spreads the corrected totals over the order's fill chunks (cumulative-difference guarantees every fee chunk >= 0;
    // when explicit per-chunk notionals/fees are supplied from deals[] or confirmed prefix, preserves exact chunk values).
    void adjust_order_fills_for_price_correction(const std::string& order_id, Px new_avg_price,
                                                 Money new_total_notional, Money new_total_fee,
                                                 const std::vector<std::pair<Px, Money>>& per_chunk_override = {},
                                                 const std::vector<Money>& per_chunk_fee_override = {}, bool fee_only = false);
    // R12-11: current highest order_fills rowid for ownership-transfer replay checkpoints.
    [[nodiscard]] std::int64_t max_order_fill_rowid();
    // R8-22: in-place restoration of fill amounts preserving original rowid, broker_order_id & chronological tie-break order.
    bool update_order_fill_amounts(const std::string& fill_id, Px fill_price, Money notional_usd, Money fee_usd);
    enum class OwnerFillScope : std::uint8_t {
        ManualSpot = 0,
        RegularBot = 1,
        CustomEtf = 2,
        EtfBotConstituent = 3,
    };
    struct OwnerFillChronRow {
        std::string fill_id;
        std::string order_id;
        std::string action;  // "BUY" | "SELL"
        Shares delta_qty;
        Money notional_usd;
        Money fee_usd;
        std::optional<std::int64_t> leg_index;
        Shares cum_filled_qty{};  // R8-03: exact per-fill cumulative qty for ClassicGrid per-fill allocation lookup
        std::int64_t rowid{0};    // Structural edit checkpoint, independent of execution order.
        std::string created_at{};
        std::optional<std::string> deal_seq{};
        Px fill_price{};
        Shares reported_qty{};
    };
    // P1-07 + R6-P1-04/05 + R6-P2-01: chronological owner fill stream for exact buy cost, avg_cost & realized P&L replay.
    std::vector<OwnerFillChronRow> list_owner_fills_chronological(const std::string& symbol,
                                                                  const std::optional<std::string>& bot_id,
                                                                  std::optional<std::int64_t> cycle_count = std::nullopt,
                                                                  OwnerFillScope scope = OwnerFillScope::ManualSpot);
    std::int64_t delete_order_fills_above(const std::string& order_id, Shares prev_cum_qty);
    // queued + resting_limit rows of `bot_id` (optionally one side / leg) -> cancelled_user with `note`.
    // M4-C1 custom ETFs (database.py find_orders_by_idempotency_prefix / find_orders_by_comp_id /
    // list_orders_by_etf_basket / add_archived_custom_etf_realized_pnl_usd), oldest first.
    std::vector<OrderRecord> find_orders_by_idempotency_prefix(const std::string& prefix);
    std::vector<OrderRecord> find_orders_by_comp_id(const std::string& comp_id);
    std::vector<OrderRecord> list_orders_by_etf_basket(const std::string& basket_id);
    // V-03: untruncated SQL count of later orders (eliminates 200-row LIMIT blindness in reverse_manual_fill)
    std::int64_t count_later_orders(const std::optional<std::string>& bot_id, const std::string& symbol_upper,
                                    const std::string& exclude_order_id, const std::string& since_iso, bool etf_only);
    Money add_archived_custom_etf_realized_pnl(Money delta, const std::string& now_iso);
    std::int64_t cancel_compensation_orders_for_bot(const std::string& bot_id, const std::string& note,
                                                    const std::string& now_iso,
                                                    const std::optional<core::Action>& action = {},
                                                    const std::optional<LegType>& leg_type = {},
                                                    const std::optional<std::int64_t>& leg_index = {});

private:
    void require_writable(const char* op) const;
    AccountPools load_or_init_pools(const std::string& now_iso);
    bool is_unfunded_blank_shioaji_sim(const AccountPools& p);
    template <class T>
    std::vector<T> query_models(const std::string& sql, const std::vector<std::string>& params,
                                T (*decode)(const codec::Json&));
    SafeList<OrderRecord> query_orders_safe(const std::string& sql, const std::vector<std::string>& params);
    // M5 hot path: byte-exact decode memo of bot rows.  codec::bot_from_text is a pure function of the stored JSON,
    // so a row whose text did not change since the last read / save is never decoded again (one tick reads the same
    // bot many times).  Keyed by the EXACT text: a stale entry can never be returned.  Caller holds mutex_.
    BotConfig decode_bot_cached(const std::string& id, std::string text);

    std::filesystem::path path_;
    core::BrokerType mode_;
    OpenMode open_mode_;
    std::optional<SqliteDb> db_;
    Mutex mutex_;
    std::unordered_map<std::string, std::pair<std::string, BotConfig>> bot_memo_;  // id -> {stored JSON, decoded}
    // M5 hot path: monthly_traded_volume scans orders + order_fills and one BUY asks it 3x (reservations, fees, cash
    // gate).  Exact memo keyed on this connection's write counter (sqlite3_total_changes64, bumped by every row write,
    // never reset by a rollback) + PRAGMA data_version (writes of other connections) + the arguments; never consulted
    // or stored inside a transaction (uncommitted rows).
    struct VolumeMemo {
        std::int64_t changes{-1};
        std::int64_t data_version{-1};
        std::string year_month;
        std::optional<std::string> exclude;
        Money total;
    };
    std::optional<VolumeMemo> volume_memo_;
};

}  // namespace gt::storage
