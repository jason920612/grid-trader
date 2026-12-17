// Shioaji TW sessions, contracts, snapshots and streams. Orders and balances live in shioaji_tw_orders.cpp.
#include "broker/quote_safety.hpp"
#include "broker/shioaji_tw.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "market/feeds/feed_json_parse.hpp"
#include "market/session_tw.hpp"

#include <algorithm>
#include <cstdint>

namespace gt::broker {

struct ShioajiTWBroker::Guard {
    std::mutex m;
    bool alive{true};
};

namespace {

std::string norm_date(const std::string& raw) {
    std::string s(core::text::py_strip(raw));
    std::replace(s.begin(), s.end(), '/', '-');
    return s.substr(0, 10);
}

std::optional<core::Px> positive(std::optional<core::Px> p) {
    return (p && p->is_positive()) ? p : std::nullopt;
}

std::optional<bool> wire_bool(const FeedJson& v) {
    if (v.is_boolean()) return v.get<bool>();
    return std::nullopt;
}

// M5-Fix P2-7: true (and remembered) when `ts` is not older than this adapter's own last update of that stream.
bool own_stream_newer(std::int64_t& last, std::int64_t ts) noexcept {
    if (ts < last) return false;
    last = ts;
    return true;
}
}  // namespace

ShioajiTWBroker::ShioajiTWBroker(ShioajiDeps deps, ShioajiCredentials creds, market::TwFeeParams fees)
    : ShioajiBrokerBase(deps, std::move(creds), core::Market::TW), fees_(fees), guard_(std::make_shared<Guard>()) {
    handler_key_ = "tw:" + std::to_string(reinterpret_cast<std::uintptr_t>(this));
    deps_.sidecar->add_event_handler(handler_key_, [g = guard_, this](const std::string& m, const FeedJson& p) {
        const std::lock_guard<std::mutex> lock(g->m);
        if (g->alive) on_event(m, p);
    });
    deps_.sidecar->add_restart_handler(handler_key_, [g = guard_, this](int) {
        const std::lock_guard<std::mutex> lock(g->m);
        if (g->alive) on_sidecar_restarted();
    });
}

ShioajiTWBroker::~ShioajiTWBroker() {
    deps_.sidecar->remove_handlers(handler_key_);
    {
        const std::lock_guard<std::mutex> lock(guard_->m);
        guard_->alive = false;
    }
    stop_async_sync();  // P1-9: the async order-sync worker finishes before anything is torn down
    disconnect();
}

void ShioajiTWBroker::on_streams_lost(const FeedJson& /*session_ev*/) {
    subscribed_.clear();
    odd_subscribed_.clear();
    focus_active_sym_.clear();
    focus_active_odd_ = false;
    focus_tick_extra_ = false;
    focus_odd_extra_ = false;
    if (!session_id_.empty()) (void)deps_.pool.grant_streams(session_id_, "tw", 0);
}

bool ShioajiTWBroker::verify_peer_relogin_account(const FeedJson& session_ev) const {
    if (!session_ev.is_object()) return false;
    const FeedJson& acct = field(session_ev, "stock_account");
    if (!acct.is_object()) return false;
    auto strict_id = [](const FeedJson& v) { return v.is_string() ? std::string(core::text::py_strip(v.get_ref<const std::string&>())) : std::string(); };
    const std::string aid = strict_id(field(acct, "account_id"));
    const std::string bid = strict_id(field(acct, "broker_id"));
    const std::string& exp_aid = !pinned_account_id_.empty() ? pinned_account_id_ : broker_account_id_;
    const std::string& exp_bid = !pinned_broker_id_.empty() ? pinned_broker_id_ : broker_id_;
    if (aid.empty() || exp_aid.empty() || aid != exp_aid) return false;
    if (!creds_.simulation && bid.empty()) return false;
    if (!exp_bid.empty() && bid != exp_bid) return false;
    if (!creds_.simulation && !(field(acct, "signed").is_boolean() && field(acct, "signed").get<bool>())) return false;
    return true;
}

core::BrokerType ShioajiTWBroker::broker_type() const noexcept {
    return creds_.simulation ? core::BrokerType::ShioajiTwSim : core::BrokerType::ShioajiTwLive;
}

std::string ShioajiTWBroker::normalize_code(const std::string& symbol) {
    std::string s = core::text::ascii_upper(core::text::py_strip(symbol));
    for (const std::string_view suf : {std::string_view(".TWO"), std::string_view(".TW")}) {
        if (s.size() > suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0) {
            return s.substr(0, s.size() - suf.size());
        }
    }
    return s;
}

std::string ShioajiTWBroker::today_tw() const { return core::to_iso(core::to_taipei(deps_.clock.now_utc_ms()).local.date); }

BrokerConnectionStatus ShioajiTWBroker::connect() {
    auto st = ShioajiBrokerBase::connect();
    std::vector<std::string> desired;
    std::function<void()> trig;
    bool resync_pending = false;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        desired = desired_;
        trig = sync_trigger_;
        resync_pending = resync_pending_;
    }
    // V-P1-17 + V-P1-10: if resync_pending_ is set (e.g. manual reconnect after sidecar restart), run finish_reconnect()
    // right now so trade resync completes, resync_pending_ clears, and streams resubscribe via on_resync_completed()!
    if (st.connected && resync_pending) {
        finish_reconnect();
    } else if (st.connected && !desired.empty()) {
        (void)refresh_trades();
        if (trig) {
            try {
                trig();
            } catch (...) {
            }
        }
        (void)sync_subscriptions(desired, {}, {});
    }
    return get_status();
}

