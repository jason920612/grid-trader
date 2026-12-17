// GridTrader route C - M4-A per-account engine context: the dependency hub every spine module works on.
//
// One EngineContext == one account (ledger mode) == the per-account half of StrategyEngine.  It owns the in-memory
// guards (kill switch latch, reject back-off, balance cache, cash-block alerts, yd cache, vanish tracker) and
// references the account's LedgerDb, broker adapter, clock, TWSE calendar and settings provider.  It is NOT
// thread-safe by design: AccountActor runs every command on the account's strand, so all state and DB mutations
// of an account are strictly serialized (the kill latch alone is lock-free / atomic for outside readers).
#pragma once

#include "broker/ibroker.hpp"
#include "core/clock.hpp"
#include "engine/engine_state.hpp"
#include "engine/engine_types.hpp"
#include "engine/kill_switch.hpp"
#include "engine/reject_backoff.hpp"
#include "engine/watcher_index.hpp"
#include "market/calendar_twse.hpp"
#include "market/session_info.hpp"
#include "storage/config_db.hpp"
#include "storage/ledger_db.hpp"

#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace gt::engine {

using SettingsProvider = std::function<storage::AppSettings()>;

struct EngineDeps {
    core::BrokerType account{core::BrokerType::Paper};
    storage::LedgerDb* ledger{nullptr};
    std::shared_ptr<broker::IBroker> broker;
    const core::IClock* clock{nullptr};
    const market::TwseCalendarRegistry* calendar{nullptr};
    SettingsProvider settings;          // fresh AppSettings of THIS account (DataStore::settings_for)
    std::filesystem::path marker_dir;   // kill-latch marker directory ("" = none)
    EventSink on_event;                 // WebSocket broadcast (M4-C)
    NotificationCallback on_notify;     // Telegram (M4-C)
    // M4-B typhoon guard: the shared calendar registry an observed closure is published to (nullptr = the closure
    // is kept in this account's runtime state + ledger only).
    market::TwseCalendarRegistry* calendar_rw{nullptr};
    // M4-C1 custom ETFs: the account market's free market data (split factors for base-price adjustment, long K-bar
    // history).  nullptr = offline: base prices are taken as split-free (the pure-paper sandbox semantics).
    feeds::MarketDataProvider* market_data{nullptr};
    // Shared global config DB for per-market cross-account features (e.g. synced US / TW watchlists).
    storage::ConfigDb* config_db{nullptr};
    // V-P1-12: reports SecretsStore::last_decrypt_failed() so recovery fails CLOSED on corrupt/unreadable secrets.
    std::function<bool()> secrets_decrypt_failed;
};

// FeeBreakdown subset the spine needs, in the ACCOUNT currency (Python *_usd names).
struct FeeQuote {
    Money gross;
    Money commission;
    Money tax;  // TW securities transaction tax / US TAF + SEC
    Money total_fees;
    Money net_settlement;
    Money taf;  // US only (the TAF part of `tax`)
    Money sec;  // US only (the SEC part of `tax`)
};

struct FeeArgs {
    std::optional<std::string> exclude_order_id;
    Money extra_monthly_volume;
    core::OrderType order_type{core::OrderType::Lmt};
    core::Tif tif{core::Tif::Rod};
    std::optional<core::OrderLot> actual_lot;
    std::optional<Money> monthly_base;  // precomputed monthly_traded_volume (reservation passes)
    std::optional<Money> gross_override;  // NEW-P0-05: exact cumulative fill gross when exact_avg_fill_price > 4dp
    std::optional<std::string> as_of_order_id;  // R6-P1-02: point-in-time monthly volume baseline for retroactive corrections
};

class EngineContext {
public:
    explicit EngineContext(EngineDeps deps);
    EngineContext(const EngineContext&) = delete;
    EngineContext& operator=(const EngineContext&) = delete;

    [[nodiscard]] storage::LedgerDb& db() const noexcept { return *deps_.ledger; }
    [[nodiscard]] storage::ConfigDb* config_db() const noexcept { return deps_.config_db; }
    [[nodiscard]] bool secrets_decrypt_failed() const noexcept {
        try { return deps_.secrets_decrypt_failed && deps_.secrets_decrypt_failed(); } catch (...) { return true; }
    }
    [[nodiscard]] broker::IBroker& broker() const noexcept { return *deps_.broker; }
    [[nodiscard]] const std::shared_ptr<broker::IBroker>& broker_ptr() const noexcept { return deps_.broker; }
    // M4-C2 reload_broker / credential changes: swaps in a new adapter of THIS account (strand only).
    void replace_broker(std::shared_ptr<broker::IBroker> b);
    [[nodiscard]] const core::IClock& clock() const noexcept { return *deps_.clock; }
    [[nodiscard]] const AccountProfile& profile() const noexcept { return profile_; }
    [[nodiscard]] core::Market market() const noexcept { return profile_.market; }
    [[nodiscard]] core::BrokerType account() const noexcept { return deps_.account; }
    [[nodiscard]] std::shared_ptr<const market::TwseCalendar> calendar() const { return deps_.calendar->snapshot(); }

