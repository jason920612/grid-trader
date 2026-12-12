// GridTrader route C - shared Shioaji broker machinery (see shioaji_common.hpp).
#include "broker/shioaji_common.hpp"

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

RpcResult ShioajiBrokerBase::rpc(const std::string& method, FeedJson params, int timeout_ms) {
    const std::string req_sid = wire_str(field(params, "session_id"));
    RpcResult r = deps_.sidecar->call(method, std::move(params), timeout_ms);
    // M5-Fix P2-10: an RPC error text reaches order notes / events / the broker status (strict JSON): valid UTF-8 only
    if (!r && !core::text::valid_utf8(r.error().message)) r.error().message = core::text::sanitize_utf8(r.error().message);
    // D05-P1-5: SESSION_NOT_FOUND (-32011) proves our shared session died on the sidecar -> degrade immediately!
    if (!r && r.error().code == -32011 && !req_sid.empty()) {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (connected_ && session_id_ == req_sid) {
            degrade(label() + "工作階段已失效（SESSION_NOT_FOUND），已排程自動重連", true);
        }
    }
    return r;
}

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
        if (force_next_open_) {  // P1-3: a dead (possibly shared) session is really logged in again
            p["force"] = true;
            if (!manual_relogin_ && login_id_ > 0) p["expect_login_id"] = login_id_;  // CAS for auto-recovery only
        }
    }
    // D05-P1-3: NEVER hold mutex_ across the 60 s blocking session.open RPC (freezes shared event dispatcher!)
    auto r = rpc("session.open", std::move(p), kRpcLoginTimeoutMs);
    if (!r) return fail(label() + " Shioaji 連線失敗：" + r.error().message);
    const std::string sid = wire_str(field(*r, "session_id"));
    if (sid.empty()) return fail(label() + " Shioaji 連線失敗：session.open 未回傳 session_id");
    const std::int64_t opened_login_id = wire_int(field(*r, "login_id")).value_or(0);
    std::string close_sid;
    std::int64_t close_login_id = 0;
    std::string on_conn_err;
    bool stale_connect = false;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (gen_.load() != gen0 || deps_.sidecar->generation() != sc_gen0) {
            stale_connect = true;
            if (deps_.sidecar->generation() == sc_gen0 && sid != session_id_ && deps_.pool.refcount(sid) == 0) {
                close_sid = sid;
                close_login_id = opened_login_id;
            }
        } else {
            force_next_open_ = false;
            manual_relogin_ = false;
            const std::string prev_sid = session_id_;
            if (sid != prev_sid) {
                if (!prev_sid.empty()) deps_.pool.release(prev_sid);
                deps_.pool.acquire(sid);
                session_id_ = sid;
            }
            login_id_ = opened_login_id;
            newest_login_id_ = std::max(newest_login_id_, login_id_);
            gen_.fetch_add(1);
            sub_epoch_.fetch_add(1);
            try {
                on_connected(*r);
            } catch (const std::exception& e) {
                if (!session_id_.empty() && deps_.pool.release(session_id_)) {
                    close_sid = session_id_;
                    close_login_id = login_id_;
                }
                session_id_.clear();
                login_id_ = 0;
                connected_ = false;
                on_conn_err = e.what();
                last_error_ = scrub_error(on_conn_err);
            }
            if (on_conn_err.empty()) {
                const std::int64_t now = deps_.clock.now_mono_ms();
                connected_ = true;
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
    if (!close_sid.empty()) {
        FeedJson cp = {{"session_id", close_sid}};
        if (close_login_id > 0) cp["expect_login_id"] = close_login_id;
        (void)rpc("session.close", std::move(cp));
    }
    if (stale_connect || !on_conn_err.empty()) return get_status();
    refresh_ca_expiry(true);
    return get_status();
}

void ShioajiBrokerBase::disconnect() {
    std::string close_sid;
    std::int64_t close_login_id = 0;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        gen_.fetch_add(1);
        on_disconnected();
        if (!session_id_.empty() && deps_.pool.release(session_id_)) {
            close_sid = session_id_;
            close_login_id = login_id_;
        }
        session_id_.clear();
        connected_ = false;
        degraded_ = false;
        trades_dirty_ = true;
        connected_at_mono_ = 0;
        cached_updates_.clear();
        active_ids_.clear();
    }
    if (!close_sid.empty()) {
        FeedJson p = {{"session_id", close_sid}};
        if (close_login_id > 0) p["expect_login_id"] = close_login_id;  // V-P1-09: CAS prevents killing peer's newer login
        (void)rpc("session.close", std::move(p));
    }
}