void ShioajiTWBroker::on_resync_completed() {
    std::vector<std::string> desired;
    std::string focus_s;
    bool focus_o = false;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        desired = desired_;
        focus_s = focus_sym_;
        focus_o = focus_odd_;
    }
    if (!desired.empty()) (void)sync_subscriptions(desired, {}, {});
    if (!focus_s.empty()) (void)set_book_focus(focus_s, focus_o);
}

void ShioajiTWBroker::on_connected(const FeedJson& r) {
    const FeedJson& acct = field(r, "stock_account");
    if (!acct.is_object()) {
        account_id_ = "未偵測到 S 台股證券帳戶";
        throw std::runtime_error("已登入永豐 API，但未偵測到台股證券 S 帳戶，請確認已完成永豐台股開戶與 API 啟用。");
    }
    auto strict_id = [](const FeedJson& v) { return v.is_string() ? std::string(core::text::py_strip(v.get_ref<const std::string&>())) : std::string(); };
    const std::string aid = strict_id(field(acct, "account_id"));
    const std::string bid = strict_id(field(acct, "broker_id"));
    if (aid.empty() || (!creds_.simulation && bid.empty())) {
        throw std::runtime_error("永豐台股證券 S 帳戶缺少完整 account_id/broker_id，已拒絕連線。");
    }
    // P1-06: on Live, require explicit boolean signed == true (missing/malformed rejected fail-closed!).
    if (!creds_.simulation && !(field(acct, "signed").is_boolean() && field(acct, "signed").get<bool>())) {
        account_id_ = core::text::mask_broker_account_id("S-", aid, "UNSIGNED");
        throw std::runtime_error("偵測到台股證券 S 帳戶尚未完成永豐 API 約定書簽署（signed!=True），實盤禁止連線。");
    }
    // R7-01: enforce pinned account identity across ALL auto-reconnect / reused-session paths!
    if (!pinned_account_id_.empty() &&
        (aid != pinned_account_id_ || (!pinned_broker_id_.empty() && bid != pinned_broker_id_))) {
        throw std::runtime_error("偵測到台股證券 S 帳戶識別碼與原先鎖定帳戶不符（帳戶漂移保護），已拒絕自動重連，請於設定頁重新確認帳戶。");
    }
    if (pinned_account_id_.empty()) {
        pinned_account_id_ = aid;
        pinned_broker_id_ = bid;
    }
    account_id_ = core::text::mask_broker_account_id("S-", aid, "CONNECTED");
    broker_id_ = bid;
    broker_account_id_ = aid;
    reset_stream_state();
    const std::string today = today_tw();
    contracts_day_ = today;
    const int hour = core::to_taipei(deps_.clock.now_utc_ms()).local.time.hour;
    refetch_post08_day_ = hour >= 8 ? today : std::string();
    refetch_done_day_.clear();
    refetch_attempt_day_.clear();
    refetch_inflight_ = false;
    refetch_attempts_ = 0;
    refetch_last_mono_ = deps_.clock.now_mono_ms();
    probe_last_mono_ = -1'000'000'000;
}

void ShioajiTWBroker::reset_stream_state() {
    subscribed_.clear();
    odd_subscribed_.clear();
    contracts_.clear();
    stock_info_cache_.clear();
    tw_spike_candidate_.clear();
    odd_tick_.clear();
    odd_book_.clear();
    odd_book_day_.clear();
    common_book_.clear();
    common_book_day_.clear();
    own_stream_ts_.clear();
    snap_book_.clear();
    focus_active_sym_.clear();
    focus_active_odd_ = false;
    focus_tick_extra_ = false;
    focus_odd_extra_ = false;
}

void ShioajiTWBroker::on_disconnected() {
    reset_stream_state();
    snap_cache_.clear();
    deps_.market_data.clear_broker_quotes(feeds::QuoteSource::ShioajiTw);
    if (!session_id_.empty()) (void)deps_.pool.grant_streams(session_id_, "tw", 0);
}

BrokerConnectionStatus ShioajiTWBroker::get_status() {
    BrokerConnectionStatus st;
    st.broker_type = broker_type();
    st.mode_label = creds_.simulation ? "永豐 Shioaji 台股模擬 (S帳戶)" : "永豐 Shioaji 台股實盤 (S帳戶)";
    st.market = core::Market::TW;
    st.currency = "TWD";
    fill_status_common(st);
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (st.connected && !st.degraded && last_error_.empty() && quote_fallback_) st.message += "（⚠️ 快照暫退回 Yahoo 台股報價）";
    st.quote_fallback_active = quote_fallback_;
    st.subscribed_count = tw_stream_count_locked();
    return st;
}

