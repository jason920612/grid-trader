// GridTrader route C - Shioaji wire JSON helpers, RPC error classification, and shared SessionPool (see shioaji_common.hpp).
#include "broker/shioaji_common.hpp"
#include "broker/shioaji_trade_batch.hpp"
#include "broker/shioaji_us.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "market/feeds/feed_json_parse.hpp"
#include "market/status_map.hpp"

#include <algorithm>
#include <charconv>
#include <limits>
#include <set>

namespace gt::broker {
namespace {
const FeedJson kNullJson;  // returned by field() for absent keys
}  // namespace

// ------------------------------------------------------------------------------------------------- helpers
const FeedJson& field(const FeedJson& obj, const char* key) {
    if (!obj.is_object()) return kNullJson;
    const auto it = obj.find(key);
    return it == obj.end() ? kNullJson : *it;
}

std::string wire_str(const FeedJson& v) {
    if (v.is_string()) return v.get<std::string>();
    if (v.is_number_integer()) return std::to_string(v.get<std::int64_t>());
    if (v.is_boolean()) return v.get<bool>() ? "True" : "False";
    return {};
}

std::string wire_keys_summary(const FeedJson& v) {
    if (v.is_null()) return "type=null";
    if (v.is_array()) return "type=array(len=" + std::to_string(v.size()) + ")";
    if (v.is_string()) return "type=string";
    if (v.is_boolean()) return "type=bool";
    if (v.is_number()) return "type=number";
    if (!v.is_object()) return "type=unknown";
    std::string out = "keys=[";
    std::size_t n = 0;
    for (auto it = v.begin(); it != v.end(); ++it) {
        if (n >= 8) {
            out += ",...";
            break;
        }
        if (n++ > 0) out.push_back(',');
        out += std::string(core::text::truncate_utf8_code_points(it.key(), 24));
    }
    out.push_back(']');
    return out;
}

std::optional<core::Px> wire_px(const FeedJson& v) {
    const auto t = feeds::number_text(v);
    return t ? feeds::exact_px(*t) : std::nullopt;
}

std::optional<core::Ratio> wire_ratio(const FeedJson& v) {
    const auto t = feeds::number_text(v);
    const auto r = t ? feeds::exact_ratio(*t) : std::nullopt;
    if (r && r->is_zero()) {  // M15: reject non-zero sub-1e-8 values ("0.000000001") that underflow to 0!
        for (char c : *t) { if (c == 'e' || c == 'E') break; if (c >= '1' && c <= '9') return std::nullopt; }
    }
    return r;
}

std::optional<std::int64_t> wire_int(const FeedJson& v) {
    if (v.is_boolean() || v.is_null()) return std::nullopt;
    if (v.is_number_integer()) {
        if (v.is_number_unsigned()) {
            const auto u = v.get<std::uint64_t>();
            if (u > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) return std::nullopt;
            return static_cast<std::int64_t>(u);
        }
        return v.get<std::int64_t>();
    }
    const auto t = feeds::number_text(v);
    if (!t || t->empty()) return std::nullopt;
    // P1-14: strict exact decimal integer parser (zero strtod/double truncation; accepts integral "123" or "123.00", rejects "123.5").
    std::string_view s = *t;
    std::size_t dot = s.find('.');
    if (dot != std::string_view::npos) {
        for (std::size_t i = dot + 1; i < s.size(); ++i) {
            if (s[i] != '0') return std::nullopt;
        }
        s = s.substr(0, dot);
        if (s.empty() || s == "-" || s == "+") return std::nullopt;
    }
    if (!s.empty() && s.front() == '+') s.remove_prefix(1);
    std::int64_t out = 0;
    const auto res = std::from_chars(s.data(), s.data() + s.size(), out);
    if (res.ec != std::errc() || res.ptr != s.data() + s.size()) return std::nullopt;
    return out;
}

// populate_trade_meta and parse_trade_dates live in shioaji_deals.cpp.
// parse_us_balance lives in shioaji_quote_guards.cpp.

void apply_trade_status(const FeedJson& w, const FeedJson& status, const std::string& raw, BrokerTradeStatus& st) {
    st.status = st.identity_conflict ? TradeStatus::Unknown
                                    : trade_status_of(market::map_shioaji_status(raw, st.filled_qty, st.order_qty));
    std::string msg = wire_str(field(status, "msg"));
    if (msg.empty()) msg = wire_str(field(w, "msg"));
    // A normalized outer Submitted cannot override the original broker state.
    std::string unproven;
    const bool executed = st.filled_qty.is_positive() || st.deals_qty.is_positive() ||
                          (st.exact_filled_qty && st.exact_filled_qty->is_positive());
    for (const auto& value : {raw, wire_str(field(w, "status")), wire_str(field(status, "status")), wire_str(field(w, "raw_status")),
                              wire_str(field(status, "raw_status"))}) {
        if (value.empty()) continue;
        if (market::is_partial_fill_status(value)) {
            if (!executed) {
                st.status = TradeStatus::Unknown;
                st.status_detail = kPartialWithoutFill;
                // A missing execution needs a fresh poll. Independent deal/cancel conflicts still latch below.
                st.unproven_working = true;
                unproven = value;
                break;
            }
            // The market mapper sees whole shares only. Retain a real sub-share execution for reconciliation.
            if (!st.identity_conflict && (value == raw || st.status == TradeStatus::Submitted))
                st.status = TradeStatus::PartiallyFilled;
            continue;
        }
        const auto state = market::map_shioaji_status(value, {}, {});
        if (state != core::OrderStatus::Unknown &&
            !(st.status == TradeStatus::Submitted && state != core::OrderStatus::Submitted)) continue;
        st.unproven_working = true;
        unproven = value;
        if (market::is_pending_submit_status(value) && st.status_detail != kInactivePending) st.status_detail = kPendingSubmit;
        if (market::is_inactive_status(value)) st.status_detail = kInactivePending;
    }
    if (st.unproven_working && st.status == TradeStatus::Submitted) st.status = TradeStatus::Unknown;
    if (st.status_detail == kPartialWithoutFill) {
        st.message = "券商回報部分成交，但尚無成交股數，維持圈存並重新查詢";
    } else if (st.unproven_working && st.status == TradeStatus::Unknown) {
        st.message = "永豐委託尚未確認（" + unproven + "），維持圈存並自動查詢";
        if (!msg.empty() && msg != unproven) st.message += "：" + msg;
    } else st.message = msg.empty() ? raw : msg;
    apply_wire_quarantine_flags(w, status, st);
}

void apply_wire_quarantine_flags(const FeedJson& w, const FeedJson& status, BrokerTradeStatus& st) {
    if (field(w, "price_conflict") == true || field(status, "price_conflict") == true) quarantine_price_conflict(st);
    if (field(w, "cancel_evidence_conflict") == true || field(status, "cancel_evidence_conflict") == true) {
        st.cancel_evidence_conflict = true;
        st.unverified_cancel = true;
        st.status = TradeStatus::Unknown;
    }
    const FeedJson& uc_top = field(w, "unverified_cancel");
    const FeedJson& uc_st = field(status, "unverified_cancel");
    if ((uc_top.is_boolean() && uc_top.get<bool>()) || (uc_st.is_boolean() && uc_st.get<bool>())) {
        st.unverified_cancel = true;
        st.status = TradeStatus::Unknown;
    }
    const FeedJson& ic_top = field(w, "identity_conflict");
    const FeedJson& ic_st = field(status, "identity_conflict");
    if ((ic_top.is_boolean() && ic_top.get<bool>()) || (ic_st.is_boolean() && ic_st.get<bool>())) {
        st.identity_conflict = true;
        st.unverified_cancel = true;
        st.status = TradeStatus::Unknown;
        st.filled_qty = core::Shares{};
        st.deals_qty = core::Shares{};
        st.priced_filled_qty = {};
        st.deal_min_price.reset();
        st.deal_max_price.reset();
        st.raw_avg_fill_price.reset();
        st.price_corroborated = false;
        st.avg_fill_price.reset();
        st.exact_avg_fill_price.reset();
        st.deals.clear();
        st.exact_filled_qty.reset();
        st.has_fractional_fill = false;
        st.sdk_deal_avg.reset();
        st.exact_cum_gross.reset();
        st.exact_cum_value.reset();
    }
}

TradeStatus trade_status_of(core::OrderStatus s) noexcept {
    switch (s) {
        case core::OrderStatus::Filled: return TradeStatus::Filled;
        case core::OrderStatus::PartiallyFilled: return TradeStatus::PartiallyFilled;
        case core::OrderStatus::Cancelled:
        case core::OrderStatus::Expired: return TradeStatus::Cancelled;
        case core::OrderStatus::Rejected: return TradeStatus::Rejected;
        case core::OrderStatus::Unknown:
        case core::OrderStatus::NeedsReview:
        case core::OrderStatus::PendingSubmit: return TradeStatus::Unknown;
        case core::OrderStatus::Submitted:
        case core::OrderStatus::CancelPending: return TradeStatus::Submitted;
    }
    return TradeStatus::Unknown;
}

PlaceFailure classify_rpc_place_error(const RpcError& e) {
    std::vector<std::string> mro;
    if (const FeedJson& m = field(e.data, "exc_mro"); m.is_array()) {
        for (const auto& n : m) if (n.is_string()) mro.push_back(n.get<std::string>());
    }
    const bool outcome_class = std::find(mro.begin(), mro.end(), "OrderOutcomeUnknownError") != mro.end();
    if (e.outcome_unknown()) return outcome_class ? PlaceFailure::OutcomeUnknownClass : PlaceFailure::Ambiguous;
    if (e.transport) return PlaceFailure::NotSentPreSdk;  // explicit outcome_unknown=false pre-socket refusal
    switch (e.code) {  // sidecar refusals raised before any SDK call
        case -32602: case -32011: case -32020: case -32021: case -32022: case -32004: case -32003: case -32025: case -32026:
            return PlaceFailure::NotSentPreSdk;
        default:  // gt-allow-default: JSON-RPC error codes are open-ended integers, not an enum
            break;
    }
    std::optional<std::int64_t> status;
    if (const FeedJson& s = field(e.data, "status_code"); s.is_number_integer()) status = s.get<std::int64_t>();
    switch (market::classify_place_order_exception(mro, status)) {
        case market::PlaceErrorKind::SystemMaintenance: return PlaceFailure::SystemMaintenance;
        case market::PlaceErrorKind::CaExpired: return PlaceFailure::CaExpired;
        case market::PlaceErrorKind::RateLimited: return PlaceFailure::RateLimited;
        case market::PlaceErrorKind::Auth: return PlaceFailure::Auth;
        case market::PlaceErrorKind::OutcomeUnknown: return PlaceFailure::OutcomeUnknownClass;
        case market::PlaceErrorKind::Definite:
        case market::PlaceErrorKind::Ambiguous: return PlaceFailure::Definite;  // the sidecar proved "not sent"
    }
    return PlaceFailure::Definite;
}

std::pair<std::optional<bool>, std::string> inspect_cancel_response(const FeedJson& w) {
    if (!w.is_object()) {
        if (w.is_boolean() && !w.get<bool>()) return {false, "券商回傳撤單失敗"};
        return {std::nullopt, ""};
    }
    std::string raw = core::text::ascii_lower(core::text::py_strip(wire_str(field(w, "status"))));
    if (raw.empty()) raw = core::text::ascii_lower(core::text::py_strip(wire_str(field(field(field(w, "trade"), "status"), "status"))));
    if (const auto dot = raw.rfind('.'); dot != std::string::npos) raw = raw.substr(dot + 1);
    const std::string msg(core::text::py_strip(wire_str(field(w, "msg"))));
    // P0-08 + P1-01: match EXACT terminal cancelled token (never substring "cancel", which matches "cancelpending"!).
    if (raw == "cancelled" || raw == "canceled") return {true, msg};
    if (raw.find("fail") != std::string::npos || raw.find("reject") != std::string::npos) {
        return {false, msg.empty() ? std::string("券商回報撤單失敗") : msg};
    }
    const std::string lmsg = core::text::ascii_lower(msg);
    for (const char* bad : {"失敗", "無法", "不可", "fail", "error", "reject"}) {
        if (lmsg.find(bad) != std::string::npos) return {false, msg};
    }
    return {std::nullopt, msg};
}

// ----------------------------------------------------------------------------------------------- SessionPool
void SessionPool::acquire(const std::string& sid, std::int64_t login_id, std::int64_t lease_epoch) {
    const std::lock_guard<std::mutex> lock(mutex_);
    ++refs_[sid];
    ++epochs_[sid];
    if (login_id > latest_login_[sid]) latest_login_[sid] = login_id;
    if (lease_epoch > latest_lease_[sid]) latest_lease_[sid] = lease_epoch;
}

void SessionPool::update_lease(const std::string& sid, std::int64_t login_id, std::int64_t lease_epoch) {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (login_id > latest_login_[sid]) latest_login_[sid] = login_id;
    if (lease_epoch > latest_lease_[sid]) latest_lease_[sid] = lease_epoch;
}

bool SessionPool::release(const std::string& sid) { return release_with_lease(sid).has_value(); }

std::optional<SessionPool::SessionRelease> SessionPool::release_with_lease(const std::string& sid) {
    const std::lock_guard<std::mutex> lock(mutex_);
    const auto it = refs_.find(sid);
    if (it == refs_.end()) return std::nullopt;
    if (--it->second > 0) return std::nullopt;
    refs_.erase(it);
    streams_.erase(sid);
    SessionRelease rel;
    rel.pool_epoch = ++epochs_[sid];
    if (const auto lit = latest_login_.find(sid); lit != latest_login_.end()) {
        rel.login_id = lit->second;
        latest_login_.erase(lit);
    }
    if (const auto eit = latest_lease_.find(sid); eit != latest_lease_.end()) {
        rel.lease_epoch = eit->second;
        latest_lease_.erase(eit);
    }
    return rel;
}

bool SessionPool::still_unused(const std::string& sid, std::uint64_t expected_epoch) const {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (refs_.count(sid) != 0) return false;
    const auto it = epochs_.find(sid);
    return it != epochs_.end() && it->second == expected_epoch;
}

int SessionPool::refcount(const std::string& sid) const {
    const std::lock_guard<std::mutex> lock(mutex_);
    const auto it = refs_.find(sid);
    return it == refs_.end() ? 0 : it->second;
}

std::int64_t SessionPool::grant_streams(const std::string& sid, const std::string& owner, std::int64_t wanted) {
    const std::lock_guard<std::mutex> lock(mutex_);
    auto& per = streams_[sid];
    std::int64_t others = 0;
    for (const auto& [o, n] : per) { if (o != owner) others += n; }
    const std::int64_t granted = std::max<std::int64_t>(0, std::min(wanted, kSubscriptionBudget - others));
    per[owner] = granted;
    return granted;
}

std::int64_t SessionPool::available_streams(const std::string& sid, const std::string& owner) const {
    const std::lock_guard<std::mutex> lock(mutex_);
    std::int64_t others = 0;
    if (const auto it = streams_.find(sid); it != streams_.end()) {
        for (const auto& [o, n] : it->second) { if (o != owner) others += n; }
    }
    return std::max<std::int64_t>(0, kSubscriptionBudget - others);
}

std::int64_t SessionPool::available_watchlist_streams(const std::string& sid, const std::string& owner,
                                                      std::int64_t priority_streams) const {
    const std::lock_guard<std::mutex> lock(mutex_);
    std::int64_t others = 0;
    if (const auto it = streams_.find(sid); it != streams_.end()) {
        for (const auto& [o, n] : it->second) { if (o != owner) others += n; }
    }
    const std::int64_t peer_floor = std::max(others, kPeerPriorityReserve);
    const std::int64_t prio = std::max<std::int64_t>(0, priority_streams);
    const std::int64_t headroom = std::max<std::int64_t>(0, kSubscriptionBudget - peer_floor - prio);
    return std::min(headroom, kMaxWatchlistStreamsPerMarket);
}

std::int64_t SessionPool::streams_in_use(const std::string& sid) const {
    const std::lock_guard<std::mutex> lock(mutex_);
    std::int64_t n = 0;
    if (const auto it = streams_.find(sid); it != streams_.end()) {
        for (const auto& [o, c] : it->second) n += c;
    }
    return n;
}

BrokerOrderResult ShioajiBrokerBase::classify_place_failure(const RpcError& e, core::Money notional, const std::string& prefix) {
    BrokerOrderResult r;
    const std::string msg = e.message;
    const std::string friendly = core::text::user_facing_broker_error(msg, /*allow_retry_hint=*/false);
    const std::string detail = friendly.empty() ? std::string() : ("：" + friendly);
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    switch (classify_rpc_place_error(e)) {
        case PlaceFailure::NotSentPreSdk:
            if (e.code == -32026) {
                r.status = OrderOutcome::Rejected;
                r.error_code = BrokerErrorCode::KillSwitch;
                r.message = "全域急停（Kill Switch）已啟動，已於送出前攔截";
                break;
            }
            // R7-22: rpc_guarded() already verified (session_id, login_id) before degrading on -32011; never degrade blindly here!
            r.status = OrderOutcome::Rejected;
            r.message = prefix + "委託未送出（送單前置檢查未通過）" + detail;
            break;
        case PlaceFailure::SystemMaintenance:
            maintenance_block_until_mono_ = deps_.clock.now_mono_ms() + 60'000;
            r.status = OrderOutcome::Rejected;
            r.message = "永豐系統維護中（未送達交易所，系統將自動重試）" + detail;
            r.error_code = BrokerErrorCode::SystemMaintenance;
            break;
        case PlaceFailure::CaExpired:
            ca_expired_flag_ = true;
            last_error_ = "永豐 CA 憑證已過期，所有委託無法送出，請至設定更新憑證後重新連線";
            r.status = OrderOutcome::Rejected;
            r.message = "永豐 CA 憑證已過期（未送出，請至設定更新憑證後重新連線）" + detail;
            r.error_code = BrokerErrorCode::CaExpired;
            break;
        case PlaceFailure::RateLimited:
            r.status = OrderOutcome::Rejected;
            r.message = "永豐流量／頻率限制（未送出，稍後自動重試）" + detail;
            r.error_code = BrokerErrorCode::RateLimited;
            break;
        case PlaceFailure::Auth:
            // Only handle_session_error may invalidate a matching login.
            r.status = OrderOutcome::Rejected;
            r.message = prefix + "下單驗證未通過（未送進撮合）" + detail;
            break;
        case PlaceFailure::Definite:
            r.status = OrderOutcome::Rejected;
            r.message = prefix + "下單前置驗證未通過（未送進撮合）" + detail;
            break;
        case PlaceFailure::OutcomeUnknownClass:
            r.status = OrderOutcome::Unknown;
            r.notional = notional;
            r.message = prefix + "回報委託結果不明（可能已送達，系統已鎖定防重複送單，約 10 秒內將自動向券商對帳確認，切勿重複送單）" + detail;
            r.error_code = BrokerErrorCode::OutcomeUnknown;
            break;
        case PlaceFailure::Ambiguous:
            r.status = OrderOutcome::Unknown;
            r.notional = notional;
            r.message = prefix + "下單逾時或連線異常（委託可能已送達，系統已鎖定防重複送單，約 10 秒內將自動向券商對帳確認，無需人工操作）" + detail;
            break;
    }
    if (r.status == OrderOutcome::Unknown) trades_dirty_ = true;
    return r;
}

namespace {
bool dead_session(const RpcError& e) {
    const auto auth = [](const auto& type) {
        return type == "AuthError" || type == "TokenError" || type == "SessionNotEstablished" || type == "NotConnected";
    };
    const auto& mro = field(e.data, "exc_mro");
    const auto code = wire_int(field(e.data, "status_code"));
    if (e.code == -32011 || e.code == 401 || e.code == 403 || code == 401 || code == 403 ||
        field(e.data, "session_invalid") == true || auth(e.exc_type()) ||
        (mro.is_array() && std::any_of(mro.begin(), mro.end(), auth))) return true;
    const auto msg = core::text::ascii_lower(e.message);
    return core::text::contains(msg, "token is expired") || core::text::contains(msg, "sessionnotestablished") ||
           core::text::contains(msg, "session not established") || core::text::contains(msg, "notconnected");
}

bool is_non_retryable_settlement_error(const RpcError& e) {
    if (dead_session(e)) return true;
    switch (e.code) {
        case -32602: case -32011: case -32020: case -32021: case -32022: case -32004: case -32003:
            return true;
        default:  // gt-allow-default: JSON-RPC error codes are open-ended integers
            break;
    }
    if (const FeedJson& s = field(e.data, "status_code"); s.is_number_integer()) {
        const std::int64_t sc = s.get<std::int64_t>();
        if (sc >= 400 && sc < 500 && sc != 429) return true;
    }
    const auto is_perm_name = [](std::string_view n) {
        return n == "SystemMaintenance" || n == "AccountNotSignError" || n == "AccountNotProvideError" ||
               n == "AuthError" || n == "TokenError" || n == "CaError" || n == "CaExpiredError" ||
               n == "UnsupportedAccountOperation" || n == "ValidationError" || n == "BadRequestError" ||
               n == "ShioajiValueError" || n == "ValueError" || n == "TypeError" || n == "KeyError";
    };
    if (is_perm_name(e.exc_type())) return true;
    if (const FeedJson& m = field(e.data, "exc_mro"); m.is_array()) {
        for (const auto& n : m) if (n.is_string() && is_perm_name(n.get_ref<const std::string&>())) return true;
    }
    return false;
}

bool should_retry_settlement_rpc(const RpcError& e) {
    if (is_non_retryable_settlement_error(e)) return false;
    if (const FeedJson& s = field(e.data, "status_code"); s.is_number_integer()) {
        const std::int64_t sc = s.get<std::int64_t>();
        if (sc == 429) return false;  // P3-3: defer rate limits to monitor's 30 s re-probe instead of 0 ms inline retry
        if (sc >= 500) return true;
    }
    if (e.timeout || e.transport) return true;
    if (const FeedJson& r = field(e.data, "retryable"); r.is_boolean() && r.get<bool>()) return true;
    return e.code == -32005;  // P2-1: sidecar.py SDK_TIMEOUT = -32005
}

std::string format_settlement_rpc_error(const RpcError& e, const std::function<std::string(std::string_view)>& scrub) {
    const std::string cls = e.exc_type();
    if (e.timeout) return cls.empty() ? std::string("查詢逾時") : ("查詢逾時（" + cls + "）");
    std::string prefix = cls;
    if (const FeedJson& s = field(e.data, "status_code"); s.is_number_integer()) {
        prefix += (prefix.empty() ? "HTTP " : " HTTP ") + std::to_string(s.get<std::int64_t>());
    }
    const std::string msg = scrub(core::text::py_strip(e.message));
    std::string out = prefix.empty() ? msg : (msg.empty() ? prefix : (prefix + ": " + msg));
    if (out.empty()) out = "券商通訊暫時異常（代碼 " + std::to_string(e.code) + "）";
    return std::string(core::text::truncate_utf8_code_points(out, 140));
}

}  // namespace

ShioajiBrokerBase::SettlementFetch ShioajiBrokerBase::fetch_settlements(FeedJson base_params, int remaining_budget_ms) {
    // P1-2: Share one strict 13 s total budget across account.balance + account.settlements (strictly < 15 s read
    // and 25 s mutation deadlines). Attempt 2 runs ONLY when attempt 1 failed quickly (<= 3.5 s) AND at least 4 s of
    // shared budget remains; otherwise fail fast and let monitor's 30 s fast re-probe recover.
    constexpr std::int64_t kFastRetryCutoffMs = 3'500;
    constexpr int kRpcHeadroomMs = 1'500;
    constexpr int kMinRetryBudgetMs = 4'000;

    const int budget_ms = std::clamp(remaining_budget_ms, 3'500, kBalanceTotalBudgetMs);
    const int rpc1_ms = std::clamp(budget_ms, 3'500, 11'500);
    const int sdk1_ms = std::clamp(rpc1_ms - kRpcHeadroomMs, 2'000, 10'000);

    const std::int64_t t0 = deps_.clock.now_mono_ms();
    FeedJson p1 = base_params;
    p1["timeout_ms"] = sdk1_ms;
    RpcResult st = rpc("account.settlements", std::move(p1), rpc1_ms);
    const std::int64_t elapsed = std::max<std::int64_t>(0, deps_.clock.now_mono_ms() - t0);
    const std::int64_t rem_after_1 = static_cast<std::int64_t>(budget_ms) - elapsed;

    bool retried = false;
    const bool null_answer = st.has_value() && field(*st, "settlements").is_null();
    const bool retryable_err = !st.has_value() && should_retry_settlement_rpc(st.error());
    if ((null_answer || retryable_err) && elapsed <= kFastRetryCutoffMs && rem_after_1 >= kMinRetryBudgetMs) {
        retried = true;
        const int rpc2_ms = static_cast<int>(std::clamp<std::int64_t>(rem_after_1, 3'500, 8'500));
        const int sdk2_ms = std::clamp(rpc2_ms - kRpcHeadroomMs, 2'000, 7'000);
        FeedJson p2 = std::move(base_params);
        p2["timeout_ms"] = sdk2_ms;
        st = rpc("account.settlements", std::move(p2), rpc2_ms);
    }

    SettlementFetch out;
    out.retried = retried;
    if (st) {
        out.settlements = field(*st, "settlements");
    } else {
        out.error_detail = format_settlement_rpc_error(st.error(), [this](std::string_view m) { return scrub_error(m); });
    }
    return out;
}

std::pair<bool, std::vector<FeedJson>> ShioajiBrokerBase::refresh_trades(std::int64_t* out_used_gen,
                                                                         std::string* out_err) {
    FeedJson p;
    std::int64_t gen0 = 0;
    std::string sid0;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!connected_ || session_id_.empty()) {
            if (out_err != nullptr) *out_err = label() + " 連線已中斷，無法查詢委託狀態";
            return {false, {}};
        }
        gen0 = gen_.load();
        if (out_used_gen != nullptr) *out_used_gen = gen0;
        sid0 = session_id_;
        trades_dirty_ = false;  // a callback during the RPC re-dirties it
        p = session_params();
        p["account"] = account_kind();
        p["timeout_ms"] = 14'000;
        p["max_queue_ms"] = 5'000;
    }
    auto r = rpc("order.sync", std::move(p), kRpcSyncTimeoutMs);
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    // P1-18: discard responses from an older session generation so reconnect never applies stale trades or clears degraded_
    if (gen_.load() != gen0 || session_id_ != sid0 || !connected_) {
        if (out_err != nullptr) {
            *out_err = connected_ ? label() + " 重新連線進行中，將重試委託同步" : label() + " 連線已中斷，無法查詢委託狀態";
        }
        return {false, {}};
    }
    if (!r) {
        if (field(r.error().data, "has_incomplete_batch") == true) {
            has_incomplete_batch_ = true;
            pending_report_wm_.reset();
        }
        const std::string why =
            r.error().code == -32025
                ? "委託查詢排隊逾時，系統仍保持連線並將於下個週期自動重對帳"
                : ((r.error().timeout || r.error().code == -32005)
                       ? "券商委託查詢逾時，系統仍保持連線並將於下個週期自動重對帳"
                       : r.error().message);
        note_sync_failure(why);
        if (out_err != nullptr) *out_err = last_error_;
        return {false, {}};
    }
    const FeedJson& raw_trades = field(*r, "trades");
    if (!raw_trades.is_array()) {
        has_incomplete_batch_ = true;
        pending_report_wm_.reset();
        note_sync_failure("券商委託清單回傳格式異常（非陣列）");
        if (out_err != nullptr) *out_err = last_error_;
        return {false, {}};
    }
    ShioajiTradeBatch batch;
    const bool tw = account_kind() != "us";
    const bool allow_status_id = tw && deps_.sidecar->kind() != ShioajiTransportKind::Http;
    const auto& partial = field(*r, "has_incomplete_batch");
    batch.incomplete = (!partial.is_null() && partial != false) || (r->contains("complete") && field(*r, "complete") != true);
    for (const FeedJson& t : raw_trades) {
        batch.append(t, tw, allow_status_id, broker_account_id_, broker_id_, [this](const FeedJson& w) { return parse_trade(w); });
    }
    batch.check_prices(cached_trades_by_id_, ambiguous_trade_ids_);
    batch.check_prices(omitted_trade_prices_, {});
    for (const auto& [oid, vec] : batch.by_id) {
        bool all_clean_terminal = !batch.ambiguous.contains(oid);
        for (const auto& st : vec) {
            if (!is_terminal(st.status) || st.price_is_tentative ||
                (st.filled_qty.is_positive() && !st.exact_cum_gross.has_value())) {
                all_clean_terminal = false;
                break;
            }
        }
        if (all_clean_terminal) active_ids_.erase(oid);
        else active_ids_.insert(oid);
    }
    // R12-10: commit staged per-broker caches (e.g. TW lot_mult_) ONLY after full row & batch ambiguity validation!
    on_trades_batch_validated(batch.rows, batch.by_id, batch.ambiguous);
    // active_ids_ controls idle probing only. Keep terminal observations for later price comparisons.
    omitted_trade_prices_ = batch.omitted_prices(cached_trades_by_id_, ambiguous_trade_ids_);
    cached_trades_by_id_ = std::move(batch.by_id);
    // A foreign-only ID has no matching target. Never route it through the missing-ID cancel fallback.
    for (const auto& id : batch.other_account_ids) cached_trades_by_id_.try_emplace(id);
    ambiguous_trade_ids_ = std::move(batch.ambiguous);
    has_incomplete_batch_ = batch.incomplete;
    if (batch.incomplete) {
        pending_report_wm_.reset();
        trades_dirty_ = true;
    } else if (const FeedJson& rwm = field(*r, "report_watermark"); rwm.is_object()) {
        const auto sg = wire_int(field(rwm, "sse_gen"));
        const auto wm = wire_int(field(rwm, "watermark"));
        if (sg && *sg >= 0 && wm && *wm >= 0) {
            pending_report_wm_ = std::make_pair(static_cast<std::uint64_t>(*sg), static_cast<std::uint64_t>(*wm));
        }
    }
    if (!batch.incomplete) last_trade_poll_mono_ = deps_.clock.now_mono_ms();
    mark_healthy();
    return {true, std::move(batch.rows)};
}

