// GridTrader route C - M4-B multi-account manager (see account_manager.hpp).
#include "engine/account_manager.hpp"

#include "broker/broker_factory.hpp"
#include "core/text.hpp"
#include "engine/bot_lifecycle.hpp"
#include "engine/broker_health.hpp"
#include "engine/monitor.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_sync.hpp"
#include "engine/position_protections.hpp"
#include "engine/recovery.hpp"
#include "engine/typhoon.hpp"
#include "market/feeds/market_data_provider.hpp"
#include "storage/kill_marker.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <set>

namespace gt::engine {
namespace {

using core::BrokerType;

bool counts_as_live(BrokerType a) { return a == BrokerType::ShioajiLive || a == BrokerType::ShioajiTwLive; }

// M4-Fix-2 P1-17: one account's kill-all sweep result, shared between the waiting caller and the posted strand task.
struct KillSlot {
    std::mutex mu;
    std::condition_variable cv;
    bool done{false};
    std::optional<Json> result;
    std::string error;

    void complete(std::optional<Json> r, std::string err) {
        {
            const std::lock_guard<std::mutex> lock(mu);
            result = std::move(r);
            error = std::move(err);
            done = true;
        }
        cv.notify_all();  // the slot outlives this call: the posted task holds its own shared_ptr
    }
    bool wait_until(std::chrono::steady_clock::time_point deadline, std::optional<Json>& r, std::string& err) {
        std::unique_lock<std::mutex> lock(mu);
        if (!cv.wait_until(lock, deadline, [this] { return done; })) return false;
        r = result;
        err = error;
        return true;
    }
};

Money to_usd(Money native, Px fx) {
    if (!fx.is_positive()) return native;
    return Money::from_raw(core::mul_div_or_throw(native.raw(), Px::kScale, fx.raw(), core::Round::HalfEven));
}

}  // namespace

Json GlobalLiveSummary::to_json() const {
    Json j = Json::object();
    j["total_net_worth_usd"] = money_json(total_net_worth_usd);
    j["total_net_worth_twd"] = money_json(total_net_worth_twd);
    j["us_live_net_worth_usd"] = money_json(us_live_net_worth_usd);
    j["tw_live_net_worth_twd"] = money_json(tw_live_net_worth_twd);
    j["total_holdings_value_usd"] = money_json(total_holdings_value_usd);
    j["broker_cash_usd"] = money_json(broker_cash_usd);
    j["emergency_cash_usd"] = money_json(emergency_cash_usd);
    j["skimmed_cash_pool_usd"] = money_json(skimmed_cash_pool_usd);
    j["sgov_parked_usd"] = money_json(sgov_parked_usd);
    j["usd_twd_rate"] = px_json(usd_twd_rate);
    j["accounts_count"] = live_accounts.size();
    const auto ids = [](const std::vector<BrokerType>& v) {
        Json a = Json::array();
        for (const auto x : v) a.push_back(std::string(core::to_string(x)));
        return a;
    };
    j["included_account_ids"] = ids(included);
    j["excluded_simulation_account_ids"] = ids(excluded_simulation);
    j["excluded_non_live_account_ids"] = ids(excluded_non_live);
    Json rows = Json::array();
    for (const auto& r : live_accounts) {
        Json row = Json::object();
        row["account_id"] = std::string(core::to_string(r.summary.account));
        row["label"] = r.summary.label;
        row["market"] = std::string(core::to_string(r.summary.market));
        row["currency"] = r.summary.market == core::Market::TW ? "TWD" : "USD";
        row["connected"] = r.summary.connected;
        row["kill_switch"] = r.summary.kill_switch;
        row["balance_unconfirmed"] = r.summary.balance_unconfirmed;
        row["net_worth_native"] = money_json(r.summary.net_worth);
        row["net_worth_usd"] = money_json(r.net_worth_usd);
        row["net_worth_twd"] = money_json(r.net_worth_twd);
        row["holdings_value_usd"] = money_json(r.holdings_value_usd);
        row["broker_cash_native"] = money_json(r.summary.broker_cash);
        row["broker_cash_usd"] = money_json(r.broker_cash_usd);
        row["share_pct"] = r.share_pct ? storage::codec::raw_to_json(r.share_pct->raw(), Ratio::kDecimals) : Json();
        row["positions_count"] = r.summary.positions;
        row["active_bots_count"] = r.summary.active_bots;
        row["open_orders_count"] = r.summary.open_orders;
        rows.push_back(std::move(row));
    }
    j["live_accounts"] = std::move(rows);
    return j;
}

AccountManager::AccountManager(AccountManagerDeps deps) : deps_(std::move(deps)) {
    if (deps_.store == nullptr || !deps_.brokers || deps_.clock == nullptr || deps_.calendar == nullptr) {
        throw std::invalid_argument("AccountManager: store, broker provider, clock and calendar are required");
    }
    try {
        active_.store(deps_.store->active_account());
    } catch (const std::exception&) {
        active_.store(BrokerType::Paper);
    }
}

AccountManager::~AccountManager() {
    try {
        shutdown();
    } catch (...) {
    }
}

std::vector<RecoveryReport> AccountManager::start() {
    std::vector<RecoveryReport> reports;
    // D06-P1-6 + V-P1-09: construct AND recover live accounts FIRST with per-account try/catch isolation so a corrupt
    // paper/sim SQLite DB or corrupt account_settings KV can NEVER abort live recovery or /api/accounts/kill-all!
    std::vector<BrokerType> start_order;
    start_order.reserve(deps_.accounts.size());
    for (const BrokerType account : deps_.accounts) {
        if (core::is_live(account)) start_order.push_back(account);
    }
    for (const BrokerType account : deps_.accounts) {
        if (!core::is_live(account)) start_order.push_back(account);
    }
    std::set<const broker::IBroker*> used;
    for (const BrokerType account : start_order) {
        std::shared_ptr<broker::IBroker> br;
        try {
            br = deps_.brokers(account);
        } catch (const std::exception& e) {
            log_event(core::LogLevel::Error, "account_startup_broker_failed",
                      {{"account", core::to_string(account)}, {"error", std::string(e.what())}});
            if (core::is_live(account) && deps_.clock) {
                try {
                    (void)storage::write_kill_marker(deps_.marker_dir, account, core::format_iso_utc(deps_.clock->now_utc_ms()));
                } catch (const std::exception&) {
                }
            }
            continue;
        }
        if (!br) throw EngineError("帳號 " + std::string(core::to_string(account)) + " 無法建立券商連線物件");
        if (br->broker_type() != account) {
            throw EngineError("帳號 " + std::string(core::to_string(account)) + " 的券商類型為 " + std::string(core::to_string(br->broker_type())) +
                              "，禁止跨帳號共用券商（隔離保護）");
        }
        if (!used.insert(br.get()).second) throw EngineError("同一券商物件不可同時服務兩個帳號（隔離保護）");
        try {
            EngineDeps d;
            d.account = account;
            d.ledger = &deps_.store->ledger(account);
            d.config_db = &deps_.store->config();
            d.broker = br;
            d.clock = deps_.clock;
            d.calendar = deps_.calendar;
            d.calendar_rw = deps_.calendar;
            storage::DataStore* store = deps_.store;
            d.settings = [store, account] { return store->settings_for(account); };
            d.secrets_decrypt_failed = [store] { return store->secrets().last_decrypt_failed(); };
            d.marker_dir = deps_.marker_dir;
            if (deps_.market_data) d.market_data = deps_.market_data(account);
            const std::string tag(core::to_string(account));
            if (deps_.on_event) {
                d.on_event = [sink = deps_.on_event, tag](const EngineEvent& e) {
                    EngineEvent t = e;
                    t.payload["account_id"] = tag;  // _tag_events: every event names its account
                    sink(t);
                };
            }
            if (deps_.on_notify) {
                d.on_notify = [sink = deps_.on_notify, tag](const std::vector<EngineEvent>& evs) {
                    std::vector<EngineEvent> t = evs;
                    for (auto& e : t) e.payload["account_id"] = tag;
                    sink(t);
                };
            }
            Slot slot;
            slot.actor = std::make_unique<AccountActor>(deps_.executor, std::move(d));
            auto fetcher = deps_.ex_rights_fetcher;
            slot.actor->post_sync([fetcher](EngineContext& ctx, OrderGateway&) {
                install_typhoon_guard(ctx);
                ctx.runtime().ex_rights_fetcher = fetcher;
            });
            {
                const std::lock_guard<std::mutex> lock(mutex_);
                slots_[account] = std::move(slot);
            }
            {
                const std::lock_guard<std::mutex> blk(broker_mu_);
                brokers_[account] = br;
            }
        } catch (const std::exception& e) {
            log_event(core::LogLevel::Error, "account_startup_init_failed",
                      {{"account", core::to_string(account)}, {"error", std::string(e.what())}});
            if (core::is_live(account) && deps_.clock) {
                try {
                    (void)storage::write_kill_marker(deps_.marker_dir, account, core::format_iso_utc(deps_.clock->now_utc_ms()));
                } catch (const std::exception&) {
                }
            }
        }
    }
    for (const BrokerType account : start_order) {
        if (!has(account)) {
            reports.emplace_back();
            continue;
        }
        AccountActor& a = actor(account);
        try {
            reports.push_back(a.start());
            a.post_sync([](EngineContext& ctx, OrderGateway&) { recover_bots_on_startup(ctx); });
        } catch (const std::exception& e) {
            a.engage_kill_latch_now();
            log_event(core::LogLevel::Error, "account_startup_recovery_failed",
                      {{"account", core::to_string(account)}, {"error", std::string(e.what())}});
            reports.emplace_back();
        }
    }
    return reports;
}

void AccountManager::shutdown() {
    if (stopped_) return;
    stopped_ = true;
    if (monitor_) monitor_->stop();
    shutdown_log_.emplace_back("monitor_stopped");
    std::vector<std::shared_ptr<broker::IBroker>> brokers;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        for (auto& [id, slot] : slots_) {
            // M4-C2: drain the strand first - a command whose result was already handed back (HTTP reply sent) may
            // still be republishing its snapshot; destroying the actor under it would be a use-after-free.
            // M5-Fix P2-17: quiesce() closes the broker-callback gate BEFORE that drain (a push from a broker thread
            // can no longer post behind it and run on the actor while it is destroyed below) and unwires the
            // callbacks on the strand; async work still queued behind the drain skips.
            if (slot.actor) {
                try {
                    slot.actor->quiesce();
                } catch (...) {
                }
            }
            slot.actor.reset();
        }
    }
    {
        const std::lock_guard<std::mutex> blk(broker_mu_);
        for (auto& [id, br] : brokers_) {
            if (br) brokers.push_back(std::move(br));
        }
        brokers_.clear();  // V-13: release broker refs before stop_sidecars() so destructors stop async threads
    }
    shutdown_log_.emplace_back("actors_stopped");
    for (auto& b : brokers) {
        try {
            b->disconnect();
        } catch (const std::exception&) {
        }
    }
    brokers.clear();
    if (deps_.stop_sidecars) deps_.stop_sidecars();
    shutdown_log_.emplace_back("sidecars_stopped");
}

