// GridTrader route C - M4-C2 shared route context (see app_context.hpp).
#include "api/app_context.hpp"
#include "api/dashboard_live.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "engine/engine_types.hpp"
#include "notify/format.hpp"
#include "notify/telegram_notifier.hpp"
#include "storage/codec_common.hpp"
#include "storage/kill_marker.hpp"

namespace gt::api {
namespace {

std::string valid_ids() {
    std::string out;
    for (const auto aid : storage::kAccountIds) out += (out.empty() ? "" : ", ") + std::string(core::to_string(aid));
    return out;
}

std::string py_repr(const std::string& s) {
    const char q = s.find('\'') != std::string::npos && s.find('"') == std::string::npos ? '"' : '\'';
    std::string out(1, q);
    for (const char c : s) {
        if (c == q || c == '\\') out.push_back('\\');
        out.push_back(c);
    }
    out.push_back(q);
    return out;
}

// "/api/bots/x" -> {"api", "bots", "x"}; empty segments are kept (they never match a {param}).
std::vector<std::string> split_path(const std::string& path) {
    std::vector<std::string> out;
    std::size_t i = (!path.empty() && path[0] == '/') ? 1 : 0;
    while (true) {
        const std::size_t j = path.find('/', i);
        out.emplace_back(path.substr(i, j == std::string::npos ? std::string::npos : j - i));
        if (j == std::string::npos) break;
        i = j + 1;
    }
    return out;
}

}  // namespace

// ------------------------------------------------------------------------------------------------ accounts
core::BrokerType AppContext::account_of(const HttpRequest& req) {
    if (const auto raw = req.header("x-account-id")) {
        const auto id = core::parse_enum<core::BrokerType>(core::text::py_strip(*raw));
        if (!id || !manager.has(*id)) {
            throw HttpError(400, "未知或空白的帳號標頭 X-Account-Id (" + py_repr(*raw) + ")，有效帳號：" + valid_ids());
        }
        return *id;
    }
    if (is_mutating_method(req.method)) {
        throw HttpError(428, "多帳號寫入請求必須攜帶有效的 X-Account-Id 標頭（請重新整理頁面載入最新前端）");
    }
    return manager.active_account();
}

engine::AccountActor& AppContext::actor(core::BrokerType a) { return manager.actor(a); }

bool AppContext::latch_kill_now(core::BrokerType a) noexcept {
    try {
        if (store.read_only()) {
            actor(a).engage_kill_latch_now();
            return false;
        }
        // P1-08: engage latch + write marker atomically under KillSwitch::state_mutex_.
        return actor(a).engage_kill_and_mark_now();
    } catch (...) {
        return false;
    }
}

Json AppContext::read(core::BrokerType a, StrandFn fn, std::int64_t timeout_ms) {
    return run_read(actor(a), a, std::move(fn), timeout_ms);
}

Json AppContext::read_uncancellable(core::BrokerType a, StrandFn fn, std::int64_t timeout_ms) {
    return run_read_uncancellable(actor(a), a, std::move(fn), timeout_ms);
}

Json AppContext::mutate(core::BrokerType a, MutationOptions opts, StrandFn fn) {
    struct CacheInvalidator {
        DashboardCache* cache;
        core::BrokerType acct;
        ~CacheInvalidator() {
            if (cache != nullptr) cache->invalidate(acct);
        }
    } guard{dashboards, a};
    return writes.run(actor(a), a, opts, std::move(fn));
}

// ---------------------------------------------------------------------------------------------------- push
void AppContext::broadcast(const Json& msg) {
    if (!ws_send) return;
    try {
        ws_send(msg.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
    } catch (const std::exception&) {
    }
}

void AppContext::refresh(core::BrokerType a, const std::optional<Json>& events) {
    Json m = Json::object();
    m["type"] = "refresh";
    m["account_id"] = std::string(core::to_string(a));
    if (events) m["events"] = *events;
    broadcast(m);
}

void AppContext::notify_events(core::BrokerType a, const std::vector<engine::EngineEvent>& evs) {
    if (notifier == nullptr || evs.empty()) return;
    try {
        (void)notifier->enqueue_events(evs, a, label(a));
    } catch (const std::exception&) {
    }
}

void AppContext::notify_json(core::BrokerType a, const Json& event_or_list) {
    if (event_or_list.is_array()) {
        notify_events(a, events_from_json(event_or_list));
    } else if (event_or_list.is_object() && event_or_list.contains("event")) {
        notify_events(a, events_from_json(Json::array({event_or_list})));
    }
}

void AppContext::notify_html(std::string html, bool critical) {
    if (notifier == nullptr || html.empty()) return;
    (void)notifier->enqueue_html(std::move(html), critical);
}

// -------------------------------------------------------------------------------------------------- labels
std::string AppContext::label(core::BrokerType a) {
    {
        const std::lock_guard<std::mutex> lock(label_mu);
        if (const auto it = labels.find(a); it != labels.end()) return it->second;
    }
    std::string lbl;
    try {
        lbl = std::string(core::text::py_strip(store.settings_for(a).account_label));
    } catch (const std::exception&) {
        lbl.clear();
    }
    if (lbl.empty()) lbl = std::string(notify::default_account_label(a));
    cache_label(a, lbl);
    return lbl;
}

void AppContext::cache_label(core::BrokerType a, const std::string& lbl) {
    const std::lock_guard<std::mutex> lock(label_mu);
    labels[a] = lbl.empty() ? std::string(notify::default_account_label(a)) : lbl;
}

void AppContext::forget_label(core::BrokerType a) {
    const std::lock_guard<std::mutex> lock(label_mu);
    labels.erase(a);
}

void AppContext::refresh_live_configured(core::BrokerType a) noexcept {
    const auto idx = static_cast<std::size_t>(a);
    if (idx >= live_configured_.size()) return;
    bool configured = false;
    try {
        const auto st = store.settings_for(a);
        configured = !core::text::py_strip(st.shioaji_api_key).empty() &&
                     !core::text::py_strip(st.shioaji_secret_key).empty();
    } catch (const std::exception&) {
        configured = false;
    }
    live_configured_[idx].store(configured, std::memory_order_release);
}

void AppContext::refresh_all_live_configured() noexcept {
    for (const auto a : {core::BrokerType::ShioajiLive, core::BrokerType::ShioajiTwLive}) {
        refresh_live_configured(a);
    }
}

bool AppContext::is_live_configured(core::BrokerType a) const noexcept {
    const auto idx = static_cast<std::size_t>(a);
    return idx < live_configured_.size() && live_configured_[idx].load(std::memory_order_acquire);
}

std::string AppContext::now_iso() const { return core::format_iso_utc(clock.now_utc_ms()); }

// ------------------------------------------------------------------------------------------------- errors
HttpResponse error_response(const std::exception& e) {
    if (const auto* h = dynamic_cast<const HttpError*>(&e)) return h->response();
    if (dynamic_cast<const engine::ConflictError*>(&e)) return HttpResponse::detail(409, e.what());
    if (dynamic_cast<const engine::EngineError*>(&e) || dynamic_cast<const engine::GateBlocked*>(&e))
        return HttpResponse::detail(400, e.what());
    if (dynamic_cast<const storage::codec::CodecError*>(&e) || dynamic_cast<const std::invalid_argument*>(&e))
        return HttpResponse::detail(400, "資料格式有誤，無法完成操作。請核對輸入與委託紀錄後再試。");
    return HttpResponse::detail(500, "系統無法確認操作結果，帳款與圈存請以對帳結果為準。請先核對委託與成交紀錄，切勿重複送單。");
}

HttpResponse with_replay(AppContext& ctx, core::BrokerType a, const std::string& key, const HttpRequest& req,
                         const std::function<HttpResponse(bool replayed)>& run, const std::string& review_digest) {
    storage::LedgerDb& ledger = ctx.store.ledger(a);
    const bool seen = ctx.writes.replay_seen(ledger, key, req, review_digest);
    HttpResponse r = run(seen);
    if (seen) {
        r.set("X-Idempotent-Replay", "1");
        return r;
    }
    try {
        ctx.writes.replay_store(ledger, key, req, r, ctx.now_iso(), review_digest);
    } catch (const std::exception&) {
        // the engine's own idempotency record still protects a retried order
    }
    return r;
}

// --------------------------------------------------------------------------------------------------- events
std::vector<engine::EngineEvent> events_from_json(const Json& list) {
    std::vector<engine::EngineEvent> out;
    if (!list.is_array()) return out;
    for (const auto& e : list) {
        if (!e.is_object()) continue;
        engine::EngineEvent ev;
        ev.type = e.value("event", std::string(e.value("type", std::string())));
        ev.payload = e;
        out.push_back(std::move(ev));
    }
    return out;
}

Json events_to_json(const std::vector<engine::EngineEvent>& evs) {
    Json out = Json::array();
    for (const auto& e : evs) out.push_back(e.payload);
    return out;
}

// --------------------------------------------------------------------------------------------- route table
void RouteTable::add(std::string method, std::string pattern, RouteHandler handler) {
    Route r;
    r.method = std::move(method);
    r.segments = split_path(pattern);
    r.pattern = std::move(pattern);
    r.handler = std::move(handler);
    routes_.push_back(std::move(r));
}

RouteTable::Match RouteTable::match(const std::string& method, const std::string& path) const {
    Match m;
    const auto segs = split_path(path);
    for (const auto& r : routes_) {
        if (r.segments.size() != segs.size()) continue;
        RouteParams params;
        bool ok = true;
        for (std::size_t i = 0; i < segs.size() && ok; ++i) {
            const std::string& p = r.segments[i];
            if (p.size() >= 2 && p.front() == '{' && p.back() == '}') {
                if (segs[i].empty()) ok = false;
                else params[p.substr(1, p.size() - 2)] = segs[i];
            } else if (p != segs[i]) {
                ok = false;
            }
        }
        if (!ok) continue;
        m.path_matched = true;
        if (r.method == method) {
            m.handler = &r.handler;
            m.params = std::move(params);
            return m;
        }
    }
    return m;
}

std::vector<std::string> RouteTable::describe() const {
    std::vector<std::string> out;
    for (const auto& r : routes_) out.push_back(r.method + " " + r.pattern);
    return out;
}

}  // namespace gt::api
