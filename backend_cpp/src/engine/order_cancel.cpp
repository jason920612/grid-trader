// GridTrader route C - M4-A broker-confirmed cancel flow + kill-all (see order_cancel.hpp).
#include "engine/order_cancel.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "engine/bot_legs.hpp"
#include "engine/close_out.hpp"
#include "engine/etf/etf_bot_basket.hpp"
#include "engine/order_sync.hpp"
#include "market/session_info.hpp"
#include "storage/sqlite.hpp"

#include <algorithm>

namespace gt::engine {
namespace {

using core::OrderStatus;
using storage::LegType;

std::optional<storage::OrderRecord> find_order(EngineContext& ctx, const std::string& id) {
    auto o = ctx.db().get_order_by_id(id);
    return o ? o : ctx.db().get_order_by_broker_id(id);
}

void append(std::vector<EngineEvent>& to, const std::vector<EngineEvent>& from) { to.insert(to.end(), from.begin(), from.end()); }

// M4-Fix-2 P1-16: Python `str(msg)[:200]` keeps 200 CODE POINTS - a byte cut could split a CJK character and persist
// invalid UTF-8 (which then breaks every JSON dump of the order).
constexpr std::size_t kCancelErrorMaxCodePoints = 200;
std::string clip_cancel_error(const std::string& msg) {
    return std::string(core::text::truncate_utf8_code_points(msg, kCancelErrorMaxCodePoints));
}

// M4-Fix-2 P1-16: one order whose cancel throws (DB error, sync failure ...) never aborts a kill / withdraw sweep.
std::optional<CancelResult> guarded_cancel(EngineContext& ctx, const std::string& order_id, const std::string& reason,
                                           std::string* error) {
    try {
        return request_cancel_order(ctx, order_id, reason);
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Error, "cancel_sweep_order_failed", {{"order_id", order_id}, {"error", std::string(e.what())}});
        if (error != nullptr) *error = clip_cancel_error(std::string("撤單流程異常：") + e.what());
        return std::nullopt;
    }
}

std::pair<bool, std::string> safe_cancel(EngineContext& ctx, const std::string& broker_id) {
    try {
        return ctx.broker().cancel_order(broker_id);
    } catch (const std::exception& e) {  // timeout / transport loss: outcome unknown -> stays CancelPending
        return {false, std::string("撤單請求逾時或連線中斷（結果不明，維持圈存鎖定）：") + e.what()};
    }
}

EngineEvent withdrawn_event(const storage::BotConfig& bot, const char* action, const std::string& leg, Px price,
                            const std::string& reason) {
    Json p = Json::object();
    p["bot_id"] = bot.id;
    p["bot_name"] = bot.name;
    p["symbol"] = bot.symbol;
    p["action"] = action;
    p["leg"] = leg;
    p["price"] = px_json(price);
    p["reason"] = reason;
    return make_event("order_withdrawn", std::move(p));
}

// _withdraw_bot_staged_orders: software-staged legs (no live broker order) are released; live ones are cancelled.
std::vector<EngineEvent> withdraw_staged(EngineContext& ctx, const std::string& reason) {
    std::vector<EngineEvent> evs;
    for (auto bot : ctx.db().list_bots_safe().valid) {
        bool changed = false;
        for (auto& tr : bot.tranches) {
            if (tr.status != core::TrancheStatus::Staged) continue;
            const std::string sid = tr.staged_order_id.value_or("");
            if (!sid.empty() && sid.rfind("STG-", 0) != 0) {
                if (const auto c = guarded_cancel(ctx, sid, reason, nullptr)) append(evs, c->events);
                continue;
            }
            const bool done = tr.planned_shares.is_positive() && tr.filled_shares >= tr.planned_shares;
            set_tranche_status(tr, done ? core::TrancheStatus::Filled : core::TrancheStatus::Waiting);
            tr.staged_order_id.reset();
            tr.staged_at.reset();
            evs.push_back(withdrawn_event(bot, "BUY", "B" + std::to_string(tr.index), tr.trigger_price, reason));
            changed = true;
        }
        for (auto& t : bot.tp_tiers) {
            if (t.status != core::TierStatus::Staged) continue;
            const std::string sid = t.staged_order_id.value_or("");
            if (!sid.empty() && sid.rfind("STG-", 0) != 0) {
                if (const auto c = guarded_cancel(ctx, sid, reason, nullptr)) append(evs, c->events);
                continue;
            }
            const bool done = t.planned_shares.is_positive() && t.filled_shares >= t.planned_shares;
            set_tier_status(t, done ? core::TierStatus::Filled : core::TierStatus::Waiting);
            t.staged_order_id.reset();
            t.staged_at.reset();
            evs.push_back(withdrawn_event(bot, "SELL", "TP" + std::to_string(t.tier), t.target_price.value_or(Px{}), reason));
            changed = true;
        }
        for (auto& t : bot.tp_tiers) {  // P0-2: clear Tier 3 repricing state on a kill sweep
            if (t.tier == 3 && (t.pending_reprice || t.reprice_attempts != 0)) {
                t.pending_reprice = false;
                t.reprice_attempts = 0;
                t.reprice_cooldown_until.reset();
                changed = true;
            }
        }
        if (changed) ctx.db().save_bot(bot, ctx.now_iso());
    }
    for (const auto& e : evs) ctx.emit(e);
    return evs;
}

}  // namespace