bool AccountManager::has(BrokerType account) const {
    const std::lock_guard<std::mutex> lock(mutex_);
    const auto it = slots_.find(account);
    return it != slots_.end() && it->second.actor;
}

AccountActor& AccountManager::actor(BrokerType account) {
    const std::lock_guard<std::mutex> lock(mutex_);
    const auto it = slots_.find(account);
    if (it == slots_.end() || !it->second.actor) throw EngineError("未知或未啟動的帳號代碼：" + std::string(core::to_string(account)));
    return *it->second.actor;
}

std::shared_ptr<broker::IBroker> AccountManager::broker_of(BrokerType account) const {
    const std::lock_guard<std::mutex> blk(broker_mu_);
    const auto it = brokers_.find(account);
    return it == brokers_.end() ? nullptr : it->second;
}

std::vector<BrokerType> AccountManager::accounts() const {
    std::vector<BrokerType> out;
    for (const auto a : deps_.accounts) {
        if (has(a)) out.push_back(a);
    }
    return out;
}

Json AccountManager::switch_account(BrokerType target, bool confirm_live_switch, std::optional<BrokerType> caller) {
    if (!has(target)) throw EngineError("未知的帳號代碼：" + std::string(core::to_string(target)));
    const BrokerType prev = active_.load();
    const bool needs_confirm = core::is_live(target) && (caller ? *caller != target : prev != target);
    if (needs_confirm && !confirm_live_switch) {
        throw EngineError("切換至「" + std::string(core::to_string(target)) + "」需要明確二次確認（confirm_live_switch=true）");
    }
    active_.store(target);
    if (!deps_.store->read_only()) deps_.store->config().set_active_account_id(target, core::format_iso_utc(deps_.clock->now_utc_ms()));
    Json j = Json::object();
    j["ok"] = true;
    j["previous_account_id"] = std::string(core::to_string(prev));
    j["active_account_id"] = std::string(core::to_string(target));
    return j;
}

