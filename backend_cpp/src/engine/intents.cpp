// GridTrader route C - M4-B P1 order intents (see intents.hpp).
#include "engine/intents.hpp"
#include "engine/working_evidence.hpp"
#include "engine/position_protections.hpp"

#include "core/text.hpp"
#include "engine/bot_rules.hpp"
#include "engine/cash_gate.hpp"
#include "engine/close_out.hpp"
#include "engine/typhoon.hpp"
#include "engine/tw_schedule.hpp"
#include "market/calendar_nyse.hpp"
#include "market/session_tw.hpp"
#include "market/session_us.hpp"
#include "storage/codec_comp.hpp"

#include <algorithm>
#include <map>

namespace gt::engine {
namespace {

using storage::QueuedCompensationOrder;

std::string mmdd(const core::CivilDate& d) {
    const std::string iso = core::to_iso(d);
    return iso.substr(5, 2) + "/" + iso.substr(8, 2);
}

core::CivilDate market_today(EngineContext& ctx) {
    return ctx.market() == core::Market::TW ? core::to_taipei(ctx.now_ms()).local.date : core::to_new_york(ctx.now_ms()).local.date;
}

std::string act_zh(core::Action a) { return a == core::Action::Buy ? "買進" : "賣出"; }

bool manual_leg(const storage::OrderRecord& o) {
    // P0-2: custom-ETF and ETF-bot basket legs MUST NEVER roll into single-stock manual compensation rows
    if (o.custom_etf_id || o.etf_basket_id) return false;
    if (o.bot_name && *o.bot_name == "持倉止盈止損") return false;
    if (o.idempotency_key && o.idempotency_key->rfind("pprot:", 0) == 0) return false;
    if (o.comp_id && o.comp_id->rfind("comp-pprot-", 0) == 0) return false;
    // CR-P0-01: negative leg_index (-1 initial buy, -2 TP, -3 SL) are ClassicGrid automatic orders; never roll as manual intents.
    if (o.leg_index < 0) return false;
    return o.leg_type == storage::LegType::Spot || o.leg_type == storage::LegType::ManualBot;
}

EngineEvent rolled_event(EngineContext& ctx, const QueuedCompensationOrder& c, const std::string& symbol, const std::string& reason,
                         bool emit_now = true) {
    Json p = Json::object();
    p["compensation"] = storage::codec::encode_comp(c);
    p["symbol"] = symbol;
    p["reason"] = reason;
    EngineEvent ev = make_event("manual_intent_rolled", std::move(p));
    if (emit_now) ctx.emit(ev);
    return ev;
}

QueuedCompensationOrder fresh_intent(const storage::OrderRecord& o, const std::string& id, Shares rem, const std::string& origin) {
    QueuedCompensationOrder c;
    c.id = id;
    c.source = o.leg_type == storage::LegType::Spot ? storage::CompSource::Spot : storage::CompSource::Bot;
    c.bot_id = o.bot_id;
    c.bot_name = o.bot_name;
    c.symbol = o.symbol;
    c.action = o.action;
    c.order_type = storage::OrderKind::Lmt;
    c.leg_type = *o.leg_type;
    c.leg_index = o.leg_index;
    c.cycle_count = o.cycle_count;
    c.quantity = rem;
    c.original_trigger_price = o.limit_price;
    if (o.action == core::Action::Buy) c.max_buy_limit_price = o.limit_price;
    if (o.action == core::Action::Sell) c.min_sell_floor_price = o.limit_price;
    c.tif = o.tif;
    c.intent_max_days = kManualIntentMaxDays;
    c.intent_origin_date = origin;
    return c;
}

// V-P1-07: keep rolled BUY compensation budget_cap_usd proportional to the remaining quantity so partial fills
// and split-leg rolls never leak 2x-10x cash reservations.
void rescale_rolled_budget_cap(EngineContext& ctx, QueuedCompensationOrder& item, const storage::OrderRecord& order,
                               const std::optional<QueuedCompensationOrder>& comp, Shares rem, bool is_best_open) {
    if (item.action != core::Action::Buy) return;
    if (!comp || !comp->budget_cap_usd.is_positive()) return;
    if (!is_best_open) {
        const Px lim = item.max_buy_limit_price.value_or(order.limit_price);
        if (lim.is_positive()) {
            const storage::AppSettings s = ctx.settings();
            item.budget_cap_usd = buy_cash_reserve_net(ctx, rem, lim, item.symbol, {}, s);
            return;
        }
    }
    const std::int64_t orig_q = std::max<std::int64_t>({comp->quantity.count(), order.quantity.count(), rem.count(), 1});
    item.budget_cap_usd = mul_frac_2dp(comp->budget_cap_usd, rem.count(), orig_q);
}

}  // namespace

std::string_view to_string(IntentState s) noexcept {
    switch (s) {
        case IntentState::Pending: return "pending";
        case IntentState::Active: return "active";
        case IntentState::PartiallyFilled: return "partially_filled";
        case IntentState::Filled: return "filled";
        case IntentState::Cancelled: return "cancelled";
        case IntentState::Expired: return "expired";
        case IntentState::NeedsReview: return "needs_review";
    }
    return "pending";
}

Json IntentView::to_json() const {
    Json j = Json::object();
    j["intent_id"] = intent_id;
    j["symbol"] = symbol;
    j["action"] = std::string(core::to_string(action));
    j["state"] = std::string(to_string(state));
    j["days_used"] = days_used;
    j["max_days"] = max_days;
    j["target_date"] = target_date ? Json(*target_date) : Json();
    j["requested_quantity"] = requested.count();
    j["filled_quantity"] = filled.count();
    j["user_cancel_requested"] = user_cancel_requested;
    j["comp_ids"] = comp_ids;
    j["order_ids"] = order_ids;
    return j;
}

bool is_real_trading_day(EngineContext& ctx, const core::CivilDate& d) {
    if (ctx.market() == core::Market::TW) return ctx.calendar()->is_trading_day(d) && !is_observed_closure(ctx, d);
    return market::is_nyse_trading_day(d);
}

core::CivilDate next_real_trading_date(EngineContext& ctx, const core::CivilDate& after) {
    core::CivilDate d = core::add_days(after, 1);
    for (int i = 0; i < 400 && !is_real_trading_day(ctx, d); ++i) d = core::add_days(d, 1);
    return d;
}

std::int64_t count_trading_days(EngineContext& ctx, const std::string& start_iso, const std::string& end_iso_exclusive) {
    const auto s = core::parse_iso_date(start_iso.substr(0, 10));
    const auto e = core::parse_iso_date(end_iso_exclusive.substr(0, 10));
    if (!s || !e) return 0;
    std::int64_t n = 0;
    for (core::CivilDate d = *s; d < *e && n < 400; d = core::add_days(d, 1)) {
        if (is_real_trading_day(ctx, d)) ++n;
    }
    return n;
}

EngineEvent expire_manual_intent(EngineContext& ctx, QueuedCompensationOrder& item, bool emit_now) {
    comp_transition(item, core::CompStatus::ExpiredUnfilled);
    item.resolution_note = "手動委託意圖已達 " + std::to_string(item.intent_max_days) + " 個真實交易日有效期上限仍未成交，自動過期（未再送出新委託）";
    item.resolved_at = ctx.now_iso();
    ctx.db().save_compensation_order(item, ctx.now_iso());
    ctx.touch();
    Json p = Json::object();
    p["item"] = storage::codec::encode_comp(item);
    p["symbol"] = item.symbol;
    p["reason"] = item.resolution_note;
    EngineEvent ev = make_event("manual_intent_expired", std::move(p));
    if (emit_now) ctx.emit_and_notify(ev);
    return ev;
}

std::optional<EngineEvent> roll_comp_forward(EngineContext& ctx, QueuedCompensationOrder& item, const market::MarketSessionInfo& session) {
    const std::string today(core::text::py_strip(session.et_date_str));
    const std::string tgt(core::text::py_strip(item.target_et_date.value_or("")));
    if (today.empty() || tgt.empty() || tgt >= today) return std::nullopt;
    const std::int64_t passed = count_trading_days(ctx, tgt, today);
    if (item.intent_max_days > 0) {
        item.intent_days_used += passed;
        if (item.intent_days_used >= item.intent_max_days) return expire_manual_intent(ctx, item);
    }
    const std::string nt = market::target_trading_date_for_session(session, ctx.market());
    item.target_et_date = nt.empty() ? today : nt;
    item.scheduled_open_tw = ctx.profile().tw()
        ? tw_scheduled_open_for_date(market_today(ctx), *item.target_et_date, tw_comp_open_time(item))
        : session.next_rth_exec_tw;
    item.rested_et_date.reset();
    item.rested_during_real_rth = false;
    ctx.db().save_compensation_order(item, ctx.now_iso());
    ctx.touch();
    return std::nullopt;
}

std::optional<EngineEvent> on_order_session_expired(EngineContext& ctx, storage::OrderRecord& order, bool emit_now) {
    if ((order.status != core::OrderStatus::Expired && order.status != core::OrderStatus::Cancelled) ||
        outstanding_evidence(ctx, order)) return std::nullopt;
    // V-P1-03: never roll manual intents into tomorrow while Kill Switch is active
    if (ctx.kill().latched() || ctx.kill().is_active()) return std::nullopt;
    const Shares rem = remaining(order);
    if (!rem.is_positive() || order.order_type != storage::OrderKind::Lmt) return std::nullopt;
    if (order.tif != storage::TifType::Rod && order.tif != storage::TifType::Day) return std::nullopt;
    if (!manual_leg(order)) return std::nullopt;
    if (order.user_cancel_requested) return std::nullopt;   // red-team P1-11: the user ended the intent
    if (order.intent_closure_rolled) return std::nullopt;  // red-team P2-1: a closure already re-queued it
    if (order.closure_cancel_date) return roll_closure_cancelled_order(ctx, order);
    const auto comp = order.comp_id ? ctx.db().get_compensation_order(*order.comp_id) : std::nullopt;
    if (comp && comp->status == core::CompStatus::CancelledUser) return std::nullopt;
    if (order.leg_type == storage::LegType::ManualBot) {
        const auto bot = ctx.db().get_bot(order.bot_id.value_or(""));
        if (!bot || bot->is_paused || (order.action == core::Action::Buy && bot->buy_paused)) return std::nullopt;
        // CR-P0-01: ClassicGrid orders are re-evaluated dynamically each session; never roll into manual compensation rows.
        if (bot->strategy_type == storage::StrategyType::ClassicGrid) return std::nullopt;
        // D04-P1-4: never roll an expired ManualBot order from an earlier cycle into the new cycle
        if (order.cycle_count && *order.cycle_count != bot->cycle_count) return std::nullopt;
    }
    const std::string cur(ctx.profile().cur());
    const std::string intent_id = comp ? comp->intent_id.value_or(comp->id) : "intent-" + order.id;
    const std::int64_t days_used = (comp ? comp->intent_days_used : 0) + 1;
    const std::int64_t max_days = (comp && comp->intent_max_days > 0) ? comp->intent_max_days : kManualIntentMaxDays;
    std::string new_id = intent_id + "-d" + std::to_string(days_used);
    if (auto existing = ctx.db().get_compensation_order(new_id)) {
        // red-team P1-8: the whole-lot and odd-lot legs of ONE intent share `{intent_id}-dN`
        const auto& ids = existing->rolled_order_ids;
        if (std::find(ids.begin(), ids.end(), order.id) != ids.end()) return std::nullopt;
        // P1-7: if the user already cancelled or the rolled intent expired, NEVER resurrect it for a second split leg!
        if (existing->status == core::CompStatus::CancelledUser || existing->status == core::CompStatus::ExpiredUnfilled ||
            existing->status == core::CompStatus::CancelledGapChase || existing->status == core::CompStatus::CancelledGapDrop) {
            return std::nullopt;
        }
        if (existing->status == core::CompStatus::Queued) {
            const Shares prev_q = existing->quantity;
            existing->quantity = prev_q + rem;
            existing->rolled_order_ids.push_back(order.id);
            const bool is_best_open_roll = existing->cap_mode == storage::CapMode::BestOpen;
            // V-P1-07: update budget_cap_usd when a second split leg merges into the rolled row
            if (order.action == core::Action::Buy &&
                (existing->budget_cap_usd.is_positive() || (comp && comp->budget_cap_usd.is_positive()))) {
                if (!is_best_open_roll && existing->max_buy_limit_price && existing->max_buy_limit_price->is_positive()) {
                    const storage::AppSettings s = ctx.settings();
                    existing->budget_cap_usd = buy_cash_reserve_net(ctx, existing->quantity, *existing->max_buy_limit_price,
                                                                    order.symbol, {}, s);
                } else if (comp && comp->budget_cap_usd.is_positive()) {
                    const std::int64_t orig_q = std::max<std::int64_t>({comp->quantity.count(), order.quantity.count(), rem.count(), 1});
                    const Money add_cap = mul_frac_2dp(comp->budget_cap_usd, rem.count(), orig_q);
                    existing->budget_cap_usd = r2(existing->budget_cap_usd + add_cap);
                } else if (prev_q.is_positive()) {
                    existing->budget_cap_usd = mul_frac_2dp(existing->budget_cap_usd, existing->quantity.count(), prev_q.count());
                }
            }
            existing->reason =
                is_best_open_roll
                    ? ("手動" + act_zh(order.action) + "開盤市價單當日未成交（" + (ctx.profile().tw() ? "整股＋零股" : "") + "合計剩 " +
                       fmt_qty(existing->quantity) + " 股），次一交易日開盤續以當時最佳價成交（第 " + std::to_string(days_used + 1) + "/" +
                       std::to_string(max_days) + " 個交易日）")
                    : ("手動" + act_zh(order.action) + "限價 " + cur + fmt2(order.limit_price) + " 當日未成交（" +
                       (ctx.profile().tw() ? "整股＋零股" : "") + "合計剩 " + fmt_qty(existing->quantity) + " 股），自動續掛第 " +
                       std::to_string(days_used + 1) + "/" + std::to_string(max_days) + " 個交易日");
            ctx.db().save_compensation_order(*existing, ctx.now_iso());
            ctx.touch();
            return rolled_event(ctx, *existing, order.symbol, existing->reason, emit_now);
        }
        new_id += "-" + order.id;  // already sent / finished: this leg rolls into its own sibling row
        if (ctx.db().get_compensation_order(new_id)) return std::nullopt;
    }
    const std::string raw_d = order.effective_et_date.value_or(order.submitted_et_date.value_or(""));
    const auto parsed = raw_d.size() >= 10 ? core::parse_iso_date(raw_d.substr(0, 10)) : std::nullopt;
    const core::CivilDate sess_d = parsed ? *parsed : market_today(ctx);
    const core::CivilDate next_d = next_real_trading_date(ctx, sess_d);
    const bool is_best_open = comp && comp->cap_mode == storage::CapMode::BestOpen;
    QueuedCompensationOrder item = comp ? *comp : fresh_intent(order, new_id, rem, core::to_iso(sess_d));
    item.id = new_id;
    item.quantity = rem;
    item.planned_exec_qty.reset();
    item.status = core::CompStatus::Queued;  // a NEW row of the intent (never a transition of the old one)
    if (is_best_open) {
        item.order_type = storage::OrderKind::Mkt;
        item.cap_mode = storage::CapMode::BestOpen;
        item.max_buy_limit_price.reset();
        item.min_sell_floor_price.reset();
    }
    rescale_rolled_budget_cap(ctx, item, order, comp, rem, is_best_open);
    item.intent_id = intent_id;
    item.intent_days_used = days_used;
    item.intent_max_days = max_days;
    if (!item.intent_origin_date) item.intent_origin_date = core::to_iso(sess_d);
    item.target_et_date = core::to_iso(next_d);
    // Retain the dated receipt for a future session. Late expiry recovery can target today.
    item.scheduled_open_tw = scheduled_open(item, ctx.profile().tw(), ctx.now_ms(), mmdd(next_d) + " 開盤", TwOpenDate::MonthDay);
    item.cash_deferred = false;
    item.rested_et_date.reset();
    item.rested_during_real_rth = false;
    item.wait_code = is_best_open ? "market_closed" : "gap_wait";
    item.reason = is_best_open
                      ? ("手動" + act_zh(order.action) + "開盤市價單當日未成交（剩 " + fmt_qty(rem) + " 股），次一交易日開盤續以當時最佳價成交（第 " +
                         std::to_string(days_used + 1) + "/" + std::to_string(max_days) + " 個交易日）")
                      : ("手動" + act_zh(order.action) + "限價 " + cur + fmt2(order.limit_price) + " 當日未成交（剩 " + fmt_qty(rem) + " 股），自動續掛第 " +
                         std::to_string(days_used + 1) + "/" + std::to_string(max_days) + " 個交易日");
    item.resolution_note.clear();
    item.next_retry_at.reset();
    item.retry_count = 0;
    item.rolled_order_ids = {order.id};
    item.created_at = ctx.now_iso();
    item.resolved_at.reset();
    if (days_used >= max_days) return expire_manual_intent(ctx, item, emit_now);
    ctx.db().save_compensation_order(item, ctx.now_iso());
    ctx.touch();
    return rolled_event(ctx, item, order.symbol, item.reason, emit_now);
}

std::optional<EngineEvent> roll_closure_cancelled_order(EngineContext& ctx, storage::OrderRecord& o) {
    if (o.status != core::OrderStatus::Cancelled || outstanding_evidence(ctx, o)) return std::nullopt;
    const Shares rem = remaining(o);
    if (!o.closure_cancel_date || o.intent_closure_rolled || o.user_cancel_requested || !rem.is_positive() ||
        o.order_type != storage::OrderKind::Lmt || !manual_leg(o)) {
        return std::nullopt;
    }
    if (o.leg_type == storage::LegType::ManualBot && o.bot_id) {
        const auto bot = ctx.db().get_bot(*o.bot_id);
        if (!bot || bot->strategy_type == storage::StrategyType::ClassicGrid) return std::nullopt;
    }
    const auto day = core::parse_iso_date(o.closure_cancel_date->substr(0, 10));
    if (!day) return std::nullopt;
    const auto now_tw = core::to_taipei(ctx.now_ms()).local;
    const bool still_closed = is_observed_closure(ctx, *day);
    const bool same_day_open = !still_closed && now_tw.date == *day && now_tw.time < core::CivilTime{13, 30, 0, 0};
    const core::CivilDate target = same_day_open ? *day : next_tw_trading_date(ctx, *day);
    const auto comp = o.comp_id ? ctx.db().get_compensation_order(*o.comp_id) : std::nullopt;
    const std::string intent_id = comp ? comp->intent_id.value_or(comp->id) : "intent-" + o.id;
    const std::string ymd = core::to_iso(*day);
    const std::string new_id = intent_id + "-c" + ymd.substr(0, 4) + ymd.substr(5, 2) + ymd.substr(8, 2) + "-" + o.id;
    const std::string cur(ctx.profile().cur());
    if (!ctx.db().get_compensation_order(new_id)) {
        QueuedCompensationOrder item = comp ? *comp : fresh_intent(o, new_id, rem, ymd);
        item.id = new_id;
        item.intent_id = intent_id;
        item.quantity = rem;
        item.planned_exec_qty.reset();
        item.status = core::CompStatus::Queued;  // new row
        item.target_et_date = core::to_iso(target);
        item.scheduled_open_tw = scheduled_open(item, true, ctx.now_ms(), {}) +
            (target != *day ? "（休市順延）" : "（撤銷誤判休市）");
        item.wait_code = "market_closed";
        item.max_buy_limit_price = o.action == core::Action::Buy ? std::optional<Px>(o.limit_price) : std::nullopt;
        item.min_sell_floor_price = o.action == core::Action::Sell ? std::optional<Px>(o.limit_price) : std::nullopt;
        item.cap_mode = storage::CapMode::Fixed;
        rescale_rolled_budget_cap(ctx, item, o, comp, rem, false);
        item.rested_et_date.reset();
        item.rested_during_real_rth = false;
        item.next_retry_at.reset();
        item.retry_count = 0;
        item.rolled_order_ids = {o.id};
        item.reason = "台股 " + ymd + " 臨時休市：手動" + act_zh(o.action) + "限價 " + cur + fmt2(o.limit_price) + " 剩 " + fmt_qty(rem) +
                      " 股原封不動順延至 " + core::to_iso(target);
        item.resolution_note.clear();
        item.created_at = ctx.now_iso();
        item.resolved_at.reset();
        ctx.db().save_compensation_order(item, ctx.now_iso());
        if (target != *day) record_closure_roll(ctx, *day, new_id, ymd, "", core::to_iso(target));
    }
    o.intent_closure_rolled = new_id;
    ctx.db().save_order(o);
    ctx.touch();
    const auto row = ctx.db().get_compensation_order(new_id);
    QueuedCompensationOrder shown;
    shown.id = new_id;
    return rolled_event(ctx, row.value_or(shown), o.symbol,
                        "台股 " + ymd + " 臨時休市撤單：手動委託剩 " + fmt_qty(rem) + " 股順延至 " + core::to_iso(target));
}

bool reservation_target_closed(EngineContext& ctx, const std::optional<std::string>& target) {
    if (!target || target->empty() || ctx.market() != core::Market::TW) return false;
    const auto d = core::parse_iso_date(target->substr(0, std::min<std::size_t>(10, target->size())));
    return d && is_observed_closure(ctx, *d);
}

std::vector<EngineEvent> roll_queued_intents(EngineContext& ctx, const market::MarketSessionInfo& session) {
    std::vector<EngineEvent> evs;
    const auto safe = ctx.db().list_compensation_orders_safe(std::string("queued"));
    if (!safe.corrupt.empty()) {
        log_event(core::LogLevel::Error, "roll_queued_intents_corrupt",
                  {{"corrupt_count", std::to_string(safe.corrupt.size())}});
    }
    for (auto q : safe.valid) {
        if (ctx.profile().tw() && q.target_et_date == session.et_date_str && !session.et_date_str.empty()) {
            const auto label = scheduled_open(q, true, ctx.now_ms(), {});
            if (!q.scheduled_open_tw.starts_with(label)) {
                q.scheduled_open_tw = label;
                ctx.db().save_compensation_order(q, ctx.now_iso());
                ctx.touch();
            }
        }
        if (q.custom_etf_id) continue;  // custom ETF baskets refill across days on their own (A8)
        if (reservation_target_closed(ctx, q.target_et_date)) {
            roll_forward_queued_reservations(ctx, *core::parse_iso_date(q.target_et_date->substr(0, 10)));
            continue;
        }
        if (auto ev = roll_comp_forward(ctx, q, session)) evs.push_back(*ev);
    }
    return evs;
}

std::vector<EngineEvent> sync_intent_orders(EngineContext& ctx) {
    std::vector<EngineEvent> evs;
    // V-P1-03: never resurrect expired manual intents while Kill Switch is active
    if (ctx.kill().latched() || ctx.kill().is_active()) return evs;
    const std::string cutoff = core::format_iso_utc(ctx.now_ms() - 5 * core::kMsPerDay);
    const auto safe_o = ctx.db().list_orders_safe(200);
    if (!safe_o.corrupt.empty()) {
        log_event(core::LogLevel::Error, "sync_intent_orders_corrupt",
                  {{"corrupt_count", std::to_string(safe_o.corrupt.size())}});
    }
    for (auto o : safe_o.valid) {
        if (!manual_leg(o) || o.updated_at.value_or(o.created_at) < cutoff || o.user_cancel_requested) continue;
        std::optional<EngineEvent> ev;
        if (o.status == core::OrderStatus::Cancelled && o.closure_cancel_date && !o.intent_closure_rolled) {
            ev = roll_closure_cancelled_order(ctx, o);  // red-team P2-1: typhoon-day cancel became terminal
        } else if (o.status == core::OrderStatus::Expired && order_session_closed(ctx, o)) {
            // natural end-of-day expiry the engine itself recorded at the close (idempotent per order id).  M4-Fix-1
            // P1-7: a broker-reported Cancelled order is NEVER rolled here - "is the session closed NOW" cannot tell an
            // intraday broker-app cancel from one at the close; process_single_order_update decides that on arrival.
            ev = on_order_session_expired(ctx, o);
        }
        if (ev) evs.push_back(*ev);
    }
    return evs;
}

// ------------------------------------------------------------- M5-Fix P1-C: alive-at-close evidence of an intent order
namespace {

std::string seen_key(const std::string& order_id) { return std::string(kIntentSeenWorkingPrefix) + order_id; }

// The order's own regular-session close (TW 13:30 Taipei; US 16:00 New York or 13:00 on an NYSE early close).
std::optional<std::int64_t> session_close_ms(EngineContext& ctx, const storage::OrderRecord& o) {
    const auto sd = order_session_date(ctx, o);
    if (!sd) return std::nullopt;
    return ctx.market() == core::Market::TW ? market::tw_market_close_utc_ms(*sd) : market::us_market_close_utc_ms(*sd);
}

}  // namespace

bool intent_seen_tracked(EngineContext& ctx, const storage::OrderRecord& o) {
    // Audit R2 P2-3 + V-P1-20: track alive-at-close evidence for live protection orders (LMT or MKT) too.
    const bool pprot = (o.bot_name && *o.bot_name == "持倉止盈止損") ||
                       (o.idempotency_key && o.idempotency_key->rfind("pprot:", 0) == 0) ||
                       (o.comp_id && o.comp_id->rfind("comp-pprot-", 0) == 0);
    const bool day_tif = o.tif == storage::TifType::Rod || o.tif == storage::TifType::Day;
    return !ctx.profile().paper && !o.user_cancel_requested && day_tif &&
           ((manual_leg(o) && o.order_type == storage::OrderKind::Lmt) || pprot);
}

void stamp_intent_seen_working(EngineContext& ctx, const storage::OrderRecord& o) {
    try {
        if ((o.status != core::OrderStatus::Submitted && o.status != core::OrderStatus::PartiallyFilled) ||
            (o.status == core::OrderStatus::PartiallyFilled && !o.filled_quantity.is_positive()) || outstanding_evidence(ctx, o)) return;
        const std::string now = ctx.now_iso();
        ctx.db().set_kv(seen_key(o.id), now, now);
    } catch (const std::exception& e) {  // never fails the submit / sync that observed the order
        log_event(core::LogLevel::Warn, "intent_seen_stamp_failed", {{"order_id", o.id}, {"error", std::string(e.what())}});
    }
}

bool intent_alive_at_close(EngineContext& ctx, const storage::OrderRecord& o,
                           const std::optional<std::string>& broker_status_time) {
    if (outstanding_evidence(ctx, o)) return false;
    const auto close = session_close_ms(ctx, o);
    if (!close) return false;
    const std::int64_t bar = *close - kIntentAliveAtCloseMs;
    if (broker_status_time) {  // (a) wire data must carry its offset: a naive broker time proves nothing
        const auto t = core::parse_iso8601_utc_ms(*broker_status_time, core::NaiveTz::RejectNaive);
        if (t && *t >= bar) return true;
    }
    std::optional<std::string> seen;
    try {  // (b)
        seen = ctx.db().get_kv(seen_key(o.id));
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Warn, "intent_seen_read_failed", {{"order_id", o.id}, {"error", std::string(e.what())}});
        return false;
    }
    const auto t = seen ? core::parse_iso8601_utc_ms(*seen, core::NaiveTz::Utc) : std::nullopt;
    return t && *t >= bar;
}

