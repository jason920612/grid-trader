// GridTrader route C - M4-C1 custom-ETF compensation queue (see etf_comp.hpp).
#include "engine/tw_schedule.hpp"
#include "engine/comp_budget.hpp"
#include "engine/etf/etf_comp.hpp"

#include "core/civil_time.hpp"
#include "engine/bot_rules.hpp"
#include "engine/cash_gate.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/etf/etf_common.hpp"
#include "engine/etf/etf_replay.hpp"
#include "engine/order_guards.hpp"
#include "engine/reservations.hpp"
#include "market/tick_size.hpp"
#include "market/reject_classifier.hpp"
#include "storage/codec_comp.hpp"
#include "storage/ledger_db_engine.hpp"

#include <algorithm>

namespace gt::engine::etf {
namespace {

using storage::QueuedCompensationOrder;
struct RetiredBeforeSubmit {};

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
    ctx.db().atomic([&] {
        item = ctx.db().save_compensation_order(item, ctx.now_iso());
        if (item.action == core::Action::Sell && item.etf_trade_action == storage::EtfTradeAction::Rebalance &&
            item.wait_code != "unknown_reconcile" && !find_existing_comp_order(ctx, item.id))
            cancel_rebalance_buys(ctx, item, to == core::CompStatus::CancelledUser ? to : core::CompStatus::ExpiredUnfilled);
    });
    ctx.touch();
}

// Check once before market/quote gates, then again atomically with the claim.
bool load_active(EngineContext& ctx, QueuedCompensationOrder& item, bool claim) {
    bool active = false;
    ctx.db().atomic([&] {
        const auto live = ctx.db().get_compensation_order(item.id);
        if (!live || live->status != core::CompStatus::Queued) return;
        item = *live;
        if (storage::comp_lineage_cancelled(ctx.db(), item)) {
            close_row(ctx, item, core::CompStatus::CancelledUser, "使用者已取消原補償，停止續送剩餘股數");
            return;
        }
        active = !claim || ctx.db().claim_compensation_order(item.id, core::CompStatus::Queued);
    });
    return active;
}

// Count existing fills and the full limit exposure of working siblings, including
// orders from a previous pass or a -rem/-retry descendant after a restart.
Money part_cost(EngineContext& ctx, const QueuedCompensationOrder& item, Shares qty, Px limit,
                const storage::AppSettings& s, Money other = {}) {
    FeeArgs fa;
    fa.tif = to_core_tif(normalize_tif_for_market(ctx.market(), item.tif));
    if (ctx.profile().tw()) fa.actual_lot = tw_lot_for(qty);
    else fa.extra_monthly_volume = other;
    return buy_cash_reserve_net(ctx, qty, limit, item.symbol, fa, s);
}

Shares affordable_qty(EngineContext& ctx, const QueuedCompensationOrder& item, Px limit,
                      const storage::AppSettings& s) {
    if (!limit.is_positive()) return {};
    const Money cap = remaining_comp_budget(ctx, item, s);
    const auto tif = normalize_tif_for_market(ctx.market(), item.tif);
    const Money other = ctx.profile().tw() ? Money{} : buy_reservations(ctx, s).open_buy_gross;
    auto fits = [&](Shares qty) {
        Money cost;
        for (const auto part : optimize_tw_legs(ctx, item.action, qty, limit, item.symbol, tif))
            cost += part_cost(ctx, item, part, limit, s, other);
        return cost <= cap;
    };
    const auto lot = share_increment(ctx.profile(), tif);
    auto high = std::min(item.quantity.count(), cap.raw() / limit.raw()) / lot;
    std::int64_t low = 0;
    while (low < high) {
        const auto mid = low + (high - low + 1) / 2;
        if (fits(Shares::of(mid * lot))) low = mid;
        else high = mid - 1;
    }
    return Shares::of(low * lot);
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
    const Px lmt = limit;
    Shares eff = qty;
    if (buy && !eff.is_positive()) return {"invalid_qty", "開盤重算後股數為 0", {}, {}, {}, {}};
    if (!buy) {
        const auto* c_row = find_constituent(*etf, sym);
        // V-08: close CustomEtf sell comp immediately once constituent shares == 0 (never keep a 30-day zombie sell!)
        if (c_row == nullptr || !c_row->shares.is_positive()) {
            return {"etf_shares_flat", "自組 ETF " + etf->ticker + " 成分股 " + sym + " 庫存已歸零，終止預約賣出補償單", {}, {}, {}, {}};
        }
        eff = tradable_quantity(min_shares(eff, free_sell_shares(ctx, *etf, sym, item.id)), share_increment(ctx.profile(), tif));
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
        if (ctx.kill().latched() || ctx.kill().is_active()) {
            if (i == 0) return {"blocked_kill_switch", "緊急急停啟動", BlockCode::KillSwitch, {}, {}, {}};
            return r;
        }
        if (i > 0) {
            const auto fresh = get_etf(ctx, etf->id);
            if (!fresh || !find_constituent(*fresh, sym) ||
                (!buy && free_sell_shares(ctx, *fresh, sym, item.id) < parts[i])) return r;
            invalidate_live_balance_cache(ctx);
        }
        if (buy && has_comp_budget_cap(ctx, item)) {
            const auto settings = ctx.settings();
            const auto other = ctx.profile().tw() ? Money{} : buy_reservations(ctx, settings).open_buy_gross;
            if (part_cost(ctx, item, parts[i], lmt, settings, other) > remaining_comp_budget(ctx, item, settings)) {
                if (i == 0) return {"invalid_qty", "含手續費超過成分股或籃子預算", {}, {}, {}, {}};
                return r;
            }
        }
        SubmitIntent in;
        auto& o = in.draft;
        o.bot_id = etf->id;
        o.bot_name = owner_name(*etf);
        o.leg_type = storage::LegType::CustomEtf;
        o.leg_index = leg_idx;
        o.comp_id = item.id;
        o.etf_basket_id = item.etf_basket_id;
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
        // Each split leg has its own durable PendingSubmit. Roll it back if
        // cancellation arrived while the gateway was running its prechecks.
        in.persist_pending = [&](const auto&) {
            if (storage::comp_lineage_cancelled(ctx.db(), item)) throw RetiredBeforeSubmit{};
        };
        SubmitOutcome out = gw.submit(std::move(in));
        record_paper_working_leg(ctx, out);
        if (item.etf_trade_action == storage::EtfTradeAction::Rebalance && stop_failed_rebalance(ctx, out.order)) {
            r.event = "order_cancelled";
            r.reason = out.message;
            return r;
        }
        if ((out.kind == SubmitKind::Submitted || out.kind == SubmitKind::Filled || out.kind == SubmitKind::Cancelled) &&
            !confirmed_basket_leg(ctx, out.order)) {
            out.kind = SubmitKind::Unknown;
            out.message = "等待券商確認掛單或成交，已暫停同籃子剩餘委託。";
        }
        if (out.kind == SubmitKind::Cancelled && out.order.reject_category) {
            out.kind = SubmitKind::Rejected;
            out.reject_category = out.order.reject_category;
        }
        const bool first = r.sent.count() == 0 && i == 0;
        switch (out.kind) {
            case SubmitKind::Blocked: {
                // Even a blocked second TW sub-leg must not fund the basket's purchases.
                if (!first || out.block_code != BlockCode::InvalidOrder)
                    cancel_rebalance_buys(ctx, item, core::CompStatus::ExpiredUnfilled);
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
            case SubmitKind::Cancelled:
                // A cancelled remainder was dispatched. Never treat it as an unsent split.
                r.sent = r.sent + parts[i];
                r.event = "order_cancelled";
                r.reason = out.message;
                return r;
            case SubmitKind::Rejected:
                r.event = "order_rejected";
                r.reason = out.message.empty() ? "券商拒絕委託" : out.message;
                r.reject_category = out.reject_category;
                r.sent = r.sent + out.order.filled_quantity;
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
    if (!exists && active_comps(ctx, etf_id).empty() && !cancellable_remainders(ctx, etf_id)) throw EngineError("找不到該自組 ETF");
    std::int64_t cancelled = 0;
    std::int64_t rem_cancelled = 0;
    bool retired = false;
    ctx.db().atomic([&] {
        retired = retire_pending_resume(ctx, etf_id);
        rem_cancelled = cancellable_remainders(ctx, etf_id);
        cancelled = ctx.db().cancel_compensation_orders_for_bot(etf_id, "使用者手動取消自組 ETF " + label + " 預約開盤補償單", ctx.now_iso(), std::nullopt,
                                                               storage::LegType::CustomEtf);
    });
    ctx.touch();
    if (cancelled > 0 || retired || rem_cancelled > 0) {
        if (cancelled > 0) notify_local_buy_reservation_released(ctx);
        Json p = Json::object();
        p["etf_id"] = etf_id;
        p["cancelled"] = cancelled + (retired ? 1 : 0) + rem_cancelled;
        p["cancelled_remainder_count"] = rem_cancelled;
        p["resume_cancelled"] = retired;
        ctx.emit(make_event("compensation_resolved", std::move(p)));
    }
    Json out = Json::object();
    // Existing engine callers count retired operations. Keep the number of
    // actual queue rows separate from the one optional resume plan.
    out["cancelled"] = cancelled + (retired ? 1 : 0) + rem_cancelled;
    out["cancelled_remainder_count"] = rem_cancelled;
    out["etf_id"] = etf_id;
    out["cancelled_count"] = cancelled;
    out["resume_cancelled"] = retired;
    return out;
}

bool has_basket_unclear_order(EngineContext& ctx, const std::string& etf_id, const std::string& basket_id, const std::string& exclude_comp_id) {
    if (basket_id.empty()) return false;
    const std::string prefix = "comp-" + basket_id + "-";
    for (const auto& o : reserved_orders(ctx, etf_id)) {
        if (confirmed_basket_leg(ctx, o)) continue;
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
    for (const auto& p : ctx.db().list_compensation_orders(std::string("failed"))) {
        if (p.id != exclude_comp_id && p.source == storage::CompSource::CustomEtf &&
            p.etf_basket_id == basket_id && p.wait_code == "unknown_reconcile") return true;
    }
    return false;
}

std::int64_t pause_remaining_basket_comps(EngineContext& ctx, const std::string& basket_id, const std::string& exclude_comp_id,
                                          const std::string& trigger_symbol) {
    if (basket_id.empty()) return 0;
    std::int64_t n = 0;
    const std::string retry_iso = core::format_iso_utc(ctx.now_ms() + 15'000);
    for (auto& c : ctx.db().list_compensation_orders(std::string("queued"))) {
        if (c.id == exclude_comp_id || c.source != storage::CompSource::CustomEtf || c.etf_basket_id != basket_id ||
            rejection_cooling_down(ctx, c)) continue;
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
        if (ctx.kill().latched() || ctx.kill().is_active()) break;
        auto item = items[idx];
        if (!load_active(ctx, item, false)) continue;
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
        // D04-P2-6: check indexed existing order BEFORE claiming so crash/retry never double-sends
        if (auto existing = find_existing_comp_order(ctx, item.id)) {
            finalize_with_existing_order(ctx, item, *existing);
            continue;
        }
        if (item.action == core::Action::Buy && item.etf_trade_action == storage::EtfTradeAction::Rebalance && !basket.empty()) {
            bool wait = false;
            for (const auto& sale : ctx.db().list_compensation_orders_by_basket(basket)) {
                if (sale.source != item.source || sale.bot_id != item.bot_id || sale.etf_trade_action != item.etf_trade_action ||
                    sale.action != core::Action::Sell) continue;
                if (sale.status == core::CompStatus::CancelledUser) {
                    // Also release legacy baskets cancelled before dependent buys were retired atomically.
                    cancel_rebalance_buys(ctx, sale, core::CompStatus::CancelledUser);
                    wait = true;
                    break;
                }
                if (sale.status != core::CompStatus::Executed) wait = true;
                for (const auto& o : orders_for_comp(ctx, sale.id))
                    if (stop_failed_rebalance(ctx, o)) wait = true;
            }
            if (wait) continue;
        }
        if (has_basket_unclear_order(ctx, etf->id, basket, item.id)) {
            aborted.insert(basket);
            continue;
        }
        const auto open = reserved_orders(ctx, etf->id);
        if (item.action == core::Action::Buy && std::any_of(open.begin(), open.end(), [&](const auto& o) {
                return !confirmed_basket_leg(ctx, o);
            })) {
            if (!item.rested_et_date) item.rested_et_date = session.et_date_str;
            item.rested_during_real_rth = item.rested_during_real_rth || session.can_execute_rth_now;
            item.resolution_note = "自組 ETF 尚有狀態不明或待核對委託，暫緩開盤買進補償待結案";
            ctx.db().update_compensation_order_if_status(item, core::CompStatus::Queued);
            continue;
        }
        if (!force && item.target_et_date && !session.et_date_str.empty() && *item.target_et_date > session.et_date_str) continue;
        if (ctx.profile().tw() && session.is_preopen_auction && tw_comp_open_time(item) == "09:00") continue;
        if (rejection_cooling_down(ctx, item)) continue;
        if (!force && iso_in_future(ctx, item.next_retry_at)) {
            const auto cit = ctx.balance().comp_cash_defer_epoch.find(item.id);
            const bool cash_woken = (item.cash_deferred || item.wait_code == "cash_wait") &&
                                    cit != ctx.balance().comp_cash_defer_epoch.end() && cit->second != ctx.balance().cash_epoch;
            if (!cash_woken) continue;
        }
        const auto quote = safe_quote(ctx, item.symbol);
        const bool buy = item.action == core::Action::Buy;
        if (!quote) continue;
        const bool preopen = ctx.profile().tw() && session.is_preopen_auction;
        const auto pre = preopen && normalize_tif_for_market(ctx.market(), item.tif) == storage::TifType::Rod
                             ? tw_preopen_lmt_reference(ctx, item.symbol, *quote, session) : std::nullopt;
        if (preopen && !pre) continue;
        // V-P1-13 + P1-02 + CRO-P1-03 + D12-P2-01: sell uses exit-grade; queued buy basket allows US thin-RTH.
        if (!pre && !(buy ? ((quote_tradable(ctx, *quote, true) && us_trigger_grade(ctx, *quote, session)) ||
                               (session.is_rth && us_thin_rth_tradable(ctx, *quote, session)))
                            : (quote_exit_tradable(ctx, *quote, session) && us_exit_trigger_grade(ctx, *quote, session)))) {
            continue;
        }
        const Px open_px = pre.value_or(quote->price);
        const Px ref = item.original_trigger_price;
        // re-price from the real open; a gap rests at the cap / floor (never chased, never cancelled)
        const auto align = [&](Px price, core::Round mode) {
            if (!price.is_positive()) return Px{};
            if (!ctx.profile().tw()) return market::snap_price(price, core::Market::US, item.symbol, mode).px();
            return round_market_price(ctx, price, item.symbol, mode, true, item.action);
        };
        Px lmt = align(px_scale_pct(open_px, item.slippage_limit_pct, buy), buy ? core::Round::Ceil : core::Round::Floor);
        std::string gap = "開盤價 " + cur + px2(open_px);
        if (ref.is_positive()) {
            const Px bound = align(px_scale_pct(ref, buy ? item.max_chase_pct : item.max_drop_pct, buy),
                                   buy ? core::Round::Floor : core::Round::Ceil);
            if (buy && lmt > bound) {
                lmt = bound;
                gap += "（高於原價 " + cur + px2(ref) + " 逾 +" + fmt_g(item.max_chase_pct) + "%，以上限價掛單等回落）";
            } else if (!buy && lmt < bound) {
                lmt = bound;
                gap += "（低於原價 " + cur + px2(ref) + " 逾 -" + fmt_g(item.max_drop_pct) + "%，以底價掛單等反彈）";
            }
        }
        if (buy && item.max_buy_limit_price) lmt = core::min_of(lmt, *item.max_buy_limit_price);
        if (!buy && item.min_sell_floor_price) lmt = core::max_of(lmt, *item.min_sell_floor_price);
        Shares qty = tradable_quantity(item.quantity, share_increment(ctx.profile(), item.tif));
        if (buy && has_comp_budget_cap(ctx, item)) {
            qty = affordable_qty(ctx, item, lmt, s);
            if (!qty.is_positive()) {
                close_row(ctx, item, core::CompStatus::Failed,
                          std::string("開盤重算含") + (ctx.profile().tw() ? "" : "階梯") + "手續費後預算不足 1 股，已終止補償");
                events.push_back(emit_compensation_failed(ctx, item));
                continue;
            }
        }
        if (ctx.kill().latched() || ctx.kill().is_active()) break;
        if (buy) invalidate_live_balance_cache(ctx);
        if (!load_active(ctx, item, true)) continue;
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
        } catch (const RetiredBeforeSubmit&) {
            close_row(ctx, item, core::CompStatus::CancelledUser, "使用者已取消原補償，停止續送剩餘股數");
            continue;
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
        } else if (res.event == "order_cancelled") {
            if (auto order = find_existing_comp_order(ctx, item.id)) finalize_with_existing_order(ctx, item, *order);
            else close_row(ctx, item, core::CompStatus::ExpiredUnfilled, res.reason);
        } else if (res.event == "order_rejected" && !res.sent.is_positive()) {
            if (item.etf_trade_action == storage::EtfTradeAction::Rebalance && item.action == core::Action::Sell) {
                if (const auto o = find_existing_comp_order(ctx, item.id)) {
                    finalize_with_existing_order(ctx, item, *o);
                    continue;
                }
            }
            if (res.reject_category && requeue_after_broker_reject(ctx, item, res.reason, item.action, *res.reject_category)) {
                continue;
            }
            close_row(ctx, item, core::CompStatus::Failed, "自組 ETF 開盤補償遭券商拒單：" + res.reason);
            events.push_back(emit_compensation_failed(ctx, item));
        } else {
            if (auto ev = finalize_executed_with_shortfall(ctx, item, res.planned, res.sent, gap, false, "自組ETF", true)) events.push_back(*ev);
            if (item.status == core::CompStatus::CancelledUser) continue;
            Json p = Json::object();
            p["item"] = storage::codec::encode_comp(item);
            events.push_back(make_event("compensation_executed", std::move(p)));
            ctx.emit(events.back());
        }
    }
    return events;
}

}  // namespace gt::engine::etf
