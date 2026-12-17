// GridTrader route C - SinoPac US sub-brokerage broker (see shioaji_us.hpp).
#include "broker/shioaji_us.hpp"
#include "broker/shioaji_identity.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "market/feeds/feed_json_parse.hpp"
#include "market/session_us.hpp"
#include "market/status_map.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <future>

namespace gt::broker {

struct ShioajiUSBroker::Guard {
    std::mutex m;
    bool alive{true};
    std::future<void> reference_check;
    std::optional<std::int64_t> last_check;
};

namespace {

BrokerOrderResult rejected(std::string msg, BrokerErrorCode code = BrokerErrorCode::None) {
    BrokerOrderResult r;
    r.status = OrderOutcome::Rejected;
    r.message = std::move(msg);
    r.error_code = code;
    return r;
}

std::string_view tif_wire(TifType t) {
    switch (t) {
        case TifType::Atc: return "ATC";
        case TifType::Ioc: return "IOC";  // refused by the sidecar (not sent)
        case TifType::Fok: return "FOK";
        case TifType::Day:
        case TifType::Rod: return "DAY";
    }
    return "DAY";
}

}  // namespace

ShioajiUSBroker::ShioajiUSBroker(ShioajiDeps deps, ShioajiCredentials creds, core::Ratio fee_rate_pct)
    : ShioajiBrokerBase(deps, std::move(creds), core::Market::US), fee_rate_pct_(fee_rate_pct),
      guard_(std::make_shared<Guard>()) {
    handler_key_ = "us:" + std::to_string(reinterpret_cast<std::uintptr_t>(this));
    deps_.sidecar->add_event_handler(handler_key_, [g = guard_, this](const std::string& m, const FeedJson& p) {
        const std::lock_guard<std::mutex> lock(g->m);
        if (g->alive) on_event(m, p);
    });
    deps_.sidecar->add_restart_handler(handler_key_, [g = guard_, this](int) {
        const std::lock_guard<std::mutex> lock(g->m);
        if (g->alive) on_sidecar_restarted();
    });
}

ShioajiUSBroker::~ShioajiUSBroker() {
    deps_.sidecar->remove_handlers(handler_key_);
    {
        const std::lock_guard<std::mutex> lock(guard_->m);
        guard_->alive = false;
    }
    if (guard_->reference_check.valid()) guard_->reference_check.wait();
    stop_async_sync();  // P1-9
    disconnect();
}

BrokerConnectionStatus ShioajiUSBroker::connect() {
    const auto st = ShioajiBrokerBase::connect();
    std::vector<std::string> desired;
    std::function<void()> trig;
    bool resync_pending = false;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        desired = desired_;
        trig = sync_trigger_;
        resync_pending = resync_pending_;
    }
    if (st.connected && resync_pending) {
        // V-P1-17 + V-P1-10: finish trade resync, clear resync_pending_, and resubscribe via on_resync_completed()!
        finish_reconnect();
    } else if (st.connected && !desired.empty()) {
        (void)refresh_trades();
        if (trig) {
            try {
                trig();
            } catch (...) {
            }
        }
        (void)sync_subscriptions(desired, {}, {});  // P2-14: resubscribe
    }
    return get_status();
}

// ShioajiUSBroker::on_resync_completed and verify_peer_relogin_account live in shioaji_quote_guards.cpp.

std::vector<FeedJson> ShioajiUSBroker::consume_attach_halts_locked(std::int64_t login) {
    std::vector<FeedJson> replay;
    for (auto it = pending_attach_overflow_.begin(); it != pending_attach_overflow_.end();) {
        const auto& [sid, lid] = it->first;
        if (sid != session_id_ || lid > login) { ++it; continue; }
        if (lid == 0 || lid == login) {
            recent_live_halts_overflowed_ = true;
            overflow_max_seq_ = std::max(overflow_max_seq_, it->second);
        }
        it = pending_attach_overflow_.erase(it);
    }
    const auto pit = pending_attach_halts_.find(session_id_);
    if (pit == pending_attach_halts_.end()) return replay;
    std::erase_if(pit->second, [&](const FeedJson& ev) {
        const auto lid = wire_int(field(ev, "login_id")).value_or(0);
        if (lid > login) return false;
        if (lid > 0 && lid < login) return true;
        if (const auto seq = wire_int(field(ev, "seq"))) {
            if (recent_live_halts_.size() >= 256) {
                recent_live_halts_.pop_front();
                recent_live_halts_overflowed_ = true;
                overflow_max_seq_ = std::max(overflow_max_seq_, *seq);
            }
            recent_live_halts_.push_back(ev);
        }
        replay.push_back(ev);
        return true;
    });
    if (pit->second.empty()) pending_attach_halts_.erase(pit);
    return replay;
}