bool account_monitored_on_strand(EngineContext& ctx, bool foreground) noexcept {
    try {
        // P2-2: a kill latch still waiting for its DB persistence keeps the account monitored
        if (ctx.kill().latched()) {
            try {
                if (!ctx.db().kill_switch_flag()) return true;
            } catch (const std::exception&) {
                return true;
            }
        }
        if (foreground) return true;
        if (core::is_paper(ctx.account())) return false;
        // V-P1-19: never drop a live account from monitoring while startup recovery is incomplete, or when any
        // bot, order, manual position, custom ETF holding, active protection, queued/processing/resting_limit comp,
        // or corrupt row exists.
        if (!ctx.recovery_complete()) return true;
        const auto bots_s = ctx.db().list_bots_safe();
        const auto open_s = ctx.db().list_open_orders_safe();
        const auto rev_s = ctx.db().list_needs_review_orders_safe();
        if (!bots_s.valid.empty() || !bots_s.corrupt.empty() || !open_s.valid.empty() || !open_s.corrupt.empty() ||
            !rev_s.valid.empty() || !rev_s.corrupt.empty()) {
            return true;
        }
        const auto man_s = ctx.db().list_manual_positions_safe();
        if (!man_s.corrupt.empty()) return true;
        for (const auto& m : man_s.valid) {
            if (m.shares.is_positive()) return true;
        }
        const auto etf_s = ctx.db().list_custom_etfs_safe();
        if (!etf_s.corrupt.empty()) return true;
        for (const auto& e : etf_s.valid) {
            for (const auto& c : e.constituents) {
                if (c.shares.is_positive()) return true;
            }
        }
        if (!active_protection_symbols(ctx).empty() || !list_corrupt_position_protections(ctx).empty()) return true;
        const auto comp_s = ctx.db().list_compensation_orders_safe(std::nullopt, 0);
        if (!comp_s.corrupt.empty()) return true;
        for (const auto& c : comp_s.valid) {
            if (c.status == core::CompStatus::Queued || c.status == core::CompStatus::Processing ||
                c.status == core::CompStatus::RestingLimit) {
                return true;
            }
        }
        return ctx.broker().get_status().connected;
    } catch (...) {
        return true;  // fail CLOSED: keep monitoring
    }
}