std::string compute_cancel_retry_iso(EngineContext& ctx, std::int64_t attempts) {
    const std::int64_t exp = std::clamp<std::int64_t>(attempts - 1, 0, 5);
    const std::int64_t delay = std::min<std::int64_t>(15 * (std::int64_t{1} << exp), 300);
    return core::format_iso_utc(ctx.now_ms() + delay * core::kMsPerSecond);
}

std::optional<EngineEvent> maybe_emit_cancel_failed_alert(EngineContext& ctx, storage::OrderRecord& rec,
                                                          const std::string& fallback) {
    const bool tier3 = rec.leg_type == LegType::TpTier && rec.leg_index == 3;
    if (!tier3 && rec.cancel_attempts < 3) return std::nullopt;
    const std::int64_t now = ctx.now_ms();
    if (rec.last_cancel_alert_at) {
        const auto prev = core::parse_iso8601_utc_ms(*rec.last_cancel_alert_at, core::NaiveTz::Utc);
        if (prev && now - *prev < 180'000) return std::nullopt;
    }
    rec.last_cancel_alert_at = core::format_iso_utc(now);
    ctx.db().save_order(rec);
    Json p = Json::object();
    p["order"] = order_json(rec);
    p["reason"] = rec.last_cancel_error.value_or(fallback.empty() ? "撤單請求失敗" : fallback);
    EngineEvent ev = make_event("cancel_failed_alert", std::move(p));
    ctx.emit_and_notify(ev);
    return ev;
}

namespace {

// request_cancel_order, also reporting through `sent` whether the broker cancel went out (M5-Fix P2-11: the kill sweep
// must know whether a failure happened before or after it).
CancelResult request_cancel_impl(EngineContext& ctx, const std::string& order_id, const std::string& reason, bool& sent) {
    CancelResult r;
    append(r.events, sync_broker_orders(ctx, false, false, nullptr, false));  // settle anything already filled first
    auto rec = find_order(ctx, order_id);
    if (!rec) return r;
    if (rec->status == OrderStatus::Cancelled || rec->status == OrderStatus::Expired) {
        r.confirmed = true;
        return r;
    }
    if (rec->status == OrderStatus::Filled || rec->status == OrderStatus::Rejected) return r;
    if (rec->broker_order_id.empty()) {  // unknown / pending_submit without a broker id cannot be cancelled directly
        r.pending = true;
        return r;
    }
    // V-P1-08: paper orders never skip PaperBroker::cancel_order via session closeout (paper keeps matching after close!)
    if (!ctx.profile().paper) {
        if (auto closed = closeout_on_cancel_request(ctx, *rec)) {  // after the close a DAY order is already dead
            append(closed->events, r.events);
            return *closed;
        }
    }
    ctx.db().atomic([&] {
        set_status(*rec, OrderStatus::CancelPending);
        rec->cancel_attempts += 1;
        rec->next_cancel_retry_at = compute_cancel_retry_iso(ctx, rec->cancel_attempts);
        rec->updated_at = ctx.now_iso();
        rec->note = rec->note.empty() ? "請求撤單：" + reason : rec->note + " | 請求撤單：" + reason;
        ctx.db().save_order(*rec);
        set_bot_leg_status(ctx, *rec, LegStatus::CancelPending);
    });
    ctx.touch();
    const auto [ok, msg] = safe_cancel(ctx, rec->broker_order_id);
    sent = true;
    if (!ok) {
        rec->last_cancel_error = clip_cancel_error(msg.empty() ? "券商拒絕撤單請求" : msg);
        rec->next_cancel_retry_at = compute_cancel_retry_iso(ctx, rec->cancel_attempts);
    } else {
        rec->last_cancel_error.reset();
        rec->next_cancel_retry_at = core::format_iso_utc(ctx.now_ms() + 30'000);
    }
    rec->updated_at = ctx.now_iso();
    ctx.db().save_order(*rec);
    append(r.events, sync_broker_orders(ctx, false, false, nullptr, false));  // the exchange may already have confirmed Cancelled / Filled
    auto after = ctx.db().get_order_by_id(rec->id);
    if (!after) return r;
    if (after->status == OrderStatus::Cancelled || after->status == OrderStatus::Expired) {
        r.confirmed = true;
        return r;
    }
    if (after->status == OrderStatus::Filled) return r;
    if (!ok) {
        if (auto ev = maybe_emit_cancel_failed_alert(ctx, *after, msg)) r.events.push_back(*ev);
        r.failed = true;
        return r;
    }
    r.pending = true;
    return r;
}

// M5-Fix P2-11: the state of ONE kill sweep.  A busy / locked ledger costs the whole SQLite busy budget (up to ~24 s)
// per write, so once it was hit the remaining orders skip the ledger flow and go straight to the broker.
struct KillSweep {
    std::string reason;
    bool ledger_busy{false};
    std::string ledger_error;
};

// M5-Fix P2-11: one order of the kill sweep - never throws, never loses the broker cancel.  The ledger flow (settle,
// CancelPending, cancel, settle) runs first; when it throws BEFORE the broker cancel went out (unwritable / locked /
// full SQLite, a corrupt row ...) the cancel is still sent straight to the broker (best effort, logged).  Such an
// order is reported failed: the ledger holds no CancelPending for it (no background retry), so the operator verifies.
std::optional<CancelResult> kill_cancel_one(EngineContext& ctx, const storage::OrderRecord& o, KillSweep& sw, std::string& error) {
    bool sent = false;
    std::string why = sw.ledger_error;
    if (!sw.ledger_busy) {
        try {
            return request_cancel_impl(ctx, o.id, sw.reason, sent);
        } catch (const storage::SqliteError& e) {
            why = e.what();
            if (e.busy()) {
                sw.ledger_busy = true;
                sw.ledger_error = why;
            }
        } catch (const std::exception& e) {
            why = e.what();
        }
        log_event(core::LogLevel::Error, "cancel_sweep_order_failed", {{"order_id", o.id}, {"error", why}});
    }
    const AccountProfile& prof = ctx.profile();
    const std::string check = "，請至" + std::string(prof.broker_check_hint()) + "確認";
    if (sent) {
        error = clip_cancel_error("撤單流程異常（" + why + "）：撤單請求已送出，但帳本未能更新" + check);
        return std::nullopt;
    }
    if (o.broker_order_id.empty()) {
        error = clip_cancel_error("撤單流程異常（" + why + "）：尚無" + std::string(prof.broker_zh()) + "委託單號可直接撤單" + check);
        return std::nullopt;
    }
    const auto [ok, msg] = safe_cancel(ctx, o.broker_order_id);
    log_event(ok ? core::LogLevel::Warn : core::LogLevel::Error, "kill_direct_cancel",
              {{"order_id", o.id}, {"broker_order_id", o.broker_order_id}, {"ok", ok}, {"message", msg}});
    error = clip_cancel_error("撤單流程異常（" + why + "）：已直接向" + std::string(prof.broker_zh()) + "送出撤單" +
                              (ok ? std::string() : "但未成功（" + msg + "）") + "，帳本未記錄撤單中狀態、不會自動重試" + check);
    return std::nullopt;
}

}  // namespace

CancelResult request_cancel_order(EngineContext& ctx, const std::string& order_id, const std::string& reason) {
    bool sent = false;
    return request_cancel_impl(ctx, order_id, reason, sent);
}

std::optional<CancelResult> try_cancel_order(EngineContext& ctx, const std::string& order_id, const std::string& reason) {
    return guarded_cancel(ctx, order_id, reason, nullptr);
}

std::optional<std::string> hold_bot_leg_after_user_cancel(EngineContext& ctx, const std::optional<std::string>& bot_id,
                                                          std::optional<LegType> leg_type, std::int64_t leg_index,
                                                          std::optional<std::int64_t> cycle_count, const std::string& symbol) {
    if (!bot_id || (leg_type != LegType::Tranche && leg_type != LegType::TpTier)) return std::nullopt;
    auto bot = ctx.db().get_bot(*bot_id);
    if (!bot || (cycle_count && *cycle_count != bot->cycle_count)) return std::nullopt;
    const std::string hold = market::target_trading_date_for_session(ctx.session(), ctx.market());
    // audit P1-8 (_hold_etf_leg_after_user_cancel): an ETF basket holds only that constituent for the day - the rest
    // of the basket carries on, and queue_etf_gaps / the refill triggers skip a held leg
    if (bot->custom_etf_id) return etf::hold_leg_after_user_cancel(ctx, *bot, leg_type, leg_index, etf::upper_strip(symbol), hold);
    if (hold.empty()) return std::nullopt;
    if (leg_type == LegType::Tranche) {
        auto* tr = find_tranche(*bot, leg_index);
        if (tr == nullptr) return std::nullopt;
        tr->user_hold_date = hold;
    } else {
        auto* t = find_tier(*bot, leg_index);
        if (t == nullptr) return std::nullopt;
        t->user_hold_date = hold;
        t->pending_reprice = false;
    }
    ctx.db().save_bot(*bot, ctx.now_iso());
    return hold;
}

std::optional<std::string> hold_bot_leg_after_user_cancel(EngineContext& ctx, const storage::OrderRecord& order) {
    return hold_bot_leg_after_user_cancel(ctx, order.bot_id, order.leg_type, order.leg_index, order.cycle_count, order.symbol);
}

Json cancel_order_by_id(EngineContext& ctx, const std::string& order_id, const std::string& reason) {
    auto order = find_order(ctx, order_id);
    if (!order) throw EngineError("找不到該筆委託單");
    // Audit P1-2: a cancelled `BestOpen` order still awaiting its replacement is stoppable by user cancel!
    if (order->status == OrderStatus::Cancelled && order->mkt_reprice_requested && !order->mkt_reprice_done) {
        order->user_cancel_requested = true;
        order->mkt_reprice_requested = false;
        order->mkt_reprice_done = true;
        order->updated_at = ctx.now_iso();
        ctx.db().save_order(*order);
        const std::string ref = order->broker_order_id.empty() ? order->id : order->broker_order_id;
        Json out = Json::object();
        out["ok"] = true;
        out["status"] = std::string(core::to_string(order->status));
        out["order"] = order_json(*order);
        out["cancelled_confirmed"] = true;
        out["cancel_pending"] = false;
        out["cancel_failed"] = false;
        out["message"] = "委託 " + ref + " 已停止自動追價改單";
        Json ev = Json::object();
        ev["order"] = order_json(*order);
        ev["confirmed"] = true;
        ev["pending"] = false;
        ev["failed"] = false;
        ctx.emit(make_event("order_cancel_requested", std::move(ev)));
        return out;
    }
    if (order->status == OrderStatus::Filled || order->status == OrderStatus::Cancelled || order->status == OrderStatus::Rejected ||
        order->status == OrderStatus::Expired) {
        throw EngineError("委託單已處於終態（" + std::string(core::to_string(order->status)) + "），無法撤單");
    }
    if (!order->user_cancel_requested || order->mkt_reprice_requested) {  // P1-11: a GridTrader cancel ENDS the intent (persisted before the broker)
        order->user_cancel_requested = true;
        order->mkt_reprice_requested = false;
        order->mkt_reprice_done = true;
        order->updated_at = ctx.now_iso();
        ctx.db().save_order(*order);
    }
    const auto hold = hold_bot_leg_after_user_cancel(ctx, *order);
    CancelResult c = request_cancel_order(ctx, order->id, reason);
    const auto fresh = ctx.db().get_order_by_id(order->id).value_or(*order);
    ctx.notify(c.events);
    const std::string ref = fresh.broker_order_id.empty() ? fresh.id : fresh.broker_order_id;
    std::string msg;
    if (c.confirmed) {
        msg = "委託 " + ref + " 已確認撤銷";
    } else if (c.failed) {
        msg = "撤單請求遭拒或失敗（" +
              fresh.last_cancel_error.value_or("請稍後重試或至" + std::string(ctx.profile().broker_check_hint()) + "確認") +
              "），維持圈存鎖定並將自動重試";
    } else if (c.pending) {
        msg = fresh.broker_order_id.empty()
                  ? "已標記撤單（" + ref + "），待券商對帳綁定委託單號後將自動補發撤單（期間維持圈存鎖定）"
                  : "已送出撤單請求（" + ref + "），等待券商確認撤銷（期間維持圈存鎖定）";
    } else {
        msg = "委託已於撤單前狀態變更為 " + std::string(core::to_string(fresh.status));
    }
    if (hold && fresh.status != OrderStatus::Filled) msg += "；機器人於 " + *hold + " 交易日結束前不會自動重掛此批（暫停再恢復機器人可立即解除）";
    Json out = Json::object();
    out["ok"] = !c.failed;
    out["status"] = std::string(core::to_string(fresh.status));
    out["order"] = order_json(fresh);
    out["cancelled_confirmed"] = c.confirmed;
    out["cancel_pending"] = c.pending;
    out["cancel_failed"] = c.failed;
    out["message"] = msg;
    Json ev = Json::object();
    ev["order"] = order_json(fresh);
    ev["confirmed"] = c.confirmed;
    ev["pending"] = c.pending;
    ev["failed"] = c.failed;
    ctx.emit(make_event("order_cancel_requested", std::move(ev)));
    return out;
}

std::vector<storage::OrderRecord> list_cancellable_orders(EngineContext& ctx, const std::optional<std::string>& bot_id,
                                                          Json* unverifiable,
                                                          std::vector<storage::CorruptRow>* corrupt_out) {
    std::vector<storage::OrderRecord> out;
    std::set<std::string> seen;
    // D06-P1-6: row-isolated scans so a single corrupt order row never hides healthy open orders from Kill Switch
    auto open_safe = ctx.db().list_open_orders_safe();
    if (corrupt_out != nullptr) corrupt_out->insert(corrupt_out->end(), open_safe.corrupt.begin(), open_safe.corrupt.end());
    for (auto& o : open_safe.valid) {
        if (bot_id && o.bot_id.value_or("") != *bot_id) continue;
        if (seen.insert(o.id).second) out.push_back(std::move(o));
    }
    std::vector<storage::OrderRecord> nr;
    auto nr_safe = ctx.db().list_needs_review_orders_safe();
    if (corrupt_out != nullptr) corrupt_out->insert(corrupt_out->end(), nr_safe.corrupt.begin(), nr_safe.corrupt.end());
    for (auto& o : nr_safe.valid) {
        if (seen.count(o.id) != 0 || (bot_id && o.bot_id.value_or("") != *bot_id)) continue;
        const std::string& bid = o.broker_order_id;
        if (bid.empty() || bid.rfind("MANUAL-", 0) == 0 || bid.rfind("REJ-", 0) == 0) continue;
        nr.push_back(std::move(o));
    }
    if (nr.empty()) return out;
    std::map<std::string, broker::BrokerTradeStatus> upd;
    bool poll_ok = false;
    try {
        if (ctx.broker().is_healthy()) {
            std::vector<std::string> ids;
            for (const auto& o : nr) ids.push_back(o.broker_order_id);
            upd = ctx.broker().sync_open_orders(ids, true);
            poll_ok = ctx.broker().is_healthy();
        }
    } catch (const std::exception&) {
        poll_ok = false;
    }
    const std::string today = ctx.session().et_date_str;
    for (auto& o : nr) {
        const auto it = poll_ok ? upd.find(o.broker_order_id) : upd.end();
        if (it != upd.end() && broker::is_terminal(it->second.status)) continue;
        const std::string ord_et = o.effective_et_date.value_or(o.submitted_et_date.value_or(""));
        if (it == upd.end() && poll_ok && !ord_et.empty() && !today.empty() && ord_et < today) {
            if (unverifiable != nullptr) {
                Json u = Json::object();
                u["order_id"] = o.broker_order_id;
                u["symbol"] = o.symbol;
                u["status"] = std::string(core::to_string(o.status));
                u["et_date"] = ord_et;
                u["reason"] = "前日已過期且券商清單未列出之待核對單";
                unverifiable->push_back(std::move(u));
            }
            continue;
        }
        seen.insert(o.id);
        out.push_back(std::move(o));
    }
    return out;
}

Json emergency_cancel_all_open_orders(EngineContext& ctx, const std::string& reason) {
    std::vector<EngineEvent> events;
    // M4-Fix-2 P1-16: neither the staged-leg withdrawal nor one basket halt may stop the live-order sweep below
    try {
        events = withdraw_staged(ctx, reason);
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Error, "kill_withdraw_staged_failed", {{"error", std::string(e.what())}});
    }
    // audit P1-9: every fired custom-ETF basket stops refilling; after the unlock only a fresh NAV trigger resumes it
    try {
        for (const auto& b : ctx.db().list_bots_safe().valid) {
            try {
                etf::halt_baskets(ctx, b.id, etf::kHaltKill);
            } catch (const std::exception& e) {
                log_event(core::LogLevel::Error, "kill_halt_basket_failed", {{"bot_id", b.id}, {"error", std::string(e.what())}});
            }
        }
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Error, "kill_halt_baskets_failed", {{"error", std::string(e.what())}});
    }
    Json cancelled = Json::array(), pending = Json::array(), failed = Json::array(), unverifiable = Json::array();
    // M5-Fix P2-11: a failing listing (unreadable ledger, a corrupt row) never aborts the kill: the plain open-order list
    // is the fallback and the gap is reported as a failure (the operator must check the broker side)
    std::vector<storage::OrderRecord> targets;
    std::vector<storage::CorruptRow> corrupt_orders;
    try {
        targets = list_cancellable_orders(ctx, std::nullopt, &unverifiable, &corrupt_orders);
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Error, "kill_list_orders_failed", {{"error", std::string(e.what())}});
        try {
            auto safe = ctx.db().list_open_orders_safe();
            targets = std::move(safe.valid);
            corrupt_orders.insert(corrupt_orders.end(), safe.corrupt.begin(), safe.corrupt.end());
        } catch (const std::exception& e2) {
            log_event(core::LogLevel::Error, "kill_list_open_orders_failed", {{"error", std::string(e2.what())}});
        }
        Json f = Json::object();
        f["order_id"] = "";
        f["status"] = "unknown";
        f["error"] = clip_cancel_error(std::string("讀取在途委託清單失敗（") + e.what() + "），可能仍有委託未撤銷，請至" +
                                       std::string(ctx.profile().broker_check_hint()) + "確認");
        failed.push_back(std::move(f));
    }
    for (const auto& c : corrupt_orders) {
        log_event(core::LogLevel::Error, "kill_corrupt_order_row",
                  {{"order_id", c.id}, {"symbol", c.label}, {"status", c.status}, {"error", c.error}});
        Json f = Json::object();
        f["order_id"] = c.id;
        f["status"] = c.status.empty() ? "unknown" : c.status;
        f["error"] = clip_cancel_error("委託資料列損毀無法解碼（" + c.error + "），請至" +
                                       std::string(ctx.profile().broker_check_hint()) + "確認是否仍有掛單");
        failed.push_back(std::move(f));
    }
    KillSweep sw;
    sw.reason = reason;
    for (const auto& cand : targets) {
        // Audit P1-1: re-read fresh row before clearing flags so sync fills from earlier iterations are NEVER overwritten!
        storage::OrderRecord o = cand;
        if (!sw.ledger_busy) {
            try {
                if (auto fresh = ctx.db().get_order_by_id(cand.id)) {
                    o = *fresh;
                    // V-P1-03 + V-P1-04: persist user_cancel_requested on EVERY non-terminal target order during emergency kill
                    // so neither late-bound Unknown orders nor post-close session expiration can ever resurrect killed orders!
                    bool dirty = false;
                    if (o.mkt_reprice_requested && !o.mkt_reprice_done) {
                        o.mkt_reprice_requested = false;
                        o.mkt_reprice_done = true;
                        dirty = true;
                    }
                    if (!core::is_terminal(o.status) && !o.user_cancel_requested) {
                        o.user_cancel_requested = true;
                        if (o.broker_order_id.empty()) {
                            o.note += " | 急停已標記撤單（待對帳綁定券商單號後自動補撤）";
                        }
                        dirty = true;
                    }
                    if (dirty) {
                        o.updated_at = ctx.now_iso();
                        ctx.db().save_order(o);
                    }
                }
            } catch (const std::exception& e) {
                log_event(core::LogLevel::Warn, "kill_clear_mkt_reprice_failed", {{"order_id", o.id}, {"error", std::string(e.what())}});
            }
        }
        const std::string label = o.broker_order_id.empty() ? o.id : o.broker_order_id;
        std::string sweep_error;
        const auto attempt = kill_cancel_one(ctx, o, sw, sweep_error);
        if (!attempt) {  // M4-Fix-2 P1-16: reported as failed, the sweep carries on with the next live order
            Json f = Json::object();
            f["order_id"] = label;
            f["status"] = std::string(core::to_string(o.status));
            f["error"] = sweep_error;
            failed.push_back(std::move(f));
            continue;
        }
        const CancelResult& c = *attempt;
        append(events, c.events);
        if (c.confirmed) {
            cancelled.push_back(label);
        } else if (c.pending && !c.failed) {
            pending.push_back(label);
        } else {
            std::optional<storage::OrderRecord> fresh;
            try {
                fresh = ctx.db().get_order_by_id(o.id);
            } catch (const std::exception&) {
                fresh.reset();
            }
            Json f = Json::object();
            f["order_id"] = label;
            f["status"] = std::string(core::to_string(fresh ? fresh->status : o.status));
            f["error"] = (fresh && fresh->last_cancel_error) ? *fresh->last_cancel_error : std::string("撤單請求失敗");
            failed.push_back(std::move(f));
        }
    }
    // Audit P1-2: also disarm any already-cancelled `BestOpen` orders still awaiting replacement so unlocking
    // Kill Switch can NEVER send a deferred replacement order!
    if (!sw.ledger_busy) {
        try {
            for (const auto& cand : ctx.db().list_orders_safe(500).valid) {
                if (cand.mkt_reprice_requested && !cand.mkt_reprice_done) {
                    if (auto fresh = ctx.db().get_order_by_id(cand.id);
                        fresh && fresh->mkt_reprice_requested && !fresh->mkt_reprice_done) {
                        fresh->user_cancel_requested = true;
                        fresh->mkt_reprice_requested = false;
                        fresh->mkt_reprice_done = true;
                        fresh->updated_at = ctx.now_iso();
                        ctx.db().save_order(*fresh);
                    }
                }
            }
        } catch (const std::exception& e) {
            log_event(core::LogLevel::Warn, "kill_sweep_pending_reprice_failed", {{"error", std::string(e.what())}});
        }
    }
    ctx.notify(events);
    Json out = Json::object();
    out["cancelled"] = cancelled.size();
    out["cancel_pending"] = pending.size();
    out["failed"] = failed.size();
    out["cancelled_ids"] = std::move(cancelled);
    out["cancel_pending_ids"] = std::move(pending);
    out["failed_details"] = std::move(failed);
    out["unverifiable"] = std::move(unverifiable);
    return out;
}