void ShioajiUSBroker::on_streams_lost(const FeedJson& session_ev) {
    subscribed_.clear();
    // R6-RT-P1-02 + H10 + H11: drop previous login's live halts, preserve any live SSE halts already tagged with the
    // NEW login_id, and atomically re-apply the fresh halt snapshot when present. On Python relogin (no snapshot
    // endpoint), preserve active halts conservatively instead of clearing them blind!
    const std::int64_t ev_login = wire_int(field(session_ev, "login_id")).value_or(0);
    std::deque<FeedJson> kept_live;
    if (ev_login > 0) {
        for (auto& ev : recent_live_halts_) {
            if (wire_int(field(ev, "login_id")).value_or(0) == ev_login) kept_live.push_back(std::move(ev));
        }
    }
    recent_live_halts_ = std::move(kept_live);
    recent_live_halts_overflowed_ = false;
    overflow_max_seq_ = -1;
    const auto replay_for_login = consume_attach_halts_locked(ev_login);
    const bool has_snap = field(session_ev, "us_halts").is_array() || field(session_ev, "halt_snapshot_gen").is_number_integer();
    // R12-17: merge future-login buffered halts for ev_login BEFORE snapshot replay, preserve monotonic last_halt_publish_seq_
    // across same-session relogin, and NEVER let an older session snapshot (publish_seq <= last_halt_publish_seq_) wipe newer coverage!
    if (has_snap) {
        const auto snap_ps = wire_int(field(session_ev, "publish_seq")).value_or(0);
        const bool snap_is_stale = (snap_ps > 0 && static_cast<std::uint64_t>(snap_ps) <= last_halt_publish_seq_);
        if (!snap_is_stale) {
            // Keep the old sets until the replacement has been validated and compared.
            halt_snapshot_gen_ = 0; halt_watermark_seq_ = -1;
            FeedJson snap_ev{{"session_id", session_id_}, {"region", "US"}, {"scope", "snapshot"},
                             {"snapshot_gen", wire_int(field(session_ev, "halt_snapshot_gen")).value_or(0)},
                             {"halts", field(session_ev, "us_halts").is_array() ? field(session_ev, "us_halts") : FeedJson::array()}};
            if (snap_ps > 0) snap_ev["publish_seq"] = snap_ps;
            if (field(session_ev, "halt_coverage_ok").is_boolean()) snap_ev["halt_coverage_ok"] = field(session_ev, "halt_coverage_ok").get<bool>();
            if (const auto wm = wire_int(field(session_ev, "watermark_seq"))) snap_ev["watermark_seq"] = *wm;
            apply_halt_event_locked(snap_ev);
        }
    } else if (deps_.sidecar->kind() == ShioajiTransportKind::Http) {
        halt_coverage_ok_ = false;
    }
    for (const FeedJson& ev : replay_for_login) {
        const std::string sc = wire_str(field(ev, "scope"));
        if (!has_snap || sc == "coverage" || sc == "snapshot") apply_halt_event_locked(ev);
    }
    if (deps_.sidecar->kind() == ShioajiTransportKind::Http && (recent_live_halts_overflowed_ || !halt_coverage_ok_) &&
        !session_id_.empty()) {
        last_halt_resync_req_mono_ = deps_.clock.now_mono_ms();
        deps_.sidecar->request_halt_resync(session_id_);
    }
    focus_active_sym_.clear(); focus_tick_extra_ = false;
    if (!session_id_.empty()) (void)deps_.pool.grant_streams(session_id_, "us", 0);
}

core::BrokerType ShioajiUSBroker::broker_type() const noexcept {
    return creds_.simulation ? core::BrokerType::ShioajiSim : core::BrokerType::ShioajiLive;
}

std::string ShioajiUSBroker::norm(const std::string& s) { return core::text::ascii_upper(core::text::py_strip(s)); }