bool AccountManager::is_account_monitored(BrokerType account) {
    if (!has(account)) return false;
    try {
        const bool foreground = account == active_.load();
        return actor(account).post_sync([foreground](EngineContext& ctx, OrderGateway&) { return account_monitored_on_strand(ctx, foreground); });
    } catch (const std::exception&) {
        return true;  // fail CLOSED: keep monitoring
    }
}

std::vector<BrokerType> AccountManager::monitored_accounts() {
    std::vector<BrokerType> out;
    for (const auto a : accounts()) {
        if (is_account_monitored(a)) out.push_back(a);
    }
    return out;
}

Json AccountManager::kill_all_accounts(bool include_paper, std::int64_t timeout_ms) {
    std::vector<BrokerType> targets;
    for (const auto a : {BrokerType::ShioajiLive, BrokerType::ShioajiTwLive, BrokerType::ShioajiSim, BrokerType::ShioajiTwSim, BrokerType::Ibkr}) {
        if (has(a)) targets.push_back(a);
    }
    if (include_paper) {
        for (const auto a : {BrokerType::Paper, BrokerType::PaperTw}) {
            if (has(a)) targets.push_back(a);
        }
    }
    // phase 1: the lock-free latch of EVERY target first (live first): no new order can pass from here on
    for (const auto a : targets) actor(a).engage_kill_latch_now();
    // phase 2: persist + cancel every account in parallel (no account waits for another one's SQLite / broker).
    // M4-Fix-2 P1-17: the sweep is POSTED onto each account strand and reports into a shared KillSlot; this thread
    // only waits on the slots' condition variables until the deadline.  Nothing here owns or joins the work (an
    // std::async future would block in its destructor until a wedged broker returned), so kill-all always returns by
    // the deadline.  A late sweep writes into its slot through its own shared_ptr (never into this frame), and the
    // actor itself is protected by AccountActor's alive flag + AccountManager::shutdown's strand drain.
    std::vector<std::pair<BrokerType, std::shared_ptr<KillSlot>>> slots;
    for (const auto a : targets) {
        auto slot = std::make_shared<KillSlot>();
        auto state = std::make_shared<std::pair<std::optional<Json>, std::string>>();
        try {
            // M4-Fix-2 P1-17: complete() runs in post_async_then AFTER AccountActor::after_command() republishes the
            // immutable snapshot, so callers immediately observe snapshot()->kill_switch_active == true.
            actor(a).post_async_then(
                [state](EngineContext& ctx, OrderGateway&) {
                    try {
                        state->first = engage_kill_switch(ctx, "跨帳號一鍵緊急全停：自動撤銷所有在途掛單釋放圈存資金");
                    } catch (const std::exception& e) {
                        state->second = e.what();
                    } catch (...) {
                        state->second = "unknown error";
                    }
                },
                [slot, state]() { slot->complete(std::move(state->first), std::move(state->second)); });
        } catch (const std::exception& e) {
            slot->complete(std::nullopt, e.what());
        }
        slots.emplace_back(a, std::move(slot));
    }
    Json accounts = Json::object();
    std::int64_t total_cancelled = 0, total_pending = 0, total_failed = 0;
    Json failed_persist = Json::array();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max<std::int64_t>(timeout_ms, 100));
    for (auto& [a, slot] : slots) {
        Json entry = Json::object();
        entry["kill_switch"] = true;
        entry["kill_switch_in_memory_latched"] = true;
        std::int64_t failed = 0;
        std::optional<Json> result;
        std::string error;
        if (slot->wait_until(deadline, result, error)) {
            try {
                if (!result) throw EngineError(error.empty() ? std::string("unknown error") : error);
                const Json& r = *result;
                const bool persisted = r.value("persisted", false);
                entry["kill_switch_persisted"] = persisted;
                const Json sweep = r.contains("sweep") ? r["sweep"] : Json::object();
                entry["cancelled"] = sweep.value("cancelled", 0);
                entry["cancel_pending"] = sweep.value("cancel_pending", 0);
                failed = sweep.value("failed", std::int64_t{0});
                total_cancelled += sweep.value("cancelled", std::int64_t{0});
                total_pending += sweep.value("cancel_pending", std::int64_t{0});
                if (!persisted) {
                    failed_persist.push_back(std::string(core::to_string(a)));
                    ++failed;
                }
            } catch (const std::exception& e) {
                entry["error"] = std::string("撤單流程異常：") + e.what();
                entry["kill_switch_persisted"] = false;
                ++failed;
            }
        } else {
            entry["kill_switch_persisted"] = false;
            entry["timed_out"] = true;  // the latch holds; the posted sweep keeps running on the account strand
            entry["error"] = "撤單等待逾時（該帳號已啟用急停鎖定，背景仍持續撤單）";
            failed_persist.push_back(std::string(core::to_string(a)));
            ++failed;
        }
        entry["failed"] = failed;
        total_failed += failed;
        accounts[std::string(core::to_string(a))] = std::move(entry);
    }
    Json out = Json::object();
    out["ok"] = total_failed == 0 && failed_persist.empty();
    out["include_paper"] = include_paper;
    out["total_cancelled"] = total_cancelled;
    out["total_cancel_pending"] = total_pending;
    out["total_failed"] = total_failed;
    out["failed_persist_accounts"] = std::move(failed_persist);
    out["accounts"] = std::move(accounts);
    return out;
}