void sweep_intent_seen_working(EngineContext& ctx) {
    if (ctx.profile().paper) return;
    // V-P1-20: collect order IDs still referenced by Active/Triggered protection rules AND keep a 2-day grace period
    // so sweep_intent_seen_working() NEVER deletes EOD proof before reconcile_position_protections() runs!
    std::set<std::string> keep_oids;
    bool has_corrupt_prot = false;
    try {
        for (const auto& p : list_position_protections(ctx)) {
            for (const auto& r : p.rules) {
                if (r.status == ProtectionStatus::Active || r.status == ProtectionStatus::Triggered) {
                    keep_oids.insert(r.linked_order_ids.begin(), r.linked_order_ids.end());
                }
            }
        }
        has_corrupt_prot = !list_corrupt_position_protections(ctx).empty();
    } catch (const std::exception&) {
        has_corrupt_prot = true;
    }
    const std::int64_t now_ms = ctx.now_ms();
    const std::string prefix(kIntentSeenWorkingPrefix);
    std::vector<std::pair<std::string, std::string>> rows;
    try {
        rows = ctx.db().list_kv_prefix(prefix);
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Warn, "intent_seen_sweep_failed", {{"error", std::string(e.what())}});
        return;
    }
    for (const auto& row : rows) {
        try {  // one unreadable order row never keeps the other stamps alive
            const std::string oid = row.first.substr(prefix.size());
            if (keep_oids.count(oid) != 0) continue;
            const auto o = ctx.db().get_order_by_id(oid);
            const bool is_pprot = o && ((o->bot_name && *o->bot_name == "持倉止盈止損") ||
                                        (o->idempotency_key && o->idempotency_key->rfind("pprot:", 0) == 0) ||
                                        (o->comp_id && o->comp_id->rfind("comp-pprot-", 0) == 0));
            if (has_corrupt_prot && is_pprot) {
                const auto stamp_ms = core::parse_iso8601_utc_ms(row.second, core::NaiveTz::Utc);
                if (stamp_ms && now_ms - *stamp_ms < 7 * core::kMsPerDay) continue;
            }
            if (!o || core::is_terminal(o->status) || !intent_seen_tracked(ctx, *o)) (void)ctx.db().delete_kv(row.first);
        } catch (const std::exception& e) {
            log_event(core::LogLevel::Warn, "intent_seen_sweep_failed", {{"key", row.first}, {"error", std::string(e.what())}});
        }
    }
    try {
        const std::string eod_pfx("pprot_eod_proven:");
        for (const auto& row : ctx.db().list_kv_prefix(eod_pfx)) {
            const std::string oid = row.first.substr(eod_pfx.size());
            if (keep_oids.count(oid) != 0) continue;
            const auto stamp_ms = core::parse_iso8601_utc_ms(row.second, core::NaiveTz::Utc);
            if (!stamp_ms || now_ms - *stamp_ms >= 7 * core::kMsPerDay) (void)ctx.db().delete_kv(row.first);
        }
    } catch (const std::exception&) {
    }
}