void ShioajiUSBroker::on_connected(const FeedJson& r) {
    const FeedJson& us = field(r, "us_account");
    if (!us.is_object()) {
        account_id_ = "未偵測到 H 複委託帳戶";
        throw std::runtime_error(field(r, "stock_account").is_object()
                                     ? "已登入永豐 API（偵測到台股 S 帳戶），但此組 API Key 未回傳美股複委託 H 帳戶。請至永豐金證券 API 管理後台確認已勾選「複委託」權限並完成複委託 API 簽署（加開後可能需重新產生 API Key）。"
                                     : "已登入永豐 API，但未偵測到美股複委託 H 帳戶，請確認已完成複委託開戶與 API 約定書簽署。");
    }
    auto strict_id = [](const FeedJson& v) { return v.is_string() ? std::string(core::text::py_strip(v.get_ref<const std::string&>())) : std::string(); };
    const std::string aid = strict_id(field(us, "account_id"));
    const std::string bid = strict_id(field(us, "broker_id"));
    if (aid.empty() || (!creds_.simulation && bid.empty())) {
        throw std::runtime_error("永豐美股複委託 H 帳戶缺少完整 account_id/broker_id，已拒絕連線。");
    }
    // P1-06: on Live, require explicit boolean signed == true (missing/malformed rejected fail-closed!).
    if (!creds_.simulation && !(field(us, "signed").is_boolean() && field(us, "signed").get<bool>())) {
        account_id_ = core::text::mask_broker_account_id("H-", aid, "UNSIGNED");
        throw std::runtime_error("偵測到美股複委託 H 帳戶尚未完成永豐 API 約定書簽署（signed!=True），實盤禁止連線。");
    }
    // R7-01: enforce pinned account identity across ALL auto-reconnect / reused-session paths!
    if (!pinned_account_id_.empty() &&
        (aid != pinned_account_id_ || (!pinned_broker_id_.empty() && bid != pinned_broker_id_))) {
        throw std::runtime_error("偵測到美股複委託 H 帳戶識別碼與原先鎖定帳戶不符（帳戶漂移保護），已拒絕自動重連，請於設定頁重新確認帳戶。");
    }
    if (pinned_account_id_.empty()) {
        pinned_account_id_ = aid;
        pinned_broker_id_ = bid;
    }
    account_id_ = core::text::mask_broker_account_id("H-", aid, "CONNECTED");
    broker_id_ = bid;
    broker_account_id_ = aid;
    subscribed_.clear();
    const bool reused = field(r, "reused").is_boolean() && field(r, "reused").get<bool>();
    const auto open_snap_gen = wire_int(field(r, "halt_snapshot_gen")).value_or(0);
    const bool had_snap = (open_snap_gen > 0 || field(r, "us_halts").is_array());
    const bool same_sid = (session_id_ == last_halt_sid_);
    if (!reused || !same_sid) {
        if (!had_snap) halt_book_.clear();
        halt_snapshot_gen_ = 0; halt_watermark_seq_ = -1;
        if (!same_sid) last_halt_publish_seq_ = 0;
        std::deque<FeedJson> kept_live;
        if (same_sid && login_id_ > 0) {
            for (auto& ev : recent_live_halts_) {
                if (wire_int(field(ev, "login_id")).value_or(0) == login_id_) kept_live.push_back(std::move(ev));
            }
        }
        recent_live_halts_ = std::move(kept_live);
        recent_live_halts_overflowed_ = false; overflow_max_seq_ = -1; last_halt_resync_req_mono_ = 0;
    }
    last_halt_sid_ = session_id_;
    const auto replay_for_login = consume_attach_halts_locked(login_id_);
    const FeedJson& cov = field(r, "halt_coverage_ok");
    const bool server_cov = cov.is_boolean() ? cov.get<bool>() : (deps_.sidecar->kind() != ShioajiTransportKind::Http);
    const auto open_ps = wire_int(field(r, "publish_seq")).value_or(0);
    const bool open_stale = same_sid && open_ps > 0 && static_cast<std::uint64_t>(open_ps) <= last_halt_publish_seq_;
    if (!open_stale) halt_coverage_ok_ = server_cov && !recent_live_halts_overflowed_;
    else if (recent_live_halts_overflowed_) halt_coverage_ok_ = false;
    if (had_snap && !open_stale) {
        FeedJson snap_ev{{"session_id", session_id_}, {"region", "US"}, {"scope", "snapshot"}, {"snapshot_gen", open_snap_gen},
                         {"halts", field(r, "us_halts").is_array() ? field(r, "us_halts") : FeedJson::array()},
                         {"halt_coverage_ok", server_cov}};
        if (open_ps > 0) snap_ev["publish_seq"] = open_ps;
        if (const auto wm = wire_int(field(r, "watermark_seq"))) snap_ev["watermark_seq"] = *wm;
        apply_halt_event_locked(snap_ev);
    }
    for (const FeedJson& ev : replay_for_login) {
        const std::string sc = wire_str(field(ev, "scope"));
        if (!had_snap || sc == "coverage" || sc == "snapshot") apply_halt_event_locked(ev);
    }
    if (deps_.sidecar->kind() == ShioajiTransportKind::Http && recent_live_halts_overflowed_) {
        last_halt_resync_req_mono_ = deps_.clock.now_mono_ms();
        deps_.sidecar->request_halt_resync(session_id_);
    }
    snap_book_.clear(); own_tick_ts_.clear(); own_book_ts_.clear(); last_book_.clear();
    spike_candidate_.clear(); focus_active_sym_.clear(); focus_tick_extra_ = false; last_quote_rpc_mono_ = 0;
}

void ShioajiUSBroker::on_disconnected() {
    subscribed_.clear(); halt_book_.clear_all(); halt_snapshot_gen_ = 0; last_halt_publish_seq_ = 0; halt_watermark_seq_ = -1;
    recent_live_halts_.clear(); recent_live_halts_overflowed_ = false; overflow_max_seq_ = -1;
    last_halt_resync_req_mono_ = 0; pending_attach_overflow_.clear(); last_halt_sid_.clear(); pending_attach_halts_.clear();
    halt_coverage_ok_ = (deps_.sidecar->kind() != ShioajiTransportKind::Http);
    snap_cache_.clear(); snap_book_.clear(); own_tick_ts_.clear(); own_book_ts_.clear(); last_book_.clear();
    resume_after_ms_.clear(); exchange_resume_after_ms_.clear(); market_resume_after_ms_ = 0;
    spike_candidate_.clear(); focus_active_sym_.clear(); focus_tick_extra_ = false; last_quote_rpc_mono_ = 0;
    deps_.market_data.clear_broker_quotes(feeds::QuoteSource::ShioajiUs);
    if (!session_id_.empty()) (void)deps_.pool.grant_streams(session_id_, "us", 0);
}

BrokerConnectionStatus ShioajiUSBroker::get_status() {
    BrokerConnectionStatus st;
    st.broker_type = broker_type();
    st.mode_label = creds_.simulation ? "永豐 Shioaji 美股模擬 (H帳戶)" : "永豐 Shioaji 美股實盤 (H帳戶)";
    st.market = core::Market::US;
    st.currency = "USD";
    fill_status_common(st);
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    st.subscribed_count = us_stream_count_locked();
    // P1-08 (Rule 7): honestly surface US halt coverage resync in status message instead of silent green!
    if (deps_.sidecar->kind() == ShioajiTransportKind::Http && connected_ && !degraded_ && !resync_pending_ &&
        !halt_coverage_ok_) {
        st.message = "已連線至 " + account_id_ + "（美股停牌覆蓋自動同步中，買單暫緩、保護性賣單將核驗個股即時狀態後放行）";
    }
    return st;
}