broker::BrokerConnectionStatus AccountManager::reload_broker_on_strand(BrokerType account, AccountActor& a,
                                                                       EngineContext& ctx, bool auto_connect) {
    auto fresh = deps_.brokers(account);
    if (!fresh) throw EngineError("帳號 " + std::string(core::to_string(account)) + " 無法建立券商連線物件");
    if (fresh->broker_type() != account) throw EngineError("禁止跨帳號共用券商（隔離保護）");
    const std::shared_ptr<broker::IBroker> old = ctx.broker_ptr();
    if (old && old.get() != fresh.get()) {
        AccountActor::unwire_broker_callbacks(*old);  // a late push of the replaced adapter never lands here
        ctx.replace_broker(fresh);
        {
            const std::lock_guard<std::mutex> blk(broker_mu_);
            brokers_[account] = fresh;
        }
        try {
            old->disconnect();
        } catch (const std::exception&) {
        }
    } else {
        {
            const std::lock_guard<std::mutex> blk(broker_mu_);
            brokers_[account] = fresh;
        }
        try {
            fresh->disconnect();
        } catch (const std::exception&) {
        }
    }
    a.wire_broker_callbacks();  // M4 P1-1: order callback + sync trigger on the (possibly new) adapter
    ctx.balance() = BalanceCache{};
    ctx.cash_block() = CashBlockState{};
    ctx.runtime().last_subscriptions.clear();  // the new / re-logged-in session holds no streams yet
    ctx.touch();
    if (!auto_connect) return fresh->get_status();
    fresh->request_relogin();  // M4 P1-1: a shared TW + US session really logs in again (session.open force)
    const auto st = fresh->connect();
    // P1-21: settle any broker fills on the strand immediately after connect/relogin before releasing control
    if (st.connected) {
        if (!ctx.recovery_complete()) {
            (void)run_startup_recovery(ctx);
        } else {
            try {
                (void)sync_broker_orders(ctx, false);
                (void)reconcile_position_protections(ctx);
            } catch (const std::exception& e) {
                log_event(core::LogLevel::Warn, "reload_post_connect_sync_failed",
                          {{"account", std::string(core::to_string(account))}, {"error", std::string(e.what())}});
            }
        }
        ctx.touch();
    }
    return st;
}

