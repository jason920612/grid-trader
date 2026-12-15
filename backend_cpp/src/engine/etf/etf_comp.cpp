// GridTrader route C - M4-C1 custom-ETF compensation queue (see etf_comp.hpp).
#include "engine/etf/etf_comp.hpp"

#include "core/civil_time.hpp"
#include "engine/bot_rules.hpp"
#include "engine/cash_gate.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/etf/etf_common.hpp"
#include "engine/order_guards.hpp"
#include "market/reject_classifier.hpp"
#include "storage/codec_comp.hpp"

#include <algorithm>

namespace gt::engine::etf {
namespace {

using storage::QueuedCompensationOrder;

struct LegResult {
    std::string event;  // order_submitted | order_filled | order_unknown | order_rejected | blocked_kill_switch |
                        // broker_unhealthy | buy_blocked_insufficient_cash | etf_missing | constituent_missing |
                        // invalid_qty | insufficient_shares
    std::string reason;
    std::optional<BlockCode> block_code;
    std::optional<core::RejectCategory> reject_category;
    Shares planned;
    Shares sent;
};

void close_row(EngineContext& ctx, QueuedCompensationOrder& item, core::CompStatus to, const std::string& note) {
    if (item.status != to && !core::can_transition(item.status, to)) return;
    item.status = to;
    item.cash_deferred = false;
    if (!(to == core::CompStatus::Failed && item.wait_code == "unknown_reconcile")) item.planned_exec_qty.reset();
    item.resolution_note = note;
    item.resolved_at = ctx.now_iso();
    item = ctx.db().save_compensation_order(item, ctx.now_iso());
    ctx.touch();
}

LegResult execute_comp_leg(EngineContext& ctx, OrderGateway& gw, QueuedCompensationOrder& item, Shares qty, Px limit, const std::string& note_desc,
                           const std::set<std::string>& exclude) {
    LegResult r;
    const auto etf = get_etf(ctx, item.bot_id.value_or(""));
    if (!etf) return {"etf_missing", "自組 ETF 已不存在", {}, {}, {}, {}};
    const std::string sym = upper_strip(item.symbol);
    if (find_constituent(*etf, sym) == nullptr) return {"constituent_missing", "成分股 " + sym + " 已自自組 ETF 移除", {}, {}, {}, {}};
    if (ctx.kill().latched() || ctx.kill().is_active()) return {"blocked_kill_switch", "緊急急停啟動", BlockCode::KillSwitch, {}, {}, {}};
    if (!ctx.profile().paper && !ctx.broker().is_healthy()) return {"broker_unhealthy", "券商暫時離線", BlockCode::BrokerUnhealthy, {}, {}, {}};
    const bool buy = item.action == core::Action::Buy;
    const storage::TifType tif = normalize_tif_for_market(ctx.market(), item.tif);
    const Px lmt = round_market_price(ctx, limit, sym, buy ? core::Round::Ceil : core::Round::Floor, true, item.action);
    Shares eff = qty;
    if (buy && !eff.is_positive()) return {"invalid_qty", "開盤重算後股數為 0", {}, {}, {}, {}};
    if (!buy) {
        const auto* c_row = find_constituent(*etf, sym);
        // V-08: close CustomEtf sell comp immediately once constituent shares == 0 (never keep a 30-day zombie sell!)
        if (c_row == nullptr || !c_row->shares.is_positive()) {
            return {"etf_shares_flat", "自組 ETF " + etf->ticker + " 成分股 " + sym + " 庫存已歸零，終止預約賣出補償單", {}, {}, {}, {}};
        }
        eff = min_shares(eff, free_sell_shares(ctx, *etf, sym, item.id));
        if (!eff.is_positive()) return {"insufficient_shares", "自組 ETF " + etf->ticker + " 成分股 " + sym + " 目前無可賣自由股數", {}, {}, {}, {}};
        if (eff != item.quantity) {
            item.planned_exec_qty = eff;
            item = ctx.db().save_compensation_order(item, ctx.now_iso());
        }
    }
    r.planned = eff;
    std::string prefix = owner_name(*etf) + " " + (buy ? "買進" : "賣出") +
                         (item.etf_trade_action == storage::EtfTradeAction::Rebalance ? "(再平衡)" : "") + " | " + note_desc;
    if (!item.note.empty()) prefix += " | " + item.note;
    std::int64_t leg_idx = item.leg_index;
    for (std::size_t i = 0; i < etf->constituents.size(); ++i) {
        if (etf->constituents[i].symbol == sym) leg_idx = static_cast<std::int64_t>(i);
    }
    const auto parts = optimize_tw_legs(ctx, item.action, eff, lmt, sym, tif);
    for (std::size_t i = 0; i < parts.size(); ++i) {
        SubmitIntent in;
        auto& o = in.draft;
        o.bot_id = etf->id;
        o.bot_name = owner_name(*etf);
        o.leg_type = storage::LegType::CustomEtf;
        o.leg_index = leg_idx;
        o.comp_id = item.id;
        o.idempotency_key = parts.size() == 1 ? "comp:" + item.id : "comp:" + item.id + "|twleg|" + std::to_string(i);
        o.symbol = sym;
        o.action = item.action;
        o.order_type = storage::OrderKind::Lmt;
        o.tif = tif;
        o.quantity = parts[i];
        o.limit_price = lmt;
        o.note = parts.size() > 1 ? prefix + " | 整股＋零股分單 " + std::to_string(i + 1) + "/" + std::to_string(parts.size()) + "（" +
                                        (parts[i].count() >= Shares::kTwLot ? "整股" : "零股") + "）"
                                  : prefix;
        in.origin = OrderOrigin::Compensation;
        in.lock_leg = false;
        in.exclude_comp_id = item.id;
        in.ex.comp_ids = exclude;
        in.ex.comp_ids.insert(item.id);
        SubmitOutcome out = gw.submit(std::move(in));
        const bool first = r.sent.count() == 0 && i == 0;
        switch (out.kind) {
            case SubmitKind::Blocked: {
                if (!first) return r;
                const BlockCode code = out.block_code.value_or(BlockCode::InvalidOrder);
                r.block_code = code;
                r.reason = out.message;
                switch (code) {
                    case BlockCode::KillSwitch: r.event = "blocked_kill_switch"; break;
                    case BlockCode::BrokerUnhealthy:
                    case BlockCode::RecoveryPending:
                    case BlockCode::BrokerMismatch:
                    case BlockCode::MarketClosed:
                    case BlockCode::PriceBand:
                    case BlockCode::RejectBackoff: r.event = "broker_unhealthy"; break;
                    case BlockCode::InsufficientCash:
                    case BlockCode::BalanceUnavailable:
                    case BlockCode::CashMismatch: r.event = "buy_blocked_insufficient_cash"; break;
                    case BlockCode::InsufficientShares: r.event = "insufficient_shares"; break;
                    case BlockCode::InvalidOrder: r.event = "order_rejected"; break;
                }
                return r;
            }
            case SubmitKind::Unknown:
                r.event = "order_unknown";
                r.reason = out.message.empty() ? "自組 ETF " + etf->ticker + " 開盤補償委託 " + sym + " 結果不明，已鎖定待對帳" : out.message;
                r.sent = r.sent + parts[i];
                return r;
            case SubmitKind::Rejected:
                if (first) {
                    r.event = "order_rejected";
                    r.reason = out.message.empty() ? "券商拒絕委託" : out.message;
                    r.reject_category = out.reject_category;
                }
                return r;
            case SubmitKind::Submitted:
            case SubmitKind::Filled:
                r.sent = r.sent + parts[i];
                if (r.event.empty() || out.kind == SubmitKind::Filled) r.event = out.kind == SubmitKind::Filled ? "order_filled" : "order_submitted";
                break;
        }
    }
    return r;
}

}  // namespace

Json cancel_custom_etf_compensations(EngineContext& ctx, const std::string& etf_id) {
    std::string label = etf_id;
    bool exists = false;
    try {
        if (const auto etf = get_etf(ctx, etf_id)) {
            exists = true;
            label = etf->ticker;
        }
    } catch (const std::exception&) {
        exists = true;  // P3-3: a corrupt ETF row never traps its reservations
    }
    if (!exists && active_comps(ctx, etf_id).empty()) throw EngineError("找不到該自組 ETF");
    std::int64_t cancelled = 0;
    ctx.db().atomic([&] {
        cancelled = ctx.db().cancel_compensation_orders_for_bot(etf_id, "使用者手動取消自組 ETF " + label + " 預約開盤補償單", ctx.now_iso(), std::nullopt,
                                                                storage::LegType::CustomEtf);
    });
    ctx.touch();
    if (cancelled > 0) {
        notify_local_buy_reservation_released(ctx);
        Json p = Json::object();
        p["etf_id"] = etf_id;
        p["cancelled"] = cancelled;
        ctx.emit(make_event("compensation_resolved", std::move(p)));
    }
    Json out = Json::object();
    out["cancelled"] = cancelled;
    out["etf_id"] = etf_id;
    return out;
}

bool has_basket_unclear_order(EngineContext& ctx, const std::string& etf_id, const std::string& basket_id, const std::string& exclude_comp_id) {
    if (basket_id.empty()) return false;
    const std::string prefix = "comp-" + basket_id + "-";
    for (const auto& o : reserved_orders(ctx, etf_id)) {
        if (o.status != core::OrderStatus::PendingSubmit && o.status != core::OrderStatus::Unknown && o.status != core::OrderStatus::NeedsReview) continue;
        if (ctx.unsent_rollbacks().count(o.id) != 0) continue;
        const std::string cid = o.comp_id.value_or("");
        if (cid.rfind(prefix, 0) == 0) return true;
        if (!cid.empty()) {
            try {
                const auto sib = ctx.db().get_compensation_order(cid);
                if (sib && sib->etf_basket_id == basket_id) return true;
            } catch (const std::exception&) {
                return true;
            }
        }
    }
    for (const auto& p : ctx.db().list_compensation_orders(std::string("processing"))) {
        if (p.id != exclude_comp_id && p.source == storage::CompSource::CustomEtf && p.etf_basket_id == basket_id) return true;
    }
    return false;
}

std::int64_t pause_remaining_basket_comps(EngineContext& ctx, const std::string& basket_id, const std::string& exclude_comp_id,
                                          const std::string& trigger_symbol) {
    if (basket_id.empty()) return 0;
    std::int64_t n = 0;
    const std::string retry_iso = core::format_iso_utc(ctx.now_ms() + 15'000);
    for (auto& c : ctx.db().list_compensation_orders(std::string("queued"))) {
        if (c.id == exclude_comp_id || c.source != storage::CompSource::CustomEtf || c.etf_basket_id != basket_id) continue;
        c.wait_code = "basket_reconcile";
        c.next_retry_at = retry_iso;
        c.resolution_note = "同籃子前序成分股（" + trigger_symbol + "）委託對帳中，待券商 API 確認後自動續送";
        ctx.db().update_compensation_order_if_status(c, core::CompStatus::Queued);
        ++n;
    }
    return n;
}

std::vector<EngineEvent> process_custom_etf_compensations(EngineContext& ctx, OrderGateway& gw, bool force) {
    std::vector<EngineEvent> events;
    const storage::AppSettings s = ctx.settings();
    const market::MarketSessionInfo session = ctx.session(&s);
    auto queued = ctx.db().list_compensation_orders(std::string("queued"));
    std::vector<QueuedCompensationOrder> items;
    for (const auto& c : queued) {
        if (c.source == storage::CompSource::CustomEtf) items.push_back(c);
    }
    std::sort(items.begin(), items.end(), [](const auto& a, const auto& b) { return a.created_at != b.created_at ? a.created_at < b.created_at : a.id < b.id; });
    std::set<std::string> aborted;
    const std::string cur(ctx.profile().cur());
    for (std::size_t idx = 0; idx < items.size(); ++idx) {
        auto live = ctx.db().get_compensation_order(items[idx].id);
        if (!live || live->status != core::CompStatus::Queued) continue;
        QueuedCompensationOrder item = *live;
        const std::string basket = item.etf_basket_id.value_or("");
        if (aborted.count(basket) != 0) continue;
        const auto etf = get_etf(ctx, item.bot_id.value_or(""));
        if (!etf) {
            close_row(ctx, item, core::CompStatus::Failed, "自組 ETF 已不存在，終止開盤補償送單");
            continue;
        }
        if (find_constituent(*etf, upper_strip(item.symbol)) == nullptr) {
            close_row(ctx, item, core::CompStatus::CancelledUser, "成分股 " + item.symbol + " 已自自組 ETF 移除，取消開盤補償送單");
            continue;
        }
        if (has_basket_unclear_order(ctx, etf->id, basket, item.id)) {
            aborted.insert(basket);
            continue;
        }
        const auto open = reserved_orders(ctx, etf->id);
        if (item.action == core::Action::Buy && std::any_of(open.begin(), open.end(), [](const auto& o) {
                return o.status == core::OrderStatus::PendingSubmit || o.status == core::OrderStatus::Unknown || o.status == core::OrderStatus::NeedsReview;
            })) {
            if (!item.rested_et_date) item.rested_et_date = session.et_date_str;
            item.rested_during_real_rth = item.rested_during_real_rth || session.can_execute_rth_now;
            item.resolution_note = "自組 ETF 尚有狀態不明或待核對委託，暫緩開盤買進補償待結案";
            ctx.db().update_compensation_order_if_status(item, core::CompStatus::Queued);
            continue;
        }
        if (!force && item.target_et_date && !session.et_date_str.empty() && *item.target_et_date > session.et_date_str) continue;
        if (!force && iso_in_future(ctx, item.next_retry_at)) {
            const auto cit = ctx.balance().comp_cash_defer_epoch.find(item.id);
            const bool cash_woken = (item.cash_deferred || item.wait_code == "cash_wait") &&
                                    cit != ctx.balance().comp_cash_defer_epoch.end() && cit->second != ctx.balance().cash_epoch;
            if (!cash_woken) continue;
        }
        // D04-P2-6: check indexed existing order BEFORE claiming so crash/retry never double-sends
        if (auto existing = find_existing_comp_order(ctx, item.id)) {
            finalize_with_existing_order(ctx, item, *existing);
            continue;
        }
        const auto quote = safe_quote(ctx, item.symbol);
        const bool buy = item.action == core::Action::Buy;
        // V-P1-13 + P1-02 + CRO-P1-03 + D12-P2-01: sell uses exit-grade; queued buy basket allows US thin-RTH.
        if (!quote || !(buy ? ((quote_tradable(ctx, *quote, true) && us_trigger_grade(ctx, *quote, session)) ||
                               (session.is_rth && us_thin_rth_tradable(ctx, *quote, session)))
                            : (quote_exit_tradable(ctx, *quote, session) && us_exit_trigger_grade(ctx, *quote, session)))) {
            continue;
        }
        const Px open_px = quote->price;
        const Px ref = item.original_trigger_price;
        // re-price from the real open; a gap rests at the cap / floor (never chased, never cancelled)
        Px lmt = px_scale_pct(open_px, item.slippage_limit_pct, buy);
        std::string gap = "開盤價 " + cur + px2(open_px);
        if (ref.is_positive()) {
            const Px bound = px_scale_pct(ref, buy ? item.max_chase_pct : item.max_drop_pct, buy);
            if (buy && lmt > bound) {
                lmt = bound;
                gap += "（高於原價 " + cur + px2(ref) + " 逾 +" + fmt_g(item.max_chase_pct) + "%，以上限價掛單等回落）";
            } else if (!buy && lmt < bound) {
                lmt = bound;
                gap += "（低於原價 " + cur + px2(ref) + " 逾 -" + fmt_g(item.max_drop_pct) + "%，以底價掛單等反彈）";
            }
        }
        Shares qty = item.quantity;
        if (buy && item.budget_cap_usd.is_positive()) {
            // P3-1: refit against the exact sequential fee tiers (never above the leg's budget cap)
            while (qty.is_positive() && ctx.calc_fees(core::Action::Buy, qty, lmt, item.symbol, {}, &s).net_settlement > item.budget_cap_usd + kCent) {
                qty = qty - Shares::of(1);
            }
            if (!qty.is_positive()) {
                close_row(ctx, item, core::CompStatus::Failed,
                          std::string("開盤重算含") + (ctx.profile().tw() ? "" : "階梯") + "手續費後預算不足 1 股，已終止補償");
                events.push_back(emit_compensation_failed(ctx, item));
                continue;
            }
        }
        if (!ctx.db().claim_compensation_order(item.id, core::CompStatus::Queued)) continue;
        item.status = core::CompStatus::Processing;
        item.cash_deferred = false;  // V-P1-02: mirror DB claim clear in memory
        item.wait_code.clear();      // V-P1-07: clear stale wait_code & old cash defer epoch on claim
        ctx.balance().comp_cash_defer_epoch.erase(item.id);
        if (qty != item.quantity) {
            item.planned_exec_qty = qty;
            item = ctx.db().save_compensation_order(item, ctx.now_iso());
        }
        std::set<std::string> later;
        for (std::size_t k = idx + 1; k < items.size(); ++k) {
            if (items[k].action == core::Action::Buy) later.insert(items[k].id);
        }
        LegResult res;
        try {
            res = execute_comp_leg(ctx, gw, item, qty, lmt, "開盤補償｜" + gap, later);
        } catch (const std::exception& e) {
            log_event(core::LogLevel::Error, "etf_comp_leg_failed", {{"comp_id", item.id}, {"error", std::string(e.what())}});
            requeue_waiting(ctx, item, std::string("執行異常，稍後重試：") + e.what(), 60);
            continue;
        }
        if (res.event == "broker_unhealthy") {
            requeue_waiting(ctx, item, "券商暫時離線，保留於開盤補償佇列待重試", 30);
        } else if (res.event == "blocked_kill_switch") {
            restore_or_finalize(ctx, item, "緊急急停攔截，保留於開盤補償佇列待解除急停後處理");
        } else if (res.event == "buy_blocked_insufficient_cash" || res.event == "insufficient_shares") {
            item.cash_deferred = (res.block_code == BlockCode::InsufficientCash);
            if (!item.rested_et_date) item.rested_et_date = session.et_date_str;
            item.rested_during_real_rth = item.rested_during_real_rth || session.can_execute_rth_now;
            const bool is_cash = res.event == "buy_blocked_insufficient_cash";
            if (is_cash) ctx.balance().comp_cash_defer_epoch[item.id] = ctx.balance().cash_epoch;
            requeue_waiting(ctx, item, res.reason.empty() ? "防違約安全閘門攔截，保留於佇列待自動恢復" : res.reason,
                            60, is_cash ? std::optional<std::string>("cash_wait") : std::nullopt);
        } else if (res.event == "etf_missing" || res.event == "constituent_missing" || res.event == "invalid_qty" ||
                   res.event == "etf_shares_flat") {
            const core::CompStatus end_st =
                res.event == "etf_shares_flat" ? core::CompStatus::ExpiredUnfilled
                                               : (res.event == "constituent_missing" ? core::CompStatus::CancelledUser : core::CompStatus::Failed);
            close_row(ctx, item, end_st, res.reason);
        } else if (res.event == "order_unknown") {
            aborted.insert(basket);
            ctx.db().atomic([&] {
                item.wait_code = "unknown_reconcile";
                close_row(ctx, item, core::CompStatus::Failed, "自組 ETF 開盤補償狀態不明（已鎖定待對帳，不重送）：" + res.reason);
                pause_remaining_basket_comps(ctx, basket, item.id, item.symbol);
            });
        } else if (res.event == "order_rejected") {
            if (res.reject_category && requeue_after_broker_reject(ctx, item, res.reason, item.action, *res.reject_category)) {
                continue;
            }
            close_row(ctx, item, core::CompStatus::Failed, "自組 ETF 開盤補償遭券商拒單：" + res.reason);
        } else {
            if (auto ev = finalize_executed_with_shortfall(ctx, item, res.planned, res.sent, gap, false, "自組ETF", true)) events.push_back(*ev);
            Json p = Json::object();
            p["item"] = storage::codec::encode_comp(item);
            events.push_back(make_event("compensation_executed", std::move(p)));
            ctx.emit(events.back());
        }
    }
    return events;
}

}  // namespace gt::engine::etf