// ---------------------------------------------------------------------------------------------- contracts
bool ShioajiTWBroker::contract_fresh(const TwContract& c) const {
    const std::string today = today_tw();
    if (c.update_date.size() == 10 && c.update_date[4] == '-' && c.update_date[7] == '-') return c.update_date == today;
    const auto d = core::parse_iso_date(today);
    if (d && !deps_.calendar.snapshot()->is_trading_day(*d)) return true;
    // P1-20: on native HTTP transport during a trading day, an undated contract is never assumed fresh!
    if (deps_.sidecar->kind() == ShioajiTransportKind::Http) return false;
    return refetch_post08_day_ == today;
}

void ShioajiTWBroker::maybe_refresh_daily_contracts() {
    const std::string today = today_tw();
    FeedJson p;
    std::int64_t g0 = 0;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (contracts_day_ != today) {
            contracts_.clear();
            stock_info_cache_.clear();  // V-11: invalidate stale prior-day disposition cache on day rollover
            contracts_day_ = today;
            refetch_attempts_ = 0;
            refetch_attempt_day_.clear();
        }
        if (refetch_done_day_ == today || !connected_ || refetch_inflight_) return;
        const auto local = core::to_taipei(deps_.clock.now_utc_ms()).local;
        const auto d = core::parse_iso_date(today);
        if (d && !deps_.calendar.snapshot()->is_trading_day(*d)) {
            refetch_done_day_ = today;
            return;
        }
        const int hm = local.time.minute_of_day();
        if (local.time.hour < 8) return;
        if (hm > 13 * 60 + 30) {
            refetch_done_day_ = today;
            return;
        }
        const std::int64_t now = deps_.clock.now_mono_ms();
        // D05-P1-4: throttle BOTH successful refreshes (3m/15m) AND failed attempts (30s/60s backoff) — never spin at
        // 0ms after an 08:00 maintenance tail error and never permanently abandon the rest of the trading day.
        if (refetch_post08_day_ == today) {
            const std::int64_t interval = hm <= 9 * 60 + 15 ? 180'000 : 900'000;
            if (now - refetch_last_mono_ < interval) return;
        } else if (refetch_attempt_day_ == today) {
            const std::int64_t fail_backoff = refetch_attempts_ >= 3 ? 60'000 : 30'000;
            if (now - refetch_last_mono_ < fail_backoff) return;
        }
        refetch_inflight_ = true;
        refetch_attempt_day_ = today;
        refetch_last_mono_ = now;
        ++refetch_attempts_;
        p = session_params();
        g0 = gen_.load();
    }
    // D05-P1-3: run 60s blocking contract.fetch strictly outside mutex_
    const auto r = rpc("contract.fetch", std::move(p), 60'000);
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    refetch_inflight_ = false;
    if (r && gen_.load() == g0) {
        contracts_.clear();
        stock_info_cache_.clear();  // V-11: discard pre-refresh StockInfo (disposition flags may change after 08:00)
        refetch_post08_day_ = today;
        refetch_last_mono_ = deps_.clock.now_mono_ms();
    }
}

std::optional<TwContract> ShioajiTWBroker::contract(const std::string& code) {
    maybe_refresh_daily_contracts();
    FeedJson p;
    std::int64_t g0 = 0;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (const auto it = contracts_.find(code); it != contracts_.end()) {
            if (contract_fresh(it->second)) return it->second;
            contracts_.erase(it);
        }
        if (!connected_ || session_id_.empty()) return std::nullopt;
        p = session_params();
        g0 = gen_.load();
    }
    p["code"] = code;
    auto r = rpc("contract.get", p);
    if (!r) return std::nullopt;
    FeedJson c = field(*r, "contract");
    if (field(c, "limit_up").is_null()) {  // a v2 base contract without daily limits -> StockInfo
        if (auto info = rpc("contract.info", p)) c = field(*info, "stock_info");
    }
    const std::string ret_code = normalize_code(wire_str(field(c, "code")));
    if (!ret_code.empty() && ret_code != code) return std::nullopt;  // P0-04: refuse wrong-symbol contract
    TwContract out;
    out.code = code;
    out.exchange = wire_str(field(c, "exchange"));
    out.reference = positive(wire_px(field(c, "reference")));
    out.limit_up = positive(wire_px(field(c, "limit_up")));
    out.limit_down = positive(wire_px(field(c, "limit_down")));
    out.update_date = norm_date(wire_str(field(c, "update_date")));
    out.trading_suspended = wire_bool(field(c, "trading_suspended")).value_or(false);
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (gen_.load() == g0) {
        const std::string today = today_tw();
        if (out.update_date == today) {
            contract_update_seen_day_ = out.update_date;
            refetch_done_day_ = today;  // V-11: only lock daily refetch once a real today update_date is observed!
        }
        if (contract_fresh(out)) contracts_[code] = out;
    }
    return out;
}

