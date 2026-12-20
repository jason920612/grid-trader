// GridTrader route C - M4-B multi-account manager (backend/engine/account_manager.py AccountManager).
//
//   isolation   the 7 accounts (paper, paper_tw, shioaji_sim, shioaji_tw_sim, shioaji_live, shioaji_tw_live, ibkr) each
//               own an AccountActor (strand + EngineContext + OrderGateway + snapshot), their own ledger
//               grid_trader_{account}.db and their own IBroker.  A broker whose type is not exactly the account is
//               refused at startup (never cross-wired); production brokers come from BrokerFactory, whose LIVE and SIM
//               tiers run separate sidecar supervisors / processes (factory_broker_provider).
//   foreground  the active account is persisted (config kv active_account_id); entering a live account from another
//               one needs an explicit confirmation; switching never stops a monitored background account.
//   monitored   fail-closed: the foreground account, any non-paper account with trading state (bots, open / review
//               orders, positions, queued intents), a connected broker, or a kill latch not persisted yet.
//   kill all    phase 1 engages every target's lock-free latch FIRST (live accounts first), phase 2 persists + cancels
//               every account in parallel (bounded wait); paper only when asked.  M4-Fix-2 P1-17: phase 2 is posted
//               onto each strand and reports into a shared slot - the caller TRULY returns by the deadline even when
//               an account's broker / strand is wedged (that account is reported "timed_out"; its sweep keeps
//               running in the background and never touches the caller's frame).
//   live total  the global net worth counts LIVE accounts only (simulation and paper never), TWD converted at one FX
//               rate, with a per-account breakdown (native + USD, share of the total).
//   shutdown    strict order: stop the monitor (M5: its event dispatcher first) -> stop the actors -> disconnect
//               brokers / stop the sidecars.  M5-Fix P2-17: each actor is quiesced before it is destroyed (broker-
//               callback gate closed, strand drained, callbacks unwired on the strand, later async work skipped).
#pragma once

#include "engine/account_actor.hpp"
#include "storage/data_store.hpp"

#include <asio/any_io_executor.hpp>

#include <array>
#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace gt::broker {
class BrokerFactory;
}

namespace gt::engine {

class Monitor;
struct MonitorOptions;
struct AccountTickInfo;

using BrokerProvider = std::function<std::shared_ptr<broker::IBroker>(core::BrokerType)>;
using ExRightsFetcher = std::function<std::optional<market::ExRightsSchedule>()>;

struct AccountManagerDeps {
    storage::DataStore* store{nullptr};  // ReadWrite: ledgers + settings + config
    BrokerProvider brokers;
    asio::any_io_executor executor;
    const core::IClock* clock{nullptr};
    market::TwseCalendarRegistry* calendar{nullptr};
    std::filesystem::path marker_dir;
    EventSink on_event;
    NotificationCallback on_notify;
    ExRightsFetcher ex_rights_fetcher;
    std::function<void()> stop_sidecars;  // production: BrokerFactory / supervisor teardown
    std::vector<core::BrokerType> accounts{storage::kAccountIds.begin(), storage::kAccountIds.end()};
    // M4-C2: the account market's free market data (custom-ETF splits / long K-bars); empty or nullptr = offline.
    std::function<feeds::MarketDataProvider*(core::BrokerType)> market_data;
    // M5: the shared real-trade tape (AppServer's board) the eval_mode = Event dispatcher listens to; nullptr = no
    // quote push (event mode then relies on the periodic cycle only).  Must outlive the manager.
    market::QuoteBoard* quote_board{nullptr};
    // D05-P1-2: optional isolated tape for ShioajiSim / ShioajiTwSim so sim ticks never touch live accounts.
    market::QuoteBoard* sim_quote_board{nullptr};
};

struct AccountSummary {
    core::BrokerType account{core::BrokerType::Paper};
    std::string label;
    core::Market market{core::Market::US};
    bool live{false};
    bool connected{false};
    bool kill_switch{false};
    bool balance_unconfirmed{false};
    bool valuation_uses_cost_fallback{false};
    Money net_worth;  // native currency
    Money holdings_value;
    Money broker_cash;
    Money emergency_cash;
    Money skimmed_cash_pool;
    Money sgov_parked;
    std::int64_t positions{0};
    std::int64_t active_bots{0};
    std::int64_t open_orders{0};
};

struct LiveBreakdownRow {
    AccountSummary summary;
    Money net_worth_usd;
    Money holdings_value_usd;
    Money broker_cash_usd;
    Money net_worth_twd;
    std::optional<Ratio> share_pct;  // 1 dp
};

struct GlobalLiveSummary {
    Px usd_twd_rate;
    Money us_live_net_worth_usd;
    Money tw_live_net_worth_twd;
    Money total_net_worth_usd;
    Money total_net_worth_twd;  // 0 dp
    Money total_holdings_value_usd;
    Money broker_cash_usd;
    Money emergency_cash_usd;
    Money skimmed_cash_pool_usd;
    Money sgov_parked_usd;
    std::vector<core::BrokerType> included;
    std::vector<core::BrokerType> excluded_simulation;
    std::vector<core::BrokerType> excluded_non_live;
    std::vector<LiveBreakdownRow> live_accounts;
    [[nodiscard]] Json to_json() const;
};

class AccountManager {
public:
    explicit AccountManager(AccountManagerDeps deps);
    ~AccountManager();
    AccountManager(const AccountManager&) = delete;
    AccountManager& operator=(const AccountManager&) = delete;

