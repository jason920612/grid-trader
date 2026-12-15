// GridTrader route C - Shioaji wire JSON helpers, RPC error classification, and shared SessionPool (see shioaji_common.hpp).
#include "broker/shioaji_common.hpp"
#include "broker/shioaji_us.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "market/feeds/feed_json_parse.hpp"
#include "market/status_map.hpp"

#include <algorithm>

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
    return t ? feeds::exact_ratio(*t) : std::nullopt;
}

std::optional<std::int64_t> wire_int(const FeedJson& v) {
    if (v.is_number_integer()) return v.get<std::int64_t>();
    const auto t = feeds::number_text(v);
    return t ? feeds::py_int_of_float(*t) : std::nullopt;
}

namespace {

std::optional<std::int64_t> parse_trade_datetime_ms(std::string_view raw, bool is_tw) {
    const std::string_view s = core::text::py_strip(raw);
    if (s.empty()) return std::nullopt;
    // ISO-8601 with explicit offset (or naive Taipei on TW)
    if (auto utc = core::parse_iso8601_utc_ms(s, is_tw ? core::NaiveTz::Taipei : core::NaiveTz::RejectNaive)) return utc;
    // Naive "YYYY-MM-DD HH:MM:SS[.fff]" or "YYYY-MM-DDTHH:MM:SS[.fff]" -> Taipei (UTC+8) on TW, New York on US
    if (s.size() < 19 || s[4] != '-' || s[7] != '-' || (s[10] != ' ' && s[10] != 'T') || s[13] != ':' || s[16] != ':') {
        return std::nullopt;
    }
    const auto d = core::parse_iso_date(s.substr(0, 10));
    if (!d) return std::nullopt;
    auto dig2 = [](std::string_view v) -> std::optional<int> {
        if (v.size() != 2 || v[0] < '0' || v[0] > '9' || v[1] < '0' || v[1] > '9') return std::nullopt;
        return (v[0] - '0') * 10 + (v[1] - '0');
    };
    const auto hh = dig2(s.substr(11, 2));
    const auto mm = dig2(s.substr(14, 2));
    const auto ss = dig2(s.substr(17, 2));
    if (!hh || !mm || !ss || *hh > 23 || *mm > 59 || *ss > 59) return std::nullopt;
    const core::CivilDateTime dt{*d, core::CivilTime{*hh, *mm, *ss, 0}};
    return is_tw ? core::from_taipei(dt) : core::from_new_york(dt);
}

}  // namespace

void populate_trade_meta(const FeedJson& order, const FeedJson& status, BrokerTradeStatus& st, bool is_tw) {
    const std::string pt = core::text::ascii_upper(std::string(core::text::py_strip(wire_str(field(order, "price_type")))));
    if (pt == "LMT") st.order_type = storage::OrderKind::Lmt;
    else if (pt == "MKT" || pt == "MKP") st.order_type = storage::OrderKind::Mkt;
    const std::string tf = core::text::ascii_upper(std::string(core::text::py_strip(wire_str(field(order, "time_in_force")))));
    if (tf == "ROD") st.tif = storage::TifType::Rod;
    else if (tf == "IOC") st.tif = storage::TifType::Ioc;
    else if (tf == "FOK") st.tif = storage::TifType::Fok;
    else if (tf == "DAY") st.tif = storage::TifType::Day;
    else if (tf == "ATC") st.tif = storage::TifType::Atc;
    st.custom_field = std::string(core::text::py_strip(wire_str(field(order, "custom_field"))));
    st.order_datetime_ms = parse_trade_datetime_ms(wire_str(field(status, "order_datetime")), is_tw);
}

namespace {

std::optional<core::Money> first_us_money(const FeedJson& obj, std::initializer_list<const char*> keys) {
    for (const char* k : keys) {
        if (const auto p = wire_px(field(obj, k))) return core::Money::from_raw(p->raw());
    }
    return std::nullopt;
}

}  // namespace