void ShioajiBrokerBase::ensure_trades_fresh_or_throw(const char* action_zh) {
    std::int64_t used_gen = 0;
    std::string err_msg;
    if (refresh_trades(&used_gen, &err_msg).first) return;
    bool still_conn = false;
    std::int64_t gen_after = 0;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        still_conn = connected_;
        gen_after = gen_.load();
    }
    if (still_conn && used_gen > 0 && gen_after != used_gen) {
        err_msg.clear();
        if (refresh_trades(&used_gen, &err_msg).first) return;
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        still_conn = connected_;
        gen_after = gen_.load();
    }
    if (!err_msg.empty()) throw std::runtime_error(err_msg);
    if (!still_conn) throw std::runtime_error(label() + " 連線已中斷，無法" + action_zh);
    throw std::runtime_error(label() + " 暫時無法" + action_zh + "，將於下個週期自動重對帳");
}

std::map<std::string, std::vector<BrokerTradeStatus>> ShioajiBrokerBase::sync_open_orders_multi(
    const std::vector<std::string>& ids, bool force) {
    std::map<std::string, std::vector<BrokerTradeStatus>> out;
    if (ids.empty()) return out;
    const auto now = deps_.clock.now_utc_ms();
    const auto today = core::to_iso(account_kind() == "us" ? core::to_new_york(now).local.date
                                                            : core::to_taipei(now).local.date);
    auto collect_locked = [&](bool only_if_all_ready) -> bool {
        out.clear();
        for (const auto& id : ids) {
            const auto it = cached_trades_by_id_.find(id);
            const bool is_amb = ambiguous_trade_ids_.count(id) != 0;
            if (only_if_all_ready) {
                if (is_amb || it == cached_trades_by_id_.end() || it->second.empty()) return false;
                for (const auto& st : it->second) {
                    // A requested same-day fill may be repriced even at unchanged volume. A cached
                    // candidate also cannot count as the independent observation needed to confirm it.
                    if (st.price_is_tentative || st.price_conflict || st.identity_conflict || st.deal_conflict ||
                        st.status_detail == kPartialWithoutFill || needs_price_poll(st) ||
                        (st.status == TradeStatus::Filled && st.trade_date_ymd == today)) return false;
                }
            }
            if (is_amb) {
                out[id] = {make_ambiguous_trade_status(id, "券商委託資料異常或同號重複，已隔離該單待核對")};
            } else if (it != cached_trades_by_id_.end() && !it->second.empty()) {
                out[id] = it->second;
            }
        }
        return true;
    };
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        // V-P1-15: NEVER return an empty map when disconnected or sync fails — silent {} triggers false vanished-order
        // NeedsReview and premature tentative-fill finalization when reconnect_thread_ restores connected_=true!
        if (!connected_ || session_id_.empty()) throw std::runtime_error(label() + " 尚未連線，無法同步在途委託狀態");
        // P1-09: never serve cached trades on HTTP transport without letting native ADR 0003 continuity check run!
        const bool fresh_enough = deps_.sidecar->kind() != ShioajiTransportKind::Http && !force && !trades_dirty_ &&
                                  deps_.clock.now_mono_ms() - last_trade_poll_mono_ < 25'000;
        if (fresh_enough && collect_locked(true)) return out;
        out.clear();
    }
    ensure_trades_fresh_or_throw("同步在途委託狀態");
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!connected_ || session_id_.empty()) throw std::runtime_error(label() + " 連線已中斷，無法同步在途委託狀態");
    (void)collect_locked(false);
    return out;
}

