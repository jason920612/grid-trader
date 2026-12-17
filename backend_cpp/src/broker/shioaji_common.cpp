// GridTrader route C - shared Shioaji broker machinery (see shioaji_common.hpp).
#include "broker/shioaji_common.hpp"
#include "broker/broker_message.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "market/feeds/feed_json_parse.hpp"
#include "market/session_tw.hpp"
#include "market/status_map.hpp"

#include <algorithm>
#include <thread>

namespace gt::broker {
namespace {
constexpr std::int64_t kHealthProbeMs = 300'000;
constexpr std::int64_t kStableSessionMs = 120'000;
}  // namespace

// --------------------------------------------------------------------------------------- ShioajiBrokerBase
ShioajiBrokerBase::ShioajiBrokerBase(ShioajiDeps deps, ShioajiCredentials creds, core::Market market)
    : deps_(deps), creds_(std::move(creds)), quota_(market, deps.clock, deps.calendar) {}

ShioajiBrokerBase::~ShioajiBrokerBase() { stop_async_sync(); }

std::int64_t ShioajiBrokerBase::login_id() const {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    return login_id_;
}

std::int64_t ShioajiBrokerBase::stream_budget(const std::string& owner) const {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    return session_id_.empty() ? SessionPool::kSubscriptionBudget : deps_.pool.available_streams(session_id_, owner);
}

std::int64_t ShioajiBrokerBase::watchlist_stream_budget(const std::string& owner, std::int64_t priority_streams) const {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (session_id_.empty()) {
        const std::int64_t prio = std::max<std::int64_t>(0, priority_streams);
        const std::int64_t headroom =
            std::max<std::int64_t>(0, SessionPool::kSubscriptionBudget - SessionPool::kPeerPriorityReserve - prio);
        return std::min(headroom, SessionPool::kMaxWatchlistStreamsPerMarket);
    }
    return deps_.pool.available_watchlist_streams(session_id_, owner, priority_streams);
}

FeedJson ShioajiBrokerBase::session_params() const {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    FeedJson p = FeedJson::object();
    p["session_id"] = session_id_;
    // H07: carry login_id on BOTH Python & native HTTP RPCs so stale pre-relogin calls fail closed pre-dispatch!
    if (login_id_ > 0) p["login_id"] = login_id_;
    return p;
}

BrokerConnectionStatus ShioajiBrokerBase::connect() {
    // P1-17: serialize concurrent connect() attempts (reconnect_thread_ vs ensure_connected()) and fence on
    // (gen_, sidecar->generation()) so a stale or disconnect()-cancelled session.open NEVER overwrites live state.
    const std::lock_guard<std::mutex> connect_guard(connect_mu_);
    std::int64_t gen0 = 0;
    int sc_gen0 = 0;
    const auto fail = [&](std::string msg) {
        {
            const std::lock_guard<std::recursive_mutex> lock(mutex_);
            if (gen_.load() == gen0 && !connected_) {
                connected_ = false;
                last_error_ = scrub_error(msg);
            }
        }
        return get_status();
    };
    FeedJson p = FeedJson::object();
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        connect_ran_finish_reconnect_ = false;
        gen0 = gen_.load();
        sc_gen0 = deps_.sidecar->generation();
        if (core::text::py_strip(creds_.api_key).empty() || core::text::py_strip(creds_.secret_key).empty()) {
            return fail("尚未填入永豐 API Key / Secret Key，請先至設定頁完成設定。");
        }
        const bool tier_sim = deps_.sidecar->tier() == SidecarTier::Sim;
        if (tier_sim != creds_.simulation) {  // live and simulation never share a process
            return fail("帳戶模式與 sidecar 層級不符（實盤 / 模擬必須使用各自獨立的 sidecar 行程），已拒絕連線");
        }
        if (!creds_.simulation && (creds_.ca_path.empty() || creds_.ca_password.empty())) {
            return fail(label() + "實盤必須設定 CA 憑證路徑 (.pfx) 與密碼，否則禁止連線下單。");
        }
        p["api_key"] = creds_.api_key;
        p["secret_key"] = creds_.secret_key;
        p["simulation"] = creds_.simulation;
        if (!creds_.ca_path.empty() && !creds_.ca_password.empty()) {
            p["ca_path"] = creds_.ca_path;
            p["ca_passwd"] = creds_.ca_password;
            if (!creds_.person_id.empty()) p["person_id"] = creds_.person_id;
        }
        if (manual_relogin_ || (force_next_open_ && login_id_ > 0)) {
            p["force"] = true;
            if (!manual_relogin_ && login_id_ > 0) p["expect_login_id"] = login_id_;  // CAS for auto-recovery only
        }
        connecting_ = true;  // P2-04: guard against self-triggered relogin event bumping gen_ during connect()
        pending_peer_login_ = 0;
        pending_peer_lease_ = 0;
        pending_peer_ev_ = FeedJson();
    }
    struct ConnectingGuard {
        ShioajiBrokerBase& self;
        ~ConnectingGuard() {
            bool schedule_sync = false;
            {
                const std::lock_guard<std::recursive_mutex> lk(self.mutex_);
                self.connecting_ = false;
                // P2-04 + M02 + H08: adopt newer peer login if our connect() failed/superseded; if !connected_ (reopen),
                // clear stale force_next_open_ so next reconnect reuses peer's fresh login instead of clobbering it!
                if (!self.session_id_.empty() && self.pending_peer_login_ > self.login_id_) {
                    self.newest_login_id_ = std::max(self.newest_login_id_, self.pending_peer_login_);
                    if (self.connected_) {
                        if (!self.verify_peer_relogin_account(self.pending_peer_ev_)) {
                            self.degrade(self.label() + "工作階段重連後目標帳戶變更或未簽署，已鎖定待重新驗證連線", true);
                        } else {
                            self.login_id_ = self.pending_peer_login_;
                            if (self.pending_peer_lease_ > 0) self.lease_epoch_ = self.pending_peer_lease_;
                            self.deps_.pool.update_lease(self.session_id_, self.login_id_, self.lease_epoch_);
                            if (!self.degraded_) self.gen_.fetch_add(1);
                            self.retire_sim_terminals_locked();
                            self.trades_dirty_ = true;
                            self.on_streams_lost(self.pending_peer_ev_);
                            self.sub_epoch_.fetch_add(1);
                            schedule_sync = true;
                        }
                    } else if (!self.manual_relogin_) {
                        self.force_next_open_ = false;
                    }
                }
                self.pending_peer_login_ = 0;
                self.pending_peer_lease_ = 0;
                self.pending_peer_ev_ = FeedJson();
            }
            if (schedule_sync) self.schedule_async_sync();
        }
    } connecting_guard{*this};
    // D05-P1-3: NEVER hold mutex_ across the 60 s blocking session.open RPC (freezes shared event dispatcher!)
    auto r = rpc("session.open", std::move(p), kRpcLoginTimeoutMs);
    if (!r) return fail(label() + " Shioaji 連線失敗：" + r.error().message);
    const std::string sid = wire_str(field(*r, "session_id"));
    if (sid.empty()) return fail(label() + " Shioaji 連線失敗：session.open 未回傳 session_id");
    const std::int64_t opened_login_id = wire_int(field(*r, "login_id")).value_or(0);
    const std::int64_t opened_lease = wire_int(field(*r, "lease_epoch")).value_or(0);
    // H5: native forced relogin bumps transport generation itself and returns transport_gen; compare against it!
    const int opened_sc_gen = static_cast<int>(wire_int(field(*r, "transport_gen")).value_or(0));
    const int expected_sc_gen = opened_sc_gen > 0 ? opened_sc_gen : sc_gen0;
    std::string close_sid;
    std::int64_t close_login_id = 0;
    std::int64_t close_lease = 0;
    std::optional<std::uint64_t> close_pool_epoch;
    std::string on_conn_err;
    bool stale_connect = false;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        connecting_ = false;
        // P2-05: publish server's latest (login_id, lease_epoch) into shared SessionPool immediately whenever another
        // holder still owns `sid`, so even if THIS connect cancels/aborts, the last holder closes with the true lease!
        if (deps_.pool.refcount(sid) > 0) deps_.pool.update_lease(sid, opened_login_id, opened_lease);
        const bool superseded_by_newer_login = opened_login_id > 0 && newest_login_id_ > opened_login_id;
        if (gen_.load() != gen0 || deps_.sidecar->generation() != expected_sc_gen || superseded_by_newer_login) {
            stale_connect = true;
            if (deps_.sidecar->generation() == expected_sc_gen && sid != session_id_ && deps_.pool.refcount(sid) == 0) {
                close_sid = sid;
                close_login_id = opened_login_id;
                close_lease = opened_lease;
            }
        } else {
            force_next_open_ = false;
            manual_relogin_ = false;
            const std::string prev_sid = session_id_;
            if (sid != prev_sid) {
                if (!prev_sid.empty()) (void)deps_.pool.release(prev_sid);
                deps_.pool.acquire(sid, opened_login_id, opened_lease);
                session_id_ = sid;
            } else {
                deps_.pool.update_lease(sid, opened_login_id, opened_lease);
            }
            login_id_ = opened_login_id;
            lease_epoch_ = opened_lease;
            newest_login_id_ = std::max(newest_login_id_, login_id_);
            if (pending_peer_login_ <= login_id_) {
                pending_peer_login_ = 0;
                pending_peer_lease_ = 0;
                pending_peer_ev_ = FeedJson();
            }
            gen_.fetch_add(1);
            sub_epoch_.fetch_add(1);
            try {
                on_connected(*r);
            } catch (const std::exception& e) {
                if (!session_id_.empty()) {
                    if (auto rel = deps_.pool.release_with_lease(session_id_)) {
                        close_sid = session_id_;
                        close_login_id = rel->login_id > 0 ? rel->login_id : login_id_;
                        close_lease = rel->lease_epoch > 0 ? rel->lease_epoch : lease_epoch_;
                        close_pool_epoch = rel->pool_epoch;
                    }
                }
                session_id_.clear();
                login_id_ = 0;
                lease_epoch_ = 0;
                connected_ = false;
                on_conn_err = e.what();
                last_error_ = broker::broker_error_message(scrub_error(on_conn_err));
            }
            if (on_conn_err.empty()) {
                retire_sim_terminals_locked();
                const std::int64_t now = deps_.clock.now_mono_ms();
                connected_ = true;
                immediate_reconnect_pending_ = false;
                degraded_ = false;
                sync_errors_ = 0;
                connected_at_mono_ = last_ok_mono_ = last_probe_mono_ = now;
                trades_dirty_ = true;
                maintenance_block_until_mono_ = 0;
                ca_expired_flag_ = false;
                last_error_.clear();
                usage_fetched_mono_ = 0;
            }
        }
    }
    const bool may_close =
        !close_sid.empty() &&
        (close_pool_epoch ? deps_.pool.still_unused(close_sid, *close_pool_epoch) : deps_.pool.refcount(close_sid) == 0);
    if (may_close) {
        FeedJson cp = {{"session_id", close_sid}};
        if (close_login_id > 0) cp["expect_login_id"] = close_login_id;
        if (close_lease > 0) cp["expect_lease_epoch"] = close_lease;
        (void)rpc("session.close", std::move(cp));
    }
    if (stale_connect || !on_conn_err.empty()) return get_status();
    refresh_ca_expiry(true);
    return get_status();
}