void ShioajiBrokerBase::mark_healthy() {
    const std::int64_t now = deps_.clock.now_mono_ms();
    sync_errors_ = 0;
    degraded_ = false;
    if (!ca_expired_flag_) last_error_.clear();
    last_ok_mono_ = now;
    if (connected_at_mono_ > 0 && now - connected_at_mono_ >= kStableSessionMs) {
        reconnect_attempts_ = 0;
        next_reconnect_mono_ = 0;
    }
}

void ShioajiBrokerBase::mark_query_ok() {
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
    degrade(label() + "委託同步失敗：" + what, sync_errors_ >= 3);
}

bool ShioajiBrokerBase::is_healthy() {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    // V-P1-17: stay unhealthy while reconnect full-order resync is still pending (prevents premature order placement).
    return deps_.sidecar->ready() && connected_ && !degraded_ && !resync_pending_ && !session_id_.empty() &&
           !broker_account_id_.empty();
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
    // D05-P1-3: run usage/CA/trades RPCs strictly outside mutex_
    if (need_usage) (void)get_api_usage(false);
    refresh_ca_expiry(false);
    if (!need_probe) return is_healthy();
    return refresh_trades().first && is_healthy();
}

bool ShioajiBrokerBase::take_reconnect_slot() {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    const std::int64_t now = deps_.clock.now_mono_ms();
    if (now < next_reconnect_mono_) return false;
    ++reconnect_attempts_;
    std::int64_t backoff = 30'000LL << std::min(std::max(reconnect_attempts_ - 1, 0), 10);
    backoff = std::min<std::int64_t>(backoff, 300'000);
    if (market::is_sinopac_maintenance_window(deps_.clock.now_utc_ms())) backoff = 300'000;  // silent
    next_reconnect_mono_ = now + backoff;
    return true;
}

void ShioajiBrokerBase::finish_reconnect() {
    bool resync = false;
    std::int64_t gen0 = 0;
    std::function<void()> trig;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        resync = connected_ && resync_pending_;
        if (resync) { gen0 = gen_.load(); trig = sync_trigger_; }
    }
    if (!resync) return;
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
    complete_strand_resync(gen0);  // standalone broker without AccountActor (e.g. M3 unit tests)
}

void ShioajiBrokerBase::complete_strand_resync(std::int64_t expected_gen) {
    bool cleared = false;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (connected_ && !degraded_ && resync_pending_ && gen_.load() == expected_gen) {
            resync_pending_ = false;
            cleared = true;
        }
    }
    if (!cleared) return;
    resync_count_.fetch_add(1);
    on_resync_completed();
}