std::map<std::string, BrokerTradeStatus> ShioajiBrokerBase::sync_open_orders(const std::vector<std::string>& ids,
                                                                               bool force) {
    auto multi = sync_open_orders_multi(ids, force);
    std::map<std::string, BrokerTradeStatus> out;
    const bool is_tw = (account_kind() != "us");
    for (auto& [id, vec] : multi) {
        if (auto sel = select_trade_for_hint(id, vec, false, nullptr, is_tw)) out.emplace(id, std::move(*sel));
    }
    return out;
}

std::optional<BrokerTradeStatus> ShioajiBrokerBase::get_order_status(const std::string& id) {
    return lookup_order_status_with_hint(id, {}).trade;
}

std::optional<BrokerTradeStatus> ShioajiBrokerBase::get_order_status_with_hint(const std::string& id,
                                                                               const CancelTargetHint& hint) {
    return lookup_order_status_with_hint(id, hint).trade;
}

OrderLookupResult ShioajiBrokerBase::lookup_order_status_with_hint(const std::string& id, const CancelTargetHint& hint) {
    try {
        ensure_trades_fresh_or_throw("查詢委託狀態");
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!connected_ || session_id_.empty()) return {OrderLookupReason::OfflineUnavailable, {}};
        const auto it = cached_trades_by_id_.find(id);
        if (it == cached_trades_by_id_.end())
            return {has_incomplete_batch_ ? OrderLookupReason::IdentityConflict : OrderLookupReason::NotFoundOnline, {}};
        auto row = select_trade_for_hint(id, it->second, ambiguous_trade_ids_.contains(id), &hint, account_kind() != "us");
        if (!row) return {OrderLookupReason::HintMismatch, {}};
        // A disputed price alone leaves the identity and execution quantity usable for cancellation.
        const bool conflict = row->identity_conflict || row->deal_conflict || row->deal_data_anomaly ||
                              row->status_detail == kPartialWithoutFill;
        return {conflict ? OrderLookupReason::IdentityConflict : OrderLookupReason::Found, std::move(row)};
    } catch (const std::exception&) {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (connected_ && has_incomplete_batch_) return {OrderLookupReason::IdentityConflict, {}};
        return {OrderLookupReason::OfflineUnavailable, {}};
    }
}

