// GridTrader route C - M4-A broker-confirmed cancel flow + kill-all (see order_cancel.hpp).
#include "engine/order_cancel.hpp"
#include "engine/working_evidence.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "engine/bot_legs.hpp"
#include "engine/close_out.hpp"
#include "engine/etf/etf_bot_basket.hpp"
#include "engine/order_sync.hpp"
#include "engine/order_updates.hpp"
#include "engine/tentative_price.hpp"
#include "market/session_info.hpp"
#include "storage/sqlite.hpp"

#include <algorithm>

namespace gt::engine {
namespace {

using core::OrderStatus;
using storage::LegType;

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
        if (error != nullptr) *error = "撤單流程異常，請至券商確認掛單及成交。";
        return std::nullopt;
    }
}

broker::IBroker::CancelTargetHint make_cancel_hint(const storage::OrderRecord& ord) {
    broker::IBroker::CancelTargetHint h;
    h.symbol = ord.symbol;
    h.action = std::string(core::to_shioaji_string(ord.action));
    h.quantity = ord.quantity.count();
    h.order_date = ord.effective_et_date.value_or(ord.submitted_et_date.value_or(""));
    if (ord.submitted_et_date && *ord.submitted_et_date != h.order_date) h.alt_order_date = *ord.submitted_et_date;
    return h;
}

broker::BrokerCancelOutcome safe_cancel(EngineContext& ctx, const std::string& broker_id,
                                        const storage::OrderRecord& ord, bool force_through_price_conflict) {
    try {
        const auto hint = make_cancel_hint(ord);
        return ctx.broker().cancel_order_checked(broker_id, hint, force_through_price_conflict);
    } catch (const std::exception& e) {  // timeout / transport loss: outcome unknown -> stays CancelPending
        log_event(core::LogLevel::Warn, "cancel_transport_failed", {{"broker_order_id", broker_id}, {"error", std::string(e.what())}});
        return {false, "撤單逾時或連線中斷，結果不明。仍保留圈存，請至券商核對掛單。",
                broker::CancelDispatchState::Unknown};
    }
}