void ShioajiBrokerBase::disconnect() {
    std::string close_sid;
    std::int64_t close_login_id = 0;
    std::int64_t close_lease = 0;
    std::optional<std::uint64_t> close_pool_epoch;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        gen_.fetch_add(1);
        retire_sim_terminals_locked();
        on_disconnected();
        if (!session_id_.empty()) {
            if (auto rel = deps_.pool.release_with_lease(session_id_)) {
                close_sid = session_id_;
                close_login_id = rel->login_id > 0 ? rel->login_id : login_id_;
                close_lease = rel->lease_epoch > 0 ? rel->lease_epoch : lease_epoch_;
                close_pool_epoch = rel->pool_epoch;
            }
        }
        session_id_.clear();
        lease_epoch_ = 0;
        pending_report_wm_.reset();
        connected_ = false;
        degraded_ = false;
        skip_next_nonblocking_soft_probe_ = false;
        if (!ca_expired_flag_) last_error_.clear();
        trades_dirty_ = true;
        connected_at_mono_ = 0;
        cached_trades_by_id_.clear();
        omitted_trade_prices_.clear();
        ambiguous_trade_ids_.clear();
        has_incomplete_batch_ = false;
        active_ids_.clear();
    }
    // P1-08 + H6: re-check atomic pool release epoch AND pass expect_lease_epoch so a concurrent acquire cannot be torn down!
    if (!close_sid.empty() && close_pool_epoch && deps_.pool.still_unused(close_sid, *close_pool_epoch)) {
        FeedJson p = {{"session_id", close_sid}};
        if (close_login_id > 0) p["expect_login_id"] = close_login_id;
        if (close_lease > 0) p["expect_lease_epoch"] = close_lease;
        (void)rpc("session.close", std::move(p));
    }
}

