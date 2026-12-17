// GridTrader route C - Off-hours queued MKT (`CapMode::BestOpen`) best-price open pricing and
// cancel-confirmed-first protective limit repricing (p1_intents.py _best_open_marketable_price,
// _complete_cancelled_mkt_reprice, _drive_open_mkt_reprices).
#include "engine/comp_exec.hpp"

#include "engine/bot_rules.hpp"
#include "engine/cash_gate.hpp"
#include "engine/disposition.hpp"
#include "engine/intents.hpp"
#include "engine/manual_orders.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_guards.hpp"
#include "engine/previews.hpp"
#include "engine/reservations.hpp"
#include "market/tick_size.hpp"

#include <algorithm>
#include <array>
#include <map>

namespace gt::engine {
namespace {

using core::CompStatus;
using storage::QueuedCompensationOrder;

constexpr std::array<std::int64_t, 5> kMktOpenSlipLadderRaw = {
    25'000'000, 50'000'000, 100'000'000, 150'000'000, 200'000'000};
constexpr std::int64_t kMktOpenRepriceCooldownMs = 30'000;
constexpr std::int64_t kMktOpenMaxReprices = 4;
constexpr std::int64_t kMktOpenAntiSpikeRaw = 500'000'000;  // 5.0%
constexpr std::int64_t kMktOpenBookMaxAgeMs = 30'000;
constexpr std::int64_t kMktOpenBookMaxDevPct = 3;

std::optional<Px> fresh_l1_book_price(EngineContext& ctx, const std::string& symbol, core::Action action, Shares quantity,
                                      Px live_price) {
    if (!live_price.is_positive() || !ctx.profile().tw()) return std::nullopt;
    std::optional<Px> cand;
    std::optional<std::int64_t> age_ms;
    try {
        if (quantity.is_positive() && quantity.count() < Shares::kTwLot) {
            if (const auto odd = ctx.broker().get_odd_lot_quote(symbol)) {
                cand = action == core::Action::Buy ? odd->ask1 : odd->bid1;
                age_ms = odd->book_age_ms;
            }
        } else {
            if (const auto ba = ctx.broker().get_best_bid_ask(symbol)) {
                cand = action == core::Action::Buy ? ba->ask1 : ba->bid1;
                age_ms = ba->book_age_ms;
            }
        }
    } catch (const std::exception&) {
        return std::nullopt;
    }
    if (!cand || !cand->is_positive() || !age_ms || *age_ms > kMktOpenBookMaxAgeMs) return std::nullopt;
    const Px diff = *cand > live_price ? (*cand - live_price) : (live_price - *cand);
    if (core::checked_mul(diff.raw(), 100) > core::checked_mul(live_price.raw(), kMktOpenBookMaxDevPct)) return std::nullopt;
    return cand;
}

bool rp_idem_exists(EngineContext& ctx, const std::string& key) {
    if (ctx.db().find_order_by_idempotency_key(key)) return true;
    for (int i = 0; i < 64; ++i) {
        if (ctx.db().find_order_by_idempotency_key(key + "|twleg|" + std::to_string(i))) return true;
    }
    return false;
}

std::optional<EngineEvent> complete_cancelled_mkt_reprice(EngineContext& ctx, OrderGateway& gw, const storage::OrderRecord& order,
                                                          const QueuedCompensationOrder& comp) {
    auto o = ctx.db().get_order_by_id(order.id);
    if (!o || o->status != core::OrderStatus::Cancelled || !o->mkt_reprice_requested || o->mkt_reprice_done ||
        o->user_cancel_requested || ctx.db().get_kv("unverified_cancel:" + o->id).has_value() ||
        ctx.db().get_kv("identity_conflict:" + o->id).has_value()) {
        return std::nullopt;
    }
    Shares rem = remaining(*o);
    const std::int64_t next_attempt = o->reprice_attempts + 1;
    if (immediate_tif(o->tif) || immediate_tif(comp.tif) || !rem.is_positive() || next_attempt > kMktOpenMaxReprices || comp.status == CompStatus::CancelledUser) {
        o->mkt_reprice_done = true;
        o->mkt_reprice_requested = false;
        o->updated_at = ctx.now_iso();
        ctx.db().save_order(*o);
        return std::nullopt;
    }
    // V-P1-05: check idempotency replacement BEFORE cross-day rollover so a crash after submit_split_order
    // NEVER rolls a previously-replaced order into a duplicate next-day order!
    const std::string rp_idem = "mkt-rp:" + o->id;
    if (rp_idem_exists(ctx, rp_idem)) {
        o->mkt_reprice_done = true;
        o->mkt_reprice_requested = false;
        o->updated_at = ctx.now_iso();
        ctx.db().save_order(*o);
        return std::nullopt;
    }
    // Audit P1-2: trading-day bound — if the cancelled order belongs to an earlier session, NEVER send a silent
    // direct replacement today; mark reprice done and hand remainder to on_order_session_expired (visible, cancellable).
    const std::string today_et = ctx.session().et_date_str.substr(0, 10);
    const std::string raw_ord_d = o->effective_et_date.value_or(o->submitted_et_date.value_or(""));
    const std::string ord_et = raw_ord_d.size() >= 10 ? raw_ord_d.substr(0, 10) : raw_ord_d;
    if (!ord_et.empty() && !today_et.empty() && ord_et < today_et) {
        std::optional<EngineEvent> ev_r;
        ctx.db().atomic([&] {
            o->mkt_reprice_done = true;
            o->mkt_reprice_requested = false;
            o->updated_at = ctx.now_iso();
            ctx.db().save_order(*o);
            ev_r = on_order_session_expired(ctx, *o);
        });
        return ev_r;
    }
    if (o->action == core::Action::Buy && disposition_blocks_buy(ctx, o->symbol, rem)) return std::nullopt;
    const auto q = safe_quote(ctx, o->symbol);
    const storage::AppSettings s = ctx.settings();
    const market::MarketSessionInfo sess_rp = ctx.session(&s);
    // P2-09 + P1-04 (D12): Sell repricing uses exit-grade liveness so a cancelled SELL is never abandoned on >60s no-trade;
    // Buy repricing (already bounded by anchor +/-5%) accepts healthy US thin-RTH quotes.
    const bool q_ok = q && (o->action == core::Action::Sell
                                ? (quote_exit_tradable(ctx, *q, sess_rp) && us_exit_trigger_grade(ctx, *q, sess_rp))
                                : ((quote_tradable(ctx, *q, true) && us_trigger_grade(ctx, *q, sess_rp)) ||
                                   (sess_rp.is_rth && us_thin_rth_tradable(ctx, *q, sess_rp))));
    if (!q_ok) return std::nullopt;
    const Px live_px = q->price;
    const Px anchor = (o->mkt_reprice_anchor_price && o->mkt_reprice_anchor_price->is_positive())
                          ? *o->mkt_reprice_anchor_price
                          : (o->limit_price.is_positive() ? o->limit_price : live_px);
    const Px new_lmt = best_open_marketable_price(ctx, o->symbol, o->action, rem, live_px, next_attempt, anchor);
    if (!new_lmt.is_positive()) return std::nullopt;

    const auto rp_tif = normalize_tif_for_market(ctx.market(), o->tif);
    if (o->action == core::Action::Buy) {
        const Money other_open_buy_gross = buy_reservations(ctx, s, {}, true).open_buy_gross;
        FeeArgs fa;
        fa.extra_monthly_volume = other_open_buy_gross;
        fa.order_type = core::OrderType::Lmt;
        fa.tif = to_core_tif(rp_tif);
        const Money gate_req = buy_cash_reserve_net(ctx, rem, new_lmt, o->symbol, fa, s);
        CashGateOptions go;
        go.symbol = o->symbol;
        go.notify_on_block = false;
        go.read_only = true;
        go.reserve_active_bots = true;
        const CashGateResult gate = evaluate_buy_cash_gate(ctx, gate_req, go);
        if (!gate.allowed) {
            if (gate.block_code == BlockCode::BalanceUnavailable || gate.block_code == BlockCode::CashMismatch) return std::nullopt;
            rem = min_shares(rem, max_buyable_shares(ctx, new_lmt, gate.effective_free, gate.buffer_pct, other_open_buy_gross, o->symbol, s));
            if (!rem.is_positive()) {
                o->mkt_reprice_done = true;
                o->mkt_reprice_requested = false;
                o->updated_at = ctx.now_iso();
                ctx.db().save_order(*o);
                return std::nullopt;
            }
        }
    } else {
        rem = min_shares(rem, free_manual_sell_shares(ctx, o->symbol));
        if (!rem.is_positive()) {
            o->mkt_reprice_done = true;
            o->mkt_reprice_requested = false;
            o->updated_at = ctx.now_iso();
            ctx.db().save_order(*o);
            return std::nullopt;
        }
        if (ctx.profile().tw()) {
            const ReserveResult rr = ensure_disposition_sell_reserve(ctx, o->symbol, rem);
            if (!rr.ok) return std::nullopt;
        }
    }
    const std::string cur(ctx.profile().cur());
    const std::string note_rp = "開盤市價自動追價第 " + std::to_string(next_attempt) + "/" + std::to_string(kMktOpenMaxReprices) +
                                " 次｜現價 " + cur + fmt2(live_px) + "，保護限價 " + cur + fmt2(new_lmt);
    storage::OrderRecord base;
    base.leg_type = storage::LegType::Spot;
    base.bot_name = "手動現股交易";
    base.comp_id = o->comp_id;
    base.symbol = o->symbol;
    base.action = o->action;
    base.order_type = storage::OrderKind::Lmt;
    base.tif = rp_tif;
    base.mkt_reprice_anchor_price = anchor;
    base.reprice_attempts = next_attempt;
    base.note = note_rp;
    const auto legs = plan_legs(ctx, o->action, rem, o->symbol, new_lmt, live_px, true);
    Json res = submit_split_order(ctx, gw, base, legs, OrderOrigin::Compensation, rp_idem);
    const std::int64_t sent_qty = res.value("sent_quantity", std::int64_t{0});
    const bool is_unknown = res.value("unknown", false);
    std::string first_bc;
    if (res.contains("blocked") && res["blocked"].is_array() && !res["blocked"].empty()) {
        first_bc = res["blocked"].front().value("block_code", std::string());
    }
    // V-P1-06: never mark mkt_reprice_done or emit fake open_mkt_repriced on retryable blocks, market_closed, or broker reject!
    if (sent_qty == 0 && !is_unknown) {
        if (first_bc == "kill_switch" || first_bc == "balance_unavailable" || first_bc == "cash_mismatch" ||
            first_bc == "broker_unhealthy" || first_bc == "reject_backoff" || first_bc == "price_band" ||
            first_bc == "recovery_pending") {
            return std::nullopt;
        }
        if (first_bc == "market_closed") {
            if (auto fresh = ctx.db().get_order_by_id(o->id)) {
                fresh->mkt_reprice_done = true;
                fresh->mkt_reprice_requested = false;
                fresh->updated_at = ctx.now_iso();
                ctx.db().save_order(*fresh);
                (void)on_order_session_expired(ctx, *fresh);
            }
            ctx.touch();
            return std::nullopt;
        }
        const auto reprice_block_zh = [](std::string_view code) -> std::string {
            if (code.empty()) return "券商拒單";
            if (code == "kill_switch") return "全域急停已啟動";
            if (code == "broker_unhealthy") return "券商連線暫時異常";
            if (code == "insufficient_cash" || code == "cash_gate" || code == "cash_blocked") return "可用資金不足或受交割鎖定";
            if (code == "t1_lock" || code == "insufficient_shares") return "可用賣出股數不足或受台股 T+1 限制";
            if (code == "disposition_reserve_pending" || code == "disposition_blocked") return "處置股預收款券待確認或遭拒";
            if (code == "market_closed" || code == "closing_auction") return "目前非可委託時段";
            if (code == "price_band") return "價格超出漲跌停限制";
            return "受風控或券商規則攔截";
        };
        const std::string bc_zh = reprice_block_zh(first_bc);
        if (auto fresh = ctx.db().get_order_by_id(o->id)) {
            fresh->mkt_reprice_done = true;
            fresh->mkt_reprice_requested = false;
            fresh->updated_at = ctx.now_iso();
            fresh->note += " | 開盤市價追價補單失敗（" + bc_zh + "）";
            ctx.db().save_order(*fresh);
        }
        ctx.touch();
        Json fp = Json::object();
        fp["symbol"] = o->symbol;
        fp["action"] = std::string(core::to_string(o->action));
        fp["previous_order_id"] = o->id;
        fp["comp_id"] = o->comp_id ? Json(*o->comp_id) : Json(nullptr);
        fp["quantity"] = rem.count();
        fp["block_code"] = first_bc;
        fp["reason"] = "開盤市價追價補單失敗（" + bc_zh + "），請檢視委託狀態並確認是否需手動補單";
        fp["result"] = std::move(res);
        EngineEvent fev = make_event("open_mkt_reprice_failed", std::move(fp));
        ctx.emit_and_notify(fev);
        return fev;
    }
    // Audit P1-1: re-read fresh row after submit_split_order before marking reprice done
    if (auto fresh = ctx.db().get_order_by_id(o->id)) {
        fresh->mkt_reprice_done = true;
        fresh->mkt_reprice_requested = false;
        fresh->updated_at = ctx.now_iso();
        ctx.db().save_order(*fresh);
    }
    ctx.touch();
    if (sent_qty > 0 && sent_qty < rem.count() && !is_unknown) {
        Json pa = Json::object();
        pa["symbol"] = o->symbol;
        pa["action"] = std::string(core::to_string(o->action));
        pa["previous_order_id"] = o->id;
        pa["sent_quantity"] = sent_qty;
        pa["unsent_quantity"] = rem.count() - sent_qty;
        pa["reason"] = "開盤市價追價僅部分送出 " + std::to_string(sent_qty) + "/" + std::to_string(rem.count()) + " 股，剩餘 " +
                       std::to_string(rem.count() - sent_qty) + " 股未送出，請立即核對";
        ctx.emit_and_notify(make_event("open_mkt_reprice_partial_alert", std::move(pa)));
    }
    Json p = Json::object();
    p["symbol"] = o->symbol;
    p["action"] = std::string(core::to_string(o->action));
    p["previous_order_id"] = o->id;
    p["comp_id"] = o->comp_id ? Json(*o->comp_id) : Json(nullptr);
    p["quantity"] = sent_qty > 0 ? sent_qty : rem.count();
    p["new_limit"] = px_json(new_lmt);
    p["attempt"] = next_attempt;
    p["reason"] = note_rp;
    p["result"] = std::move(res);
    EngineEvent ev = make_event("open_mkt_repriced", std::move(p));
    ctx.emit(ev);
    return ev;
}

}  // namespace

Px best_open_marketable_price(EngineContext& ctx, const std::string& symbol, core::Action action, Shares quantity, Px live_price,
                              std::int64_t attempt, std::optional<Px> anchor_price) {
    if (!live_price.is_positive()) return Px{};
    const std::size_t idx =
        static_cast<std::size_t>(std::clamp<std::int64_t>(attempt, 0, static_cast<std::int64_t>(kMktOpenSlipLadderRaw.size() - 1)));
    const Ratio slip = Ratio::from_raw(kMktOpenSlipLadderRaw[idx]);
    const Ratio anti_spike = Ratio::from_raw(kMktOpenAntiSpikeRaw);
    const std::optional<Px> l1 = fresh_l1_book_price(ctx, symbol, action, quantity, live_price);
    const Px anchor = (anchor_price && anchor_price->is_positive()) ? *anchor_price : live_price;
    if (action == core::Action::Buy) {
        Px raw = scale_pct(live_price, slip, true, core::Round::Ceil);
        if (l1 && *l1 > raw) raw = *l1;
        if (anchor.is_positive()) raw = core::min_of(raw, scale_pct(anchor, anti_spike, true, core::Round::Floor));
        return round_market_price(ctx, raw, symbol, core::Round::Ceil, true, core::Action::Buy);
    }
    Px raw = scale_pct(live_price, slip, false, core::Round::Floor);
    if (l1 && *l1 < raw) raw = *l1;
    if (anchor.is_positive()) raw = core::max_of(raw, scale_pct(anchor, anti_spike, false, core::Round::Ceil));
    return round_market_price(ctx, raw, symbol, core::Round::Floor, true, core::Action::Sell);
}

std::vector<EngineEvent> drive_open_mkt_reprices(EngineContext& ctx, OrderGateway& gw) {
    std::vector<EngineEvent> events;
    const storage::AppSettings s = ctx.settings();
    if (ctx.kill().latched() || ctx.kill().is_active(s.kill_switch)) return events;
    const market::MarketSessionInfo sess = ctx.session(&s);
    // Overnight visibility (Audit P2): if market is closed (after-hours/weekend/holiday) and any
    // broker-confirmed cancelled `BestOpen` order is still awaiting replacement, roll it immediately into a
    // visible, user-cancellable `queued` `BestOpen` compensation row instead of hiding it overnight.
    if (!sess.can_execute_rth_now && !sess.is_preopen_auction) {
        using core::SessionCode;
        const bool closed_after = sess.session == SessionCode::AfterHours || sess.session == SessionCode::Overnight23h ||
                                  sess.session == SessionCode::SettlementPause || sess.session == SessionCode::Weekend ||
                                  sess.session == SessionCode::Holiday;
        if (closed_after) {
            const std::string today_et = sess.et_date_str.substr(0, 10);
            for (const auto& cand : ctx.db().list_orders_safe(500).valid) {
                if (ctx.kill().latched()) return events;
                if (cand.leg_type != storage::LegType::Spot || cand.status != core::OrderStatus::Cancelled ||
                    !cand.mkt_reprice_requested || cand.mkt_reprice_done || cand.user_cancel_requested || !cand.comp_id) {
                    continue;
                }
                auto o_off = ctx.db().get_order_by_id(cand.id);
                if (!o_off || o_off->status != core::OrderStatus::Cancelled || !o_off->mkt_reprice_requested ||
                    o_off->mkt_reprice_done || o_off->user_cancel_requested) {
                    continue;
                }
                const std::string raw_d = o_off->effective_et_date.value_or(o_off->submitted_et_date.value_or(""));
                const std::string ord_et = raw_d.size() >= 10 ? raw_d.substr(0, 10) : raw_d;
                if (!ord_et.empty() && !today_et.empty() && ord_et > today_et) continue;
                // V-P1-05: if replacement already exists (crash between submit & save), mark done only — NEVER roll!
                const bool already_replaced = rp_idem_exists(ctx, "mkt-rp:" + o_off->id);
                std::optional<EngineEvent> ev_r;
                ctx.db().atomic([&] {
                    o_off->mkt_reprice_done = true;
                    o_off->mkt_reprice_requested = false;
                    o_off->updated_at = ctx.now_iso();
                    ctx.db().save_order(*o_off);
                    const auto comp = ctx.db().get_compensation_order(*o_off->comp_id);
                if (!already_replaced && !immediate_tif(o_off->tif) && (!comp || !immediate_tif(comp->tif)))
                    ev_r = on_order_session_expired(ctx, *o_off);
                });
                if (ev_r) events.push_back(std::move(*ev_r));
            }
        }
        return events;
    }
    if (!sess.can_execute_rth_now || sess.is_preopen_auction || sess.is_closing_auction) return events;
    if (!ctx.profile().paper && !ctx.broker().is_healthy()) return events;

    std::map<std::string, std::optional<QueuedCompensationOrder>> comp_cache;
    const auto get_comp = [&](const std::optional<std::string>& cid) -> const std::optional<QueuedCompensationOrder>& {
        static const std::optional<QueuedCompensationOrder> kNone;
        if (!cid || cid->empty()) return kNone;
        auto it = comp_cache.find(*cid);
        if (it == comp_cache.end()) it = comp_cache.emplace(*cid, ctx.db().get_compensation_order(*cid)).first;
        return it->second;
    };

    // Phase A: Complete broker-confirmed cancelled orders waiting for replacement
    for (const auto& cand : ctx.db().list_orders_safe(500).valid) {
        if (ctx.kill().latched()) return events;
        if (cand.leg_type != storage::LegType::Spot || cand.status != core::OrderStatus::Cancelled || !cand.mkt_reprice_requested ||
            cand.mkt_reprice_done || cand.user_cancel_requested || !cand.comp_id) {
            continue;
        }
        // P1-11: never let mkt_open_reprice steal position protection orders (comp-pprot-* / pprot:*);
        // chase_stale_sl_limits owns SL chasing end-to-end.
        if (cand.comp_id->rfind("comp-pprot-", 0) == 0 ||
            (cand.idempotency_key && cand.idempotency_key->rfind("pprot:", 0) == 0)) {
            continue;
        }
        // Audit P1-1: re-fetch fresh row before any DB write or replacement send
        auto o = ctx.db().get_order_by_id(cand.id);
        if (!o || o->leg_type != storage::LegType::Spot || o->status != core::OrderStatus::Cancelled || !o->mkt_reprice_requested ||
            o->mkt_reprice_done || o->user_cancel_requested || !o->comp_id) {
            continue;
        }
        const auto& comp = get_comp(o->comp_id);
        if (!comp || comp->source != storage::CompSource::Spot || comp->cap_mode != storage::CapMode::BestOpen) {
            o->mkt_reprice_done = true;
            o->mkt_reprice_requested = false;
            o->updated_at = ctx.now_iso();
            ctx.db().save_order(*o);
            continue;
        }
        if (auto ev = complete_cancelled_mkt_reprice(ctx, gw, *o, *comp)) events.push_back(std::move(*ev));
    }

    // Phase B: Request cancel on working `BestOpen` orders that have rested past cooldown behind market
    const std::int64_t now_ms = ctx.now_ms();
    std::vector<std::string> open_ids;
    for (const auto& cand : ctx.db().list_open_orders_safe().valid) open_ids.push_back(cand.id);
    for (const std::string& oid : open_ids) {
        if (ctx.kill().latched()) return events;
        // Audit P1-1: ALWAYS re-read fresh row on every iteration — prior iteration's `request_cancel_order`
        // runs `sync_broker_orders` which can book fills/status transitions on OTHER open orders!
        auto o_opt = ctx.db().get_order_by_id(oid);
        if (!o_opt) continue;
        auto& o = *o_opt;
        if (immediate_tif(o.tif) || o.leg_type != storage::LegType::Spot ||
            (o.status != core::OrderStatus::Submitted && o.status != core::OrderStatus::PartiallyFilled) ||
            o.broker_order_id.empty() || !o.comp_id || o.user_cancel_requested || o.mkt_reprice_requested || o.mkt_reprice_done ||
            o.reprice_attempts >= kMktOpenMaxReprices) {
            continue;
        }
        // P1-11: exclude position protection orders (comp-pprot-* / pprot:*)
        if (o.comp_id->rfind("comp-pprot-", 0) == 0 ||
            (o.idempotency_key && o.idempotency_key->rfind("pprot:", 0) == 0)) {
            continue;
        }
        const Shares rem = remaining(o);
        if (!rem.is_positive()) continue;
        if (o.action == core::Action::Buy && disposition_blocks_buy(ctx, o.symbol, rem)) continue;
        const auto& comp = get_comp(o.comp_id);
        if (!comp || comp->source != storage::CompSource::Spot || comp->cap_mode != storage::CapMode::BestOpen ||
            immediate_tif(comp->tif) || comp->status == CompStatus::CancelledUser) {
            continue;
        }
        const std::string ref_ts = (o.last_reprice_at && !o.last_reprice_at->empty()) ? *o.last_reprice_at : o.created_at;
        if (!ref_ts.empty()) {
            if (const auto r_ms = core::parse_iso8601_utc_ms(ref_ts, core::NaiveTz::Utc)) {
                std::int64_t cooldown_ms = kMktOpenRepriceCooldownMs;
                if (const auto disp = disposition_info(ctx, o.symbol); disp && disp->match_interval_min > 0) {
                    cooldown_ms = std::max(cooldown_ms, disp->match_interval_min * 60'000);
                }
                if (now_ms - *r_ms < cooldown_ms) continue;
            }
        }
        const auto q = safe_quote(ctx, o.symbol);
        const market::MarketSessionInfo sess_now = ctx.session();
        const bool q_ok = q && q->price.is_positive() &&
                          (o.action == core::Action::Sell
                               ? (quote_exit_tradable(ctx, *q, sess_now) && us_exit_trigger_grade(ctx, *q, sess_now))
                               : ((quote_tradable(ctx, *q, true) && us_trigger_grade(ctx, *q, sess_now)) ||
                                  (sess_now.is_rth && us_thin_rth_tradable(ctx, *q, sess_now))));
        if (!q_ok) continue;
        const Px live_px = q->price;
        const std::int64_t next_attempt = o.reprice_attempts + 1;
        const Px anchor = (o.mkt_reprice_anchor_price && o.mkt_reprice_anchor_price->is_positive())
                              ? *o.mkt_reprice_anchor_price
                              : (o.limit_price.is_positive() ? o.limit_price : live_px);
        const Px desired = best_open_marketable_price(ctx, o.symbol, o.action, rem, live_px, next_attempt, anchor);
        const Px tick = ctx.profile().tw() ? market::tw_tick_size(o.limit_price, market::is_tw_etf(o.symbol))
                                           : market::us_tick_size(o.limit_price);
        const std::int64_t half_tick = tick.raw() / 2;
        const bool behind_mkt = (o.action == core::Action::Buy)
                                    ? (desired.raw() > o.limit_price.raw() + half_tick && live_px >= o.limit_price)
                                    : (desired.raw() < o.limit_price.raw() - half_tick && live_px <= o.limit_price);
        if (!behind_mkt) continue;

        // Re-verify fresh snapshot right before persisting flag (never overwrite fills)
        auto fresh = ctx.db().get_order_by_id(oid);
        if (!fresh || immediate_tif(fresh->tif) || (fresh->status != core::OrderStatus::Submitted && fresh->status != core::OrderStatus::PartiallyFilled) ||
            !remaining(*fresh).is_positive() || fresh->user_cancel_requested || fresh->mkt_reprice_requested ||
            fresh->mkt_reprice_done) {
            continue;
        }
        fresh->mkt_reprice_requested = true;
        fresh->updated_at = ctx.now_iso();
        ctx.db().save_order(*fresh);
        const CancelResult cr = request_cancel_order(
            ctx, fresh->id, "開盤市價單未成交，自動撤舊單改掛最新最佳價（第 " + std::to_string(next_attempt) + "/" +
                                std::to_string(kMktOpenMaxReprices) + " 次）");
        for (const auto& ce : cr.events) events.push_back(ce);
        if (cr.confirmed) {
            if (auto ev = complete_cancelled_mkt_reprice(ctx, gw, *fresh, *comp)) events.push_back(std::move(*ev));
        }
    }
    return events;
}

}  // namespace gt::engine