broker::BrokerConnectionStatus AccountManager::reload_broker(BrokerType account, bool auto_connect) {
    AccountActor& a = actor(account);
    return a.post_sync([this, account, &a, auto_connect](EngineContext& ctx, OrderGateway&) {
        return reload_broker_on_strand(account, a, ctx, auto_connect);
    });
}

AccountSummary AccountManager::summary(BrokerType account) {
    AccountSummary s;
    s.account = account;
    s.market = core::market_of(account);
    s.live = counts_as_live(account);
    const auto snap = actor(account).snapshot();
    const DashboardView& v = snap->dashboard;
    s.kill_switch = snap->kill_switch_active;
    s.valuation_uses_cost_fallback = v.valuation_uses_cost_fallback;
    s.net_worth = v.net_worth;
    s.holdings_value = v.holdings_value;
    s.broker_cash = v.pools.broker_cash_usd;
    s.emergency_cash = v.pools.emergency_cash_usd;
    s.skimmed_cash_pool = v.pools.skimmed_cash_pool_usd;
    s.sgov_parked = v.pools.sgov_parked_usd;
    s.positions = v.positions;
    s.active_bots = v.active_bots;
    s.open_orders = v.open_orders;
    s.balance_unconfirmed = !v.pools.balance_confirmed.value_or(!core::is_live(account));
    try {
        s.label = std::string(core::text::py_strip(deps_.store->settings_for(account).account_label));
    } catch (const std::exception&) {
        s.label.clear();
    }
    if (s.label.empty()) s.label = std::string(core::to_string(account));
    try {
        s.connected = broker_of(account)->get_status().connected;
    } catch (const std::exception&) {
        s.connected = false;
    }
    return s;
}