    [[nodiscard]] storage::AppSettings settings() const;
    // M5: while a SettingsSnapshot is alive (one event-driven evaluation on the strand), settings() reads the provider
    // ONCE and serves that consistent snapshot to every caller of the evaluation (bot rules, gateway, cash gate ...).
    // Outside a snapshot every call reads fresh (unchanged).  Settings are only written by HTTP strand commands
    // (never inside an evaluation) and by the kill switch, whose in-memory latch every gate checks first.
    class SettingsSnapshot {
    public:
        explicit SettingsSnapshot(EngineContext& ctx) noexcept : ctx_(ctx) { ++ctx_.settings_scope_; }
        ~SettingsSnapshot() {
            if (--ctx_.settings_scope_ == 0) ctx_.settings_memo_.reset();
        }
        SettingsSnapshot(const SettingsSnapshot&) = delete;
        SettingsSnapshot& operator=(const SettingsSnapshot&) = delete;

    private:
        EngineContext& ctx_;
    };
    [[nodiscard]] market::MarketSessionInfo session(const storage::AppSettings* s = nullptr) const;
    // _must_queue_for_rth: the session cannot execute now and the account enforces RTH (Shioaji always; paper only
    // with enforce_rth_in_paper).
    [[nodiscard]] bool must_queue_for_rth(const market::MarketSessionInfo& sess, const storage::AppSettings& s) const;

    [[nodiscard]] std::int64_t now_ms() const { return deps_.clock->now_utc_ms(); }
    [[nodiscard]] std::int64_t mono_ms() const { return deps_.clock->now_mono_ms(); }
    [[nodiscard]] std::string now_iso() const;
    [[nodiscard]] std::string year_month() const;  // UTC "YYYY-MM" (monthly fee quota)

    // _calc_fees: TW compute_tw_order_fees / US compute_order_fees with the month's executed volume.
    FeeQuote calc_fees(core::Action action, Shares qty, Px price, std::string_view symbol, const FeeArgs& args = {},
                       const storage::AppSettings* s = nullptr) const;
    Money monthly_volume(const std::optional<std::string>& exclude_order_id = std::nullopt,
                         const std::optional<std::string>& as_of_order_id = std::nullopt) const;

    // get_pools / save_pools with this account's clock.  M5-Fix P1-A: every pool write (each fill - a SELL credits cash -,
    // reverse fill, price correction, cash sync) also clears the cash-block back-off (cash_gate.hpp).
    storage::AccountPools pools() const;
    storage::AccountPools save_pools(const storage::AccountPools& p, std::optional<bool> confirm = std::nullopt);

    // WebSocket push; a Telegram-critical kind (broker_health.hpp is_telegram_critical_kind) is notified as well.
    void emit(const EngineEvent& ev) const;
    void emit_ws(const EngineEvent& ev) const;  // WebSocket only
    void notify(const std::vector<EngineEvent>& evs) const;
    void emit_and_notify(const EngineEvent& ev) const;

    KillSwitch& kill() noexcept { return kill_; }
    RejectBackoff& backoff() noexcept { return backoff_; }
    BalanceCache& balance() noexcept { return balance_; }
    CashBlockState& cash_block() noexcept { return cash_block_; }
    CashReport& last_cash_report() noexcept { return last_cash_report_; }
    YdCache& yd() noexcept { return yd_; }
    RuntimeState& runtime() noexcept { return runtime_; }
    [[nodiscard]] const RuntimeState& runtime() const noexcept { return runtime_; }
    [[nodiscard]] market::TwseCalendarRegistry* calendar_rw() const noexcept { return deps_.calendar_rw; }
    [[nodiscard]] feeds::MarketDataProvider* market_data() const noexcept { return deps_.market_data; }
    std::map<std::string, std::pair<std::int64_t, int>>& vanish_seen() noexcept { return vanish_seen_; }
    std::map<std::string, std::string>& unsent_rollbacks() noexcept { return unsent_rollbacks_; }

    // Startup recovery gate: no new submission until PendingSubmit rows were reconciled (recovery.cpp).
    [[nodiscard]] bool recovery_complete() const noexcept { return recovered_.load(std::memory_order_acquire); }
    void set_recovery_complete(bool v) noexcept { recovered_.store(v, std::memory_order_release); }
    // Bumped by every mutating command; the actor republishes the snapshot when it moved.
    void touch() noexcept { mutations_.fetch_add(1, std::memory_order_acq_rel); }
    [[nodiscard]] std::uint64_t mutations() const noexcept { return mutations_.load(std::memory_order_acquire); }
    // M5: the published watcher index (written on the strand, read lock-free by the event dispatcher).
    WatcherCell& watchers() noexcept { return watchers_; }
    [[nodiscard]] const WatcherCell& watchers() const noexcept { return watchers_; }

    // Test seam: a hook run right before broker->place_order (e.g. to prove the PendingSubmit row is durable).
    std::function<void(const storage::OrderRecord&)> before_place_hook;

private:
    [[nodiscard]] storage::AppSettings load_settings() const;
    void log_notable_event(const EngineEvent& ev) const noexcept;
    void notify_impl(const std::vector<EngineEvent>& evs, bool log_alerts) const;

    EngineDeps deps_;
    AccountProfile profile_;
    mutable std::optional<storage::AppSettings> settings_memo_;  // M5: SettingsSnapshot (strand only)
    int settings_scope_{0};
    KillSwitch kill_;
    RejectBackoff backoff_;
    BalanceCache balance_;
    CashBlockState cash_block_;
    CashReport last_cash_report_;
    YdCache yd_;
    RuntimeState runtime_;
    std::map<std::string, std::pair<std::int64_t, int>> vanish_seen_;  // order id -> (first mono ms, polls)
    std::map<std::string, std::string> unsent_rollbacks_;               // order id -> bot id (deferred rollbacks)
    std::atomic<bool> recovered_{false};
    std::atomic<std::uint64_t> mutations_{0};
    WatcherCell watchers_;
};

}  // namespace gt::engine