Json engage_kill_switch(EngineContext& ctx, const std::string& reason) {
    const std::uint64_t epoch = ctx.kill().engage();  // nanosecond latch FIRST: no order can pass from here on
    auto persisted = ctx.kill().ensure_persisted();
    bool marker = false;
    if (!persisted.ok) marker = ctx.kill().write_marker();  // SQLite unwritable: the marker survives a restart
    Json sweep = emergency_cancel_all_open_orders(ctx, reason);
    ctx.touch();
    Json p = Json::object();
    p["epoch"] = epoch;
    p["persisted"] = persisted.ok;
    p["marker_written"] = marker;
    p["reason"] = reason;
    p["sweep"] = sweep;
    ctx.emit_and_notify(make_event("kill_switch_engaged", p));
    return p;
}

void unlock_kill_switch(EngineContext& ctx) {
    ctx.kill().release();
    ctx.touch();
    ctx.emit_and_notify(make_event("kill_switch_released"));
}

std::vector<EngineEvent> cancel_old_cycle_open_orders(EngineContext& ctx, const std::string& bot_id, std::int64_t prev_cycle) {
    std::vector<EngineEvent> evs;
    for (const auto& o : list_cancellable_orders(ctx, bot_id, nullptr)) {
        if (!o.cycle_count || *o.cycle_count <= prev_cycle) {
            append(evs, request_cancel_order(ctx, o.id, "第 " + std::to_string(prev_cycle) + " 輪已清倉換輪，自動撤銷舊輪未結委託").events);
        }
    }
    return evs;
}