std::optional<core::Px> ShioajiTWBroker::get_reference_price(const std::string& symbol) {
    const auto c = contract(normalize_code(symbol));
    if (!c || !contract_fresh(*c)) return std::nullopt;
    return c->reference;
}

std::pair<std::optional<core::Px>, std::optional<core::Px>> ShioajiTWBroker::get_price_limits(const std::string& symbol) {
    const auto c = contract(normalize_code(symbol));
    // V-P1-05: distinguish unavailable/stale contract (throw -> gateway Fail-Closed) from genuine exchange no-limit.
    if (!c || !contract_fresh(*c)) {
        throw std::runtime_error("台股標的 " + symbol + " 今日合約漲跌停資料尚未就緒或查詢失敗");
    }
    return {c->limit_down, c->limit_up};
}

// ------------------------------------------------------------------------------------------------- quotes
void ShioajiTWBroker::store_quote(const std::string& code, feeds::Quote& q, std::optional<LiveBookEvent> book_hint) {
    if (const auto it = snap_cache_.find(code); it != snap_cache_.end() &&
        newer_same_day_quote(&it->second.second, tick_halt_, code, q.ts_utc_ms, deps_.clock.now_utc_ms(), true)) {
        q = it->second.second;
        overlay_tw_cached_locked(code, q);
        return;
    }
    snap_cache_[code] = {deps_.clock.now_mono_ms(), q};
    if (book_hint) snap_book_[code] = std::move(*book_hint);
    quote_fallback_ = false;
    last_ok_mono_ = deps_.clock.now_mono_ms();
    deps_.market_data.put_live_quote(q);
}

std::optional<feeds::Quote> ShioajiTWBroker::parse_snapshot(const std::string& code, const FeedJson& snap,
                                                            std::optional<LiveBookEvent>* out_book) {
    auto close = positive(wire_px(field(snap, "close")));
    if (!close) close = positive(wire_px(field(snap, "last_price")));
    const std::int64_t now = deps_.clock.now_utc_ms();
    const std::string today = today_tw();
    feeds::Quote q;
    // UTC ns since protocol 1.1. Never substitute the current time for a missing timestamp.
    const auto ns = wire_int(field(snap, "ts"));
    q.ts_utc_ms = ns && *ns > 0 ? *ns / 1'000'000 : 0;
    q.is_stale = !tw_snapshot_time_valid(q.ts_utc_ms, now, today);
    const auto prior = snap_cache_.find(code);
    const auto* prev = prior == snap_cache_.end() ? nullptr : &prior->second.second;
    const bool older = newer_same_day_quote(prev, tick_halt_, code, q.ts_utc_ms, now, true);
    if (older && !prev) return std::nullopt;
    const auto it = contracts_.find(code);
    const TwContract* c = it == contracts_.end() ? nullptr : &it->second;
    const bool fresh = c != nullptr && contract_fresh(*c);
    // Even an old snapshot must respect every published bound before locked-book substitution.
    const bool valid_close = close && !(fresh && ((c->limit_down && *close < *c->limit_down) ||
                                                 (c->limit_up && *close > *c->limit_up)));
    const auto suspend = wire_bool(field(snap, "suspend"));
    if (!older && (valid_close || suspend.value_or(false)))
        q.is_halted = observe_tw_halt_locked(code, today, q.ts_utc_ms, suspend, same_quote_day(q.ts_utc_ms, now, true));
    if (!valid_close) return std::nullopt;
    const feeds::Quote base = deps_.market_data.cached_raw_quote_no_override(code);
    const bool live = base.high_52w_is_live && base.source != feeds::QuoteSource::Snapshot;
    core::Px hi = *close, lo = *close;
    if (live) {
        hi = core::max_of(base.high_52w, *close);
        lo = base.low_52w.is_positive() ? core::min_of(base.low_52w, *close) : *close;
    }
    const core::Px chg_price = wire_px(field(snap, "change_price")).value_or(core::Px{});
    if (fresh && c->reference) q.prev_close = feeds::r2(*c->reference);
    else if (!chg_price.is_zero() && (*close - chg_price).is_positive()) q.prev_close = feeds::r2(*close - chg_price);
    else if (live && base.prev_close.is_positive()) q.prev_close = feeds::r2(base.prev_close);
    // P1-04: Fail-Closed — missing or zero `open` is NEVER rth_session_ready.
    const auto open = wire_px(field(snap, "open"));
    const bool has_open = open.has_value() && open->is_positive();
    if (!older && !q.is_halted && !q.is_stale && !(fresh && c->tw_price_band_valid())) {
        const auto anchor = fresh && c->reference ? *c->reference : open.value_or(core::Px{});
        if (!tw_tick_spike_passes(code, *close, anchor, prev, deps_.clock.now_mono_ms(), q.ts_utc_ms))
            return std::nullopt;
    }
    const auto price = !has_open && fresh ? locked_book_price(q, *c, snap, *close) : *close;
    q.symbol = code;
    q.price = feeds::r2(price);
    q.change_pct = core::round_to(feeds::exact_ratio(feeds::number_text(field(snap, "change_rate")).value_or("0"))
                                      .value_or(core::Ratio{}), 2, core::Round::HalfEven);
    q.high_52w = feeds::r2(hi);
    q.low_52w = feeds::r2(lo);
    q.drawdown_pct = feeds::pct_change(*close, hi);
    q.source = feeds::QuoteSource::ShioajiTw;
    q.high_52w_is_live = live;
    q.rth_session_ready = has_open && !q.is_stale && !q.is_halted;
    q.origin = feeds::QuoteOrigin::Snapshot;  // M4-Fix-2 P1-14
    if (out_book != nullptr) *out_book = parse_snapshot_book_hint(code, snap, q.ts_utc_ms, false, q.is_stale);
    return q;
}