void ShioajiBrokerBase::mark_healthy() {
    const std::int64_t now = deps_.clock.now_mono_ms();
    sync_errors_ = 0;
    degraded_ = false;
    skip_next_nonblocking_soft_probe_ = false;
    if (!ca_expired_flag_) last_error_.clear();
    last_ok_mono_ = now;
    if (connected_at_mono_ > 0 && now - connected_at_mono_ >= kStableSessionMs) {
        reconnect_attempts_ = 0;
        next_reconnect_mono_ = 0;
    }
}

void ShioajiBrokerBase::mark_query_ok() {
    if (!degraded_) sync_errors_ = 0;  // Never clear an order-sync failure from the query lane.
    last_ok_mono_ = deps_.clock.now_mono_ms();
}

std::string ShioajiBrokerBase::scrub_error(std::string_view msg) const {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);  // P1-1: broker_account_id_ is mutated under mutex_ in on_connected()
    return core::text::sanitize_sensitive_text(
        msg, {creds_.api_key, creds_.secret_key, creds_.ca_path, creds_.ca_password, creds_.person_id, broker_account_id_});
}

void ShioajiBrokerBase::degrade(const std::string& reason, bool disconnect_too) {
    degraded_ = true;
    if (disconnect_too) { connected_ = false; resync_pending_ = true; }  // P1-04: require full resync on reconnect
    last_error_ = scrub_error(reason);
}