    // Builds every account (isolated), installs the protections and runs each account's crash recovery.
    std::vector<RecoveryReport> start();
    void shutdown();
    [[nodiscard]] const std::vector<std::string>& shutdown_log() const noexcept { return shutdown_log_; }

    [[nodiscard]] bool has(core::BrokerType account) const;
    AccountActor& actor(core::BrokerType account);
    std::shared_ptr<broker::IBroker> broker_of(core::BrokerType account) const;
    [[nodiscard]] std::vector<core::BrokerType> accounts() const;

    [[nodiscard]] core::BrokerType active_account() const noexcept { return active_.load(); }
    Json switch_account(core::BrokerType target, bool confirm_live_switch, std::optional<core::BrokerType> caller = std::nullopt);
    bool is_account_monitored(core::BrokerType account);
    std::vector<core::BrokerType> monitored_accounts();

    Json kill_all_accounts(bool include_paper, std::int64_t timeout_ms = 15'000);
    // M4-C2 strategy_engine.reload_broker: asks the broker provider again (credentials may have changed), swaps the
    // adapter into the account strand, disconnects a replaced one and (auto_connect) connects the new one.
    broker::BrokerConnectionStatus reload_broker(core::BrokerType account, bool auto_connect = true);
    // Strand-local implementation so WriteGuard::run callers hold their slot and timeout while staying strictly
    // serialized per account with zero divergence between brokers_ and ctx.broker().
    broker::BrokerConnectionStatus reload_broker_on_strand(core::BrokerType account, AccountActor& actor,
                                                           EngineContext& ctx, bool auto_connect = true);
    AccountSummary summary(core::BrokerType account);
    GlobalLiveSummary global_live_summary(Px usd_twd_rate);

    // M4 P1-1: logs in every non-paper broker with saved credentials at startup - posted onto each account's strand
    // (never blocks the caller; a failed / offline login is logged and left to the monitor's ensure_connected).
    // Returns the number of accounts queued.
    std::size_t connect_configured_brokers();

    Monitor& monitor();
    [[nodiscard]] std::vector<AccountTickInfo> monitor_ticks() const;
    void start_monitor(const MonitorOptions& options);
    // Audit P1-3: refresh cached Yahoo USD/TWD FX rate off-strand and off-HTTP (600 s internal TTL, no-op offline).
    void refresh_fx_rates_off_strand(const std::atomic<bool>* stop = nullptr) const;
    [[nodiscard]] market::QuoteBoard* quote_board() const noexcept { return deps_.quote_board; }
    [[nodiscard]] market::QuoteBoard* sim_quote_board() const noexcept { return deps_.sim_quote_board; }
    [[nodiscard]] const market::TwseCalendarRegistry* calendar() const noexcept { return deps_.calendar; }

private:
    struct Slot {
        std::unique_ptr<AccountActor> actor;
    };
    AccountManagerDeps deps_;
    std::map<core::BrokerType, Slot> slots_;
    mutable std::mutex broker_mu_;  // leaf lock protecting brokers_ only (never held across quiesce/strand work)
    std::map<core::BrokerType, std::shared_ptr<broker::IBroker>> brokers_;
    std::atomic<core::BrokerType> active_{core::BrokerType::Paper};
    std::unique_ptr<Monitor> monitor_;
    std::vector<std::string> shutdown_log_;
    mutable std::mutex mutex_;
    bool stopped_{false};
};

// The monitored rule evaluated ON the account strand (no manager lock taken: safe while shutdown drains the strand
// under the manager mutex).  `foreground` = the account is the active one.  Fails closed (any error -> true).
bool account_monitored_on_strand(EngineContext& ctx, bool foreground) noexcept;

// Production broker provider: BrokerFactory brokers (non-owning; the factory outlives the manager) with the Shioaji
// credentials of each account's own scoped settings; live and simulation accounts land on different sidecar tiers.
BrokerProvider factory_broker_provider(broker::BrokerFactory& factory, storage::DataStore& store);

}  // namespace gt::engine