std::optional<feeds::Quote> ShioajiTWBroker::fresh_cached(const std::string& code) {
    const auto it = snap_cache_.find(code);
    if (it != snap_cache_.end() && deps_.clock.now_mono_ms() - it->second.first < effective_snap_ttl_ms(code)) {
        feeds::Quote q = it->second.second;
        overlay_tw_cached_locked(code, q);
        return q;
    }
    return std::nullopt;
}

std::int64_t ShioajiTWBroker::effective_snap_ttl_ms(const std::string& code) {
    const auto it = snap_cache_.find(code);
    if (it != snap_cache_.end() && quota_.quiet_hold_valid(it->second.second, deps_.clock.now_mono_ms() - it->second.first)) {
        quota_.record_quiet_hold_hit();
        return kQuietHoldTtlMs;
    }
    if (subscribed_.count(code) == 0) return 15'000;
    if (it != snap_cache_.end() && it->second.second.is_stale) {
        return market::tw_market_session(deps_.clock.now_utc_ms(), *deps_.calendar.snapshot()).is_rth ? 15'000 : 180'000;
    }
    return 60'000;
}

feeds::Quote ShioajiTWBroker::get_quote(const std::string& symbol) {
    const std::string code = normalize_code(symbol);
    bool disconnected = false;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (const auto q = fresh_cached(code)) return *q;
        disconnected = !connected_ || session_id_.empty();
    }
    // P1-19: NEVER call blocking libcurl Yahoo/TWSE fallback while holding mutex_ (freezes shared event dispatcher!)
    const auto fallback = [&] {
        auto q = deps_.market_data.get_raw_quote_no_override(code);
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        overlay_tw_fallback_locked(code, q);
        return q;
    };
    if (disconnected) return fallback();
    const std::lock_guard<std::mutex> flight(quota_.single_flight(code));
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (const auto q = fresh_cached(code)) return *q;  // the leader already fetched it
    }
    if (!contract(code)) return fallback();
    quota_.record_snapshot_call(1);
    FeedJson p;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        disconnected = !connected_ || session_id_.empty();
        if (!disconnected) p = session_params();
    }
    if (disconnected) return fallback();
    p["codes"] = FeedJson::array({code});
    auto r = rpc("quote.snapshots", std::move(p));
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!r) {
            quote_fallback_ = true;
        } else {
            const FeedJson& snaps = field(*r, "snapshots");
            if (snaps.is_array() && snaps.size() == 1 && field(snaps[0], "code").is_string()) {
                const std::string rcode = normalize_code(wire_str(field(snaps[0], "code")));
                if (!rcode.empty() && rcode == code) {
                    std::optional<LiveBookEvent> book_hint;
                    if (auto q = parse_snapshot(code, snaps[0], &book_hint)) {
                        store_quote(code, *q, std::move(book_hint));
                        return *q;
                    }
                    if (const auto it = snap_cache_.find(code); it != snap_cache_.end()) {
                        return rejected_refresh(it->second.second, tw_halted(contracts_, tick_halt_, code, today_tw()));
                    }
                }
            }
        }
    }
    return fallback();
}

