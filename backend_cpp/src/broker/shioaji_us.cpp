// GridTrader route C - SinoPac US sub-brokerage broker (see shioaji_us.hpp).
#include "broker/shioaji_us.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "market/feeds/feed_json_parse.hpp"
#include "market/session_us.hpp"
#include "market/status_map.hpp"

#include <algorithm>
#include <cstdint>

namespace gt::broker {

struct ShioajiUSBroker::Guard {
    std::mutex m;
    bool alive{true};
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

void ShioajiUSBroker::on_resync_completed() {
    std::vector<std::string> desired;
    std::string focus_s;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        desired = desired_;
        focus_s = focus_sym_;
    }
    if (!desired.empty()) (void)sync_subscriptions(desired, {}, {});
    if (!focus_s.empty()) (void)set_book_focus(focus_s, false);
}

void ShioajiUSBroker::on_streams_lost() {
    subscribed_.clear();
    focus_active_sym_.clear();
    focus_tick_extra_ = false;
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
    const std::string aid = wire_str(field(us, "account_id"));
    if (!creds_.simulation && field(us, "signed").is_boolean() && !field(us, "signed").get<bool>()) {
        account_id_ = core::text::mask_broker_account_id("H-", aid, "UNSIGNED");
        throw std::runtime_error("偵測到美股複委託 H 帳戶尚未完成永豐 API 約定書簽署（signed=False），實盤禁止連線。");
    }
    account_id_ = core::text::mask_broker_account_id("H-", aid, "CONNECTED");
    broker_account_id_ = aid;
    subscribed_.clear();
    halted_.clear();
    snap_book_.clear();
    own_tick_ts_.clear();
    own_book_ts_.clear();
    last_book_.clear();
    spike_candidate_.clear();
    focus_active_sym_.clear();
    focus_tick_extra_ = false;
    market_halted_ = false;
    last_quote_rpc_mono_ = 0;
}

void ShioajiUSBroker::on_disconnected() {
    subscribed_.clear();
    halted_.clear();
    snap_cache_.clear();
    snap_book_.clear();
    own_tick_ts_.clear();
    own_book_ts_.clear();
    last_book_.clear();
    spike_candidate_.clear();
    focus_active_sym_.clear();
    focus_tick_extra_ = false;
    last_quote_rpc_mono_ = 0;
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
    return st;
}

bool ShioajiUSBroker::is_halted(const std::string& symbol) const {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    return market_halted_ || halted_.count(norm(symbol)) != 0;
}

// parse_snapshot lives in shioaji_book.cpp (keeps shioaji_us.cpp <= 800 lines).

// backend shioaji_us.py _effective_snap_ttl (mutex_ held): quiet hold (closed market, quote of this frozen window)
// -> held; unsubscribed 15 s; subscribed 60 s (stream ticks are free), 180 s while the cached quote is stale.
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
        // M4-Fix-2 P1-14 + V-09: cached Snapshot AND StreamTick quotes age out after 60 s (never trigger when stale)
        const std::int64_t now_utc = deps_.clock.now_utc_ms();
        if ((q.origin == feeds::QuoteOrigin::Snapshot || q.origin == feeds::QuoteOrigin::StreamTick) &&
            (q.ts_utc_ms <= 0 || now_utc - q.ts_utc_ms > kUsSnapshotFreshMs || q.ts_utc_ms - now_utc > kUsSnapshotFreshMs)) {
            q.is_stale = true;
        }
        return q;
    }
    return std::nullopt;
}