bool ShioajiBrokerBase::try_soft_probe_reconnect() {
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
        if (need_resync) { if (trig) { try { trig(); } catch (...) {} } else { complete_strand_resync(gen0); } }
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

void ShioajiBrokerBase::launch_reconnect_worker() {
    std::thread prev;
    {
        const std::lock_guard<std::mutex> lock(sync_mu_);
        if (sync_stopped_ || reconnect_pending_->exchange(true)) return;
        prev = std::move(reconnect_thread_);
        reconnect_thread_ = std::thread([this, pending = reconnect_pending_]() {
            try {
                (void)connect();
                bool stopped = false;
                { const std::lock_guard<std::mutex> lk(sync_mu_); stopped = sync_stopped_; }
                if (!stopped) finish_reconnect();
            } catch (...) {}
            pending->store(false);
        });
    }
    if (prev.joinable()) prev.join();
}

bool ShioajiBrokerBase::ensure_connected_impl(bool nonblocking) {
    if (is_healthy()) return true;
    if (try_soft_probe_reconnect()) return is_healthy();
    if (!deps_.sidecar->ready() || (nonblocking && reconnect_pending_->load())) return false;
    if (!take_reconnect_slot()) return false;
    prepare_reopen_locked();
    if (nonblocking) { launch_reconnect_worker(); return false; }
    (void)connect();
    finish_reconnect();
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    return connected_ && !degraded_ && !resync_pending_;
}

bool ShioajiBrokerBase::ensure_connected() { return ensure_connected_impl(false); }
bool ShioajiBrokerBase::ensure_connected_nonblocking() { return ensure_connected_impl(true); }

void ShioajiBrokerBase::request_relogin() {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    force_next_open_ = true;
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
    st.connected = connected_;
    st.degraded = degraded_ || resync_pending_;  // V-P1-10: surface resync_pending_ honestly to UI
    st.account_id = account_id_;
    st.shioaji_installed = deps_.sidecar->ready();
    st.supports_us_subbrokerage = true;
    if (degraded_) st.message = "連線降級（連續同步異常 " + std::to_string(sync_errors_) + " 次，已暫停新單）：" + last_error_;
    else if (resync_pending_) st.message = "重連全量委託對帳中（暫停新單直至對帳完成）";
    else if (!last_error_.empty()) st.message = last_error_;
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
    // V-P1-09: treat a newer peer "opened" on our active shared sid identically to "relogin" so streams rebuild!
    const bool peer_replaced = kind == "relogin" || (kind == "opened" && connected_ && !session_id_.empty() && ev_login > login_id_);
    if (peer_replaced) {
        if (ev_login != 0 && ev_login == login_id_) return;
        if (ev_login > 0 && connected_ && !degraded_) login_id_ = ev_login;
        trades_dirty_ = true;
        on_streams_lost();
        sub_epoch_.fetch_add(1);
        return;
    }
    // M4 P1-2: a late event of an OLDER login generation (the logout of the login a re-login replaced) never takes
    // the fresh login down.
    if (ev_login > 0 && ev_login < std::max(login_id_, newest_login_id_) && (kind == "session_down" || kind == "sdk_event")) return;
    if (kind == "session_down" || kind == "sidecar_exit") {
        const std::string why = wire_str(field(params, "reason"));
        degrade(label() + "連線中斷（" + (!why.empty() ? (kind + ": " + why) : kind) + "），已排程自動重連", true);
        return;
    }
    if (kind == "closed") {
        // D05-P1-5: unexpected close of our active generation accelerates health probe (a peer relogin sends "relogin" next)
        if (connected_ && (ev_login == 0 || ev_login >= login_id_)) {
            trades_dirty_ = true;
            last_probe_mono_ = 0;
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
    const std::string detail(core::text::truncate_utf8_code_points(!info.empty() ? info : event, 140));
    degrade(label() + "連線中斷事件 (code=" + ec_text + "): " + detail,
            (ev && (*ev == 1 || *ev == 2)) || txt.find("kick") != std::string::npos);
}

std::pair<bool, std::vector<FeedJson>> ShioajiBrokerBase::refresh_trades() {
    FeedJson p;
    std::int64_t gen0 = 0;
    std::string sid0;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!connected_ || session_id_.empty()) return {false, {}};
        gen0 = gen_.load();
        sid0 = session_id_;
        trades_dirty_ = false;  // a callback during the RPC re-dirties it
        p = session_params();
        p["account"] = account_kind();
    }
    auto r = rpc("order.sync", std::move(p), kRpcSyncTimeoutMs);
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    // P1-18: discard responses from an older session generation so reconnect never applies stale trades or clears degraded_
    if (gen_.load() != gen0 || session_id_ != sid0 || !connected_) return {false, {}};
    if (!r) {
        note_sync_failure(r.error().message);
        return {false, {}};
    }
    const std::string want_type = account_kind() == "us" ? "H" : "S";
    std::vector<FeedJson> ours;
    std::map<std::string, BrokerTradeStatus> fresh;
    for (const FeedJson& t : field(*r, "trades")) {
        const FeedJson& acct_obj = field(field(field(t, "trade"), "order"), "account");
        const std::string acct = wire_str(field(acct_obj, "account_id"));
        const std::string atype = core::text::ascii_upper(wire_str(field(acct_obj, "account_type")));
        if (!atype.empty() && atype != want_type) continue;  // D05-P2: cross S/H isolation on shared session
        if (!broker_account_id_.empty() && !acct.empty() && acct != broker_account_id_) continue;  // other account
        ours.push_back(t);
        if (auto st = parse_trade(t)) {
            if (is_terminal(st->status) && !st->price_is_tentative) active_ids_.erase(st->broker_order_id);
            else active_ids_.insert(st->broker_order_id);
            fresh[st->broker_order_id] = *st;
        }
    }
    for (auto it = active_ids_.begin(); it != active_ids_.end();) {
        if (fresh.count(*it) == 0) it = active_ids_.erase(it);
        else ++it;
    }
    cached_updates_ = std::move(fresh);
    last_trade_poll_mono_ = deps_.clock.now_mono_ms();
    mark_healthy();
    return {true, std::move(ours)};
}

std::map<std::string, BrokerTradeStatus> ShioajiBrokerBase::sync_open_orders(const std::vector<std::string>& ids, bool force) {
    std::map<std::string, BrokerTradeStatus> out;
    if (ids.empty()) return out;
    std::int64_t gen_before = 0;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        // V-P1-15: NEVER return an empty map when disconnected or sync fails — silent {} triggers false vanished-order
        // NeedsReview and premature tentative-fill finalization when reconnect_thread_ restores connected_=true!
        if (!connected_ || session_id_.empty()) {
            throw std::runtime_error(label() + " 尚未連線，無法同步在途委託狀態");
        }
        gen_before = gen_.load();
        const bool fresh_enough = !force && !trades_dirty_ && deps_.clock.now_mono_ms() - last_trade_poll_mono_ < 25'000;
        if (fresh_enough) {
            bool all = true;
            for (const auto& id : ids) {
                const auto it = cached_updates_.find(id);
                if (it == cached_updates_.end() || it->second.price_is_tentative) all = false;
                else out[id] = it->second;
            }
            if (all) return out;
            out.clear();
        }
    }
    if (!refresh_trades().first) {
        bool retry_ok = false;
        bool still_conn = false;
        {
            const std::lock_guard<std::recursive_mutex> lock(mutex_);
            still_conn = connected_;
        }
        if (gen_.load() != gen_before && still_conn) retry_ok = refresh_trades().first;
        if (!retry_ok) throw std::runtime_error(label() + " 委託狀態同步失敗或連線世代已變更");
    }
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    for (const auto& id : ids) {
        if (const auto it = cached_updates_.find(id); it != cached_updates_.end()) out[id] = it->second;
    }
    return out;
}