std::vector<BrokerTradeStatus> ShioajiBrokerBase::list_all_trades() {
    ensure_trades_fresh_or_throw("取得券商委託清單");
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!connected_ || session_id_.empty()) throw std::runtime_error(label() + " 連線已中斷，無法取得券商委託清單");
    if (has_incomplete_batch_) throw std::runtime_error("券商委託清單不完整，無法確認缺漏委託");
    std::vector<BrokerTradeStatus> out;
    for (const auto& [id, vec] : cached_trades_by_id_) {
        if (ambiguous_trade_ids_.count(id) != 0) {
            out.push_back(make_ambiguous_trade_status(id, "券商委託資料異常或同號重複，已隔離該單待核對"));
            continue;
        }
        for (const auto& st : vec) out.push_back(st);
    }
    return out;
}

void ShioajiBrokerBase::set_kill_latch_handle(std::shared_ptr<const std::atomic<bool>> latch) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    kill_latch_ = std::move(latch);
}

void ShioajiBrokerBase::notify_kill_state(bool active, std::uint64_t seq) noexcept {
    try { if (deps_.sidecar) deps_.sidecar->set_kill_gate(account_kind(), active, seq); } catch (...) {}
}

bool ShioajiBrokerBase::is_kill_latched() const noexcept {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    return kill_latch_ && kill_latch_->load(std::memory_order_acquire);
}