bool ShioajiUSBroker::is_halted(const std::string& symbol) const {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    return halted_locked(norm(symbol));
}

bool ShioajiUSBroker::is_halt_coverage_ok() const {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    return halt_coverage_ok_;
}

// Caller holds mutex_. Closed-market quotes may be held longer than the normal polling TTL.
std::int64_t ShioajiUSBroker::effective_snap_ttl_ms(const std::string& sym) {
    const auto it = snap_cache_.find(sym);
    if (it != snap_cache_.end() && quota_.quiet_hold_valid(it->second.second, deps_.clock.now_mono_ms() - it->second.first)) {
        quota_.record_quiet_hold_hit();
        return kQuietHoldTtlMs;
    }
    if (subscribed_.count(sym) == 0) return 15'000;
    if (it != snap_cache_.end() && it->second.second.is_stale) {
        return market::us_market_session(deps_.clock.now_utc_ms()).is_rth ? 15'000 : 180'000;
    }
    return 60'000;
}

std::optional<feeds::Quote> ShioajiUSBroker::fresh_cached(const std::string& sym) {
    const auto it = snap_cache_.find(sym);
    if (it != snap_cache_.end() && deps_.clock.now_mono_ms() - it->second.first < effective_snap_ttl_ms(sym)) {
        feeds::Quote q = it->second.second;
        overlay_quote_halt(q, halted_locked(sym));
        // M4-Fix-2 P1-14 + V-09: cached Snapshot AND StreamTick quotes age out after 60 s (never trigger when stale)
        const std::int64_t now_utc = deps_.clock.now_utc_ms();
        if (q.ts_utc_ms - now_utc > kUsSnapshotFreshMs) return std::nullopt;
        if ((q.origin == feeds::QuoteOrigin::Snapshot || q.origin == feeds::QuoteOrigin::StreamTick) &&
            (q.ts_utc_ms <= 0 || now_utc - q.ts_utc_ms > kUsSnapshotFreshMs)) {
            q.is_stale = true;
        }
        return q;
    }
    return std::nullopt;
}

void ShioajiUSBroker::store_snapshot(const std::string& sym, feeds::Quote& q, const FeedJson& row,
                                     std::optional<LiveBookEvent> book_hint) {
    const std::int64_t mono = deps_.clock.now_mono_ms();
    const auto now = deps_.clock.now_utc_ms();
    if (q.ts_utc_ms - now > kUsSnapshotFreshMs) {
        q = rejected_refresh(q, halted_locked(sym));
        return;
    }
    const auto prev_it = snap_cache_.find(sym);
    const auto* prev_q = prev_it == snap_cache_.end() ? nullptr : &prev_it->second.second;
    // An expired polling interval never lets an older source change the cache or corroborate a spike.
    if (newer_same_day_quote(prev_q, quote_halts_, sym, q.ts_utc_ms, now, false)) {
        if (!prev_q) {
            q = rejected_refresh(q, halted_locked(sym));
            return;
        }
        q = *prev_q;
        if (now - q.ts_utc_ms > kUsSnapshotFreshMs) q.is_stale = true;
        return;
    }
    // Thin prints up to 15 minutes old still need an independently supported price.
    if (!apply_snapshot_status_locked(sym, q, row) ||
        (q.rth_session_ready && !q.display_only &&
         !us_tick_spike_passes(sym, q.price, q.prev_close, prev_q, mono, q.ts_utc_ms))) {
        q = rejected_refresh(q, false);
        return;
    }
    snap_cache_[sym] = {mono, q};
    if (book_hint) snap_book_[sym] = std::move(*book_hint);
    last_ok_mono_ = mono;
    if (q.ts_utc_ms > 0 && !q.is_stale && !q.display_only && !q.is_halted) last_quote_rpc_mono_ = mono;
    deps_.market_data.put_live_quote(q);
}

feeds::Quote ShioajiUSBroker::get_quote(const std::string& symbol) {
    const std::string sym = norm(symbol);
    bool disconnected = false;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (const auto q = fresh_cached(sym)) return *q;
        disconnected = !connected_ || session_id_.empty();
    }
    // P1-19: NEVER run blocking libcurl Yahoo fallback while holding mutex_ (freezes shared event dispatcher!)
    const auto fallback = [&] {
        feeds::Quote fb = deps_.market_data.get_raw_quote_no_override(sym);
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        overlay_us_fallback_locked(sym, fb);
        return fb;
    };
    if (disconnected) return fallback();
    const std::lock_guard<std::mutex> flight(quota_.single_flight(sym));
    FeedJson p;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (const auto q = fresh_cached(sym)) return *q;  // P1-10: the single-flight leader already fetched it
        p = session_params();
    }
    quota_.record_snapshot_call(1);
    p["codes"] = FeedJson::array({sym});
    p["region"] = "US";
    auto r = rpc("quote.snapshots", std::move(p));
    if (r && field(*r, "snapshots").is_array() && field(*r, "snapshots").size() == 1) {
        const FeedJson& row = field(*r, "snapshots")[0];
        const std::string rcode = norm(wire_str(field(row, "code")));
        // P0-04: reject mismatched snapshot symbol instead of trusting index 0!
        if (field(row, "code").is_string() && !rcode.empty() && rcode == sym) {
            std::optional<LiveBookEvent> book_hint;
            auto q = parse_snapshot(sym, row, &book_hint);
            const std::lock_guard<std::recursive_mutex> lock(mutex_);
            if (q) {
                store_snapshot(sym, *q, row, std::move(book_hint));
                return *q;
            }
            observe_snapshot_halt_locked(sym, row);
        }
    }
    return fallback();
}

