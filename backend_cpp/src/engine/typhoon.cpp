// GridTrader route C - M4-B Taiwan typhoon / unexpected exchange closure guard (see typhoon.hpp).
#include "engine/tw_schedule.hpp"
#include "engine/typhoon.hpp"

#include "engine/close_out.hpp"
#include "engine/order_cancel.hpp"
#include "market/session_tw.hpp"
#include "storage/codec_comp.hpp"

#include <set>

namespace gt::engine {
namespace {

using market::TwOpenState;

Json kv_json(EngineContext& ctx, const std::string& key) {
    std::optional<std::string> raw;
    try {
        raw = ctx.db().get_kv(key);
    } catch (const std::exception&) {
        return Json::object();
    }
    if (!raw) return Json::object();
    Json j = Json::parse(*raw, nullptr, false);
    return j.is_discarded() ? Json::object() : j;
}

void set_kv(EngineContext& ctx, const std::string& key, const Json& j) {
    try {
        ctx.db().set_kv(key, j.dump(), ctx.now_iso());
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Error, "typhoon_kv_write_failed", {{"key", key}, {"error", std::string(e.what())}});
    }
}

void persist_observed_closures(EngineContext& ctx) {
    std::set<std::string> days;
    for (const auto& d : ctx.calendar()->observed_closures()) days.insert(core::to_iso(d));
    for (const auto& [k, st] : ctx.runtime().tw_open_states) {
        if (st == TwOpenState::Closed) days.insert(k);
    }
    Json arr = Json::array();
    std::size_t skip = days.size() > 120 ? days.size() - 120 : 0;
    for (const auto& d : days) {
        if (skip > 0) {
            --skip;
            continue;
        }
        arr.push_back(d);
    }
    set_kv(ctx, kObservedClosuresKv, arr);
}

// M4-Fix-2 P1-15: tw_open_states (Open AND Closed) survives a restart - newest kTwOpenFactsKeep dates only.
void persist_open_facts(EngineContext& ctx) {
    const auto& st = ctx.runtime().tw_open_states;
    Json obj = Json::object();
    std::size_t skip = st.size() > kTwOpenFactsKeep ? st.size() - kTwOpenFactsKeep : 0;
    for (const auto& [day, v] : st) {  // std::map: ISO dates ascending -> the oldest are skipped
        if (skip > 0) {
            --skip;
            continue;
        }
        switch (v) {
            case TwOpenState::Open: obj[day] = "open"; break;
            case TwOpenState::Closed: obj[day] = "closed"; break;
            case TwOpenState::Pending: break;  // pending is the absence of a record
        }
    }
    set_kv(ctx, kTwOpenFactsKv, obj);
}

void load_open_facts(EngineContext& ctx) {
    const Json saved = kv_json(ctx, kTwOpenFactsKv);
    if (!saved.is_object()) return;
    auto& st = ctx.runtime().tw_open_states;
    for (const auto& [k, v] : saved.items()) {
        const auto d = core::parse_iso_date(k);
        if (!d || !v.is_string()) continue;
        const std::string tag = v.get<std::string>();
        if (tag == "open") st[core::to_iso(*d)] = TwOpenState::Open;
        if (tag == "closed") st[core::to_iso(*d)] = TwOpenState::Closed;
    }
}

void mark_open(EngineContext& ctx, const std::string& key) {
    ctx.runtime().tw_open_states[key] = TwOpenState::Open;
    persist_open_facts(ctx);
}

bool session_over(EngineContext& ctx, const core::CivilDate& day) {
    const auto now_tw = core::to_taipei(ctx.now_ms()).local;
    return now_tw.date > day || (now_tw.date == day && now_tw.time >= core::CivilTime{13, 30, 0, 0});
}

bool broker_healthy(EngineContext& ctx) {
    try {
        return ctx.broker().is_healthy();
    } catch (const std::exception&) {
        return false;
    }
}

std::optional<broker::MarketOpenEvidence> evidence(EngineContext& ctx) {
    try {
        return ctx.broker().market_open_evidence();
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

// One heartbeat probe at most every 60 s: true = traded today, false = shows a prior day, nullopt = n/a.
std::optional<bool> probe_throttled(EngineContext& ctx) {
    auto& rt = ctx.runtime();
    const std::int64_t now_m = ctx.mono_ms();
    if (rt.open_probe_last_mono && now_m - *rt.open_probe_last_mono < 60'000) return std::nullopt;
    rt.open_probe_last_mono = now_m;
    try {
        return ctx.broker().probe_market_activity_today();
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::vector<EngineEvent> maybe_recover(EngineContext& ctx, const core::CivilDate& today,
                                       const std::optional<broker::MarketOpenEvidence>& evid) {
    if (!broker_healthy(ctx)) return {};
    if (evid && evid->real_tick_after_open) return recover_tw_market_closure(ctx, today, "收到今日 09:00 後的真實成交（非模擬撮合）");
    if (probe_throttled(ctx) == std::optional<bool>(true)) return recover_tw_market_closure(ctx, today, "行情快照顯示今日已有成交量");
    return {};
}

}  // namespace

bool tw_open_facts_applicable(EngineContext& ctx) {
    return ctx.market() == core::Market::TW && !ctx.profile().paper && ctx.runtime().open_facts_enabled;
}

void install_typhoon_guard(EngineContext& ctx) {
    if (ctx.market() != core::Market::TW || ctx.profile().paper) return;
    auto& rt = ctx.runtime();
    rt.open_facts_enabled = true;
    EngineContext* self = &ctx;
    rt.session_overlay = [self](market::MarketSessionInfo& s) { apply_market_open_facts(*self, s); };
    load_open_facts(ctx);  // M4-Fix-2 P1-15 (the closures below win over a stale "open")
    const Json saved = kv_json(ctx, kObservedClosuresKv);
    if (!saved.is_array()) return;
    for (const auto& v : saved) {
        if (!v.is_string()) continue;
        const auto d = core::parse_iso_date(v.get<std::string>());
        if (!d) continue;
        rt.tw_open_states[core::to_iso(*d)] = TwOpenState::Closed;
        if (auto* reg = ctx.calendar_rw()) reg->update([&](const market::TwseCalendar& c) { return c.with_observed_closure(*d); });
    }
}

void apply_market_open_facts(EngineContext& ctx, market::MarketSessionInfo& sess) {
    const auto& rt = ctx.runtime();
    if (!rt.open_facts_enabled || ctx.market() != core::Market::TW) return;
    const auto it = rt.tw_open_states.find(sess.et_date_str);
    const bool open = it != rt.tw_open_states.end() && it->second == TwOpenState::Open;
    if (sess.is_preopen_auction && sess.can_execute_rth_now) {
        if (open || rt.contract_fresh_day == sess.et_date_str) return;
        sess.can_execute_rth_now = false;  // B7: a contract refreshed TODAY is the pre-open evidence
        sess.label_zh = "台股盤前：等待今日合約更新確認開市（颱風假／臨時休市偵測中）";
        return;
    }
    if (!sess.is_rth || open) return;
    sess.session = core::SessionCode::RthOpenBuffer;
    sess.is_open_buffer = true;
    sess.can_execute_rth_now = false;
    sess.label_zh = "台股等待開盤真實成交確認（颱風假／臨時休市偵測中）";
}

bool is_observed_closure(EngineContext& ctx, const core::CivilDate& d) {
    if (ctx.calendar()->is_observed_closure(d)) return true;
    const auto& st = ctx.runtime().tw_open_states;
    const auto it = st.find(core::to_iso(d));
    return it != st.end() && it->second == TwOpenState::Closed;
}

core::CivilDate next_tw_trading_date(EngineContext& ctx, const core::CivilDate& after) {
    const auto cal = ctx.calendar();
    core::CivilDate d = core::add_days(after, 1);
    for (int i = 0; i < 400 && (!cal->is_trading_day(d) || is_observed_closure(ctx, d)); ++i) d = core::add_days(d, 1);
    return d;
}

std::vector<EngineEvent> update_tw_market_open_facts(EngineContext& ctx) {
    if (!tw_open_facts_applicable(ctx)) return {};
    auto& rt = ctx.runtime();
    const auto now_tw = core::to_taipei(ctx.now_ms()).local;
    const core::CivilDate today = now_tw.date;
    const std::string key = core::to_iso(today);
    if (!ctx.calendar()->is_scheduled_trading_day(today) || now_tw.time < core::CivilTime{8, 30, 0, 0}) return {};
    const bool healthy = broker_healthy(ctx);
    const auto evid = healthy ? evidence(ctx) : std::nullopt;
    if (evid && evid->contract_fresh_today) rt.contract_fresh_day = key;
    if (now_tw.time < core::CivilTime{9, 0, 0, 0}) return {};
    const auto it = rt.tw_open_states.find(key);
    if ((it != rt.tw_open_states.end() && it->second == TwOpenState::Closed) || is_observed_closure(ctx, today)) {
        return maybe_recover(ctx, today, evid);
    }
    if (it != rt.tw_open_states.end() && it->second == TwOpenState::Open) return {};
    if (now_tw.time >= core::CivilTime{13, 30, 0, 0}) {
        // M4-Fix-2 P1-15: no record after the close (restart after 13:30): this ledger's own fills / accepted orders
        // of today, a real print or today's volume confirm the day WAS open.  Never registers a closure after 13:30.
        if (ledger_shows_tw_session_activity(ctx, today) ||
            (healthy && ((evid && evid->real_tick_after_open) || probe_throttled(ctx) == std::optional<bool>(true)))) {
            mark_open(ctx, key);
        }
        return {};
    }
    if (!healthy) return {};  // disconnected / degraded / reconnecting: no evidence either way -> stay pending
    std::optional<bool> snap;
    const bool real_tick = evid && evid->real_tick_after_open;
    if (!real_tick && now_tw.time >= core::CivilTime{9, 1, 0, 0}) snap = probe_throttled(ctx);
    const auto decision = market::decide_tw_market_open_state(now_tw.time, evid && evid->contract_fresh_today, real_tick, snap);
    switch (decision) {
        case TwOpenState::Open:
            mark_open(ctx, key);  // M4-Fix-2 P1-15: persisted - an evening restart remembers the open
            return {};
        case TwOpenState::Closed:
            if (!broker_healthy(ctx)) return {};
            return register_tw_market_closure(
                ctx, today, std::string("09:05 後券商連線正常、行情快照仍無任何今日成交") + ((evid && evid->contract_fresh_today) ? "" : "且今日合約未更新"));
        case TwOpenState::Pending: return {};
    }
    return {};
}

std::vector<EngineEvent> register_tw_market_closure(EngineContext& ctx, const core::CivilDate& day, const std::string& why) {
    ctx.runtime().tw_open_states[core::to_iso(day)] = TwOpenState::Closed;
    if (auto* reg = ctx.calendar_rw()) reg->update([&](const market::TwseCalendar& c) { return c.with_observed_closure(day); });
    persist_observed_closures(ctx);
    persist_open_facts(ctx);
    const auto [rolled, next_day] = roll_forward_queued_reservations(ctx, day);
    auto [cancel_evs, n_cancel] = cancel_working_orders_for_closure(ctx, day);
    Json p = Json::object();
    p["date"] = core::to_iso(day);
    p["rolled_count"] = rolled;
    p["cancelled_orders"] = n_cancel;
    p["next_trading_date"] = next_day;
    p["reason"] = "偵測到台股 " + core::to_iso(day) + " 未實際開市（" + why + "，疑似颱風假／臨時休市），已停止合約重抓、T+2 交割順延，並將 " +
                  std::to_string(rolled) + " 筆排隊預約單原封不動順延至 " + next_day +
                  (n_cancel > 0 ? "；今日 08:30 已送出的 " + std::to_string(n_cancel) + " 筆在途掛單已請求撤銷（手動意圖同步順延，不重複下單）" : "");
    std::vector<EngineEvent> out{make_event("market_closure_observed", std::move(p))};
    ctx.emit_and_notify(out.front());
    out.insert(out.end(), cancel_evs.begin(), cancel_evs.end());
    ctx.touch();
    return out;
}

std::vector<EngineEvent> recover_tw_market_closure(EngineContext& ctx, const core::CivilDate& day, const std::string& why) {
    const std::string key = core::to_iso(day);
    ctx.runtime().tw_open_states[key] = TwOpenState::Open;
    if (auto* reg = ctx.calendar_rw()) reg->update([&](const market::TwseCalendar& c) { return c.without_observed_closure(day); });
    persist_observed_closures(ctx);
    persist_open_facts(ctx);
    const std::int64_t restored = restore_reservations_rolled_by_closure(ctx, day);
    Json p = Json::object();
    p["date"] = key;
    p["restored_count"] = restored;
    p["reason"] = "台股 " + key + " 實際有開市（" + why + "），已撤銷先前的臨時休市判定：交易日曆與 T+2 交割恢復，" + std::to_string(restored) +
                  " 筆被順延的排隊預約單已改回今日執行";
    EngineEvent ev = make_event("market_closure_recovered", std::move(p));
    ctx.emit_and_notify(ev);
    ctx.touch();
    return {ev};
}

std::pair<std::int64_t, std::string> roll_forward_queued_reservations(EngineContext& ctx, const core::CivilDate& closed_day) {
    const core::CivilDate nxt = next_tw_trading_date(ctx, closed_day);
    const std::string nxt_s = core::to_iso(nxt);
    const std::string closed_s = core::to_iso(closed_day);
    std::int64_t cnt = 0;
    Json rolled = Json::array();
    for (const char* st : {"queued", "resting_limit"}) {
        for (auto c : ctx.db().list_compensation_orders(std::string(st))) {
            if (!c.target_et_date || *c.target_et_date > closed_s) continue;
            Json r = Json::object();
            r["id"] = c.id;
            r["target"] = *c.target_et_date;
            r["scheduled"] = c.scheduled_open_tw;
            rolled.push_back(std::move(r));
            c.target_et_date = nxt_s;
            c.scheduled_open_tw = tw_scheduled_open_for_date(core::to_taipei(ctx.now_ms()).local.date, nxt_s,
                                                              tw_comp_open_time(c)) + "（休市順延）";
            if (c.rested_et_date && *c.rested_et_date <= closed_s) {
                c.rested_et_date.reset();
                c.rested_during_real_rth = false;
            }
            ctx.db().save_compensation_order(c, ctx.now_iso());
            ++cnt;
        }
    }
    if (!rolled.empty()) {
        const std::string key = std::string(kClosureRolledKvPrefix) + closed_s;
        Json prev = kv_json(ctx, key);
        Json rows = Json::array();
        std::set<std::string> seen;
        if (prev.is_object() && prev.contains("rows") && prev["rows"].is_array()) {
            for (const auto& r : prev["rows"]) {
                if (r.is_object() && r.contains("id") && r["id"].is_string() && seen.insert(r["id"].get<std::string>()).second) rows.push_back(r);
            }
        }
        for (const auto& r : rolled) {
            if (seen.insert(r["id"].get<std::string>()).second) rows.push_back(r);
        }
        Json rec = Json::object();
        rec["next"] = nxt_s;
        rec["rows"] = std::move(rows);
        set_kv(ctx, key, rec);
    }
    ctx.touch();
    return {cnt, nxt_s};
}

std::int64_t restore_reservations_rolled_by_closure(EngineContext& ctx, const core::CivilDate& day) {
    const std::string key = std::string(kClosureRolledKvPrefix) + core::to_iso(day);
    const Json rec = kv_json(ctx, key);
    const std::string nxt = rec.is_object() ? rec.value("next", std::string()) : std::string();
    std::int64_t restored = 0;
    if (rec.is_object() && rec.contains("rows") && rec["rows"].is_array()) {
        for (const auto& r : rec["rows"]) {
            if (!r.is_object() || !r.contains("id") || !r["id"].is_string()) continue;
            auto c = ctx.db().get_compensation_order(r["id"].get<std::string>());
            if (!c || (c->status != core::CompStatus::Queued && c->status != core::CompStatus::RestingLimit)) continue;
            if (!nxt.empty() && c->target_et_date.value_or("") != nxt) continue;  // moved since: never touched
            c->target_et_date = core::to_iso(day);
            c->scheduled_open_tw = scheduled_open(*c, true, ctx.now_ms(), {}) + "（撤銷誤判休市，今日恢復執行）";
            ctx.db().save_compensation_order(*c, ctx.now_iso());
            ++restored;
        }
    }
    Json done = Json::object();
    done["next"] = nxt;
    done["rows"] = Json::array();
    done["restored"] = restored;
    set_kv(ctx, key, done);
    ctx.touch();
    return restored;
}

std::pair<std::vector<EngineEvent>, std::int64_t> cancel_working_orders_for_closure(EngineContext& ctx, const core::CivilDate& day) {
    std::vector<EngineEvent> evs;
    std::int64_t cnt = 0;
    if (ctx.profile().paper) return {evs, cnt};
    // V-P1-06: collect IDs first and re-read each row fresh before saving closure_cancel_date so a prior
    // iteration's request_cancel_order() -> sync_broker_orders() fill settlement is NEVER clobbered!
    std::vector<std::string> cand_ids;
    for (const auto& o : ctx.db().list_open_orders_safe().valid) {
        if ((o.status != core::OrderStatus::Submitted && o.status != core::OrderStatus::PartiallyFilled) || o.broker_order_id.empty()) continue;
        if (order_session_date(ctx, o) != std::optional<core::CivilDate>(day) || o.leg_type == storage::LegType::CustomEtf) continue;
        cand_ids.push_back(o.id);
    }
    for (const std::string& oid : cand_ids) {
        try {
            auto cur = ctx.db().get_order_by_id(oid);
            if (!cur || (cur->status != core::OrderStatus::Submitted && cur->status != core::OrderStatus::PartiallyFilled) ||
                cur->broker_order_id.empty() || cur->user_cancel_requested) {
                continue;
            }
            if (cur->leg_type == storage::LegType::Spot || cur->leg_type == storage::LegType::ManualBot) {
                // the manual intent is re-queued only once this order is TERMINAL (no duplicate on a failed cancel)
                cur->closure_cancel_date = core::to_iso(day);
                ctx.db().save_order(*cur);
            }
            const auto c = request_cancel_order(ctx, cur->id, "台股 " + core::to_iso(day) + " 臨時休市，撤銷當日在途掛單");
            evs.insert(evs.end(), c.events.begin(), c.events.end());
            ++cnt;
        } catch (const std::exception& e) {
            log_event(core::LogLevel::Error, "closure_cancel_failed", {{"order_id", oid}, {"error", std::string(e.what())}});
        }
    }
    return {evs, cnt};
}

void record_closure_roll(EngineContext& ctx, const core::CivilDate& day, const std::string& comp_id, const std::string& prev_target,
                         const std::string& prev_scheduled, const std::string& next_iso) {
    const std::string key = std::string(kClosureRolledKvPrefix) + core::to_iso(day);
    const Json prev = kv_json(ctx, key);
    Json rows = Json::array();
    if (prev.is_object() && prev.contains("rows") && prev["rows"].is_array()) {
        for (const auto& r : prev["rows"]) {
            if (r.is_object() && r.value("id", std::string()) != comp_id) rows.push_back(r);
        }
    }
    Json r = Json::object();
    r["id"] = comp_id;
    r["target"] = prev_target;
    r["scheduled"] = prev_scheduled;
    rows.push_back(std::move(r));
    Json rec = Json::object();
    const std::string pn = prev.is_object() ? prev.value("next", std::string()) : std::string();
    rec["next"] = pn.empty() ? next_iso : pn;
    rec["rows"] = std::move(rows);
    set_kv(ctx, key, rec);
}

bool closeout_paused_for(EngineContext& ctx, const core::CivilDate& session_date) {
    if (!tw_open_facts_applicable(ctx)) return false;
    if (is_observed_closure(ctx, session_date)) return true;
    const core::CivilDate today = core::to_taipei(ctx.now_ms()).local.date;
    if (session_date != today) return false;
    const auto& st = ctx.runtime().tw_open_states;
    const std::string key = core::to_iso(today);
    const auto it = st.find(key);
    if (it != st.end()) return it->second != market::TwOpenState::Open;
    // M4-Fix-2 P1-15: no record (restart after the close): the ledger's own activity of that day proves the open
    if (session_over(ctx, today) && ledger_shows_tw_session_activity(ctx, today)) {
        mark_open(ctx, key);
        return false;
    }
    return true;
}

bool ledger_shows_tw_session_activity(EngineContext& ctx, const core::CivilDate& day) {
    const std::string day_s = core::to_iso(day);
    try {
        const std::int64_t start = core::from_taipei({day, {0, 0, 0, 0}});
        for (const auto& f : ctx.db().list_fills_since(core::format_iso_utc(start))) {
            std::string sess = f.session_date;
            if (sess.empty()) {
                const auto ms = core::parse_iso8601_utc_ms(f.created_at, core::NaiveTz::Utc);
                if (ms) sess = core::to_iso(core::to_taipei(*ms).local.date);
            }
            if (sess == day_s) return true;  // a fill only exists when the exchange matched that day
        }
        for (const auto& o : ctx.db().list_open_orders_safe().valid) {
            if (o.broker_order_id.empty()) continue;
            if (o.status != core::OrderStatus::Submitted && o.status != core::OrderStatus::PartiallyFilled &&
                o.status != core::OrderStatus::CancelPending) {
                continue;
            }
            if (order_session_date(ctx, o) == std::optional<core::CivilDate>(day)) return true;  // broker-accepted
        }
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Warn, "tw_open_evidence_read_failed", {{"date", day_s}, {"error", std::string(e.what())}});
    }
    return false;
}

}  // namespace gt::engine