void ShioajiBrokerBase::handle_session_error(const RpcError& e, const std::string& sid, std::optional<std::int64_t> login) {
    if (!dead_session(e)) return;
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!connected_ || session_id_ != sid || (login && *login != login_id_)) return;
    // One immediate slot per outage. A login that fails its recovery sync is still the same outage.
    if (session_invalid_epoch_ == recovered_session_epoch_) immediate_reconnect_pending_ = true;
    ++session_invalid_epoch_;
    force_next_open_ = true;
    trades_dirty_ = true;
    if (field(e.data, "has_incomplete_batch") == true) has_incomplete_batch_ = true;
    pending_report_wm_.reset();
    degrade(label() + "連線驗證已失效，系統將自動重新登入並核對委託。請勿重複下單。", true);
}

RpcResult ShioajiBrokerBase::rpc(const std::string& method, FeedJson params, int timeout_ms) {
    const auto generation = gen_.load();
    const std::string req_sid = wire_str(field(params, "session_id"));
    const auto req_lid = wire_int(field(params, "login_id"));
    RpcResult r = deps_.sidecar->call(method, std::move(params), timeout_ms);
    // M5-Fix P2-10: an RPC error text reaches order notes / events / the broker status (strict JSON): valid UTF-8 only
    if (!r && !core::text::valid_utf8(r.error().message)) r.error().message = core::text::sanitize_utf8(r.error().message);
    if (!r && !req_sid.empty()) {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (gen_.load() == generation) handle_session_error(r.error(), req_sid, req_lid);
    }
    return r;
}

