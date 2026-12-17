// GridTrader route C - shared Shioaji broker machinery over the sidecar RPC (backend/brokers/shioaji_tw.py /
// shioaji_us.py / shioaji_common.py common parts).
//
//   session      session.open (simulation must match the supervisor tier: live + sim are separate processes),
//                CA activation for live, account detection (S stock account / H sub-brokerage account), live
//                accounts must be signed; a SessionPool reference-counts the shared sidecar session (TW + US on
//                one key) so only the last user logs out.
//   health       degraded on every order-sync failure, disconnected after 3; session_down / sidecar exit / SDK
//                disconnect events degrade; ensure_connected back-off 30 / 60 / 120 / 240 / 300 s (300 s in the
//                06:00-08:00 Taipei maintenance window); a generation counter drops events from an old session.
//                ensure_connected re-opens with session.open force:true + expect_login_id (M3 P1-3): a dead SHARED
//                session (TW + US, refcount 2) is really logged in again - exactly once, the second broker reuses it.
//   orders       order.sync = update_status + list_trades, filtered to OUR account id (the H filter for US); a
//                cancel is verified twice (status before, broker answer, fresh status after).  place errors: the
//                sidecar's outcome_unknown is authoritative - unknown never becomes "rejected", nothing is re-sent.
//   restart      after a sidecar restart the session is re-opened and a FULL order.sync runs (resync_count) - through
//                the SAME reconnect back-off as ensure_connected (M3 P1-4: a crash loop never becomes a login storm;
//                a skipped re-open is done, with its full sync, by the next ensure_connected).
//   lifetime     the supervisor is held by shared_ptr (M3 P1-1); the async order-sync worker captures no raw `this`
//                and is joined before the broker is destroyed (M3 P1-9).
#pragma once