std::optional<BrokerAccountBalance> parse_us_balance(const FeedJson& balance, const std::optional<FeedJson>& settlements,
                                                     std::string_view settlement_rpc_error,
                                                     std::optional<std::int64_t> now_utc_ms) {
    const FeedJson* bal = &balance;
    if (balance.is_array()) {  // a list: the USD entry
        bal = nullptr;
        for (const FeedJson& e : balance) {
            std::string ccy = core::text::ascii_upper(wire_str(field(e, "currency")));
            if (ccy.empty()) ccy = core::text::ascii_upper(wire_str(field(e, "ccy")));
            if (ccy == "USD") bal = &e;
        }
        if (bal == nullptr) return std::nullopt;
    }
    if (!bal->is_object()) return std::nullopt;
    const FeedJson& st = field(*bal, "status");
    const std::string raw = wire_str(st);
    const auto [ok, raw_status] = market::balance_fetch_ok(st.is_null() ? std::nullopt : std::optional<std::string_view>(raw));
    if (!ok) return std::nullopt;
    if (core::text::ascii_upper(wire_str(field(*bal, "currency"))) != "USD") return std::nullopt;
    for (const char* canonical : {"buying_power", "balance"}) {
        const auto it = bal->find(canonical);
        if (it == bal->end()) continue;
        const auto text = feeds::number_text(*it);
        if (!text || !feeds::py_float_is_finite(*text)) return std::nullopt;
    }
    // D01-P2-02: never fall back to raw "balance" (unaffected by open orders/earmarks) when buying_power is absent.
    auto avail = first_us_money(*bal, {"buying_power", "available_balance", "acc_balance"});
    const auto total = first_us_money(*bal, {"balance", "total_balance", "acc_balance"});
    if (!avail) return std::nullopt;
    if (!core::text::py_strip(wire_str(field(*bal, "errmsg"))).empty()) return std::nullopt;
    BrokerAccountBalance b;
    b.currency = "USD";
    b.available_cash = core::round_to(*avail, 2, core::Round::HalfEven);
    if (total) b.total_cash = core::round_to(*total, 2, core::Round::HalfEven);
    b.buy_settlements_prefunded = true;
    b.raw_status = raw_status;
    const std::string msg = wire_str(field(*bal, "message"));
    b.message = msg.empty() ? std::string("已取得永豐複委託美元餘額") : msg;
    core::Money pay, recv;
    if (!settlements) {
        b.settlement_verified = false;
        b.settlement_error = !settlement_rpc_error.empty() ? std::string(settlement_rpc_error) : "券商未交割明細查詢未回傳結果";
    } else if (settlements->is_null()) {
        b.settlement_verified = false;
        b.settlement_error = "券商 API 回傳 null（可能正值系統維護或尚未產生交割資料）";
    } else if (!settlements->is_array()) {
        b.settlement_verified = false;
        b.settlement_payload_malformed = true;
        b.settlement_error = "券商回傳非陣列格式（" + wire_keys_summary(*settlements) + "）";
    } else {
        const std::string today_ny =
            now_utc_ms ? core::to_iso(core::to_new_york(*now_utc_ms).local.date) : std::string();
        std::size_t row_idx = 0;
        for (const FeedJson& row : *settlements) {
            ++row_idx;
            const auto amt = first_us_money(row, {"net_amount", "amount", "t1_money"});
            if (!amt) {
                b.settlement_verified = false;
                b.settlement_payload_malformed = true;
                if (b.settlement_error.empty()) {
                    b.settlement_error = "第 " + std::to_string(row_idx) + " 筆交割列缺少有效金額欄位（" + wire_keys_summary(row) + "）";
                }
                continue;
            }
            if (amt->is_zero()) continue;
            std::string ccy = core::text::ascii_upper(wire_str(field(row, "currency")));
            if (ccy.empty()) ccy = core::text::ascii_upper(wire_str(field(row, "ccy")));
            if (ccy.empty()) {
                b.settlement_verified = false;
                b.settlement_payload_malformed = true;
                if (b.settlement_error.empty()) {
                    b.settlement_error = "第 " + std::to_string(row_idx) + " 筆交割列缺少幣別欄位（" + wire_keys_summary(row) + "）";
                }
                continue;
            }
            if (ccy != "USD") continue;
            // V-P1-02 + V-10: Shioaji 1.8.0 IntlSettlement uses `settlement_date`; preserve per-date US rows.
            std::string rdate;
            for (const char* dk : {"settlement_date", "date", "settle_date", "t_date"}) {
                const std::string raw_d = std::string(core::text::py_strip(wire_str(field(row, dk))));
                if (raw_d.size() >= 10) {
                    std::string d = raw_d.substr(0, 10);
                    for (char& ch : d) {
                        if (ch == '/') ch = '-';
                    }
                    if (d[4] == '-' && d[7] == '-') {
                        rdate = d;
                        break;
                    }
                }
            }
            // P1-01 (D01): discard expired prior-day residual IntlSettlement rows (< today_ny).
            if (!today_ny.empty() && !rdate.empty() && rdate < today_ny) continue;
            b.settlement_rows.push_back(BrokerSettlement{std::move(rdate), core::round_to(*amt, 2, core::Round::HalfEven),
                                                         wire_int(field(row, "T")), "USD"});
            if (amt->is_negative()) pay += -*amt;
            else recv += *amt;
        }
    }
    b.pending_payable = core::round_to(pay, 2, core::Round::HalfEven);
    b.pending_receivable = core::round_to(recv, 2, core::Round::HalfEven);
    b.pending_settlement = core::round_to(recv - pay, 2, core::Round::HalfEven);
    return b;
}