std::pair<std::optional<feeds::Quote>, std::optional<std::int64_t>> ShioajiTWBroker::get_cached_quote_with_age(
    const std::string& symbol) {
    const std::string code = normalize_code(symbol);
    std::optional<std::pair<feeds::Quote, std::int64_t>> snap;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (const auto it = snap_cache_.find(code); it != snap_cache_.end() && it->second.second.price.is_positive()) {
            snap = std::make_pair(it->second.second, std::max<std::int64_t>(deps_.clock.now_mono_ms() - it->second.first, 0));
            if (snap->second > 900'000) snap->first.is_stale = true;
        }
    }
    auto raw = deps_.market_data.cached_raw_quote_with_age(code);
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (snap) overlay_tw_cached_locked(code, snap->first);
    if (raw) overlay_tw_fallback_locked(code, raw->first);
    if (snap && raw) {
        if (snap->first.is_stale != raw->first.is_stale) return snap->first.is_stale ? std::make_pair(std::optional(raw->first), std::optional(raw->second))
                                                                                   : std::make_pair(std::optional(snap->first), std::optional(snap->second));
        if (snap->second <= 900'000 || snap->second <= raw->second) return {snap->first, snap->second};
        return {raw->first, raw->second};
    }
    if (snap) return {snap->first, snap->second};
    if (raw) return {raw->first, raw->second};
    return {std::nullopt, std::nullopt};
}

void ShioajiTWBroker::prefetch_quotes(const std::vector<std::string>& symbols) {
    if (!is_healthy()) return;
    std::vector<std::string> need;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        for (const auto& s : symbols) {
            const std::string code = normalize_code(s);
            const auto it = snap_cache_.find(code);
            if ((it == snap_cache_.end() || deps_.clock.now_mono_ms() - it->second.first >= effective_snap_ttl_ms(code)) &&
                std::find(need.begin(), need.end(), code) == need.end()) {
                need.push_back(code);
            }
        }
    }
    FeedJson codes = FeedJson::array();
    for (const auto& c : need) {
        if (contract(c)) codes.push_back(c);
    }
    if (codes.empty()) return;
    quota_.record_snapshot_call(static_cast<std::int64_t>(codes.size()));
    FeedJson p = session_params();
    p["codes"] = codes;
    auto r = rpc("quote.snapshots", std::move(p));
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!r) {
        quote_fallback_ = true;
        return;
    }
    for (const FeedJson& s : field(*r, "snapshots")) {
        const std::string code = normalize_code(wire_str(field(s, "code")));
        if (code.empty() || !field(s, "code").is_string() || std::find(need.begin(), need.end(), code) == need.end()) continue;
        std::optional<LiveBookEvent> book_hint;
        if (auto q = parse_snapshot(code, s, &book_hint)) store_quote(code, *q, std::move(book_hint));
    }
}

feeds::KbarsResult ShioajiTWBroker::get_kbars_with_source(const std::string& symbol, int days, bool, bool,
                                                          const std::string& check_date) {
    return deps_.market_data.get_kbars_with_source(normalize_code(symbol), days, false, false, check_date);
}

// ------------------------------------------------------------------------------------------------ streams
void ShioajiTWBroker::on_event(const std::string& method, const FeedJson& params) {
    if (method == "evt.tick" || method == "evt.bidask") {
        // P1-19: lock-free region filter so US ticks never contend on TW broker mutex_
        const std::string region = wire_str(field(params, "region"));
        if (!region.empty() && region != "TW") return;
        std::optional<feeds::Quote> pushed;
        std::optional<LiveTradeEvent> pushed_trade;
        std::optional<LiveBookEvent> pushed_book;
        {
            const std::lock_guard<std::recursive_mutex> lock(mutex_);
            const std::string sid = wire_str(field(params, "session_id"));
            if (!sid.empty() && sid != session_id_) return;
            if (method == "evt.tick") pushed = on_tick(params, &pushed_trade);
            else pushed_book = on_bidask(params);
        }
        if (pushed && deps_.on_live_quote) { try { deps_.on_live_quote(broker_type(), *pushed); } catch (...) {} }
        if (pushed_trade && deps_.on_live_trade) { try { deps_.on_live_trade(broker_type(), *pushed_trade); } catch (...) {} }
        if (pushed_book && deps_.on_live_book) { try { deps_.on_live_book(broker_type(), *pushed_book); } catch (...) {} }
        return;
    }
    ShioajiBrokerBase::on_event(method, params);
}