EngineEvent withdrawn_event(const storage::BotConfig& bot, const char* action, const std::string& leg, Px price,
                            const std::string& reason) {
    return make_event("order_withdrawn", Json{{"bot_id", bot.id}, {"bot_name", bot.name}, {"symbol", bot.symbol},
                                              {"action", action}, {"leg", leg}, {"price", px_json(price)}, {"reason", reason}});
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

bool cancel_cooldown_active(EngineContext& ctx, const storage::OrderRecord& o) {
    if (o.next_cancel_retry_at) {
        const auto t = core::parse_iso8601_utc_ms(*o.next_cancel_retry_at, core::NaiveTz::Utc);
        if (t && ctx.now_ms() < *t) return true;
    } else if (o.updated_at) {
        const auto t = core::parse_iso8601_utc_ms(*o.updated_at, core::NaiveTz::Utc);
        if (t && ctx.now_ms() - *t < 30'000) return true;
    }
    return false;
}

std::optional<EngineEvent> maybe_emit_cancel_failed_alert(EngineContext& ctx, storage::OrderRecord& rec,
                                                          const std::string& fallback) {
    const bool tier3 = rec.leg_type == LegType::TpTier && rec.leg_index == 3;
    bool kill_on = ctx.kill().latched();
    if (!kill_on) {
        try { kill_on = ctx.kill().is_active(ctx.settings().kill_switch); } catch (const std::exception&) { kill_on = true; }
    }
    if (!tier3 && !kill_on && rec.cancel_attempts < 3) return std::nullopt;
    const std::int64_t now = ctx.now_ms();
    if (rec.last_cancel_alert_at) {
        const auto prev = core::parse_iso8601_utc_ms(*rec.last_cancel_alert_at, core::NaiveTz::Utc);
        if (prev && now - *prev < 180'000) return std::nullopt;
    }
    rec.last_cancel_alert_at = core::format_iso_utc(now);
    ctx.db().save_order(rec);
    Json p = Json::object();
    p["order"] = order_json(rec);
    log_event(core::LogLevel::Warn, "cancel_failed_alert",
              {{"order_id", rec.id}, {"detail", rec.last_cancel_error.value_or(fallback)}});
    p["reason"] = rec.next_cancel_retry_at && !rec.manual_fill_reversed && !rec.last_fractional_qty
        ? "尚未確認撤單，剩餘股數仍圈存。確認仍有掛單後會自動重試，請立即至券商核對掛單及成交。"
        : "尚未確認撤單，剩餘股數仍圈存。自動重試尚未確認，請立即至券商核對後按「重新查詢並撤單」。";
    EngineEvent ev = make_event("cancel_failed_alert", std::move(p));
    ctx.emit_and_notify(ev); return ev;
}

namespace {

bool cancel_target_matches_order(EngineContext& ctx, const storage::OrderRecord& o,
                                 const broker::BrokerTradeStatus& u, bool require_explicit_identity = false) {
    if (u.unverified_cancel || u.has_fractional_fill || u.filled_qty < o.filled_quantity) return false;
    const bool req_day = !ctx.profile().paper && (require_explicit_identity || true);
    if (!broker_trade_affirmatively_owns_order(ctx, o, u, req_day)) return false;
    const BrokerOrderMatch m = match_broker_order(ctx, u);
    return !m.ambiguous && !m.date_contradiction && m.order && m.order->id == o.id;
}

// An empty attempt means the transport was never reached. Once it returns,
// preserve its exact result even if a later ledger operation throws.
CancelResult request_cancel_impl(EngineContext& ctx, const std::string& order_id, const std::string& reason,
                                 std::optional<broker::CancelDispatchState>& attempt, bool force_through_price_conflict = false) {
    CancelResult r;
    append(r.events, sync_broker_orders(ctx, false, false, nullptr, false));  // settle anything already filled first
    auto rec = find_cancel_order(ctx, order_id);
    if (!rec) return r;
    if (rec->status == OrderStatus::Cancelled || rec->status == OrderStatus::Expired) {
        r.confirmed = true;
        return r;
    }
    if (rec->status == OrderStatus::Filled || rec->status == OrderStatus::Rejected) return r;
    const bool price_locked = ctx.db().get_kv("price_conflict:" + rec->id).has_value();
    if (price_locked && !force_through_price_conflict && !ctx.kill().latched() &&
        !ctx.kill().is_active(ctx.settings().kill_switch)) {
        // The settlement poll itself may have observed the disputed price before preflight.
        if (!rec->next_cancel_retry_at || rec->cancel_attempts == 0) {
            rec->next_cancel_retry_at = ctx.now_iso();
            // User intent already schedules the retry. A read-only sync is not a cancel RPC.
            if (!rec->user_cancel_requested && rec->cancel_attempts == 0) ++rec->cancel_attempts;
            ctx.db().save_order(*rec);
        }
        r.pending = true;
        return r;
    }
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
    // H05 + R7-06: if this order has identity conflict OR shares a broker_order_id with multiple local orders,
    // NEVER send a blind cancel unless fresh broker lookup UNIQUELY resolves to this exact local order!
    const bool has_id_conflict = ctx.db().get_kv("identity_conflict:" + rec->id).has_value();
    const bool multi_broker_id = !rec->broker_order_id.empty() &&
                                 ctx.db().list_orders_by_broker_id(rec->broker_order_id).size() > 1U;
    if ((has_id_conflict || multi_broker_id) && !ctx.profile().paper) {
        std::optional<broker::BrokerTradeStatus> fresh_st;
        try { fresh_st = ctx.broker().get_order_status_with_hint(rec->broker_order_id, make_cancel_hint(*rec)); } catch (const std::exception&) {}
        const bool verified_match = fresh_st && cancel_target_matches_order(ctx, *rec, *fresh_st, true);
        if (!verified_match) {
            rec->cancel_attempts += 1;  // R11-09: persist attempt count & backoff schedule for ALL transient timeouts!
            rec->last_cancel_error = fresh_st
                ? "偵測到券商委託標的／方向／股數與本機不符或存在重複委託編號歧義，為避免誤撤其他委託已中止自動撤單，請至券商 App 人工核對"
                : "券商委託身分查詢暫時逾時或無法確認，系統已保留撤單意圖並將於下個週期自動重試驗證與補撤";
            if (!fresh_st) rec->next_cancel_retry_at = compute_cancel_retry_iso(ctx, rec->cancel_attempts);
            rec->updated_at = ctx.now_iso();
            ctx.db().save_order(*rec);
            if (auto ev = maybe_emit_cancel_failed_alert(ctx, *rec, *rec->last_cancel_error)) r.events.push_back(*ev);
            r.failed = true; r.pending = !fresh_st;
            return r;
        }
        if (has_id_conflict) ctx.db().delete_kv("identity_conflict:" + rec->id);
    }
    const bool keep_quarantine = outstanding_evidence(ctx, *rec) ||
        (rec->status == OrderStatus::NeedsReview && has_id_conflict);
    ctx.db().atomic([&] {
        set_status(*rec, keep_quarantine ? OrderStatus::NeedsReview : OrderStatus::CancelPending);
        rec->cancel_attempts += 1;
        const std::int64_t exp = std::clamp<std::int64_t>(rec->cancel_attempts - 1, 0, 5);
        const std::int64_t delay_ms = std::max<std::int64_t>(30'000, std::min<std::int64_t>(15 * (std::int64_t{1} << exp), 300) * core::kMsPerSecond);
        rec->next_cancel_retry_at = core::format_iso_utc(ctx.now_ms() + delay_ms);
        rec->updated_at = ctx.now_iso();
        rec->note = rec->note.empty() ? "請求撤單：" + reason : rec->note + " | 請求撤單：" + reason;
        ctx.db().save_order(*rec);
        set_bot_leg_status(ctx, *rec, keep_quarantine ? LegStatus::Unknown : LegStatus::CancelPending);
    });
    ctx.touch();
    const broker::BrokerCancelOutcome co = safe_cancel(ctx, rec->broker_order_id, *rec, force_through_price_conflict);
    const bool ok = co.ok;
    const std::string& msg = co.message;
    // R12-16: derive dispatch status strictly from transport evidence (Unsent local refusals stay false!).
    attempt = co.dispatch;
    r.set_dispatch(co.dispatch);
    if (!ok) {
        log_event(core::LogLevel::Warn, "cancel_not_confirmed", {{"order_id", rec->id}, {"message", msg}});
        rec->last_cancel_error = clip_cancel_error(msg.empty() ? "券商拒絕撤單請求" : msg);
        rec->next_cancel_retry_at = compute_cancel_retry_iso(ctx, rec->cancel_attempts);
    } else {
        // P1-01 + P1-02: keep a 30s cooldown so OCO/trailing/recovery never storm while awaiting exchange ack,
        // and allow closed-loop retry if fresh broker sync still proves the order is live after 30s.
        rec->last_cancel_error.reset();
        rec->next_cancel_retry_at = core::format_iso_utc(ctx.now_ms() + 30'000);
    }
    rec->updated_at = ctx.now_iso();
    const bool conflict = record_cancel_evidence(ctx, *rec, co, r.events);
    if (conflict) {
        r.failed = r.pending = true;
        ctx.touch();
        return r;
    }
    if (rec->status == OrderStatus::Cancelled) {
        // A confirmed remainder is final. Leave any disputed fill for an independent poll.
        r.confirmed = true;
        return r;
    }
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
std::optional<CancelResult> kill_cancel_one(EngineContext& ctx, const storage::OrderRecord& o, KillSweep& sw, std::string& error,
                                              broker::CancelDispatchState& dispatch) {
    std::optional<broker::CancelDispatchState> attempt;
    std::string why = sw.ledger_error;
    if (!sw.ledger_busy) {
        try {
            auto result = request_cancel_impl(ctx, o.id, sw.reason, attempt, /*force_through_price_conflict=*/true);
            dispatch = result.dispatch;
            return result;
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
    if (attempt) {
        dispatch = *attempt;
        error = "撤單流程異常，" + cancel_dispatch_message(dispatch) +
                "。帳本更新失敗，無法確認圈存或自動重試狀態" + check;
        return std::nullopt;
    }
    if (o.broker_order_id.empty()) {
        error = "撤單流程異常，尚無委託單號，未送出撤單。無法確認自動重試狀態" + check;
        return std::nullopt;
    }
    if (!prof.paper) {
        bool target_ok = false;
        try {
            const bool has_conflict = ctx.db().get_kv("identity_conflict:" + o.id).has_value();
            const bool multi_id = ctx.db().list_orders_by_broker_id(o.broker_order_id).size() > 1U;
            if (!has_conflict && !multi_id) {
                target_ok = true;
            } else if (const auto fresh_st = ctx.broker().get_order_status_with_hint(o.broker_order_id, make_cancel_hint(o))) {
                target_ok = cancel_target_matches_order(ctx, o, *fresh_st, true);
            }
        } catch (const std::exception&) {
            target_ok = false;
        }
        if (!target_ok) {
            error = "撤單流程異常，無法確認委託身分，未送出撤單。無法確認自動重試狀態" + check;
            return std::nullopt;
        }
    }
    const broker::BrokerCancelOutcome co = safe_cancel(ctx, o.broker_order_id, o, true);
    log_event(co.ok ? core::LogLevel::Warn : core::LogLevel::Error, "kill_direct_cancel",
              {{"order_id", o.id}, {"broker_order_id", o.broker_order_id}, {"ok", co.ok},
               {"dispatched", co.dispatch == broker::CancelDispatchState::Dispatched}, {"message", co.message}});
    dispatch = co.dispatch;
    const std::string disp_zh = dispatch == broker::CancelDispatchState::Dispatched
                                    ? "已直接向" + std::string(prof.broker_zh()) + "送出撤單"
                                    : cancel_dispatch_message(dispatch);
    error = "撤單流程異常，" + disp_zh + "。帳本未記錄撤單結果，無法確認圈存或自動重試狀態" + check;
    return std::nullopt;
}

}  // namespace

CancelResult request_cancel_order(EngineContext& ctx, const std::string& order_id, const std::string& reason,
                                  bool force_through_price_conflict) {
    std::optional<broker::CancelDispatchState> attempt;
    try {
        return request_cancel_impl(ctx, order_id, reason, attempt, force_through_price_conflict);
    } catch (const std::exception& e) {
        if (!attempt) throw;
        log_event(core::LogLevel::Error, "cancel_ledger_failed", {{"order_id", order_id}, {"error", std::string(e.what())}});
        CancelResult r;
        r.set_dispatch(*attempt);
        r.failed = r.pending = r.ledger_update_failed = true;
        return r;
    }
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
    if (bot->classic_grid) {
        const auto& levels = bot->classic_grid->levels;
        if (leg_index < 0 || static_cast<std::size_t>(leg_index) >= levels.size() ||
            levels[static_cast<std::size_t>(leg_index)].index != leg_index) return std::nullopt;
        ctx.db().set_kv(classic_level_hold_key(*bot, leg_index), hold, ctx.now_iso());
        return hold;
    }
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
    // R11-14: multi-row date+identity ownership matching in Kill Switch screening (never let yesterday's terminal row hide today!).
    std::map<std::string, std::vector<broker::BrokerTradeStatus>> upd_multi;
    bool poll_ok = false;
    try {
        if (ctx.broker().is_healthy()) {
            std::vector<std::string> ids;
            for (const auto& o : nr) ids.push_back(o.broker_order_id);
            upd_multi = ctx.broker().sync_open_orders_multi(ids, true);
            poll_ok = ctx.broker().is_healthy();
        }
    } catch (const std::exception&) { poll_ok = false; }
    const std::string today = ctx.session().et_date_str;
    for (auto& o : nr) {
        const auto it = poll_ok ? upd_multi.find(o.broker_order_id) : upd_multi.end();
        const broker::BrokerTradeStatus* matched_st = nullptr;
        int match_cnt = 0;
        if (it != upd_multi.end()) {
            for (const auto& cand : it->second) {
                // R12-03: ALWAYS require affirmative proven exchange day + symbol/action/qty before suppressing Kill Switch!
                if (cancel_target_matches_order(ctx, o, cand, true)) { matched_st = &cand; ++match_cnt; }
            }
        }
        if (match_cnt == 1 && matched_st != nullptr && !matched_st->identity_conflict && !matched_st->unverified_cancel &&
            broker::is_terminal(matched_st->status)) continue;
        const std::string ord_et = o.effective_et_date.value_or(o.submitted_et_date.value_or(""));
        if (match_cnt == 0 && poll_ok && !ctx.broker().has_incomplete_batch() && !ord_et.empty() && !today.empty() && ord_et < today) {
            if (unverifiable != nullptr) {
                unverifiable->push_back(Json{{"order_id", o.broker_order_id}, {"symbol", o.symbol},
                                             {"status", std::string(core::to_string(o.status))}, {"et_date", ord_et},
                                             {"cancel_dispatch_state", "unsent"}, {"cancel_dispatched", false},
                                             {"cancel_outcome_unknown", false},
                                             {"reason", "券商清單查無前日委託，尚未解除圈存。本次未自動撤單，請核對券商掛單與成交。"}});
            }
            continue;
        }
        seen.insert(o.id); out.push_back(std::move(o));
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
        add_cancel_dispatch(f, broker::CancelDispatchState::Unsent);
        f["error"] = clip_cancel_error(std::string("無法完整讀取在途委託，可能仍有掛單與圈存。無法確認自動重試狀態，請立即至") +
                                       std::string(ctx.profile().broker_check_hint()) + "確認");
        failed.push_back(std::move(f));
    }
    for (const auto& c : corrupt_orders) {
        log_event(core::LogLevel::Error, "kill_corrupt_order_row",
                  {{"order_id", c.id}, {"symbol", c.label}, {"status", c.status}, {"error", c.error}});
        Json f = Json::object();
        f["order_id"] = c.id;
        f["status"] = c.status.empty() ? "unknown" : c.status;
        add_cancel_dispatch(f, broker::CancelDispatchState::Unsent);
        f["error"] = clip_cancel_error("委託資料損毀，無法確認圈存或自動撤單，請立即至" +
                                       std::string(ctx.profile().broker_check_hint()) + "確認是否仍有掛單");
        failed.push_back(std::move(f));
    }
    Json dispatch_details = Json::array();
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
        auto dispatch = broker::CancelDispatchState::Unsent;
        const auto attempt = kill_cancel_one(ctx, o, sw, sweep_error, dispatch);
        Json detail{{"order_id", label}, {"local_order_id", o.id}};
        add_cancel_dispatch(detail, dispatch);
        dispatch_details.push_back(detail);
        if (!attempt) {  // M4-Fix-2 P1-16: reported as failed, the sweep carries on with the next live order
            Json f = Json::object();
            f["order_id"] = label;
            f["status"] = std::string(core::to_string(o.status));
            add_cancel_dispatch(f, dispatch);
            f["error"] = sweep_error;
            failed.push_back(std::move(f));
            continue;
        }
        const CancelResult& c = *attempt;
        append(events, c.events);
        if (c.confirmed) {
            cancelled.push_back(label);
        } else if (dispatch != broker::CancelDispatchState::Unsent && c.pending && !c.failed) {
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
            add_cancel_dispatch(f, dispatch);
            f["error"] = cancel_dispatch_message(dispatch) + "，未確認撤銷。請立即核對券商掛單、成交與圈存。";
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
    out["cancel_dispatch_details"] = std::move(dispatch_details);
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

void unlock_kill_switch(EngineContext& ctx, std::optional<std::uint64_t> expected_epoch) {
    ctx.kill().release(expected_epoch);
    ctx.touch();
    ctx.emit_and_notify(make_event("kill_switch_released"));
}

std::vector<EngineEvent> cancel_old_cycle_open_orders(EngineContext& ctx, const std::string& bot_id, std::int64_t prev_cycle) {
    std::vector<EngineEvent> evs;
    append(evs, retry_cycle_cancels(ctx, bot_id));
    for (const auto& o : list_cancellable_orders(ctx, bot_id, nullptr)) {
        if (!o.cycle_count || *o.cycle_count <= prev_cycle) {
            append(evs, request_cancel_order(ctx, o.id, "第 " + std::to_string(prev_cycle) + " 輪已清倉換輪，自動撤銷舊輪未結委託").events);
        }
    }
    return evs;
}

std::vector<EngineEvent> retry_stuck_cancels(EngineContext& ctx, const std::map<std::string, broker::BrokerTradeStatus>& updates) {
    std::map<std::string, std::vector<broker::BrokerTradeStatus>> multi;
    for (const auto& [k, v] : updates) multi[k].push_back(v);
    return retry_stuck_cancels_multi(ctx, multi);
}

std::vector<EngineEvent> retry_stuck_cancels_multi(
    EngineContext& ctx, const std::map<std::string, std::vector<broker::BrokerTradeStatus>>& updates_multi) {
    std::vector<EngineEvent> evs;
    if (ctx.profile().paper || !ctx.broker().is_healthy()) return evs;
    const std::int64_t now = ctx.now_ms();
    bool kill_active = ctx.kill().latched();
    if (!kill_active) {
        try { kill_active = ctx.kill().is_active(ctx.settings().kill_switch); } catch (const std::exception&) { kill_active = true; }
    }
    std::vector<storage::OrderRecord> candidates;
    for (auto& o : ctx.db().list_open_orders_safe().valid) {
        // R10-08 + R11-09: retry user/kill cancels AND engine-initiated cancels that hit transient pre-cancel timeout!
        if (o.status == OrderStatus::CancelPending ||
            ((o.status == OrderStatus::Submitted || o.status == OrderStatus::PartiallyFilled) &&
             (o.user_cancel_requested || kill_active || (o.cancel_attempts > 0 && o.next_cancel_retry_at.has_value())))) {
            candidates.push_back(std::move(o));
        }
    }
    for (auto& o : ctx.db().list_needs_review_orders_safe().valid) {
        if (o.broker_order_id.empty() || o.filled_quantity >= o.quantity) continue;
        const bool cancel_intended = kill_active || o.user_cancel_requested || o.cancel_attempts > 0 ||
                                     o.closure_cancel_date.has_value() || o.mkt_reprice_requested;
        if (!cancel_intended || !outstanding_evidence(ctx, o)) continue;
        candidates.push_back(std::move(o));
    }
    for (auto& o : candidates) {
        // Persisted user intent schedules a retry, but only a kill may bypass corroboration on a background poll.
        if (!kill_active && ctx.db().get_kv("price_conflict:" + o.id)) continue;
        if (o.broker_order_id.empty() || order_session_closed(ctx, o)) continue;
        const auto it = updates_multi.find(o.broker_order_id);
        if (it == updates_multi.end()) continue;
        const bool has_ic = ctx.db().get_kv("identity_conflict:" + o.id).has_value();
        const bool multi_id = has_ic || ctx.db().list_orders_by_broker_id(o.broker_order_id).size() > 1U || it->second.size() > 1U;
        const broker::BrokerTradeStatus* matched_st = nullptr;
        int match_cnt = 0;
        for (const auto& cand : it->second) {
            if (!cancel_target_matches_order(ctx, o, cand, multi_id)) continue;
            matched_st = &cand; ++match_cnt;
        }
        if (match_cnt != 1 || matched_st == nullptr) continue;
        // Resolve ownership before testing the exception. A competing terminal row
        // must not turn an ambiguous id into a single eligible price dispute.
        if (!is_affirmatively_working_trade(*matched_st, kill_active)) continue;
        if (!kill_active && conflicting_booked_price(o, *matched_st)) continue;
        if (matched_st->price_conflict &&
            Ratio::from_units(matched_st->filled_qty.count()) < cancel_fill_floor(ctx, o)) continue;
        bool due = true;
        if (o.next_cancel_retry_at) {
            const auto t = core::parse_iso8601_utc_ms(*o.next_cancel_retry_at, core::NaiveTz::Utc);
            due = !t || now >= *t;
        } else if (o.updated_at && o.status == OrderStatus::CancelPending) {
            const auto t = core::parse_iso8601_utc_ms(*o.updated_at, core::NaiveTz::Utc);
            due = !t || now - *t >= 30'000;
        }
        if (!due) continue;
        if (has_ic) ctx.db().delete_kv("identity_conflict:" + o.id);
        o.cancel_attempts += 1;
        const std::int64_t pre_exp = std::clamp<std::int64_t>(o.cancel_attempts - 1, 0, 5);
        const std::int64_t pre_delay = std::max<std::int64_t>(30'000, std::min<std::int64_t>(15 * (std::int64_t{1} << pre_exp), 300) * core::kMsPerSecond);
        o.next_cancel_retry_at = core::format_iso_utc(ctx.now_ms() + pre_delay);
        o.updated_at = ctx.now_iso();
        if (outstanding_evidence(ctx, o)) {
            set_status(o, OrderStatus::NeedsReview);
            set_bot_leg_status(ctx, o, LegStatus::Unknown);
        } else if ((o.status == OrderStatus::Submitted || o.status == OrderStatus::PartiallyFilled) &&
                   core::can_transition(o.status, OrderStatus::CancelPending)) {
            set_status(o, OrderStatus::CancelPending); set_bot_leg_status(ctx, o, LegStatus::CancelPending);
        }
        ctx.db().save_order(o);
        const auto co = safe_cancel(ctx, o.broker_order_id, o, kill_active);
        const bool ok = co.ok;
        const std::string& msg = co.message;
        if (ok) {
            o.last_cancel_error.reset();
            o.next_cancel_retry_at = o.cancel_attempts >= 3 ? compute_cancel_retry_iso(ctx, o.cancel_attempts)
                                                            : core::format_iso_utc(ctx.now_ms() + 30'000);
        } else {
            o.last_cancel_error = clip_cancel_error(msg.empty() ? "撤單重試失敗" : msg);
            o.next_cancel_retry_at = compute_cancel_retry_iso(ctx, o.cancel_attempts);
        }
        o.updated_at = ctx.now_iso();
        if (record_cancel_evidence(ctx, o, co, evs) || o.status == OrderStatus::Cancelled) continue;
        if (!ok) {
            if (auto ev = maybe_emit_cancel_failed_alert(ctx, o, msg.empty() ? "背景撤單重試失敗" : msg)) evs.push_back(*ev);
        } else if (o.cancel_attempts >= 3) {
            if (auto ev = maybe_emit_cancel_failed_alert(ctx, o, "已多次送出撤單但券商仍回報掛單中，系統將持續退避重試並請留意券商端狀態"))
                evs.push_back(*ev);
        }
    }
    return evs;
}

}  // namespace gt::engine