std::vector<EngineEvent> retry_stuck_cancels(EngineContext& ctx, const std::map<std::string, broker::BrokerTradeStatus>& updates) {
    std::vector<EngineEvent> evs;
    if (ctx.profile().paper || !ctx.broker().is_healthy()) return evs;
    const std::int64_t now = ctx.now_ms();
    for (auto& o : ctx.db().list_open_orders_safe().valid) {
        if (o.status != OrderStatus::CancelPending || o.broker_order_id.empty() || order_session_closed(ctx, o)) continue;
        const auto it = updates.find(o.broker_order_id);
        if (it == updates.end() ||
            (it->second.status != broker::TradeStatus::Submitted && it->second.status != broker::TradeStatus::PartiallyFilled)) {
            continue;
        }
        bool due = true;
        if (o.next_cancel_retry_at) {
            const auto t = core::parse_iso8601_utc_ms(*o.next_cancel_retry_at, core::NaiveTz::Utc);
            due = !t || now >= *t;
        } else if (o.updated_at) {
            const auto t = core::parse_iso8601_utc_ms(*o.updated_at, core::NaiveTz::Utc);
            due = !t || now - *t >= 15'000;
        }
        if (!due) continue;
        const auto [ok, msg] = safe_cancel(ctx, o.broker_order_id);
        o.cancel_attempts += 1;
        if (ok) {
            o.last_cancel_error.reset();
            o.next_cancel_retry_at = core::format_iso_utc(now + 30'000);
        } else {
            o.last_cancel_error = clip_cancel_error(msg.empty() ? "撤單重試失敗" : msg);
            o.next_cancel_retry_at = compute_cancel_retry_iso(ctx, o.cancel_attempts);
        }
        o.updated_at = ctx.now_iso();
        ctx.db().save_order(o);
        if (!ok) {
            if (auto ev = maybe_emit_cancel_failed_alert(ctx, o, msg.empty() ? "背景撤單重試失敗" : msg)) evs.push_back(*ev);
        }
    }
    return evs;
}

}  // namespace gt::engine