void ShioajiUSBroker::store_snapshot(const std::string& sym, feeds::Quote& q, std::optional<LiveBookEvent> book_hint) {
    const std::int64_t mono = deps_.clock.now_mono_ms();
    q.is_halted = q.is_halted || halted_.count(sym) != 0 || market_halted_;  // M4-Fix-2: evt.halt overlays a snapshot too
    snap_cache_[sym] = {mono, q};
    if (book_hint) snap_book_[sym] = std::move(*book_hint);
    last_ok_mono_ = mono;
    if (!q.display_only && !q.is_halted) last_quote_rpc_mono_ = mono;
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
    if (disconnected) {
        feeds::Quote fb = deps_.market_data.get_raw_quote_no_override(sym);
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        fb.is_halted = fb.is_halted || halted_.count(sym) != 0 || market_halted_;
        return fb;
    }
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
    if (r && field(*r, "snapshots").is_array() && !field(*r, "snapshots").empty()) {
        std::optional<LiveBookEvent> book_hint;
        if (auto q = parse_snapshot(sym, field(*r, "snapshots")[0], &book_hint)) {
            const std::lock_guard<std::recursive_mutex> lock(mutex_);
            store_snapshot(sym, *q, std::move(book_hint));
            return *q;
        }
    }
    feeds::Quote fb = deps_.market_data.get_raw_quote_no_override(sym);
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        fb.is_halted = fb.is_halted || halted_.count(sym) != 0 || market_halted_;  // D05-P2-5
    }
    return fb;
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
        if (std::find(need.begin(), need.end(), sym) == need.end()) continue;  // matched by code, never by position
        std::optional<LiveBookEvent> book_hint;
        if (auto q = parse_snapshot(sym, s, &book_hint)) store_snapshot(sym, *q, std::move(book_hint));
    }
}