#include "broker/ibroker.hpp"
#include "broker/shioaji_quota.hpp"
#include "broker/shioaji_transport.hpp"
#include "broker/sidecar_supervisor.hpp"
#include "core/log.hpp"
#include "market/quote_board.hpp"

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace gt::broker {

struct ShioajiCredentials {
    std::string api_key;
    std::string secret_key;
    std::string ca_path;
    std::string ca_password;
    std::string person_id;
    bool simulation{true};
};

// Reference-counted sidecar sessions per tier (sha256(api_key | simulation) == session_id): TW and US brokers of
// one account share ONE login and one 150-stream subscription budget.
class SessionPool {
public:
    static constexpr std::int64_t kSubscriptionBudget = 150;
    // Phase 2 P1-1: reserve priority headroom for the sibling market (e.g. 20 TW odd-lot bots = 60 streams)
    // and cap per-market non-priority watchlist streams so neither market can starve the other's live positions/bots.
    static constexpr std::int64_t kPeerPriorityReserve = 60;
    static constexpr std::int64_t kMaxWatchlistStreamsPerMarket = 35;
    struct SessionRelease {
        std::uint64_t pool_epoch{0};
        std::int64_t login_id{0};
        std::int64_t lease_epoch{0};
    };
    void acquire(const std::string& session_id, std::int64_t login_id = 0, std::int64_t lease_epoch = 0);
    void update_lease(const std::string& session_id, std::int64_t login_id, std::int64_t lease_epoch);
    bool release(const std::string& session_id);  // true when the last user left (caller logs out)
    // H6: atomic release epoch + authoritative shared (login_id, lease_epoch) so last owner closes cleanly & late close skips!
    std::optional<SessionRelease> release_with_lease(const std::string& session_id);
    [[nodiscard]] bool still_unused(const std::string& session_id, std::uint64_t expected_epoch) const;
    [[nodiscard]] int refcount(const std::string& session_id) const;
    // Streams `owner` may use given what the other owners of the session already hold.
    std::int64_t grant_streams(const std::string& session_id, const std::string& owner, std::int64_t wanted);
    // The same budget WITHOUT reserving anything (planning; an unhealthy broker never grabs streams).
    [[nodiscard]] std::int64_t available_streams(const std::string& session_id, const std::string& owner) const;
    // Non-priority watchlist stream budget respecting sibling-market priority reserve and per-market cap.
    [[nodiscard]] std::int64_t available_watchlist_streams(const std::string& session_id, const std::string& owner,
                                                           std::int64_t priority_streams) const;
    [[nodiscard]] std::int64_t streams_in_use(const std::string& session_id) const;

private:
    mutable std::mutex mutex_;
    std::map<std::string, int> refs_;
    std::map<std::string, std::uint64_t> epochs_;
    std::map<std::string, std::int64_t> latest_login_;
    std::map<std::string, std::int64_t> latest_lease_;
    std::map<std::string, std::map<std::string, std::int64_t>> streams_;
};

using LiveQuoteCallback = std::function<void(core::BrokerType, const feeds::Quote&)>;
using LiveBookCallback = std::function<void(core::BrokerType, const LiveBookEvent&)>;
using LiveTradeCallback = std::function<void(core::BrokerType, const LiveTradeEvent&)>;

struct ShioajiDeps {
    std::shared_ptr<IShioajiTransport> sidecar;  // shared ownership: a broker can never outlive its transport
    feeds::MarketDataProvider& market_data;  // live market data (no overrides)
    market::QuoteBoard& board;
    const core::IClock& clock;
    const market::TwseCalendarRegistry& calendar;
    SessionPool& pool;
    // Optional UI-push hooks invoked AFTER broker mutex_ is released for each accepted stream update.
    LiveQuoteCallback on_live_quote{};
    LiveBookCallback on_live_book{};
    LiveTradeCallback on_live_trade{};
};

// RPC error -> place_order classification (sidecar outcome_unknown is authoritative).
enum class PlaceFailure : std::uint8_t {
    NotSentPreSdk, SystemMaintenance, CaExpired, RateLimited, Auth, Definite, OutcomeUnknownClass, Ambiguous
};
PlaceFailure classify_rpc_place_error(const RpcError& e);
// Immediate Failed/Rejected place_order response with 0 deal quantity (even when broker omitted order_id).
bool uncertain_place_evidence(const FeedJson& wire);
std::optional<std::string> immediate_place_rejection(const FeedJson& trade_wire);
// inspect_cancel_response: (true | false | unknown, message).
std::pair<std::optional<bool>, std::string> inspect_cancel_response(const FeedJson& trade_wire);
TradeStatus trade_status_of(core::OrderStatus s) noexcept;
std::optional<core::Px> wire_px(const FeedJson& v);  // decimal string / integer -> Px (exact)
std::optional<core::Ratio> wire_ratio(const FeedJson& v);  // decimal string / integer -> Ratio (exact)
std::optional<core::Ratio> strict_exact_qty_ratio(const FeedJson& v);
std::optional<std::int64_t> wire_int(const FeedJson& v);
const FeedJson& field(const FeedJson& obj, const char* key);  // null JSON when absent
std::string wire_str(const FeedJson& v);
// Scrubbed key-name / JSON-type summary (keys only, never values) for settlement diagnostics.
std::string wire_keys_summary(const FeedJson& v);
// P1-03: extract order_type, tif, custom_field and order_datetime_ms from slim sidecar trade wire.
void populate_trade_meta(const FeedJson& order, const FeedJson& status, BrokerTradeStatus& st, bool is_tw);
// P1-05 + P2-01: propagate unverified_cancel and identity_conflict quarantine flags on ALL trade parse paths!
void apply_wire_quarantine_flags(const FeedJson& w, const FeedJson& status, BrokerTradeStatus& st);
void apply_trade_status(const FeedJson& wire, const FeedJson& status, const std::string& raw, BrokerTradeStatus& st);
// Only compare independent prices for the same cumulative quantity. Limit placeholders carry no price evidence.
bool fill_prices_conflict(const BrokerTradeStatus& a, const BrokerTradeStatus& b);
void quarantine_price_conflict(BrokerTradeStatus& st);
// C02 + M13 + M15 + H17: unified TW/US deal parsing, chronological sort, overflow & seq-conflict checks.
void parse_trade_deals_and_status(const FeedJson& w, const FeedJson& status, const std::optional<core::Px>& order_price,
                                  std::int64_t mult, bool is_us, const std::string& raw_status, BrokerTradeStatus& st);
// R10-07: cross-day broker_order_id disambiguation & per-ID ambiguity quarantine helpers (implemented in shioaji_deals.cpp).
std::string trade_exchange_date_ymd(const BrokerTradeStatus& st, bool is_tw);
bool trade_matches_hint(const BrokerTradeStatus& st, const IBroker::CancelTargetHint& hint, bool is_tw);
BrokerTradeStatus make_ambiguous_trade_status(const std::string& broker_order_id, const std::string& reason);
std::optional<BrokerTradeStatus> select_trade_for_hint(const std::string& broker_order_id,
                                                       const std::vector<BrokerTradeStatus>& candidates,
                                                       bool is_ambiguous_id, const IBroker::CancelTargetHint* hint,
                                                       bool is_tw);
// Parse optional L1 bid/ask from a Shioaji snapshot into a pure LiveBookEvent (caller writes snap_book_ under mutex_).
std::optional<LiveBookEvent> parse_snapshot_book_hint(const std::string& sym, const FeedJson& snap,
                                                      std::int64_t ts_utc_ms, bool is_us, bool stale = false);
// Parse a LiveTradeEvent (price, volume, aggressor tick_type, bid/ask side totals) from a Shioaji tick wire object.
std::optional<LiveTradeEvent> parse_live_trade_from_tick(const std::string& sym, bool intraday_odd, core::Px price,
                                                         const FeedJson& tick, std::int64_t ts_utc_ms, bool is_us);

class ShioajiBrokerBase : public IBroker {
public:
    ~ShioajiBrokerBase() override;
    BrokerConnectionStatus connect() override;
    void disconnect() override;
    bool is_healthy() override;
    bool session_connected_for_recovery() override;
    bool check_session_health() override;
    bool ensure_connected() override;
    bool ensure_connected_nonblocking() override;
    void request_relogin() override;
    [[nodiscard]] std::uint64_t subscription_epoch() const override { return sub_epoch_.load(); }
    [[nodiscard]] bool supports_live_balance_check() const override { return !creds_.simulation; }
    [[nodiscard]] bool applies_sinopac_maintenance_silence() const noexcept override { return true; }
    std::optional<ApiUsage> get_api_usage(bool force) override;
    std::optional<std::int64_t> ca_expire_utc_ms() override;

    std::pair<bool, std::string> cancel_order(const std::string& broker_order_id) override;
    std::pair<bool, std::string> cancel_order_with_hint(const std::string& broker_order_id,
                                                        const CancelTargetHint& hint) override;
    BrokerCancelOutcome cancel_order_checked(const std::string& id, const CancelTargetHint& hint,
                                              bool force_through_price_conflict = false) override;
    std::optional<BrokerTradeStatus> get_order_status(const std::string& broker_order_id) override;
    std::optional<BrokerTradeStatus> get_order_status_with_hint(const std::string& broker_order_id,
                                                                const CancelTargetHint& hint) override;
    OrderLookupResult lookup_order_status_with_hint(const std::string& id, const CancelTargetHint& hint) override;
    [[nodiscard]] bool has_incomplete_batch() const override {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        return has_incomplete_batch_;
    }
    std::map<std::string, BrokerTradeStatus> sync_open_orders(const std::vector<std::string>& ids, bool force) override;
    std::map<std::string, std::vector<BrokerTradeStatus>> sync_open_orders_multi(const std::vector<std::string>& ids,
                                                                                 bool force) override;
    std::vector<BrokerTradeStatus> list_all_trades() override;
    std::optional<std::int64_t> last_order_poll_ok_mono() override;
    void set_order_callback(std::function<void(const BrokerTradeStatus&)> cb) override;
    void set_sync_trigger(std::function<void()> trigger) override;

    [[nodiscard]] std::string session_id() const {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        return session_id_;
    }
    [[nodiscard]] std::int64_t login_id() const;
    [[nodiscard]] int resync_count() const noexcept { return resync_count_.load(); }
    [[nodiscard]] std::int64_t session_generation() const noexcept override { return gen_.load(); }
    void complete_strand_resync(std::int64_t expected_gen) override;
    std::optional<std::pair<std::uint64_t, std::uint64_t>> capture_report_watermark() override;
    void acknowledge_order_sync_clean(std::int64_t expected_gen) override;
    void acknowledge_order_sync_clean_wm(
        std::int64_t expected_gen, std::optional<std::pair<std::uint64_t, std::uint64_t>> verified_wm) override;
    void set_kill_latch_handle(std::shared_ptr<const std::atomic<bool>> latch) override;
    void notify_kill_state(bool active, std::uint64_t seq = 0) noexcept override;
    [[nodiscard]] QuotaStats quota_stats() const { return quota_.stats(); }
    // Called by the supervisor restart hook: re-open the session, then a FULL order sync.
    void on_sidecar_restarted();

protected:
    ShioajiBrokerBase(ShioajiDeps deps, ShioajiCredentials creds, core::Market market);
    [[nodiscard]] virtual std::string account_kind() const = 0;  // "stock" | "us"
    [[nodiscard]] virtual std::string label() const = 0;          // "永豐台股" | "永豐"
    virtual void on_event(const std::string& method, const FeedJson& params);
    virtual void on_connected(const FeedJson& open_result) = 0;   // account detection etc.; throw to refuse
    virtual std::optional<BrokerTradeStatus> parse_trade(const FeedJson& wire) = 0;
    virtual void on_trades_batch_validated(const std::vector<FeedJson>& /*ours*/,
                                           const std::map<std::string, std::vector<BrokerTradeStatus>>& /*by_id*/,
                                           const std::set<std::string>& /*amb_ids*/) {}
    virtual void on_disconnected() {}
    virtual void on_streams_lost(const FeedJson& /*session_ev*/) {}  // shared session replaced by peer (mutex_ held)
    virtual bool verify_peer_relogin_account(const FeedJson& /*session_ev*/) const { return true; }  // H08
    virtual void on_resync_completed() {}  // V-P1-17: called after sidecar-restart finish_reconnect() refreshes trades

    void handle_session_error(const RpcError& error, const std::string& sid, std::optional<std::int64_t> login);
    RpcResult rpc(const std::string& method, FeedJson params, int timeout_ms = 0);
    // P1-01: dispatches new risk mutations with pre-dispatch Kill Switch abort guard.
    RpcResult rpc_guarded(const std::string& method, FeedJson params, int timeout_ms = 0);
    // Called under mutex_ after the RPC, before publishing either market's acknowledgement.
    BrokerOrderResult validate_place_reply(const FeedJson& wire, const BrokerOrderRequest& req,
                                          const std::string& symbol, core::Money notional, std::int64_t mult,
                                          std::int64_t gen0, const std::string& sid0);
    void observe_cancel_wire(BrokerCancelOutcome& out, const FeedJson& wire, const std::string& id,
                             const CancelTargetHint& hint, bool waived_price);
    [[nodiscard]] bool is_kill_latched() const noexcept;
    struct SettlementFetch {
        std::optional<FeedJson> settlements;
        std::string error_detail;
        bool retried{false};
    };
    static constexpr int kBalanceTotalBudgetMs = 13'000;  // strictly < kReadTimeoutMs (15s) and kMutationTimeoutMs (25s)
    static constexpr int kBalanceSdkTimeoutMs = 6'000;
    static constexpr int kBalanceRpcTimeoutMs = 7'000;
    SettlementFetch fetch_settlements(FeedJson base_params, int remaining_budget_ms = kBalanceTotalBudgetMs);
    FeedJson session_params() const;
    std::pair<bool, std::vector<FeedJson>> refresh_trades(std::int64_t* out_used_gen = nullptr,
                                                          std::string* out_err = nullptr);
    void ensure_trades_fresh_or_throw(const char* action_zh);
    void mark_healthy();
    void mark_query_ok();  // P1-18: updates last_ok_mono_ only; never washes away order.sync degraded_ or sync_errors_
    void note_sync_failure(const std::string& what);
    void degrade(const std::string& reason, bool disconnect_too);
    [[nodiscard]] std::string scrub_error(std::string_view msg) const;
    void fill_status_common(BrokerConnectionStatus& st);
    BrokerOrderResult classify_place_failure(const RpcError& e, core::Money notional, const std::string& prefix);
    void schedule_async_sync();
    void stop_async_sync();     // derived destructors call it FIRST (after removing their event handlers)
    void finish_reconnect();    // V-P1-10: derived connect() finishes resync_pending_ on manual reconnect too
    static constexpr int kMaxNewWatchlistSubsPerSync = 10;  // P2-2: chunk watchlist subscribe bursts on live strand
    bool take_reconnect_slot();  // the shared reconnect back-off (ensure_connected + sidecar restart hook)
    std::int64_t stream_budget(const std::string& owner) const;  // non-reserving
    std::int64_t watchlist_stream_budget(const std::string& owner, std::int64_t priority_streams) const;

    ShioajiDeps deps_;
    ShioajiCredentials creds_;
    ShioajiQuota quota_;
    mutable std::recursive_mutex mutex_;
    std::string session_id_;
    std::string account_id_ = "未連線";
    std::string broker_id_;          // H08: verified alongside broker_account_id_ on peer relogin
    std::string broker_account_id_;  // the SDK account_id trades are filtered on
    std::string pinned_broker_id_;   // R7-01: first verified broker_id; preserved across auto-reconnect
    std::string pinned_account_id_;  // R7-01: first verified account_id; preserved across auto-reconnect
    std::string last_error_;
    bool connected_{false};
    bool degraded_{false};
    bool ca_expired_flag_{false};
    std::int64_t maintenance_block_until_mono_{0};
    std::int64_t connected_at_mono_{0};
    std::int64_t last_ok_mono_{0};
    std::int64_t last_probe_mono_{0};
    std::int64_t last_stream_mono_{0};
    std::int64_t last_trade_poll_mono_{0};
    std::int64_t next_reconnect_mono_{0};
    int reconnect_attempts_{0};
    int sync_errors_{0};
    std::optional<std::int64_t> ca_expire_ms_;
    std::int64_t ca_checked_mono_{0};
    std::optional<ApiUsage> usage_;
    std::int64_t usage_fetched_mono_{0};
    bool trades_dirty_{true};
    bool has_incomplete_batch_{false};  // Clean IDs remain usable, absences cannot prove a vanished order.
    struct SubmittedTerms {
        std::string symbol;
        core::Action action;
        core::Shares quantity;
        storage::OrderKind kind;
        TifType tif;
        std::int64_t generation{0};
        bool undated{false};
        bool confirmed_terminal{false};
        bool agrees(const BrokerTradeStatus& row) const {
            return row.symbol == symbol && row.has_action && row.action == action && row.order_qty == quantity &&
                   (!row.order_type || row.order_type == kind) && (!row.tif || row.tif == tif);
        }
    };
    // A later sync or cancellation must not re-admit a mismatched echo. IDs are reused across exchange days.
    std::map<std::pair<std::string, std::string>, SubmittedTerms> submitted_terms_;
    void retire_sim_terminals_locked();
    void check_submitted_terms(BrokerTradeStatus& row) const;
    std::map<std::string, std::vector<BrokerTradeStatus>> cached_trades_by_id_;
    // Comparison only. Never serve an omitted trade as a current lookup or cancel target.
    decltype(cached_trades_by_id_) omitted_trade_prices_;
    std::set<std::string> ambiguous_trade_ids_;
    std::set<std::string> active_ids_;
    std::function<void(const BrokerTradeStatus&)> order_cb_;
    std::function<void()> sync_trigger_;
    std::atomic<std::int64_t> gen_{0};
    std::atomic<int> resync_count_{0};
    std::int64_t login_id_{0};      // sidecar login generation of our session (session.open login_id)
    std::int64_t lease_epoch_{0};   // P1-08: atomic lease CAS prevents stale disconnect killing new acquisition
    std::optional<std::pair<std::uint64_t, std::uint64_t>> pending_report_wm_;  // H9: acked after clean strand order_sync
    // M4 P1-2: the newest login generation of our session seen at all (own logins + the peer's relogin events): a
    // session_down / SDK event stamped with an OLDER generation belongs to a dead login and is ignored.
    std::int64_t newest_login_id_{0};
    // bumped on every login / lost-streams event (subscription_epoch) and - M5-Fix P2-12 - by a sync_subscriptions that
    // could not apply the whole desired set (unhealthy early return, a failed subscribe): the engine then retries it
    std::atomic<std::uint64_t> sub_epoch_{0};
    std::uint64_t session_invalid_epoch_{0};
    std::uint64_t recovered_session_epoch_{0};
    bool immediate_reconnect_pending_{false};
    bool force_next_open_{false};   // automatic recovery, only with the previous login as CAS
    bool manual_relogin_{false};    // explicit user/reload relogin omits stale expect_login_id CAS
    bool connecting_{false};        // P2-04: suppresses self-gen bump from our own in-flight session.open event
    std::int64_t pending_peer_login_{0};  // P2-04: stashes newer peer login arriving while connecting_ == true
    std::int64_t pending_peer_lease_{0};
    FeedJson pending_peer_ev_;
    bool resync_pending_{false};    // a restart re-open was deferred by the back-off: full sync on reconnect
    bool skip_next_nonblocking_soft_probe_{false};

private:
    bool connect_ran_finish_reconnect_{false};  // Under mutex_: count a failed sync as an attempt too.
    void reconnect_and_resync();
    bool try_soft_probe_reconnect(bool nonblocking);
    bool ensure_connected_impl(bool nonblocking);
    void prepare_reopen_locked();
    void launch_reconnect_worker();
    void refresh_ca_expiry(bool force);

    std::mutex connect_mu_;  // P1-17: serializes blocking 60s session.open connect() calls
    std::mutex sync_mu_;
    std::thread sync_thread_;
    std::thread reconnect_thread_;  // D05-P1-3: runs sidecar-restart reconnect off the watchdog thread
    bool sync_stopped_{false};
    std::shared_ptr<std::atomic<bool>> sync_pending_ = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<bool>> reconnect_pending_ = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<const std::atomic<bool>> kill_latch_;
};

}  // namespace gt::broker