std::vector<IntentView> list_intents(EngineContext& ctx) {
    std::map<std::string, IntentView> by_id;
    std::map<std::string, std::string> comp_to_intent;
    auto rows = ctx.db().list_compensation_orders(std::nullopt, 500);
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.created_at < b.created_at; });
    for (const auto& c : rows) {
        if (c.source != storage::CompSource::Spot && c.leg_type != storage::LegType::ManualBot) continue;
        const std::string iid = c.intent_id.value_or(c.id);
        IntentView& v = by_id[iid];
        v.intent_id = iid;
        v.symbol = c.symbol;
        v.action = c.action;
        v.days_used = std::max(v.days_used, c.intent_days_used);
        v.max_days = c.intent_max_days;
        v.target_date = c.target_et_date;
        v.comp_ids.push_back(c.id);
        comp_to_intent[c.id] = iid;
        switch (c.status) {
            case core::CompStatus::Queued:
            case core::CompStatus::Processing:
            case core::CompStatus::RestingLimit:
                v.state = IntentState::Pending;
                v.requested = c.quantity;
                break;
            case core::CompStatus::CancelledUser:
            case core::CompStatus::CancelledGapChase:
            case core::CompStatus::CancelledGapDrop: v.state = IntentState::Cancelled; break;
            case core::CompStatus::ExpiredUnfilled: v.state = IntentState::Expired; break;
            case core::CompStatus::Failed: v.state = IntentState::NeedsReview; break;
            case core::CompStatus::Executed:
            case core::CompStatus::ConvertedToSignal: v.state = IntentState::Active; break;
        }
    }
    for (const auto& o : ctx.db().list_orders(500)) {
        if (!o.comp_id) continue;
        const auto it = comp_to_intent.find(*o.comp_id);
        if (it == comp_to_intent.end()) continue;
        IntentView& v = by_id[it->second];
        v.order_ids.push_back(o.id);
        v.filled = v.filled + o.filled_quantity;
        v.user_cancel_requested = v.user_cancel_requested || o.user_cancel_requested;
        if (o.status == core::OrderStatus::Unknown || o.status == core::OrderStatus::NeedsReview) v.state = IntentState::NeedsReview;
        if (v.state == IntentState::Active) {
            if (o.status == core::OrderStatus::Filled) v.state = IntentState::Filled;
            if (o.status == core::OrderStatus::PartiallyFilled) v.state = IntentState::PartiallyFilled;
            if (o.status == core::OrderStatus::Cancelled && o.user_cancel_requested) v.state = IntentState::Cancelled;
        }
    }
    std::vector<IntentView> out;
    for (auto& [k, v] : by_id) out.push_back(std::move(v));
    return out;
}

}  // namespace gt::engine