void ShioajiUSBroker::prefetch_quotes(const std::vector<std::string>& symbols) {
    if (!is_healthy()) return;
    FeedJson p;
    std::vector<std::string> need;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        for (const auto& s : symbols) {
            const std::string sym = norm(s);
            if (!sym.empty() && !fresh_cached(sym) && std::find(need.begin(), need.end(), sym) == need.end()) {
                need.push_back(sym);
            }
        }
        if (need.empty()) return;
        p = session_params();
    }
    quota_.record_snapshot_call(static_cast<std::int64_t>(need.size()));  // ONE batched call per cycle (P1-10)
    p["codes"] = FeedJson(need);
    p["region"] = "US";
    p["skip_missing"] = true;  // an unknown contract never fails the whole batch
    auto r = rpc("quote.snapshots", std::move(p));
    if (!r) return;
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    for (const FeedJson& s : field(*r, "snapshots")) {
        const std::string sym = norm(wire_str(field(s, "code")));
        if (!field(s, "code").is_string() || std::find(need.begin(), need.end(), sym) == need.end()) continue;
        std::optional<LiveBookEvent> book_hint;
        if (auto q = parse_snapshot(sym, s, &book_hint)) store_snapshot(sym, *q, s, std::move(book_hint));
        else observe_snapshot_halt_locked(sym, s);
    }
}

std::pair<std::optional<feeds::Quote>, std::optional<std::int64_t>> ShioajiUSBroker::get_cached_quote_with_age(
    const std::string& symbol) {
    const std::string sym = norm(symbol);
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (const auto it = snap_cache_.find(sym); it != snap_cache_.end()) {
            const std::int64_t age = std::max<std::int64_t>(deps_.clock.now_mono_ms() - it->second.first, 0);
            if (age <= 900'000) {
                feeds::Quote q = it->second.second;
                // D05-P2 + P2-24: mark stale after 60s (cache age OR print timestamp) and overlay active evt.halt state
                const std::int64_t now_utc = deps_.clock.now_utc_ms();
                if (age > kUsSnapshotFreshMs || q.ts_utc_ms <= 0 || now_utc - q.ts_utc_ms > kUsSnapshotFreshMs ||
                    q.ts_utc_ms - now_utc > kUsSnapshotFreshMs) {
                    q.is_stale = true;
                }
                overlay_quote_halt(q, halted_locked(sym));
                return {std::move(q), age};
            }
        }
    }
    if (auto raw = deps_.market_data.cached_raw_quote_with_age(sym)) {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        overlay_us_fallback_locked(sym, raw->first);
        return {raw->first, raw->second};
    }
    return {std::nullopt, std::nullopt};
}

feeds::KbarsResult ShioajiUSBroker::get_kbars_with_source(const std::string& symbol, int days, bool, bool,
                                                          const std::string& check_date) {
    return deps_.market_data.get_kbars_with_source(norm(symbol), days, false, false, check_date);
}

std::int64_t ShioajiUSBroker::sync_subscriptions(const std::vector<std::string>& symbols,
                                                 const std::vector<std::string>& priority, const std::vector<std::string>&) {
    const std::lock_guard<std::mutex> rpc_lock(sub_rpc_mu_);
    std::vector<std::string> unsub, to_sub;
    std::string sid;
    std::int64_t g0 = 0, lid_sub = 0;
    bool complete = true;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        const std::int64_t budget = std::max<std::int64_t>(0, stream_budget("us") - us_focus_extra_count_locked());
        std::vector<std::string> ordered;
        std::set<std::string> prio_set;
        for (const auto& s : priority) {
            const std::string c = norm(s);
            if (!c.empty() && static_cast<std::int64_t>(ordered.size()) < budget &&
                std::find(ordered.begin(), ordered.end(), c) == ordered.end()) {
                ordered.push_back(c);
                prio_set.insert(c);
            }
        }
        const std::int64_t prio_used = static_cast<std::int64_t>(ordered.size());
        const std::int64_t wl_budget = std::min(budget, prio_used + watchlist_stream_budget("us", prio_used));
        for (const auto& s : symbols) {
            const std::string c = norm(s);
            if (static_cast<std::int64_t>(ordered.size()) >= wl_budget) break;
            if (!c.empty() && std::find(ordered.begin(), ordered.end(), c) == ordered.end()) ordered.push_back(c);
        }
        desired_ = ordered;
        if (!is_healthy()) {
            sub_epoch_.fetch_add(1);
            return static_cast<std::int64_t>(subscribed_.size());
        }
        sid = session_id_;
        g0 = gen_.load();
        const std::int64_t lid0 = login_id_;
        for (auto it = subscribed_.begin(); it != subscribed_.end();) {
            if (std::find(ordered.begin(), ordered.end(), *it) == ordered.end()) {
                if (*it == focus_active_sym_) {
                    focus_tick_extra_ = true;
                    it = subscribed_.erase(it);  // P2-01: erase handed-off symbol so stream count never double-counts
                    continue;
                }
                unsub.push_back(*it);
            }
            ++it;
        }
        int new_wl_subs = 0;
        for (const auto& s : ordered) {
            if (subscribed_.count(s) != 0) continue;
            const bool is_prio = prio_set.count(s) != 0;
            if (!is_prio && new_wl_subs >= kMaxNewWatchlistSubsPerSync) { complete = false; continue; }
            if (!is_prio) ++new_wl_subs;
            to_sub.push_back(s);
        }
        lid_sub = lid0;
    }
    // D05-P1-3 + R7-21: execute subscribe/unsubscribe RPCs strictly outside mutex_, carrying login_id!
    const auto sub = [&](const std::string& code, bool on) {
        FeedJson p = FeedJson::object();
        p["session_id"] = sid;
        if (lid_sub > 0) p["login_id"] = lid_sub;
        p["code"] = code;
        p["quote_type"] = "tick";
        p["region"] = "US";
        return rpc(on ? "quote.subscribe" : "quote.unsubscribe", std::move(p)).has_value();
    };
    for (const auto& s : unsub) (void)sub(s, false);
    std::vector<std::string> ok_sub;
    for (const auto& s : to_sub) {
        if (sub(s, true)) ok_sub.push_back(s);
        else complete = false;
    }
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (gen_.load() == g0 && session_id_ == sid) {
        for (const auto& s : unsub) subscribed_.erase(s);
        for (const auto& s : ok_sub) {
            subscribed_.insert(s);
            if (s == focus_active_sym_) focus_tick_extra_ = false;
        }
        (void)deps_.pool.grant_streams(session_id_, "us", us_stream_count_locked());
        if (!complete) sub_epoch_.fetch_add(1);
    }
    return static_cast<std::int64_t>(subscribed_.size());
}