RpcResult ShioajiBrokerBase::rpc_guarded(const std::string& method, FeedJson params, int timeout_ms) {
    std::shared_ptr<const std::atomic<bool>> latch;
    { const std::lock_guard<std::recursive_mutex> lock(mutex_); latch = kill_latch_; }
    if (latch && latch->load(std::memory_order_acquire)) {
        RpcError e;
        e.code = -32026;
        e.method = method;
        e.message = "全域急停（Kill Switch）已啟動，已於送出前攔截";
        e.data = FeedJson{{"outcome_unknown", false}, {"exc_type", "KillSwitchError"},
                          {"exc_mro", FeedJson::array({"KillSwitchError"})}, {"retryable", false}};
        return tl::unexpected(std::move(e));
    }
    const auto generation = gen_.load();
    const std::string req_sid = wire_str(field(params, "session_id"));
    const auto req_lid = wire_int(field(params, "login_id"));
    RpcResult r = deps_.sidecar->call_guarded(method, std::move(params), timeout_ms, std::move(latch));
    if (!r && !core::text::valid_utf8(r.error().message)) r.error().message = core::text::sanitize_utf8(r.error().message);
    if (!r && !req_sid.empty()) {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (gen_.load() == generation) handle_session_error(r.error(), req_sid, req_lid);
    }
    return r;
}

}  // namespace gt::broker