GlobalLiveSummary AccountManager::global_live_summary(Px usd_twd_rate) {
    GlobalLiveSummary g;
    g.usd_twd_rate = usd_twd_rate.is_positive() ? usd_twd_rate : Px::from_raw(325'000);  // 32.5 default
    for (const auto a : deps_.accounts) {
        if (counts_as_live(a)) {
            if (has(a)) g.included.push_back(a);
        } else if (core::is_live(a)) {
            g.excluded_non_live.push_back(a);  // unactivated real-money stub (IBKR) never enters the total
        } else {
            g.excluded_simulation.push_back(a);  // paper / broker simulation never contaminates real net worth
        }
    }
    for (const auto a : g.included) {
        LiveBreakdownRow r;
        r.summary = summary(a);
        const bool tw = r.summary.market == core::Market::TW;
        r.net_worth_usd = r2(tw ? to_usd(r.summary.net_worth, g.usd_twd_rate) : r.summary.net_worth);
        r.holdings_value_usd = r2(tw ? to_usd(r.summary.holdings_value, g.usd_twd_rate) : r.summary.holdings_value);
        r.broker_cash_usd = r2(tw ? to_usd(r.summary.broker_cash, g.usd_twd_rate) : r.summary.broker_cash);
        r.net_worth_twd = tw ? r.summary.net_worth : r2(Money::from_raw(core::mul_div_or_throw(r.summary.net_worth.raw(), g.usd_twd_rate.raw(), Px::kScale,
                                                                                                core::Round::HalfEven)));
        if (tw) {
            g.tw_live_net_worth_twd += r.summary.net_worth;
        } else {
            g.us_live_net_worth_usd += r.summary.net_worth;
        }
        g.total_holdings_value_usd += tw ? to_usd(r.summary.holdings_value, g.usd_twd_rate) : r.summary.holdings_value;
        g.broker_cash_usd += tw ? to_usd(r.summary.broker_cash, g.usd_twd_rate) : r.summary.broker_cash;
        g.emergency_cash_usd += tw ? to_usd(r.summary.emergency_cash, g.usd_twd_rate) : r.summary.emergency_cash;
        g.skimmed_cash_pool_usd += tw ? to_usd(r.summary.skimmed_cash_pool, g.usd_twd_rate) : r.summary.skimmed_cash_pool;
        g.sgov_parked_usd += tw ? to_usd(r.summary.sgov_parked, g.usd_twd_rate) : r.summary.sgov_parked;
        g.live_accounts.push_back(std::move(r));
    }
    g.us_live_net_worth_usd = r2(g.us_live_net_worth_usd);
    g.tw_live_net_worth_twd = r2(g.tw_live_net_worth_twd);
    g.total_net_worth_usd = r2(g.us_live_net_worth_usd + to_usd(g.tw_live_net_worth_twd, g.usd_twd_rate));
    const Money us_in_twd = Money::from_raw(core::mul_div_or_throw(g.us_live_net_worth_usd.raw(), g.usd_twd_rate.raw(), Px::kScale, core::Round::HalfEven));
    g.total_net_worth_twd = core::round_to(us_in_twd + g.tw_live_net_worth_twd, 0, core::Round::HalfEven);
    g.total_holdings_value_usd = r2(g.total_holdings_value_usd);
    g.broker_cash_usd = r2(g.broker_cash_usd);
    g.emergency_cash_usd = r2(g.emergency_cash_usd);
    g.skimmed_cash_pool_usd = r2(g.skimmed_cash_pool_usd);
    g.sgov_parked_usd = r2(g.sgov_parked_usd);
    if (g.total_net_worth_usd.is_positive()) {
        for (auto& r : g.live_accounts) {
            // share = usd / total x 100, 1 dp, as a Ratio percent value
            const std::int64_t tenths = core::mul_div_or_throw(r.net_worth_usd.raw(), 1'000, g.total_net_worth_usd.raw(), core::Round::HalfEven);
            r.share_pct = Ratio::from_raw(core::checked_mul(tenths, 10'000'000));
        }
    }
    return g;
}

std::size_t AccountManager::connect_configured_brokers() {
    std::size_t queued = 0;
    for (const BrokerType account : accounts()) {
        if (core::is_paper(account)) continue;  // paper brokers are connected from construction
        actor(account).post_async([account](EngineContext& ctx, OrderGateway&) {
            if (!has_broker_credentials(ctx)) return;  // no keys: nothing to log in (the monitor skips it too)
            try {
                const auto st = ctx.broker().connect();
                log_event(st.connected ? core::LogLevel::Info : core::LogLevel::Warn, "startup_broker_connect",
                          {{"account", std::string(core::to_string(account))}, {"connected", st.connected}, {"message", st.message}});
                // P1-21: complete deferred startup recovery & order settlement on the strand immediately upon login
                if (st.connected) {
                    if (!ctx.recovery_complete()) {
                        (void)run_startup_recovery(ctx);
                    } else {
                        (void)sync_broker_orders(ctx, false);
                        (void)reconcile_position_protections(ctx);
                    }
                }
            } catch (const std::exception& e) {
                log_event(core::LogLevel::Warn, "startup_broker_connect_failed",
                          {{"account", std::string(core::to_string(account))}, {"error", std::string(e.what())}});
            }
            ctx.touch();
        });
        ++queued;
    }
    return queued;
}

Monitor& AccountManager::monitor() {
    if (!monitor_) monitor_ = std::make_unique<Monitor>(*this, MonitorOptions{});
    return *monitor_;
}

std::vector<AccountTickInfo> AccountManager::monitor_ticks() const {
    return monitor_ ? monitor_->account_ticks() : std::vector<AccountTickInfo>{};
}

void AccountManager::refresh_fx_rates_off_strand(const std::atomic<bool>* stop) const {
    if (!deps_.market_data) return;
    std::vector<feeds::MarketDataProvider*> seen;
    for (const auto a : accounts()) {
        if (stop != nullptr && stop->load(std::memory_order_acquire)) return;
        feeds::MarketDataProvider* md = deps_.market_data(a);
        if (md == nullptr || !md->enable_live()) continue;
        if (std::find(seen.begin(), seen.end(), md) != seen.end()) continue;
        seen.push_back(md);
        try {
            (void)md->usd_twd_rate();
        } catch (const std::exception& e) {
            log_event(core::LogLevel::Warn, "fx_rate_refresh_failed",
                      {{"account", std::string(core::to_string(a))}, {"error", std::string(e.what())}});
        }
    }
}

void AccountManager::start_monitor(const MonitorOptions& options) {
    if (monitor_) monitor_->stop();
    monitor_ = std::make_unique<Monitor>(*this, options);
    monitor_->start();
}

BrokerProvider factory_broker_provider(broker::BrokerFactory& factory, storage::DataStore& store) {
    return [&factory, &store](BrokerType account) -> std::shared_ptr<broker::IBroker> {
        std::optional<broker::ShioajiCredentials> creds;
        switch (account) {
            case BrokerType::ShioajiSim:
            case BrokerType::ShioajiLive:
            case BrokerType::ShioajiTwSim:
            case BrokerType::ShioajiTwLive: {
                const storage::AppSettings s = store.settings_for(account);
                // the simulation flag follows the ACCOUNT (never the stored toggle): a live account is never simulated
                creds = broker::ShioajiCredentials{s.shioaji_api_key, s.shioaji_secret_key, s.shioaji_ca_path, s.shioaji_ca_password,
                                                   s.shioaji_person_id, !core::is_live(account)};
                break;
            }
            case BrokerType::Paper:
            case BrokerType::PaperTw:
            case BrokerType::Ibkr: break;
        }
        // M4 P1-3: shared ownership - changed credentials make the factory build a NEW adapter while the account
        // strand still holds (and then disconnects) the old one
        auto res = factory.shared_broker(account, creds);
        if (!res) throw EngineError("帳號 " + std::string(core::to_string(account)) + " 券商建立失敗：" + res.error());
        return *res;
    };
}

}  // namespace gt::engine
