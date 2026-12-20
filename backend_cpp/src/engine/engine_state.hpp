// GridTrader route C - M4-A in-memory engine state of ONE account (the StrategyEngine instance attributes that are
// deliberately NOT persisted).  Every member is owned by the account's EngineContext and touched only on the
// account's strand (AccountActor), so no locks are needed here.
#pragma once

#include "broker/broker_types.hpp"
#include "engine/engine_types.hpp"
#include "market/corporate_actions.hpp"
#include "market/session_info.hpp"
#include "market/session_tw.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace gt::engine {

// _post_bal_snap_buy_orders entry: a BUY submitted after the last verified broker balance snapshot.
struct PostSnapBuy {
    Money est_gross;
    Money est_net;
    Shares remaining_qty;
    std::int64_t submit_mono_ms{0};
    std::optional<Money> recorded_at_avail;
    bool closed_pending_drop{false};
};

// Live broker balance cache (30 s TTL, 10 s negative cache, unverified fallback) + post-snapshot BUY tracking.
struct BalanceCache {
    std::uint64_t gen{0};
    std::optional<broker::BrokerAccountBalance> verified;
    std::int64_t verified_mono_ms{0};
    std::int64_t verified_utc_ms{0};
    std::optional<broker::BrokerAccountBalance> unverified;
    std::int64_t fail_until_mono_ms{0};
    std::optional<std::int64_t> last_settle_warn_mono_ms;
    std::string last_settle_warn_reason;
    // Ledger-compensated settlement fallback cache (valid only when settlements() endpoint fails while
    // account_balance + list_all_trades + list_positions + local ledger are all freshly verified consistent).
    bool settlement_fallback_active{false};
    std::int64_t fallback_verified_mono_ms{0};
    std::int64_t fallback_fail_until_mono_ms{0};
    std::int64_t fallback_session_gen{-1};
    std::uint64_t fallback_bal_gen{0};
    std::size_t fallback_positions_checked{0};
    std::size_t fallback_trades_checked{0};
    std::string fallback_fail_reason;
    // SinoPac leaves post-close Expired DAY BUYs as Submitted/PartiallyFilled in list_trades() overnight
    // and may still hold their buying power until batch reset; track exact statutory earmark (shared by
    // verified and 502-fallback balance math, cached up to 60s per session_gen + balance gen).
    Money stale_expired_buy_earmark;
    std::int64_t stale_expired_checked_mono_ms{0};
    std::int64_t stale_expired_session_gen{-1};
    std::uint64_t stale_expired_bal_gen{0};
    std::optional<std::int64_t> last_fallback_log_mono_ms;
    std::string last_fallback_log_reason;
    std::optional<Money> last_observed_avail;
    std::optional<Money> last_observed_earmark;
    std::vector<std::pair<std::string, PostSnapBuy>> post_snap;  // insertion order (Python dict)
    // M5-Fix P1-A: the last forced broker refresh (an engine-internal one reaches the broker at most once per 10 s) and
    // the cash-block back-off of engine-originated tranche BUYs: (bot id, tranche index) -> mono ms of the next try.
    std::optional<std::int64_t> last_forced_refresh_mono;
    std::map<std::pair<std::string, std::int64_t>, std::int64_t> cash_backoff_until;
    // V-P1-3: incremented whenever pools or live balance cache change so cash-deferred comp rows wake immediately
    // on deposit / sell fill / pool update while staying backed off across unchanged price ticks in Event mode.
    std::uint64_t cash_epoch{0};
    std::map<std::string, std::uint64_t> comp_cash_defer_epoch;

    PostSnapBuy* find(const std::string& id) {
        for (auto& kv : post_snap) {
            if (kv.first == id) return &kv.second;
        }
        return nullptr;
    }
    void erase(const std::string& id) {
        for (auto it = post_snap.begin(); it != post_snap.end(); ++it) {
            if (it->first == id) {
                post_snap.erase(it);
                return;
            }
        }
    }
};

// Throttled "buy blocked" / "buy cash recovered" alert state (_blocked_buy_requirements & co).
struct CashBlockState {
    struct Requirement {
        Money required_net;
        std::string block_code;
        std::int64_t updated_mono_ms{0};
        std::string reason;
    };
    std::map<std::string, Requirement> blocked;       // account-level blocks (BalanceUnavailable / CashMismatch)
    std::map<std::string, Requirement> insufficient;  // per-order InsufficientCash notices (non-blocking globally)
    bool active{false};                               // true ONLY for account-level blocks
    bool alert_notified{false};
    std::string last_reason;
    std::map<std::string, std::int64_t> last_alert_mono;  // "SYM:code"
    std::optional<std::int64_t> last_recovery_alert_mono;
    std::optional<EngineEvent> pending_recovery;

    [[nodiscard]] bool has_any() const noexcept { return active || !blocked.empty() || !insufficient.empty(); }
};