void ShioajiBrokerBase::note_sync_failure(const std::string& what) {
    trades_dirty_ = true;
    ++sync_errors_;
    degrade(label() + "委託同步失敗：" + broker::broker_error_message(what), sync_errors_ >= 3);
}

bool ShioajiBrokerBase::is_healthy() {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    // V-P1-17: stay unhealthy while reconnect full-order resync is still pending (prevents premature order placement).
    return deps_.sidecar->ready() && connected_ && !degraded_ && !resync_pending_ && !session_id_.empty() &&
           !broker_account_id_.empty() && !has_incomplete_batch_;
}

bool ShioajiBrokerBase::session_connected_for_recovery() {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    // REG-P1-01: excludes resync_pending_ ONLY so deferred startup recovery can run SQLite sync & call complete_strand_resync().
    return deps_.sidecar->ready() && connected_ && !degraded_ && !session_id_.empty() && !broker_account_id_.empty();
}

bool ShioajiBrokerBase::check_session_health() {
    bool need_usage = false;
    bool need_probe = false;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!connected_ || degraded_) return false;
        const std::int64_t now = deps_.clock.now_mono_ms();
        const bool quiet_idle = !quota_.quiet_key().empty() && active_ids_.empty();
        need_usage = now - usage_fetched_mono_ >= (quiet_idle ? 1'800'000 : 300'000);
        const std::int64_t last = std::max({last_ok_mono_, last_probe_mono_, last_stream_mono_});
        need_probe = !(last > 0 && now - last < kHealthProbeMs);
        if (need_probe) last_probe_mono_ = now;
    }
    if (need_usage) (void)get_api_usage(false);
    refresh_ca_expiry(false);
    if (!need_probe) return is_healthy();
    if (!refresh_trades().first) {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (connected_ && sync_errors_ < 3) skip_next_nonblocking_soft_probe_ = true;
        return false;
    }
    return is_healthy();
}

bool ShioajiBrokerBase::take_reconnect_slot() {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    const std::int64_t now = deps_.clock.now_mono_ms();
    if (immediate_reconnect_pending_) {
        immediate_reconnect_pending_ = false;
        reconnect_attempts_ = 0;
    } else if (now < next_reconnect_mono_) return false;
    ++reconnect_attempts_;
    std::int64_t backoff = 30'000LL << std::min(std::max(reconnect_attempts_ - 1, 0), 10);
    backoff = std::min<std::int64_t>(backoff, 300'000);
    if (market::is_sinopac_maintenance_window(deps_.clock.now_utc_ms())) backoff = 300'000;  // silent
    next_reconnect_mono_ = now + backoff;
    return true;
}

void ShioajiBrokerBase::finish_reconnect() {
    std::unique_lock guard(mutex_);
    if (!connected_ || !resync_pending_ || connect_ran_finish_reconnect_) return;
    connect_ran_finish_reconnect_ = true;
    const auto gen0 = gen_.load();
    const auto trig = sync_trigger_;
    guard.unlock();
    // V-P1-17 + P1-04: keep resync_pending_=true until refresh_trades() AND AccountActor strand order sync succeed!
    if (!refresh_trades().first) {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (gen_.load() == gen0) degrade(label() + "重連後全量委託對帳失敗，維持鎖定待重試", false);
        return;
    }
    if (trig) {
        try { trig(); } catch (...) {}  // strand calls complete_strand_resync(gen0) only after SQLite settles cleanly
        return;
    }
    const auto standalone_wm = capture_report_watermark();
    complete_strand_resync(gen0);  // standalone broker without AccountActor (e.g. M3 unit tests)
    acknowledge_order_sync_clean_wm(gen0, standalone_wm);
}

void ShioajiBrokerBase::complete_strand_resync(std::int64_t expected_gen) {
    bool cleared = false;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (connected_ && !degraded_ && !has_incomplete_batch_ && resync_pending_ && gen_.load() == expected_gen) {
            resync_pending_ = false;
            recovered_session_epoch_ = session_invalid_epoch_;
            cleared = true;
        }
    }
    if (!cleared) return;
    // Strand and standalone callers acknowledge only their own verified watermark.
    resync_count_.fetch_add(1);
    on_resync_completed();
}