std::optional<feeds::Quote> ShioajiTWBroker::on_tick(const FeedJson& params, std::optional<LiveTradeEvent>* out_trade) {
    const std::string code = normalize_code(wire_str(field(params, "code")));
    const FeedJson& tick = field(params, "tick");
    const auto close = positive(wire_px(field(tick, "close")));
    if (code.empty() || !close) return std::nullopt;
    const bool odd = wire_bool(field(params, "intraday_odd")).value_or(false);
    market::TickUpdate t;
    t.close = *close;
    t.volume = wire_int(field(tick, "volume")).value_or(0);
    t.open = wire_px(field(tick, "open")).value_or(core::Px{});
    t.high = wire_px(field(tick, "high")).value_or(*close);
    t.low = wire_px(field(tick, "low")).value_or(*close);
    const std::int64_t now = deps_.clock.now_utc_ms();
    t.simtrade = wire_bool(field(params, "simtrade"));  // REQUIRED: missing -> rejected by the board
    if (!t.simtrade.has_value() || *t.simtrade) {
        (void)deps_.board.apply_tick(core::Symbol(code), odd ? core::OrderLot::IntradayOdd : core::OrderLot::Common, t);
        return std::nullopt;
    }
    // P1-03 + P1-04 + P2-04: require volume > 0, valid exchange datetime (never fabricate now for typhoon defense!),
    // non-future ts, today's Taipei date, and within fresh contract daily [limit_down, limit_up] band.
    if (t.volume <= 0) return std::nullopt;
    const auto ts_opt = core::parse_iso8601_utc_ms(wire_str(field(tick, "datetime")), core::NaiveTz::RejectNaive);
    if (!ts_opt || (*ts_opt - now > 60'000)) return std::nullopt;
    t.ts_utc_ms = *ts_opt;
    const auto local = core::to_taipei(t.ts_utc_ms).local;
    const std::string today = today_tw();
    if (core::to_iso(local.date) != today) return std::nullopt;
    const auto cit = contracts_.find(code);
    const bool fresh_ct = cit != contracts_.end() && contract_fresh(cit->second);
    const bool has_limits = fresh_ct && cit->second.tw_price_band_valid();
    if (has_limits && (*close < *cit->second.limit_down || *close > *cit->second.limit_up)) return std::nullopt;
    const std::int64_t mono = deps_.clock.now_mono_ms();
    const auto prev_it = odd ? snap_cache_.end() : snap_cache_.find(code);
    const feeds::Quote* prev = prev_it == snap_cache_.end() ? nullptr : &prev_it->second.second;
    if (!odd && newer_same_day_quote(prev, tick_halt_, code, t.ts_utc_ms, now, true)) return std::nullopt;
    const std::int64_t src_age_ms = std::max<std::int64_t>(0, now - t.ts_utc_ms);
    const bool stale_tick = src_age_ms > 900'000;
    auto& last = own_stream_ts_[code][odd ? 1U : 0U];
    if (t.ts_utc_ms < last) return std::nullopt;
    const bool halted = !odd && observe_tw_halt_locked(code, today, t.ts_utc_ms, wire_bool(field(tick, "suspend")), !stale_tick);
    if (!stale_tick && !has_limits && !odd && !halted && !tw_tick_spike_passes(code, *close, t.open, prev, mono, t.ts_utc_ms))
        return std::nullopt;
    if (!stale_tick) {
        last = t.ts_utc_ms;
        (void)deps_.board.apply_tick(core::Symbol(code), odd ? core::OrderLot::IntradayOdd : core::OrderLot::Common, t,
                                     now + 60'000);
    }
    last_ok_mono_ = mono;
    if (!stale_tick && (!odd || src_age_ms <= 30'000)) {
        if (local.time.minute_of_day() >= 9 * 60) real_tick_after_open_day_ = today;
        last_stream_mono_ = mono - src_age_ms;
    }
    if (out_trade != nullptr) *out_trade = parse_live_trade_from_tick(code, odd, *close, tick, t.ts_utc_ms, false);
    if (odd) {
        if (!stale_tick) odd_tick_[code] = {mono - src_age_ms, *close};
        return std::nullopt;
    }
    const feeds::Quote base = deps_.market_data.cached_raw_quote_no_override(code);
    bool live = base.high_52w_is_live && base.source != feeds::QuoteSource::Snapshot;
    core::Px hi = *close, lo = *close;
    if (live) {
        hi = core::max_of(base.high_52w, *close);
        lo = base.low_52w.is_positive() ? core::min_of(base.low_52w, *close) : *close;
    } else if (prev != nullptr && prev->high_52w_is_live) {
        hi = core::max_of(prev->high_52w, *close);
        lo = core::min_of(prev->low_52w, *close);
        live = true;
    }
    const std::optional<core::Px> ref = fresh_ct ? cit->second.reference : std::nullopt;
    const core::Px chg = wire_px(field(tick, "price_chg")).value_or(core::Px{});
    feeds::Quote q;
    if (ref) q.prev_close = feeds::r2(*ref);
    else if (prev != nullptr && prev->prev_close.is_positive()) q.prev_close = prev->prev_close;
    else if (!chg.is_zero() && (*close - chg).is_positive()) q.prev_close = feeds::r2(*close - chg);
    else if (live && base.prev_close.is_positive()) q.prev_close = feeds::r2(base.prev_close);
    const auto pct = feeds::number_text(field(tick, "pct_chg"));
    q.change_pct = pct ? core::round_to(feeds::exact_ratio(*pct).value_or(core::Ratio{}), 2, core::Round::HalfEven)
                       : feeds::pct_change(*close, q.prev_close);
    q.is_halted = halted;
    q.symbol = code;
    q.price = feeds::r2(*close);
    q.high_52w = feeds::r2(hi);
    q.low_52w = feeds::r2(lo);
    q.drawdown_pct = feeds::pct_change(*close, hi);
    q.ts_utc_ms = t.ts_utc_ms;
    q.source = feeds::QuoteSource::ShioajiTw;
    q.high_52w_is_live = live;
    q.rth_session_ready = t.open.is_positive() && !stale_tick && !halted;
    q.is_stale = stale_tick;
    q.origin = feeds::QuoteOrigin::StreamTick;  // M4-Fix-2 P1-14 (simtrade ticks never get here: board-rejected)
    snap_cache_[code] = {mono, q};
    quote_fallback_ = false;
    return q;
}

std::optional<LiveBookEvent> ShioajiTWBroker::on_bidask(const FeedJson& params) {
    const std::string code = normalize_code(wire_str(field(params, "code")));
    if (code.empty()) return std::nullopt;
    const bool odd = wire_bool(field(params, "intraday_odd")).value_or(false);
    const FeedJson& ba = field(params, "bidask");
    market::BidAskUpdate b;
    const auto level = [](const FeedJson& prices, const FeedJson& vols, std::size_t i) {
        market::BookLevel l;
        if (prices.is_array() && i < prices.size()) l.price = wire_px(prices[i]).value_or(core::Px{});
        if (vols.is_array() && i < vols.size()) l.volume = wire_int(vols[i]).value_or(0);
        return l;
    };
    for (std::size_t i = 0; i < market::kBookDepth; ++i) {
        b.bids[i] = level(field(ba, "bid_price"), field(ba, "bid_volume"), i);
        b.asks[i] = level(field(ba, "ask_price"), field(ba, "ask_volume"), i);
    }
    const std::int64_t now = deps_.clock.now_utc_ms();
    const auto ts_opt = core::parse_iso8601_utc_ms(wire_str(field(ba, "datetime")), core::NaiveTz::RejectNaive);
    b.simtrade = wire_bool(field(params, "simtrade"));
    if (!b.simtrade.has_value() || *b.simtrade) {
        (void)deps_.board.apply_bidask(core::Symbol(code), odd ? core::OrderLot::IntradayOdd : core::OrderLot::Common, b);
        return std::nullopt;
    }
    // P2-04 + P0-11: reject future-timestamped TW bidask; NEVER fabricate now when ts is missing!
    if (ts_opt && (*ts_opt - now > 60'000)) return std::nullopt;
    b.ts_utc_ms = ts_opt.value_or(0);
    const std::int64_t src_age_ms = ts_opt ? std::max<std::int64_t>(0, now - *ts_opt) : 900'001;
    const bool stale_ba =
        !ts_opt || (src_age_ms > 900'000) || (core::to_iso(core::to_taipei(*ts_opt).local.date) != today_tw());
    if (!stale_ba) {
        (void)deps_.board.apply_bidask(core::Symbol(code), odd ? core::OrderLot::IntradayOdd : core::OrderLot::Common, b,
                                       now + 60'000);
        if (!own_stream_newer(own_stream_ts_[code][odd ? 3U : 2U], b.ts_utc_ms)) return std::nullopt;
    } else if (b.ts_utc_ms > 0 && own_stream_ts_[code][odd ? 3U : 2U] > b.ts_utc_ms) {
        return std::nullopt;
    }
    const std::int64_t mono_now = deps_.clock.now_mono_ms();
    last_ok_mono_ = mono_now;
    if (!stale_ba && (!odd || src_age_ms <= 30'000)) last_stream_mono_ = mono_now - src_age_ms;
    LiveBookEvent ev;
    ev.symbol = code;
    ev.intraday_odd = odd;
    ev.depth_levels = static_cast<std::uint8_t>(market::kBookDepth);
    ev.ts_utc_ms = b.ts_utc_ms;
    ev.stale = stale_ba;  // P1-05: propagate TW bidask staleness honestly to MarketBookHub & UI!
    ev.source = "shioaji_tw_l2";
    const FeedJson& dbv = field(ba, "diff_bid_vol");
    const FeedJson& dav = field(ba, "diff_ask_vol");
    std::optional<core::Px> bid1, ask1;
    std::int64_t bid1_vol = 0, ask1_vol = 0;
    for (std::size_t i = 0; i < market::kBookDepth; ++i) {
        if (b.bids[i].price.is_positive()) {
            const std::int64_t dv = (dbv.is_array() && i < dbv.size()) ? wire_int(dbv[i]).value_or(0) : 0;
            ev.bids.push_back(LiveBookLevel{b.bids[i].price, std::max<std::int64_t>(b.bids[i].volume, 0), dv});
            if (!bid1) { bid1 = b.bids[i].price; bid1_vol = b.bids[i].volume; }
        }
        if (b.asks[i].price.is_positive()) {
            const std::int64_t dv = (dav.is_array() && i < dav.size()) ? wire_int(dav[i]).value_or(0) : 0;
            ev.asks.push_back(LiveBookLevel{b.asks[i].price, std::max<std::int64_t>(b.asks[i].volume, 0), dv});
            if (!ask1) { ask1 = b.asks[i].price; ask1_vol = b.asks[i].volume; }
        }
    }
    if (!stale_ba) {  // REG-P2-01 + P1-18: preserve true source age (recv_mono - src_age) so odd-lot pricing rejects old replays
        const std::int64_t eff_mono = mono_now - std::max<std::int64_t>(0, now - b.ts_utc_ms);
        if (!odd && trading_mid(bid1, ask1).is_positive()) {
            BestBidAsk& cb = common_book_[code];
            cb.bid1 = bid1;
            cb.ask1 = ask1;
            cb.book_age_ms = eff_mono;
            common_book_day_[code] = today_tw();
        } else if (odd) {
            OddLotQuote& o = odd_book_[code];
            o.symbol = code;
            o.bid1 = bid1;
            o.bid1_volume = bid1_vol;
            o.ask1 = ask1;
            o.ask1_volume = ask1_vol;
            o.book_age_ms = eff_mono;
            odd_book_day_[code] = today_tw();
        }
    }
    return (ev.bids.empty() && ev.asks.empty()) ? std::nullopt : std::optional<LiveBookEvent>(std::move(ev));
}

}  // namespace gt::broker