// The cash half of the last reconciliation (_last_reconciliation["cash"]).
struct CashReport {
    bool supported{false};
    std::string status = "unavailable";
    Money diff;
    std::optional<Money> adjusted_diff;
    Money local_expected;
    Money tolerance = Money::from_units(1);
    std::int64_t mono_ms{0};
    std::int64_t utc_ms{0};
    Json json = Json::object();
};

// Broker yd_quantity cache (TW T+1 sell cap, p1_intents._tw_yd_map).
struct YdCache {
    std::string date;
    std::int64_t mono_ms{0};
    bool fetched{false};
    std::optional<std::map<std::string, std::optional<Shares>>> map;
    std::map<std::string, Shares> qty;
    std::optional<std::int64_t> refetch_mono_ms;
    bool disallow_broker_rpc{false};
};

// M4-B runtime bookkeeping of ONE account (the StrategyEngine / P0 / P1 mixin attributes that are never persisted):
// untradable-quote alerts, disposition / waiting-intent notification throttles, the TW close capture and ex-rights
// schedule cache (corp_action_check), the TW "open facts" state (typhoon) and its session overlay.
struct ExRightsCache {
    std::string date;                                  // Taipei date the schedule was fetched for
    bool fetched{false};
    std::optional<market::ExRightsSchedule> data;      // nullopt = every source failed
    std::optional<std::int64_t> fail_mono_ms;          // a failed fetch is retried after 10 minutes
};

struct RuntimeState {
    std::string filled_watch_cursor;
    std::set<std::string> pushed_fill_ids;  // Cleared on the next sync. Always intersect with today's ledger.

    std::map<std::string, std::int64_t> untradable_since_mono;       // bot id -> first untradable RTH tick
    std::map<std::string, std::int64_t> untradable_last_alert_mono;  // bot id -> last quote_untradable_alert
    std::map<std::string, std::int64_t> notify_last_mono;            // throttle key -> last push (disposition ...)
    std::map<std::string, std::int64_t> deals_pending_last_poll_mono;  // M11: throttle cross-day deals_gross_pending polls
    std::map<std::string, std::pair<std::string, Px>> tw_close_recorded;  // symbol -> (date, close)
    ExRightsCache ex_rights;
    // TWSE TWT48U + TPEx ex-rights fetcher (production: feeds::fetch_tw_ex_rights_schedule; tests inject one).
    std::function<std::optional<market::ExRightsSchedule>()> ex_rights_fetcher;
    std::map<std::string, market::TwOpenState> tw_open_states;  // Taipei date -> Open / Closed (absent = pending)
    std::optional<std::int64_t> open_probe_last_mono;           // probe_market_activity_today throttle (60 s)
    std::string contract_fresh_day;                             // last Taipei date with contract_fresh_today
    bool open_facts_enabled{false};                             // typhoon guard installed (live / sim TW)
    // Applied by EngineContext::session() to every session it hands out (open facts beat the calendar).
    std::function<void(market::MarketSessionInfo&)> session_overlay;
    std::optional<std::int64_t> last_reconcile_mono;
    // M5-Fix P2-2: the last forced broker order sync of a print at / through a resting US proximity stage (2 s throttle).
    std::optional<std::int64_t> last_proximity_sync_mono;
    std::vector<std::string> last_subscriptions;  // the quote stream set last applied to the broker
    std::uint64_t applied_subscription_epoch{0};  // M4 P1-2: broker subscription_epoch() of that application
    // M4 P1-1 / P1-6 monitor broker health (strategy_engine._report_broker_health_transition / p0 CA warning)
    bool broker_was_unhealthy{false};
    std::optional<std::int64_t> last_broker_unhealthy_alert_mono;
    std::string ca_warn_last_key;
    // M4 P1-6 main.py reconcile alert de-dupe (_last_mismatch_sig / _last_mismatch_cash_sig) + corrupt-row alerts
    std::string last_mismatch_sig;
    std::string last_mismatch_cash_sig;
    std::set<std::string> alerted_corrupt_rows;  // "table:id" already pushed once
    // M4 P1-6 isolated evaluate_bot failures (strategy_engine._bot_eval_error_counts / _alert_active / _last_alert)
    std::map<std::string, std::int64_t> bot_eval_error_counts;
    std::map<std::string, std::int64_t> bot_eval_alert_mono;  // bot id -> last bot_eval_error push (active alert)
    std::uint64_t monitor_cycles{0};
    std::vector<std::string> last_eval_errors;  // isolated per-stage failures of the last monitor cycle
    // M4-C2 strategy_engine._last_reconciliation: the last reconcile_positions() report (null = never ran).
    Json last_reconciliation;
    // V-P0-02: re-entrancy guard preventing nested reconcile_unknown_orders() via request_cancel_order -> sync_broker_orders.
    bool in_reconcile_unknown{false};
    // Stage 2.2: de-dupe one-time budget-limit alerts per bot upper_price during trailing-up.
    std::map<std::string, Px> trailing_up_warned_upper;
};

}  // namespace gt::engine