std::optional<std::pair<std::uint64_t, std::uint64_t>> ShioajiBrokerBase::capture_report_watermark() {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    return pending_report_wm_;
}

void ShioajiBrokerBase::acknowledge_order_sync_clean(std::int64_t expected_gen) {
    acknowledge_order_sync_clean_wm(expected_gen, capture_report_watermark());
}

void ShioajiBrokerBase::acknowledge_order_sync_clean_wm(
    std::int64_t expected_gen, std::optional<std::pair<std::uint64_t, std::uint64_t>> verified_wm) {
    if (deps_.sidecar->kind() != ShioajiTransportKind::Http || !verified_wm) return;
    FeedJson p;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!connected_ || degraded_ || has_incomplete_batch_ || session_id_.empty()) return;
        if (expected_gen > 0 && gen_.load() != expected_gen) return;
        p = session_params();
        p["sse_gen"] = verified_wm->first;
        p["watermark"] = verified_wm->second;
        // P2-07: clear pending_report_wm_ ONLY if it still equals the verified watermark (preserve any newer inner-sync wm!).
        if (pending_report_wm_ && *pending_report_wm_ == *verified_wm) pending_report_wm_.reset();
    }
    (void)rpc("report.ack_recovery", std::move(p), 5'000);
}

bool ShioajiBrokerBase::try_soft_probe_reconnect(bool nonblocking) {
    {
        std::function<void()> trig;
        {
            const std::lock_guard<std::recursive_mutex> lock(mutex_);
            if (deps_.sidecar->ready() && connected_ && !degraded_ && resync_pending_ && !session_id_.empty() &&
                !broker_account_id_.empty()) trig = sync_trigger_;
        }
        if (trig) { try { trig(); } catch (...) {} return true; }  // P1-04: session alive, only waiting for strand sync
    }
    bool soft_probe = false;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (nonblocking && skip_next_nonblocking_soft_probe_) {
            skip_next_nonblocking_soft_probe_ = false;
            return connected_ && sync_errors_ < 3;
        }
        skip_next_nonblocking_soft_probe_ = false;
        soft_probe = deps_.sidecar->ready() && connected_ && degraded_ && sync_errors_ < 3 &&
                     !manual_relogin_ && !force_next_open_ && !session_id_.empty() && !broker_account_id_.empty();
    }
    if (!soft_probe) return false;
    if (refresh_trades().first) {
        std::function<void()> trig;
        std::int64_t gen0 = 0;
        bool need_resync = false;
        {
            const std::lock_guard<std::recursive_mutex> lock(mutex_);
            need_resync = connected_ && resync_pending_;
            if (need_resync) { gen0 = gen_.load(); trig = sync_trigger_; }
        }
        if (need_resync) {
            if (trig) { try { trig(); } catch (...) {} }
            else {
                const auto standalone_wm = capture_report_watermark();
                complete_strand_resync(gen0);
                acknowledge_order_sync_clean_wm(gen0, standalone_wm);
            }
        }
        if (is_healthy()) return true;
    }
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    return connected_ && sync_errors_ < 3;
}

void ShioajiBrokerBase::prepare_reopen_locked() {
    bool atomic_reopen = false;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (login_id_ > 0 && !session_id_.empty()) {
            gen_.fetch_add(1); on_disconnected();
            connected_ = false; degraded_ = false; trades_dirty_ = true; force_next_open_ = true; atomic_reopen = true;
        }
    }
    if (!atomic_reopen) {
        disconnect();
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (login_id_ > 0) force_next_open_ = true;
    }
}

void ShioajiBrokerBase::reconnect_and_resync() {
    if (!connect().connected) return;
    std::unique_lock guard(mutex_);
    if (!connected_ || !resync_pending_ || connect_ran_finish_reconnect_) return;
    guard.unlock();
    finish_reconnect();  // Base connect() leaves the sync to us. TW and US already attempted it.
}