TradeStatus trade_status_of(core::OrderStatus s) noexcept {
    switch (s) {
        case core::OrderStatus::Filled: return TradeStatus::Filled;
        case core::OrderStatus::PartiallyFilled: return TradeStatus::PartiallyFilled;
        case core::OrderStatus::Cancelled:
        case core::OrderStatus::Expired: return TradeStatus::Cancelled;
        case core::OrderStatus::Rejected: return TradeStatus::Rejected;
        case core::OrderStatus::Unknown:
        case core::OrderStatus::NeedsReview: return TradeStatus::Unknown;
        case core::OrderStatus::PendingSubmit:
        case core::OrderStatus::Submitted:
        case core::OrderStatus::CancelPending: return TradeStatus::Submitted;
    }
    return TradeStatus::Unknown;
}

PlaceFailure classify_rpc_place_error(const RpcError& e) {
    std::vector<std::string> mro;
    if (const FeedJson& m = field(e.data, "exc_mro"); m.is_array()) {
        for (const auto& n : m) {
            if (n.is_string()) mro.push_back(n.get<std::string>());
        }
    }
    const bool outcome_class = std::find(mro.begin(), mro.end(), "OrderOutcomeUnknownError") != mro.end();
    if (e.outcome_unknown()) return outcome_class ? PlaceFailure::OutcomeUnknownClass : PlaceFailure::Ambiguous;
    if (e.transport) return PlaceFailure::NotSentPreSdk;  // explicit outcome_unknown=false pre-socket refusal
    switch (e.code) {  // sidecar refusals raised before any SDK call
        case -32602: case -32011: case -32020: case -32021: case -32022: case -32004: case -32003: case -32025:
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
    std::string raw = core::text::ascii_lower(wire_str(field(w, "status")));
    if (raw.empty()) raw = core::text::ascii_lower(wire_str(field(field(field(w, "trade"), "status"), "status")));
    const std::string msg(core::text::py_strip(wire_str(field(w, "msg"))));
    if (raw.find("cancel") != std::string::npos) return {true, msg};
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
void SessionPool::acquire(const std::string& sid) {
    const std::lock_guard<std::mutex> lock(mutex_);
    ++refs_[sid];
}

bool SessionPool::release(const std::string& sid) {
    const std::lock_guard<std::mutex> lock(mutex_);
    const auto it = refs_.find(sid);
    if (it == refs_.end()) return false;
    if (--it->second > 0) return false;
    refs_.erase(it);
    streams_.erase(sid);
    return true;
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
    for (const auto& [o, n] : per) {
        if (o != owner) others += n;
    }
    const std::int64_t granted = std::max<std::int64_t>(0, std::min(wanted, kSubscriptionBudget - others));
    per[owner] = granted;
    return granted;
}

std::int64_t SessionPool::available_streams(const std::string& sid, const std::string& owner) const {
    const std::lock_guard<std::mutex> lock(mutex_);
    std::int64_t others = 0;
    if (const auto it = streams_.find(sid); it != streams_.end()) {
        for (const auto& [o, n] : it->second) {
            if (o != owner) others += n;
        }
    }
    return std::max<std::int64_t>(0, kSubscriptionBudget - others);
}

std::int64_t SessionPool::available_watchlist_streams(const std::string& sid, const std::string& owner,
                                                      std::int64_t priority_streams) const {
    const std::lock_guard<std::mutex> lock(mutex_);
    std::int64_t others = 0;
    if (const auto it = streams_.find(sid); it != streams_.end()) {
        for (const auto& [o, n] : it->second) {
            if (o != owner) others += n;
        }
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
            if (e.code == -32011) degrade(prefix + "工作階段已失效，已排程自動重連" + detail, true);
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
            degrade(prefix + "連線驗證失效，已排程自動重連" + detail, true);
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

bool is_non_retryable_settlement_error(const RpcError& e) {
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
        for (const auto& n : m) {
            if (n.is_string() && is_perm_name(n.get_ref<const std::string&>())) return true;
        }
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
    if (e.timeout) {
        return cls.empty() ? std::string("查詢逾時") : ("查詢逾時（" + cls + "）");
    }
    std::string prefix;
    if (!cls.empty()) prefix = cls;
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

std::map<std::string, BrokerTradeStatus> ShioajiBrokerBase::sync_open_orders(const std::vector<std::string>& ids,
                                                                               bool force) {
    std::map<std::string, BrokerTradeStatus> out;
    if (ids.empty()) return out;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        // V-P1-15: NEVER return an empty map when disconnected or sync fails — silent {} triggers false vanished-order
        // NeedsReview and premature tentative-fill finalization when reconnect_thread_ restores connected_=true!
        if (!connected_ || session_id_.empty()) throw std::runtime_error(label() + " 尚未連線，無法同步在途委託狀態");
        const bool fresh_enough =
            !force && !trades_dirty_ && deps_.clock.now_mono_ms() - last_trade_poll_mono_ < 25'000;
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
    ensure_trades_fresh_or_throw("同步在途委託狀態");
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!connected_ || session_id_.empty()) throw std::runtime_error(label() + " 連線已中斷，無法同步在途委託狀態");
    for (const auto& id : ids) {
        if (const auto it = cached_updates_.find(id); it != cached_updates_.end()) out[id] = it->second;
    }
    return out;
}

std::optional<BrokerTradeStatus> ShioajiBrokerBase::get_order_status(const std::string& id) {
    try {
        auto m = sync_open_orders({id}, true);
        const auto it = m.find(id);
        return it == m.end() ? std::nullopt : std::optional<BrokerTradeStatus>(it->second);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::vector<BrokerTradeStatus> ShioajiBrokerBase::list_all_trades() {
    ensure_trades_fresh_or_throw("取得券商委託清單");
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!connected_ || session_id_.empty()) throw std::runtime_error(label() + " 連線已中斷，無法取得券商委託清單");
    std::vector<BrokerTradeStatus> out;
    for (const auto& [id, st] : cached_updates_) out.push_back(st);
    return out;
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

}  // namespace gt::broker