// A thin stream may never produce a second tick. Ask for an independent reference off the event
// thread, with at most one request in flight per broker. Never use the snapshot's last price here.
void ShioajiUSBroker::check_first_tick_reference(const std::string& sym, const FeedJson& params, SpikeCandidate candidate) {
    using namespace std::chrono_literals;
    auto& work = guard_->reference_check;
    if (!connected_ || session_id_.empty() || halted_locked(sym) ||
        (guard_->last_check && candidate.mono_ms - *guard_->last_check < 1'000) ||
        (work.valid() && work.wait_for(0ms) != std::future_status::ready)) return;
    auto p = session_params();
    p["codes"] = FeedJson::array({sym});
    p["region"] = "US";
    guard_->last_check = candidate.mono_ms;
    quota_.record_snapshot_call(1);
    // Guard owns the future and the destructor joins it before releasing the guard.
    work = std::async(std::launch::async, [this, g = guard_.get(), transport = deps_.sidecar, p = std::move(p),
                      sid = session_id_, lid = login_id_, gen = session_generation(), sym, tick = params, candidate]() mutable {
        auto r = transport->call("quote.snapshots", std::move(p), 2'000);
        if (!r) return;
        const auto& rows = field(*r, "snapshots");
        if (!rows.is_array() || rows.size() != 1 || !field(rows[0], "code").is_string() ||
            norm(wire_str(field(rows[0], "code"))) != sym) return;
        const auto& ref = field(rows[0], "reference");
        const auto price = wire_px(ref);
        const std::lock_guard<std::mutex> event_lock(g->m);
        if (!g->alive) return;
        std::optional<feeds::Quote> q;
        std::optional<LiveTradeEvent> trade;
        {
            const std::lock_guard<std::recursive_mutex> lock(mutex_);
            if (!connected_ || session_id_ != sid || login_id_ != lid || session_generation() != gen) return;
            observe_snapshot_halt_locked(sym, rows[0], &candidate);
            if (!price || !price->is_positive() || !within_quote_percent(candidate.price, *price, 8)) return;
            const std::int64_t now_utc = deps_.clock.now_utc_ms();
            const auto cached_it = snap_cache_.find(sym);
            const auto* prior = cached_it == snap_cache_.end() ? nullptr : &cached_it->second.second;
            const auto it = spike_candidate_.find(sym);
            const auto flags = us_snapshot_flags(rows[0], now_utc);
            if (flags.is_stale || !flags.rth_session_ready || flags.is_halted || halted_locked(sym) ||
                predates_resume(sym, flags.ts_utc_ms) || flags.ts_utc_ms < candidate.ts_utc_ms ||
                newer_same_day_quote(prior, quote_halts_, sym, flags.ts_utc_ms, now_utc, false) ||
                healthy_rth_today(prior, now_utc, false) || it == spike_candidate_.end() || it->second.side != 0 ||
                it->second.ts_utc_ms != candidate.ts_utc_ms || it->second.mono_ms != candidate.mono_ms ||
                deps_.clock.now_mono_ms() - candidate.mono_ms > 15'000) return;
            // Only re-evaluate the original unanchored print, never a flagged move or a replacement.
            tick["tick"]["_snap_reference"] = ref;
            spike_candidate_.erase(it);
            q = on_tick(tick, &trade);
        }
        if (q && deps_.on_live_quote) { try { deps_.on_live_quote(broker_type(), *q); } catch (...) {} }
        if (trade && deps_.on_live_trade) { try { deps_.on_live_trade(broker_type(), *trade); } catch (...) {} }
    });
}

void ShioajiUSBroker::on_event(const std::string& method, const FeedJson& params) {
    const std::string sid = wire_str(field(params, "session_id"));
    if (method == "evt.tick" || method == "evt.halt" || method == "evt.bidask") {
        // P1-19: lock-free region filter so TW events never contend on US broker mutex_
        if (wire_str(field(params, "region")) != "US") return;
        std::vector<feeds::Quote> pushed;
        std::optional<LiveTradeEvent> pushed_trade;
        std::optional<LiveBookEvent> pushed_book;
        bool need_halt_resync = false;
        std::string resync_sid;
        {
            const std::lock_guard<std::recursive_mutex> lock(mutex_);
            if (!sid.empty() && sid != session_id_) {
                // H4 + H09 + R7-23: buffer live evt.halt during attach and track per-(sid, login_id) overflow!
                if (method == "evt.halt" && (session_id_.empty() || connecting_)) {
                    auto& buf = pending_attach_halts_[sid];
                    if (buf.size() < 256) {
                        buf.push_back(params);
                    } else {
                        const auto ev_lid = wire_int(field(params, "login_id")).value_or(0);
                        const auto ev_seq = wire_int(field(params, "seq")).value_or(-1);
                        auto& slot = pending_attach_overflow_[{sid, ev_lid}];
                        slot = std::max(slot, ev_seq);
                    }
                }
                return;
            }
            if (method == "evt.halt") {
                const auto ev_lid = wire_int(field(params, "login_id")).value_or(0);
                // H11 + H09 + R7-23 + R12-17: drop stale login_id halts; buffer ALL future-login halts (both connecting
                // AND attached peers awaiting evt.session relogin!) so newer coverage events replay after session snapshot!
                if (ev_lid > 0 && login_id_ > 0 && ev_lid < login_id_) return;
                if (ev_lid > 0 && (connecting_ || login_id_ > 0) && ev_lid > login_id_) {
                    const std::string tsid = sid.empty() ? session_id_ : sid;
                    auto& buf = pending_attach_halts_[tsid];
                    if (buf.size() < 256) { buf.push_back(params); }
                    else {
                        auto& slot = pending_attach_overflow_[{tsid, ev_lid}];
                        slot = std::max(slot, wire_int(field(params, "seq")).value_or(-1));
                    }
                    return;
                }
            }
            if (method == "evt.tick") {
                if (auto q = on_tick(params, &pushed_trade)) pushed.push_back(std::move(*q));
            } else if (method == "evt.bidask") {
                pushed_book = on_bidask(params);
            } else {
                const bool was_ov = recent_live_halts_overflowed_;
                apply_halt_event_locked(params, &pushed);
                const std::int64_t now_m = deps_.clock.now_mono_ms();
                if (deps_.sidecar->kind() == ShioajiTransportKind::Http && recent_live_halts_overflowed_ &&
                    (!was_ov || wire_str(field(params, "scope")) == "snapshot" || last_halt_resync_req_mono_ == 0 ||
                     (now_m - last_halt_resync_req_mono_) >= 5'000)) {
                    last_halt_resync_req_mono_ = now_m; need_halt_resync = true; resync_sid = session_id_;
                }
            }
        }
        if (need_halt_resync) deps_.sidecar->request_halt_resync(resync_sid);
        if (deps_.on_live_quote) { for (const auto& q : pushed) { try { deps_.on_live_quote(broker_type(), q); } catch (...) {} } }
        if (pushed_trade && deps_.on_live_trade) { try { deps_.on_live_trade(broker_type(), *pushed_trade); } catch (...) {} }
        if (pushed_book && deps_.on_live_book) { try { deps_.on_live_book(broker_type(), *pushed_book); } catch (...) {} }
        return;
    }
    ShioajiBrokerBase::on_event(method, params);
}

BrokerOrderResult ShioajiUSBroker::place_order(const BrokerOrderRequest& request) {
    const BrokerOrderRequest req = normalized_atc(request);  // P1-8: OrderType::Atc is sent as LMT + ATC, never DAY
    const std::string sym = norm(req.symbol.value());
    const bool mkt = req.order_type == core::OrderType::Mkt;
    if (!req.quantity.is_positive()) return rejected("永豐複委託委託股數須為大於 0 的整數股（>= 1 股）");
    if (req.action == core::Action::Buy && mkt) return rejected("永豐美股複委託不支援買進市價單（MKT 僅限賣出），請改用限價單 LMT");
    if (req.tif == TifType::Atc && mkt) return rejected("永豐美股收盤價委託（ATC）僅支援限價單 LMT，不可搭配市價單");
    if (!mkt && (!req.limit_price || !req.limit_price->px().is_positive())) return rejected("限價單必須指定大於 0 的限價");
    std::int64_t gen0 = 0;
    std::string sid0;
    FeedJson p;
    bool need_sell_halt_check = false;
    std::int64_t verify_lid = 0;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!deps_.sidecar->ready()) {
            return rejected("永豐連線服務尚未就緒（未送出），系統將自動重連後重試。", BrokerErrorCode::BrokerUnhealthy);
        }
        if (!connected_ || session_id_.empty()) {
            return rejected(last_error_.empty() ? std::string("永豐 Shioaji H 帳戶尚未完成連線，無法送出委託。") : last_error_,
                            BrokerErrorCode::BrokerUnhealthy);
        }
        if (degraded_ || resync_pending_) {
            return rejected("永豐 API 同步降級或重連對帳中，已暫停送出新單，待連線與對帳恢復後再試。",
                            BrokerErrorCode::BrokerUnhealthy);
        }
        if (halted_locked(sym)) {
            return rejected("標的 " + sym + " 目前處於交易所停牌（Halt）狀態，已暫停送出委託。",
                            BrokerErrorCode::ClosingAuctionRestricted);
        }
        if (deps_.sidecar->kind() == ShioajiTransportKind::Http && !halt_coverage_ok_) {
            if (req.action == core::Action::Buy) {
                return rejected("永豐美股停牌覆蓋自動同步中，暫緩送出新買單（撤單與保護性賣單不受影響）。",
                                BrokerErrorCode::BrokerUnhealthy);
            }
            need_sell_halt_check = true;
            verify_lid = login_id_;
        }
        if (ca_expired_flag_) return rejected("永豐 CA 憑證已過期（未送出），請更新憑證後重新連線", BrokerErrorCode::CaExpired);
        if (deps_.clock.now_mono_ms() < maintenance_block_until_mono_) {
            return rejected("永豐系統維護中（未送達交易所，稍後自動重試）", BrokerErrorCode::SystemMaintenance);
        }
        p = session_params();
        gen0 = gen_.load();
        sid0 = session_id_;
    }
    // P1-08 + P0-10 + M06 + R7-24: protective US Sells require fresh snapshot tied to the SAME login_id (re-verify once on relogin)!
    if (need_sell_halt_check) {
        bool verified_for_current_login = false;
        for (int attempt = 0; attempt < 2 && !verified_for_current_login; ++attempt) {
            const auto snap = verify_live_snapshot_quote(sym);
            if (!snap) {
                // R8-19: if verify_live_snapshot_quote returned nullopt due to a mid-RPC peer relogin, retry once!
                const std::lock_guard<std::recursive_mutex> lock(mutex_);
                if (attempt == 0 && connected_ && !session_id_.empty() && !degraded_ && !resync_pending_ &&
                    !halted_locked(sym) && login_id_ != verify_lid) {
                    verify_lid = login_id_;
                    continue;
                }
                return rejected("美股停牌覆蓋同步中且無法確認 " + sym + " 非停牌狀態，稍後自動重試。",
                                BrokerErrorCode::BrokerUnhealthy);
            }
            if (snap->is_stale || snap->is_halted || !snap->halt_status_verified) {
                return rejected("美股停牌覆蓋同步中且無法確認 " + sym + " 非停牌狀態，稍後自動重試。",
                                BrokerErrorCode::BrokerUnhealthy);
            }
            const std::lock_guard<std::recursive_mutex> lock(mutex_);
            if (!connected_ || session_id_.empty() || degraded_ || resync_pending_ || halted_locked(sym)) {
                return rejected("永豐連線狀態變更或標的已停牌，稍後自動重試。", BrokerErrorCode::BrokerUnhealthy);
            }
            if (login_id_ == verify_lid) {
                p = session_params();
                gen0 = gen_.load();
                sid0 = session_id_;
                p["halt_snapshot_verified"] = true;
                verified_for_current_login = true;
            } else {
                verify_lid = login_id_;
            }
        }
        if (!verified_for_current_login) {
            return rejected("永豐登入世代剛變更，稍後自動重新驗證行情並重試賣單。", BrokerErrorCode::BrokerUnhealthy);
        }
    }
    const core::Px limit = req.limit_or_zero();
    const core::Px wire_price = mkt ? core::Px{}
                                    : core::round_to(limit, limit < core::Px::from_units(1) ? 4 : 2, core::Round::HalfEven);
    p["account"] = "us";
    p["code"] = sym;
    p["action"] = std::string(core::to_shioaji_string(req.action));
    p["price_type"] = mkt ? "MKT" : "LMT";
    p["time_in_force"] = std::string(tif_wire(req.tif));
    p["price"] = core::to_string(wire_price);
    p["quantity"] = req.quantity.count();  // whole shares (複委託)
    p["timeout_ms"] = kPlaceSdkTimeoutMs;
    p["max_queue_ms"] = kPlaceMaxQueueMs;
    const core::Money notional = core::round_to(core::notional(limit, req.quantity), 2, core::Round::HalfEven);
    auto r = rpc_guarded("order.place", std::move(p), kRpcPlaceTimeoutMs);
    if (!r) {
        if (r.error().code == -32020 && !r.error().outcome_unknown()) {
            return rejected("永豐委託物件建立失敗（未送出）：找不到美股合約 " + sym + "（region='US'）。");
        }
        return classify_place_failure(r.error(), notional, label());
    }
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    auto ok = validate_place_reply(*r, req, sym, notional, 1, gen0, sid0);
    if (ok.status != OrderOutcome::Submitted) return ok;
    ok.fee = fee_2dp(notional, fee_rate_pct_);  // one exact rounding (P2-15)
    ok.message = std::string("已送出永豐複委託 ") + (req.action == core::Action::Buy ? "BUY" : "SELL") + " " +
                 std::to_string(req.quantity.count()) + " 股 " + sym + " @ $" +
                 core::format_scaled_fixed(limit.raw(), core::Px::kDecimals, 2, core::Round::HalfEven) + " (" +
                 (mkt ? "MKT" : "LMT") + "/" + std::string(tif_wire(req.tif)) + ")";
    return ok;
}

}  // namespace gt::broker