void ShioajiBrokerBase::launch_reconnect_worker() {
    std::thread prev;
    {
        const std::lock_guard<std::mutex> lock(sync_mu_);
        if (sync_stopped_ || reconnect_pending_->exchange(true)) return;
        prev = std::move(reconnect_thread_);
        reconnect_thread_ = std::thread([this, pending = reconnect_pending_]() {
            try { reconnect_and_resync(); } catch (...) {}
            pending->store(false);
        });
    }
    if (prev.joinable()) prev.join();
}

bool ShioajiBrokerBase::ensure_connected_impl(bool nonblocking) {
    if (is_healthy()) return true;
    if (has_incomplete_batch() && session_connected_for_recovery()) {
        if (nonblocking) schedule_async_sync();
        else (void)refresh_trades();
        return is_healthy();
    }
    if (try_soft_probe_reconnect(nonblocking)) return is_healthy();
    if (!deps_.sidecar->ready() || (nonblocking && reconnect_pending_->load())) return false;
    if (!take_reconnect_slot()) return false;
    prepare_reopen_locked();
    if (nonblocking) { launch_reconnect_worker(); return false; }
    reconnect_and_resync();
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    return connected_ && !degraded_ && !resync_pending_ && !has_incomplete_batch_;
}

bool ShioajiBrokerBase::ensure_connected() { return ensure_connected_impl(false); }
bool ShioajiBrokerBase::ensure_connected_nonblocking() { return ensure_connected_impl(true); }

void ShioajiBrokerBase::request_relogin() {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    manual_relogin_ = true;
    next_reconnect_mono_ = 0;  // V-P1-10: manual recovery never waits on prior auto-reconnect backoff
}

void ShioajiBrokerBase::refresh_ca_expiry(bool force) {
    FeedJson p;
    std::int64_t g0 = 0;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        const std::int64_t now = deps_.clock.now_mono_ms();
        if (!connected_ || session_id_.empty()) return;
        if (!force && ca_checked_mono_ != 0 && now - ca_checked_mono_ < 12LL * 3'600'000) return;
        ca_checked_mono_ = now;
        p = session_params();
        if (!creds_.person_id.empty()) p["person_id"] = creds_.person_id;
        g0 = gen_.load();
    }
    auto r = rpc("session.ca_expiry", std::move(p));
    if (!r) return;
    const std::string s = wire_str(field(*r, "expires_at"));
    if (const auto ms = core::parse_iso8601_utc_ms(s, core::NaiveTz::Taipei)) {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (gen_.load() == g0) ca_expire_ms_ = *ms;
    }
}

std::optional<std::int64_t> ShioajiBrokerBase::ca_expire_utc_ms() {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    return ca_expire_ms_;
}

std::optional<ApiUsage> ShioajiBrokerBase::get_api_usage(bool force) {
    FeedJson p;
    std::int64_t g0 = 0;
    const std::int64_t now = deps_.clock.now_mono_ms();
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!connected_ || session_id_.empty()) return usage_;
        if (!force && usage_ && now - usage_fetched_mono_ < 300'000) return usage_;
        p = session_params();
        g0 = gen_.load();
    }
    auto r = rpc("session.usage", std::move(p));
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!r) {
        if (gen_.load() == g0) usage_fetched_mono_ = now - 240'000;  // retry in 60 s
        return usage_;
    }
    if (field(*r, "connections").is_null() && field(*r, "bytes").is_null()) return usage_;
    ApiUsage u;
    u.connections = wire_int(field(*r, "connections")).value_or(0);
    u.bytes = wire_int(field(*r, "bytes")).value_or(0);
    u.limit_bytes = wire_int(field(*r, "limit_bytes")).value_or(0);
    u.remaining_bytes = wire_int(field(*r, "remaining_bytes")).value_or(0);
    if (gen_.load() == g0) {
        usage_ = u;
        usage_fetched_mono_ = now;
    }
    return usage_;
}

void ShioajiBrokerBase::fill_status_common(BrokerConnectionStatus& st) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    const bool sidecar_ready = deps_.sidecar->ready();
    st.connected = connected_ && sidecar_ready;
    st.degraded = degraded_ || resync_pending_ || has_incomplete_batch_ || !sidecar_ready;
    st.account_id = account_id_;
    st.shioaji_installed = sidecar_ready;
    st.supports_us_subbrokerage = true;
    if (degraded_) {
        st.message = sync_errors_ > 0
                         ? "連線降級（連續同步異常 " + std::to_string(sync_errors_) + " 次，已暫停新單）：" + last_error_
                         : "連線降級（已暫停新單，將於下個週期自動恢復）：" + last_error_;
    } else if (resync_pending_) st.message = "重連全量委託對帳中（暫停新單直至對帳完成）";
    else if (has_incomplete_batch_) st.message = "券商委託清單不完整，已保留可核對的委託並排程重查";
    else if (!sidecar_ready) st.message = "永豐連線服務重啟與恢復中，系統將自動重新登入並對帳";
    else if (!last_error_.empty()) st.message = broker::broker_error_message(last_error_);
    else if (connected_) st.message = "已連線至 " + account_id_;
    else st.message = "等待連線";
    st.usage = usage_;
    st.quota = quota_.stats();
    const CaStatus ca = ca_status_fields(ca_expire_ms_, ca_expired_flag_, deps_.clock.now_utc_ms());
    st.ca_expire_at = ca.expire_at;
    st.ca_days_left = ca.days_left;
    st.ca_expiry_warning = ca.warning;
    st.ca_expired = ca.expired;
    st.maintenance_window = market::is_sinopac_maintenance_window(deps_.clock.now_utc_ms());
}