std::pair<std::optional<feeds::Quote>, std::optional<std::int64_t>> ShioajiUSBroker::get_cached_quote_with_age(
    const std::string& symbol) {
    const std::string sym = norm(symbol);
    bool sym_halted = false;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        sym_halted = halted_.count(sym) != 0 || market_halted_;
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
                q.is_halted = q.is_halted || sym_halted;
                return {std::move(q), age};
            }
        }
    }
    if (auto raw = deps_.market_data.cached_raw_quote_with_age(sym)) {
        raw->first.is_halted = raw->first.is_halted || sym_halted;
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
    std::int64_t g0 = 0;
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
    }
    // D05-P1-3: execute subscribe/unsubscribe RPCs strictly outside mutex_
    const auto sub = [&](const std::string& code, bool on) {
        FeedJson p = FeedJson::object();
        p["session_id"] = sid;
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

void ShioajiUSBroker::on_event(const std::string& method, const FeedJson& params) {
    const std::string sid = wire_str(field(params, "session_id"));
    if (method == "evt.tick" || method == "evt.halt" || method == "evt.bidask") {
        // P1-19: lock-free region filter so TW events never contend on US broker mutex_
        if (wire_str(field(params, "region")) != "US") return;
        std::vector<feeds::Quote> pushed;
        std::optional<LiveTradeEvent> pushed_trade;
        std::optional<LiveBookEvent> pushed_book;
        {
            const std::lock_guard<std::recursive_mutex> lock(mutex_);
            if (!sid.empty() && sid != session_id_) return;
            if (method == "evt.tick") {
                if (auto q = on_tick(params, &pushed_trade)) pushed.push_back(std::move(*q));
            } else if (method == "evt.bidask") {
                pushed_book = on_bidask(params);
            } else {
                const bool halted = field(params, "is_halted").is_boolean() && field(params, "is_halted").get<bool>();
                const std::string scope = core::text::ascii_lower(wire_str(field(params, "scope")));
                const std::string code = norm(wire_str(field(params, "code")));
                if (scope.find("market") != std::string::npos || scope.find("exchange") != std::string::npos) {
                    market_halted_ = halted;
                    for (auto& [sym, entry] : snap_cache_) {
                        entry.second.is_halted = halted || halted_.count(sym) != 0;
                        pushed.push_back(entry.second);
                    }
                } else if (!code.empty()) {
                    if (halted) halted_.insert(code);
                    else halted_.erase(code);
                    if (const auto it = snap_cache_.find(code); it != snap_cache_.end()) {
                        it->second.second.is_halted = halted || market_halted_;
                        pushed.push_back(it->second.second);
                    }
                }
            }
        }
        if (deps_.on_live_quote) { for (const auto& q : pushed) { try { deps_.on_live_quote(broker_type(), q); } catch (...) {} } }
        if (pushed_trade && deps_.on_live_trade) { try { deps_.on_live_trade(broker_type(), *pushed_trade); } catch (...) {} }
        if (pushed_book && deps_.on_live_book) { try { deps_.on_live_book(broker_type(), *pushed_book); } catch (...) {} }
        return;
    }
    ShioajiBrokerBase::on_event(method, params);
}

std::optional<feeds::Quote> ShioajiUSBroker::on_tick(const FeedJson& params, std::optional<LiveTradeEvent>* out_trade) {
    const std::string sym = norm(wire_str(field(params, "code")));
    if (sym.empty()) return std::nullopt;
    const FeedJson& tick = field(params, "tick");
    const auto close = wire_px(field(tick, "close"));
    const auto price = wire_px(field(tick, "price"));
    const bool updates_last = field(tick, "updates_last").is_boolean() ? field(tick, "updates_last").get<bool>() : true;
    const auto prev_it = snap_cache_.find(sym);
    const feeds::Quote* prev_q = prev_it == snap_cache_.end() ? nullptr : &prev_it->second.second;
    // Audit P1-1 + V-09: NEVER accept updates_last == false (prior-day / out-of-seq print even when close > 0)!
    if (!updates_last) return std::nullopt;
    std::optional<core::Px> eff = (close && close->is_positive()) ? close : ((price && price->is_positive()) ? price : std::nullopt);
    if (!eff || !eff->is_positive()) return std::nullopt;

    market::TickUpdate t;
    t.close = *eff;
    t.volume = wire_int(field(tick, "volume")).value_or(0);
    t.open = wire_px(field(tick, "open")).value_or(core::Px{});
    t.high = wire_px(field(tick, "high")).value_or(*eff);
    t.low = wire_px(field(tick, "low")).value_or(*eff);
    auto ts_opt = core::parse_iso8601_utc_ms(wire_str(field(tick, "datetime")), core::NaiveTz::RejectNaive);
    if (!ts_opt) ts_opt = core::parse_iso8601_utc_ms(wire_str(field(tick, "exchange_datetime")), core::NaiveTz::RejectNaive);
    const std::int64_t now_utc = deps_.clock.now_utc_ms();
    // P2-04: reject future-timestamped ticks outright (never poison QuoteBoard, own_tick_ts_, or snap_cache_ 180s backoff).
    if (ts_opt && (*ts_opt - now_utc > kUsSnapshotFreshMs)) return std::nullopt;
    const bool ts_stale = !ts_opt || (now_utc - *ts_opt > kUsSnapshotFreshMs);
    t.ts_utc_ms = ts_opt.value_or(now_utc);
    t.simtrade = field(params, "simtrade").is_boolean() ? std::optional<bool>(field(params, "simtrade").get<bool>()) : std::nullopt;
    const FeedJson& raw_sess = field(tick, "session");
    const std::string sess_str = core::text::ascii_lower(wire_str(raw_sess.is_object() ? field(raw_sess, "value") : raw_sess));
    std::optional<feeds::ExtendedSession> ext_sess;
    if (sess_str.find("pre") != std::string::npos) {
        ext_sess = feeds::ExtendedSession::Pre;
    } else if (sess_str.find("after") != std::string::npos || sess_str.find("post") != std::string::npos ||
               sess_str.find("overnight") != std::string::npos) {
        ext_sess = feeds::ExtendedSession::Post;
    }
    const bool extended = ext_sess.has_value() || us_session_is_extended(tick);
    // CRO-V-P1-01: separate non-realtime/delayed feed flags from print age so delayed ticks become display_only
    // and >60s late RTH prints STILL pass through the 8% 2-print spike filter before entering snap_cache_.
    bool non_realtime = field(tick, "stale").is_boolean() && field(tick, "stale").get<bool>();
    if (const FeedJson& fr = field(tick, "freshness"); !non_realtime && fr.is_object()) {
        const auto non_rt = [](const FeedJson& v) {
            const std::string s = core::text::ascii_lower(wire_str(v.is_object() ? field(v, "value") : v));
            return !s.empty() && s != "realtime";
        };
        non_realtime = (field(fr, "stale").is_boolean() && field(fr, "stale").get<bool>()) ||
                       (field(fr, "is_realtime").is_boolean() && !field(fr, "is_realtime").get<bool>()) ||
                       non_rt(field(fr, "status")) || non_rt(field(fr, "feed"));
    }
    const bool stale = non_realtime || ts_stale;
    if (!t.simtrade.has_value() || *t.simtrade) {
        (void)deps_.board.apply_tick(core::Symbol(sym), core::OrderLot::Common, t);  // counted as rejected
        return std::nullopt;
    }
    // P1-03: reject zero-volume regular-session prints; never let volume <= 0 become trigger-grade.
    if (!extended && !non_realtime && t.volume <= 0) return std::nullopt;
    const bool rth_ready = t.open.is_positive() && !extended && !non_realtime && t.volume > 0;
    const std::int64_t mono = deps_.clock.now_mono_ms();
    if (rth_ready) {
        if (!us_tick_spike_passes(sym, *eff, t.open, prev_q, mono)) return std::nullopt;
    }
    if (rth_ready && !stale) {
        (void)deps_.board.apply_tick(core::Symbol(sym), core::OrderLot::Common, t, now_utc + kUsSnapshotFreshMs);
        std::int64_t& own_last = own_tick_ts_[sym];
        if (t.ts_utc_ms < own_last) return std::nullopt;
        own_last = t.ts_utc_ms;
        last_stream_mono_ = mono;
    } else if (prev_q != nullptr && t.ts_utc_ms < prev_q->ts_utc_ms) {
        return std::nullopt;
    }
    last_ok_mono_ = mono;
    if (out_trade != nullptr) {
        // P3-01: during extended hours prefer actual trade print `price` / `ext_close` over frozen regular `close`.
        core::Px trade_px = *eff;
        if (extended) {
            if (price && price->is_positive()) trade_px = *price;
            else if (const auto ec = wire_px(field(tick, "ext_close")); ec && ec->is_positive()) trade_px = *ec;
        }
        *out_trade = parse_live_trade_from_tick(sym, false, trade_px, tick, t.ts_utc_ms, true);
    }
    const feeds::Quote base = deps_.market_data.cached_raw_quote_no_override(sym);
    bool live = base.high_52w_is_live && base.source != feeds::QuoteSource::Snapshot;
    core::Px hi = *eff, lo = *eff;
    if (live) {
        hi = core::max_of(base.high_52w, *eff);
        lo = base.low_52w.is_positive() ? core::min_of(base.low_52w, *eff) : *eff;
    } else if (prev_q != nullptr && prev_q->high_52w_is_live) {
        hi = core::max_of(prev_q->high_52w, *eff);
        lo = prev_q->low_52w.is_positive() ? core::min_of(prev_q->low_52w, *eff) : *eff;
        live = true;
    }
    feeds::Quote q;
    q.symbol = sym;
    q.price = feeds::r2(*eff);
    q.high_52w = feeds::r2(hi);
    q.low_52w = feeds::r2(lo);
    const core::Px price_chg = wire_px(field(tick, "price_chg")).value_or(core::Px{});
    if (live && base.prev_close.is_positive()) q.prev_close = feeds::r2(base.prev_close);
    else if (prev_q != nullptr && prev_q->prev_close.is_positive()) q.prev_close = feeds::r2(prev_q->prev_close);
    else if (!price_chg.is_zero() && (*eff - price_chg).is_positive()) q.prev_close = feeds::r2(*eff - price_chg);
    else q.prev_close = feeds::r2(*eff);
    const auto pct_txt = feeds::number_text(field(tick, "pct_chg"));
    q.change_pct = pct_txt ? core::round_to(feeds::exact_ratio(*pct_txt).value_or(core::Ratio{}), 2, core::Round::HalfEven)
                           : feeds::pct_change(*eff, q.prev_close);
    q.drawdown_pct = feeds::pct_change(*eff, hi);
    q.ts_utc_ms = t.ts_utc_ms;
    q.source = feeds::QuoteSource::ShioajiUs;
    q.high_52w_is_live = live;
    if (ext_sess) {
        auto ext_cand = wire_px(field(tick, "ext_close"));
        if (!ext_cand || !ext_cand->is_positive()) ext_cand = price;
        if (ext_cand && ext_cand->is_positive()) {
            q.extended_price = feeds::r2(*ext_cand);
            q.extended_change_pct = feeds::pct_change(*q.extended_price, q.price);
            q.extended_session = *ext_sess;
            q.extended_hours_supported = true;
        }
    }
    q.rth_session_ready = rth_ready;
    q.is_stale = stale;
    q.display_only = non_realtime;
    q.origin = feeds::QuoteOrigin::StreamTick;  // M4-Fix-2 P1-14 (simtrade ticks returned above: never cached)
    const auto ts = wire_int(field(tick, "tradable_status"));
    q.is_halted = (ts && (*ts == 2 || *ts == 3)) || halted_.count(sym) != 0 || market_halted_;
    snap_cache_[sym] = {mono, q};
    return q;
}

std::optional<BrokerTradeStatus> ShioajiUSBroker::parse_trade(const FeedJson& w) {
    const FeedJson& trade = field(w, "trade");
    const FeedJson& order = field(trade, "order");
    const FeedJson& status = field(trade, "status");
    std::string oid = wire_str(field(w, "order_id"));
    if (oid.empty()) oid = wire_str(field(order, "id"));
    oid = std::string(core::text::py_strip(oid));
    if (oid.empty()) return std::nullopt;
    BrokerTradeStatus st;
    st.broker_order_id = oid;
    st.symbol = norm(wire_str(field(field(trade, "contract"), "code")));
    const std::string act = core::text::ascii_upper(wire_str(field(order, "action")));
    if (act == "BUY" || act == "B") st.action = core::Action::Buy;
    else if (act == "SELL" || act == "S") st.action = core::Action::Sell;
    else return std::nullopt;
    st.order_qty = core::Shares::of(wire_int(field(order, "quantity")).value_or(wire_int(field(w, "order_quantity")).value_or(0)));
    const auto price = wire_px(field(order, "price"));
    if (price && price->is_positive()) st.limit_price = price;
    populate_trade_meta(order, status, st, false);
    std::string raw = wire_str(field(w, "status"));
    if (raw.empty()) raw = wire_str(field(status, "status"));
    if (raw.empty()) raw = "Submitted";
    const FeedJson& dq = !field(w, "deal_quantity").is_null() ? field(w, "deal_quantity") : field(status, "deal_quantity");
    // V-P1-4: parse US fractional fill quantities with exact Ratio (1e-8) so fractional fills never silently truncate
    // and always trigger the NeedsReview gate in order_updates.cpp.
    core::Ratio filled_r = wire_ratio(dq).value_or(core::Ratio{});
    if (filled_r.raw() < 0) filled_r = core::Ratio{};
    core::Ratio tot_q_r;
    core::Money tot_val;
    for (const FeedJson& d : field(status, "deals")) {
        const auto q_r = wire_ratio(field(d, "quantity"));
        const auto p = wire_px(field(d, "price"));
        if (!q_r || !q_r->is_positive() || !p || !p->is_positive()) continue;
        tot_q_r = tot_q_r + *q_r;
        tot_val += core::Money::from_raw(core::mul_div_or_throw(p->raw(), q_r->raw(), core::Ratio::kScale, core::Round::HalfEven));
    }
    if (tot_q_r.is_positive()) {
        if (tot_q_r > filled_r) filled_r = tot_q_r;
        st.avg_fill_price =
            core::Px::from_raw(core::mul_div_or_throw(tot_val.raw(), core::Ratio::kScale, tot_q_r.raw(), core::Round::HalfEven));
    }
    constexpr std::int64_t kFracTol = 100;  // 1e-6 shares in Ratio::kScale (1e-8)
    const std::int64_t frac_rem = filled_r.raw() % core::Ratio::kScale;
    if (std::min(frac_rem, core::Ratio::kScale - frac_rem) > kFracTol) {
        st.has_fractional_fill = true;
        st.exact_filled_qty = filled_r;
    }
    const std::int64_t filled = (filled_r.raw() + kFracTol) / core::Ratio::kScale;
    const std::int64_t tot_q = (tot_q_r.raw() + kFracTol) / core::Ratio::kScale;
    if (filled_r.is_positive() && tot_q_r.raw() + kFracTol < filled_r.raw()) {
        const auto avg = wire_px(field(status, "avg_price"));
        if (avg && avg->is_positive()) st.avg_fill_price = *avg;
        else {
            st.price_is_tentative = true;
            if (!st.avg_fill_price && price) st.avg_fill_price = *price;
        }
    }
    st.filled_qty = core::Shares::of(filled);
    st.deals_qty = core::Shares::of(tot_q);
    st.status = trade_status_of(market::map_shioaji_status(raw, st.filled_qty, st.order_qty));
    std::string msg = wire_str(field(status, "msg"));
    if (msg.empty()) msg = wire_str(field(w, "msg"));
    if (msg.empty()) msg = raw;
    if (market::is_inactive_status(raw) && st.status == TradeStatus::Unknown) {
        st.status_detail = std::string(kInactivePending);
        msg = "永豐委託尚未取得交易所確認（Inactive），維持圈存鎖定待回報：" + msg;
    }
    st.message = msg;
    return st;
}

BrokerOrderResult ShioajiUSBroker::place_order(const BrokerOrderRequest& request) {
    const BrokerOrderRequest req = normalized_atc(request);  // P1-8: OrderType::Atc is sent as LMT + ATC, never DAY
    const std::string sym = norm(req.symbol.value());
    const bool mkt = req.order_type == core::OrderType::Mkt;
    if (!req.quantity.is_positive()) return rejected("永豐複委託委託股數須為大於 0 的整數股（>= 1 股）");
    if (req.action == core::Action::Buy && mkt) return rejected("永豐美股複委託不支援買進市價單（MKT 僅限賣出），請改用限價單 LMT");
    if (req.tif == TifType::Atc && mkt) return rejected("永豐美股收盤價委託（ATC）僅支援限價單 LMT，不可搭配市價單");
    if (!mkt && (!req.limit_price || !req.limit_price->px().is_positive())) return rejected("限價單必須指定大於 0 的限價");
    FeedJson p;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!deps_.sidecar->ready()) return rejected("永豐 sidecar 尚未就緒（未送出），待自動重連恢復後再試。");
        if (!connected_ || session_id_.empty()) {
            return rejected(last_error_.empty() ? std::string("永豐 Shioaji H 帳戶尚未完成連線，無法送出委託。") : last_error_);
        }
        if (degraded_ || resync_pending_) return rejected("永豐 API 同步降級或重連對帳中，已暫停送出新單，待連線與對帳恢復後再試。");
        if (ca_expired_flag_) return rejected("永豐 CA 憑證已過期（未送出），請更新憑證後重新連線", BrokerErrorCode::CaExpired);
        if (deps_.clock.now_mono_ms() < maintenance_block_until_mono_) {
            return rejected("永豐系統維護中（未送達交易所，稍後自動重試）", BrokerErrorCode::SystemMaintenance);
        }
        p = session_params();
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
    auto r = rpc("order.place", std::move(p), kRpcPlaceTimeoutMs);
    if (!r) {
        if (r.error().code == -32020) return rejected("永豐委託物件建立失敗（未送出）：找不到美股合約 " + sym + "（region='US'）。");
        return classify_place_failure(r.error(), notional, label());
    }
    const std::string oid(core::text::py_strip(wire_str(field(*r, "order_id"))));
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    trades_dirty_ = true;
    if (oid.empty()) {
        BrokerOrderResult u;
        u.status = OrderOutcome::Unknown;
        u.notional = notional;
        u.message = "永豐未回傳委託單號，已鎖定該批次並交由 list_trades 對帳確認";
        return u;
    }
    if (const auto parsed = parse_trade(*r); parsed && parsed->status == TradeStatus::Rejected) {
        BrokerOrderResult x = rejected("永豐複委託立即拒單：" + parsed->message);
        x.broker_order_id = oid;
        return x;
    }
    active_ids_.insert(oid);
    BrokerOrderResult ok;
    ok.broker_order_id = oid;
    ok.status = OrderOutcome::Submitted;
    ok.notional = notional;
    ok.fee = fee_2dp(notional, fee_rate_pct_);  // one exact rounding (P2-15)
    ok.message = std::string("已送出永豐複委託 ") + (req.action == core::Action::Buy ? "BUY" : "SELL") + " " +
                 std::to_string(req.quantity.count()) + " 股 " + sym + " @ $" +
                 core::format_scaled_fixed(limit.raw(), core::Px::kDecimals, 2, core::Round::HalfEven) + " (" +
                 (mkt ? "MKT" : "LMT") + "/" + std::string(tif_wire(req.tif)) + ")";
    return ok;
}