std::optional<BrokerTradeStatus> ShioajiBrokerBase::get_order_status(const std::string& id) {
    try {
        auto m = sync_open_orders({id}, true);
        const auto it = m.find(id);
        if (it == m.end()) return std::nullopt;
        return it->second;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::vector<BrokerTradeStatus> ShioajiBrokerBase::list_all_trades() {
    const std::int64_t gen_before = gen_.load();
    if (!refresh_trades().first) {
        bool retry_ok = false;
        bool still_conn = false;
        {
            const std::lock_guard<std::recursive_mutex> lock(mutex_);
            still_conn = connected_;
        }
        if (gen_.load() != gen_before && still_conn) retry_ok = refresh_trades().first;
        if (!retry_ok) throw std::runtime_error(label() + " 無法取得券商委託清單（連線異常或世代變更）");
    }
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<BrokerTradeStatus> out;
    for (const auto& [id, st] : cached_updates_) out.push_back(st);
    return out;
}

std::optional<std::int64_t> ShioajiBrokerBase::last_order_poll_ok_mono() {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (last_trade_poll_mono_ == 0) return std::nullopt;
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

std::pair<bool, std::string> ShioajiBrokerBase::cancel_order(const std::string& id) {
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!connected_ || session_id_.empty()) return {false, label() + " Shioaji 尚未連線，無法撤單"};
    }
    if (const auto cur = get_order_status(id)) {
        if (cur->status == TradeStatus::Filled) return {false, "委託 " + id + " 已全部成交，無法撤單"};
        if (cur->status == TradeStatus::Cancelled || cur->status == TradeStatus::Rejected) {
            const std::lock_guard<std::recursive_mutex> lock(mutex_);
            active_ids_.erase(id);
            return {true, label() + "委託 " + id + " 已處於撤單／拒單終態"};
        }
    }
    FeedJson p;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        trades_dirty_ = true;
        p = session_params();
        p["order_id"] = id;
        p["account"] = account_kind();
        p["timeout_ms"] = 22'000;     // V-P1-14: strictly < kRpcCancelTimeoutMs (25s) so C++ never times out early
        p["max_queue_ms"] = 12'000;   // survive queued behind order.sync while leaving >= 10s for SDK cancel
    }
    auto r = rpc("order.cancel", std::move(p), kRpcCancelTimeoutMs);
    if (!r) {
        if (r.error().code == -32021) return {false, "找不到" + label() + "委託單 " + id};
        return {false, label() + "撤單失敗：" + r.error().message};
    }
    const auto [resp_ok, resp_msg] = inspect_cancel_response(*r);
    if (const auto after = get_order_status(id)) {  // second verification against a fresh broker snapshot
        if (after->status == TradeStatus::Filled) return {false, "撤單瞬間委託 " + id + " 已成交，將改以成交入帳"};
        if (after->status == TradeStatus::Cancelled || after->status == TradeStatus::Rejected) {
            const std::lock_guard<std::recursive_mutex> lock(mutex_);
            active_ids_.erase(id);
            return {true, label() + "已確認撤銷委託單 " + id};
        }
    }
    if (resp_ok == false) return {false, label() + "撤單遭拒：" + (resp_msg.empty() ? std::string("券商回報撤單失敗") : resp_msg)};
    return {true, "已向" + label() + "送出撤單請求 " + id + "（等待交易所確認撤銷）"};
}

void ShioajiBrokerBase::on_sidecar_restarted() {
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        gen_.fetch_add(1);
        connected_ = false;  // the old session died with the process
        on_disconnected();
        if (!session_id_.empty()) deps_.pool.release(session_id_);
        session_id_.clear();
        login_id_ = 0;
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