void ShioajiBrokerBase::schedule_async_sync() {
    std::function<void()> trigger;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        trigger = sync_trigger_;
    }
    if (!trigger) return;
    const std::lock_guard<std::mutex> lock(sync_mu_);
    if (sync_stopped_ || sync_pending_->exchange(true)) return;  // coalesced: one pending sync at a time
    if (sync_thread_.joinable()) sync_thread_.join();             // the previous run already finished
    // P1-9: no raw `this` in the worker, and it is joined (stop_async_sync) before the broker goes away.
    sync_thread_ = std::thread([pending = sync_pending_, trigger = std::move(trigger)]() {
        try { trigger(); } catch (...) {}
        pending->store(false);
    });
}

void ShioajiBrokerBase::stop_async_sync() {
    std::thread sync_w, recon_w;
    {
        const std::lock_guard<std::mutex> lock(sync_mu_);
        sync_stopped_ = true;
        sync_w = std::move(sync_thread_);
        recon_w = std::move(reconnect_thread_);
    }
    const auto finish = [](std::thread& t) {
        if (!t.joinable()) return;
        if (t.get_id() == std::this_thread::get_id()) t.detach();
        else t.join();
    };
    finish(sync_w);
    finish(recon_w);
}

void ShioajiBrokerBase::on_event(const std::string& method, const FeedJson& params) {
    const std::string sid = wire_str(field(params, "session_id"));
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!sid.empty() && sid != session_id_) return;
    if (method == "evt.order" || method == "evt.trades") {
        trades_dirty_ = true;
        last_ok_mono_ = deps_.clock.now_mono_ms();
        schedule_async_sync();
        return;
    }
    if (method != "evt.session") return;
    const std::string kind = wire_str(field(params, "kind"));
    const std::int64_t ev_login = wire_int(field(params, "login_id")).value_or(0);
    if (kind == "relogin" || kind == "opened") newest_login_id_ = std::max(newest_login_id_, ev_login);
    // V-P1-09 + P2-04: treat a newer peer "opened" on our active shared sid identically to "relogin" so streams rebuild,
    // WITHOUT bumping gen_ when this broker itself is mid-connect() (avoids self-invalidating forced relogin!).
    const bool peer_replaced = kind == "relogin" || (kind == "opened" && connected_ && !session_id_.empty() && ev_login > login_id_);
    if (peer_replaced) {
        if (ev_login > 0 && ev_login <= login_id_) return;  // M02: ignore stale/duplicate peer login_id
        const std::int64_t ev_lease = wire_int(field(params, "lease_epoch")).value_or(0);
        if (connecting_) {
            if (ev_login > pending_peer_login_) {
                pending_peer_login_ = ev_login;
                pending_peer_lease_ = ev_lease;
                pending_peer_ev_ = params;
            }
            return;
        }
        if (connected_ && !verify_peer_relogin_account(params)) {  // H08: refuse silent adoption on account drift
            degrade(label() + "工作階段重連後目標帳戶變更或未簽署，已鎖定待重新驗證連線", true);
            return;
        }
        if (ev_login > 0 && connected_ && !degraded_) {
            login_id_ = ev_login;
            if (ev_lease > 0) lease_epoch_ = ev_lease;
            if (!session_id_.empty()) deps_.pool.update_lease(session_id_, ev_login, ev_lease);
            gen_.fetch_add(1);
            retire_sim_terminals_locked();
        }
        trades_dirty_ = true;
        on_streams_lost(params);
        sub_epoch_.fetch_add(1);
        schedule_async_sync();
        return;
    }
    // M4 P1-2: a late event of an OLDER login generation (the logout of the login a re-login replaced) never takes
    // the fresh login down.
    if (ev_login > 0 && ev_login < std::max(login_id_, newest_login_id_) && (kind == "session_down" || kind == "sdk_event")) return;
    if (kind == "session_down" || kind == "sidecar_exit") {
        const std::string why = wire_str(field(params, "reason"));
        const std::string friendly = broker::broker_error_message(why, /*allow_retry_hint=*/false);
        degrade(label() + "連線中斷" + (!friendly.empty() ? ("（" + friendly + "）") : std::string()) + "，系統將自動重新連線", true);
        return;
    }
    if (kind == "closed") {
        // D05-P1-5 + H6: closed event for our active login invalidates the local broker immediately -> reconnect!
        if (connected_ && (ev_login == 0 || ev_login >= login_id_)) {
            degrade(label() + "工作階段已關閉，系統將自動重新連線", true);
        }
        return;
    }
    if (kind != "sdk_event") return;
    const std::string ec_text = wire_str(field(params, "event_code"));
    const std::string rc_text = wire_str(field(params, "resp_code"));
    const auto digits = [](const std::string& s) {
        const std::string_view v = !s.empty() && s[0] == '-' ? std::string_view(s).substr(1) : std::string_view(s);
        return core::text::all_ascii_digits(v);
    };
    const std::optional<std::int64_t> ev = digits(ec_text) ? std::optional<std::int64_t>(std::stoll(ec_text)) : std::nullopt;
    const std::int64_t rc = digits(rc_text) ? std::stoll(rc_text) : 0;
    const bool rc_ok = rc == 0 || rc == 200;
    std::string info = wire_str(field(params, "info")), event = wire_str(field(params, "event"));
    if (info == "None") info.clear();
    if (event == "None") event.clear();
    const std::string txt = core::text::ascii_lower(info + " " + event);
    const auto has = [&txt](std::initializer_list<const char*> words) {
        for (const char* w : words) {
            if (txt.find(w) != std::string::npos) return true;
        }
        return false;
    };
    if (ev && (*ev == 0 || *ev == 13) && rc_ok) {
        if (degraded_ && connected_) trades_dirty_ = true;  // the next sync verifies + clears degraded
        schedule_async_sync();
        return;
    }
    if (ev && (*ev == 16 || *ev == 18) && rc_ok) return;
    const bool down = (ev && (*ev == 1 || *ev == 2 || *ev == 12)) ||
                      has({"disconnect", "downerror", "broken", "kick", "reconnecting"}) ||
                      (!rc_ok && has({"session", "socket", "timeout", "closed"}));
    if (!down) return;
    // M5-Fix P2-10: Python str(info or event)[:140] = 140 CODE POINTS (a byte cut could split a CJK character)
    const auto detail = broker::broker_error_message(scrub_error(!info.empty() ? info : event));
    degrade(label() + "連線中斷事件 (code=" + ec_text + "): " + detail,
            (ev && (*ev == 1 || *ev == 2)) || txt.find("kick") != std::string::npos);
}