std::optional<std::vector<BrokerPosition>> ShioajiUSBroker::list_positions() {
    FeedJson p;
    std::int64_t gen0 = 0;
    std::string sid0;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!connected_ || session_id_.empty()) return std::nullopt;
        gen0 = gen_.load();
        sid0 = session_id_;
        p = session_params();
        p["account"] = "us";
    }
    auto r = rpc("account.positions", std::move(p));
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (gen_.load() != gen0 || session_id_ != sid0) return std::nullopt;
    if (!r) {
        if (++sync_errors_ >= 3) {
            degrade("永豐庫存查詢連續異常 " + std::to_string(sync_errors_) + " 次，已觸發自動重連：" + r.error().message, true);
        }
        return std::nullopt;
    }
    std::vector<BrokerPosition> out;
    for (const FeedJson& row : field(*r, "positions")) {
        const std::string ccy = core::text::ascii_upper(wire_str(field(row, "currency")));
        if (!ccy.empty() && ccy != "USD") continue;
        std::string sym = wire_str(field(row, "code"));
        if (sym.empty()) sym = wire_str(field(row, "symbol"));
        const auto qty_text = feeds::number_text(field(row, "quantity"));
        const auto qty = qty_text ? feeds::exact_ratio(*qty_text) : std::nullopt;
        if (sym.empty() || !qty) continue;
        const std::int64_t whole = qty->raw() / core::Ratio::kScale;  // int() truncation
        const core::Ratio frac = core::Ratio::from_raw(qty->raw() - whole * core::Ratio::kScale);
        if (whole == 0 && frac.is_zero()) continue;
        BrokerPosition bp;
        bp.symbol = norm(sym);
        bp.quantity = core::Shares::of(whole);
        bp.avg_price = wire_px(field(row, "price")).value_or(wire_px(field(row, "avg_price")).value_or(core::Px{}));
        bp.last_price = wire_px(field(row, "market_price")).value_or(wire_px(field(row, "last_price")).value_or(core::Px{}));
        bp.fractional_quantity = frac;
        out.push_back(bp);
    }
    // P1-18: query-lane list_positions() MUST NEVER call mark_healthy() (never wash away order.sync degraded_!)
    mark_query_ok();
    return out;
}

std::optional<BrokerAccountBalance> ShioajiUSBroker::get_account_balance() {
    FeedJson p;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!connected_ || session_id_.empty() || creds_.simulation) return std::nullopt;
        p = session_params();
        p["account"] = "us";
    }
    const std::int64_t t0 = deps_.clock.now_mono_ms();
    FeedJson bp = p;
    bp["timeout_ms"] = kBalanceSdkTimeoutMs;
    auto bal = rpc("account.balance", std::move(bp), kBalanceRpcTimeoutMs);
    if (!bal) return std::nullopt;
    const int rem_ms = static_cast<int>(std::max<std::int64_t>(0, kBalanceTotalBudgetMs - (deps_.clock.now_mono_ms() - t0)));
    const SettlementFetch sf = fetch_settlements(p, rem_ms);
    auto out = parse_us_balance(field(*bal, "balance"), sf.settlements, sf.error_detail, deps_.clock.now_utc_ms());
    if (out && !out->settlement_error.empty()) out->settlement_error = scrub_error(out->settlement_error);
    return out;
}

}  // namespace gt::broker