std::optional<std::int64_t> ShioajiBrokerBase::last_order_poll_ok_mono() {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (has_incomplete_batch_ || last_trade_poll_mono_ == 0) return std::nullopt;
    return last_trade_poll_mono_;
}

void ShioajiBrokerBase::set_order_callback(std::function<void(const BrokerTradeStatus&)> cb) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    order_cb_ = std::move(cb);
}

void ShioajiBrokerBase::set_sync_trigger(std::function<void()> trigger) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    sync_trigger_ = std::move(trigger);
}

void ShioajiBrokerBase::on_sidecar_restarted() {
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        gen_.fetch_add(1);
        connected_ = false;  // the old session died with the process
        retire_sim_terminals_locked();
        on_disconnected();
        if (!session_id_.empty()) deps_.pool.release(session_id_);
        session_id_.clear();
        login_id_ = 0;
        force_next_open_ = false;  // No automatic force across processes. Keep explicit manual_relogin_.
        lease_epoch_ = pending_peer_login_ = pending_peer_lease_ = 0;
        pending_peer_ev_ = FeedJson();
        pending_report_wm_.reset();
        newest_login_id_ = 0;  // the fresh process numbers its logins from 1 again
        sub_epoch_.fetch_add(1);
        resync_pending_ = true;  // whoever re-opens the session next runs the FULL order sync
        last_error_ = label() + " sidecar 已重啟，等待重新登入";
    }
    // P1-4: the same back-off as ensure_connected - a crash-looping sidecar never turns into a login storm.
    if (!take_reconnect_slot()) return;
    // D05-P1-3: run blocking session.open + finish_reconnect off the SidecarSupervisor / strand thread.
    launch_reconnect_worker();
}

}  // namespace gt::broker
