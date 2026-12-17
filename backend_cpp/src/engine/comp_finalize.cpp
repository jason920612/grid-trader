// GridTrader route C - M4-B compensation finalization (see comp_finalize.hpp).
#include "engine/comp_budget.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/comp_dispatch.hpp"

#include "core/civil_time.hpp"
#include "engine/bot_legs.hpp"
#include "engine/bot_rules.hpp"
#include "engine/etf/etf_bot_basket.hpp"
#include "engine/etf/etf_common.hpp"
#include "engine/etf/etf_replay.hpp"
#include "engine/working_evidence.hpp"
#include "engine/manual_orders.hpp"
#include "engine/reject_backoff.hpp"
#include "engine/reservations.hpp"
#include "market/reject_classifier.hpp"
#include "storage/codec_comp.hpp"
#include "storage/ledger_db_engine.hpp"

#include <algorithm>
#include <array>

namespace gt::engine {
namespace {

using core::CompStatus;
using core::OrderStatus;
using storage::QueuedCompensationOrder;

// Called inside the transaction which would otherwise create or retry the child.
bool resolve_retired(EngineContext& ctx, QueuedCompensationOrder& item) {
    if (!storage::comp_lineage_cancelled(ctx.db(), item)) return false;
    // As in close_unfilled_cancel, Failed/unknown_reconcile is provisional.
    if (item.status == CompStatus::Failed) item.status = CompStatus::CancelledUser;
    else comp_transition(item, CompStatus::CancelledUser);
    item.planned_exec_qty.reset();
    item.next_retry_at.reset();
    item.cash_deferred = false;
    item.wait_code.clear();
    item.resolved_at = ctx.now_iso();
    item.resolution_note = "使用者已取消原補償，停止續送剩餘股數";
    ctx.db().save_compensation_order(item, *item.resolved_at);
    ctx.touch();
    if (item.source == storage::CompSource::CustomEtf && item.action == core::Action::Sell &&
        item.etf_trade_action == storage::EtfTradeAction::Rebalance)
        etf::cancel_rebalance_buys(ctx, item, CompStatus::CancelledUser);
    return true;
}

bool close_unfilled_cancel(EngineContext& ctx, QueuedCompensationOrder& item,
                           const std::vector<storage::OrderRecord>& linked) {
    const bool rebalance_sale = item.source == storage::CompSource::CustomEtf &&
                                item.etf_trade_action == storage::EtfTradeAction::Rebalance && item.action == core::Action::Sell;
    // A split may have a live first order and a zero-fill terminal sibling.
    // Retire only dependent buys while the sale retains its own lifecycle.
    if (rebalance_sale && linked.size() > 1) {
        for (const auto& o : linked)
            if (etf::stop_failed_rebalance(ctx, o)) break;
    }
    bool cancelled = false, user = false, all_terminal = true, unlinked = true;
    for (const auto& o : linked) {
        if (working_at_broker(o) || o.status == OrderStatus::Filled || o.filled_quantity.is_positive() ||
            o.action != item.action || o.symbol != item.symbol ||
            (item.source == storage::CompSource::CustomEtf && o.bot_id != item.bot_id)) return false;
        if (item.source == storage::CompSource::CustomEtf && !ctx.profile().paper &&
            ctx.db().get_kv("review_closed:" + o.id) && !etf::confirmed_basket_leg(ctx, o)) return false;
        if (!o.broker_order_id.empty()) {
            unlinked = false;
            if (item.source == storage::CompSource::CustomEtf && !etf::confirmed_basket_leg(ctx, o)) {
                const bool expiry = o.status == OrderStatus::Expired && !o.user_cancel_requested &&
                    !outstanding_evidence(ctx, o) && !ctx.db().get_kv("review_closed:" + o.id);
                const bool paper_close = ctx.profile().paper && (o.status == OrderStatus::Cancelled ||
                    (o.status == OrderStatus::CancelPending && o.user_cancel_requested));
                if (!rebalance_sale || !item.etf_basket_id || item.etf_basket_id->empty() ||
                    (!expiry && !paper_close)) return false;
            }
        }
        all_terminal = all_terminal && core::is_terminal(o.status);
        cancelled = cancelled || o.status == OrderStatus::Cancelled || o.status == OrderStatus::Expired ||
            (rebalance_sale && etf::failed_rebalance_sale(storage::enum_name(*item.etf_trade_action), o));
        user = user || o.user_cancel_requested;
    }
    // A pending user cancellation keeps the order and its reservation under reconciliation.
    if (!user && !(all_terminal && cancelled)) return false;
    const auto expected = item.status;
    const auto terminal = user ? CompStatus::CancelledUser : CompStatus::ExpiredUnfilled;
    // Failed/unknown_reconcile is a provisional diagnosis. Correct just this
    // row by compare-and-set, without reopening a terminal queue entry.
    if (expected == CompStatus::Failed) item.status = terminal;
    else comp_transition(item, terminal);
    item.wait_code = "reconciled";
    item.planned_exec_qty.reset();
    item.next_retry_at.reset();
    item.cash_deferred = false;
    item.resolution_note = user ? "使用者已取消補償，尚無成交" : "關聯委託已撤銷或到期，未成交";
    if (user && unlinked) item.resolution_note = "使用者已確認取消補償（未送達券商，尚無成交）";
    if (!all_terminal) item.resolution_note += "，原委託仍待券商確認";
    item.resolved_at = ctx.now_iso();
    ctx.db().atomic([&] {
        if (!ctx.db().update_compensation_order_if_status(item, expected))
            throw ConflictError("補償單狀態已變更，請重新核對");
        if (rebalance_sale) etf::cancel_rebalance_buys(ctx, item, terminal);
    });
    ctx.touch();
    return true;
}

bool unclear_status(OrderStatus s) {
    return s == OrderStatus::PendingSubmit || s == OrderStatus::Unknown || s == OrderStatus::NeedsReview || s == OrderStatus::CancelPending;
}

std::string order_status_zh(OrderStatus s) {
    switch (s) {
        case OrderStatus::Filled: return "已成交";
        case OrderStatus::PartiallyFilled: return "部分成交";
        case OrderStatus::Submitted: return "已送出";
        case OrderStatus::CancelPending: return "撤單中";
        case OrderStatus::Cancelled: return "已撤銷";
        case OrderStatus::Expired: return "已收盤失效";
        case OrderStatus::Rejected: return "已拒單";
        case OrderStatus::PendingSubmit:
        case OrderStatus::Unknown:
        case OrderStatus::NeedsReview: return "待核對";
    }
    return "待核對";
}

void save(EngineContext& ctx, QueuedCompensationOrder& c) {
    c = ctx.db().save_compensation_order(c, ctx.now_iso());
    ctx.touch();
}

void fail_row(EngineContext& ctx, QueuedCompensationOrder& item, const std::string& note, bool alert) {
    comp_transition(item, CompStatus::Failed);
    if (item.wait_code != "unknown_reconcile") item.planned_exec_qty.reset();
    item.resolution_note = note;
    item.resolved_at = ctx.now_iso();
    save(ctx, item);
    if (alert) emit_compensation_failed(ctx, item);
}

void wake_paused_basket_siblings(EngineContext& ctx, const std::optional<std::string>& basket_id,
                                 bool delay_rebalance_buys = false,
                                 const std::optional<std::string>& buy_retry_iso = std::nullopt) {
    if (!basket_id || basket_id->empty() || ctx.kill().latched() || ctx.kill().is_active()) return;
    bool woke = false;
    for (auto c : ctx.db().list_compensation_orders_safe(std::string("queued")).valid) {
        if (c.etf_basket_id != basket_id || c.wait_code != "basket_reconcile") continue;
        if (delay_rebalance_buys && c.etf_trade_action == storage::EtfTradeAction::Rebalance &&
            c.action == core::Action::Buy) {
            if (buy_retry_iso) c.next_retry_at = buy_retry_iso;
            ctx.db().update_compensation_order_if_status(c, CompStatus::Queued);
            continue;
        }
        c.wait_code.clear();
        c.next_retry_at.reset();
        c.resolution_note = "同籃子前序委託已完成 API 對帳，已自動恢復排隊續送";
        ctx.db().update_compensation_order_if_status(c, CompStatus::Queued);
        woke = true;
    }
    if (woke) ctx.touch();
}

std::string extract_broker_rejection_text(const std::vector<storage::OrderRecord>& linked) {
    static constexpr std::array<std::string_view, 2> kMarkers{"券商回報：", "委託被拒："};
    for (auto it = linked.rbegin(); it != linked.rend(); ++it) {
        if (it->status != OrderStatus::Rejected) continue;
        const std::string& raw = it->note;
        std::size_t best_pos = std::string::npos;
        std::size_t best_len = 0;
        for (const std::string_view m : kMarkers) {
            if (const auto pos = raw.rfind(m); pos != std::string::npos && (best_pos == std::string::npos || pos > best_pos)) {
                best_pos = pos;
                best_len = m.size();
            }
        }
        if (best_pos != std::string::npos) return raw.substr(best_pos + best_len);
    }
    return {};
}

std::string scrub_unknown_phrase(std::string s) {
    const std::string needle = "狀態不明";
    const std::string repl = "狀態未明";
    for (std::size_t pos = 0; (pos = s.find(needle, pos)) != std::string::npos; pos += repl.size()) {
        s.replace(pos, needle.size(), repl);
    }
    return s;
}

}  // namespace

bool claim_active_compensation(EngineContext& ctx, const std::string& id) {
    return ctx.db().atomic([&] {
        auto live = ctx.db().get_compensation_order(id);
        return live && live->status == CompStatus::Queued && !resolve_retired(ctx, *live) &&
               ctx.db().claim_compensation_order(id, CompStatus::Queued);
    });
}

bool check_processing_compensation(EngineContext& ctx, const std::string& id) {
    return ctx.db().atomic([&] {
        auto live = ctx.db().get_compensation_order(id);
        return live && live->status == CompStatus::Processing && !resolve_retired(ctx, *live);
    });
}

std::vector<storage::OrderRecord> orders_for_comp(EngineContext& ctx, const std::string& comp_id) {
    // D04-P2-6: use indexed SQLite lookup WHERE comp_id = ? instead of decoding 1,000 orders on every tick.
    return ctx.db().find_orders_by_comp_id(comp_id);
}

std::optional<storage::OrderRecord> find_existing_comp_order(EngineContext& ctx, const std::string& comp_id) {
    for (auto& o : orders_for_comp(ctx, comp_id)) {
        if (ctx.unsent_rollbacks().count(o.id) == 0) return o;
    }
    return std::nullopt;
}

EngineEvent emit_compensation_failed(EngineContext& ctx, const QueuedCompensationOrder& item) {
    Json p = Json::object();
    p["symbol"] = item.symbol;
    p["action"] = std::string(core::to_string(item.action));
    p["quantity"] = item.quantity.count();
    p["reason"] = item.resolution_note.empty() ? std::string("開盤補償執行失敗") : item.resolution_note;
    p["item"] = storage::codec::encode_comp(item);
    EngineEvent ev = make_event("compensation_failed", std::move(p));
    ctx.emit_and_notify(ev);
    return ev;
}

std::optional<std::int64_t> rejection_retry_delay(const QueuedCompensationOrder& item, core::RejectCategory category,
                                                   bool protective) {
    using C = core::RejectCategory;
    if (item.intent_max_days > 0 && item.intent_days_used >= item.intent_max_days) return std::nullopt;
    const bool prot_t3 = protective && is_protective_t3(item);
    // D04-P1-1: Tier-3 trailing stop protective exits MUST NOT stop at retry_count >= 3; keep retrying up to intent_max_days.
    if (!prot_t3 && item.retry_count >= 3) return std::nullopt;
    const bool transient = category == C::SystemMaintenance || category == C::RateLimited ||
        category == C::MarketClosed || category == C::OutOfPriceBand;
    // Explicit T3 protective exits also retry an unclassified rejection.
    if (!transient && !(prot_t3 && category == C::Other)) return std::nullopt;
    return market::comp_requeue_delay_sec(category, item.action);
}

bool rejection_cooling_down(EngineContext& ctx, const QueuedCompensationOrder& item) {
    return (item.wait_code == "reject_wait" || item.wait_code == "band_wait") && iso_in_future(ctx, item.next_retry_at);
}

std::optional<EngineEvent> finalize_executed_with_shortfall(EngineContext& ctx, QueuedCompensationOrder& item, Shares planned, Shares sent,
                                                            const std::string& base_desc, bool is_unknown, const std::string& label_prefix,
                                                            bool clear_cash_deferred) {
    // Round 3 P1-2: only a TW split can be partially sent -> at most one deterministic remainder row
    Shares rem = (ctx.profile().tw() && !is_unknown && sent.is_positive()) ? max_shares(planned - sent, Shares{}) : Shares{};
    std::optional<std::int64_t> retry_delay;
    std::string retry_code, rejection;
    bool stop_retries = false;
    std::vector<std::string> rejected_ids;
    if (rem.is_positive()) {
        for (const auto& o : orders_for_comp(ctx, item.id)) {
            if (item.source == storage::CompSource::CustomEtf && etf::stop_failed_rebalance(ctx, o)) {
                rem = {};
                break;
            }
            if (!rejected_remainder(o)) continue;
            const auto cat = o.reject_category.value_or(classify_order_rejection(o.note));
            const auto rejected = min_shares(rem, remaining(o));
            if (!rejected.is_positive()) continue;
            const auto delay = rejection_retry_delay(item, cat, is_protective_t3(item));
            rejection += "｜拒單 " + fmt_qty(rejected) + " 股（" + std::string(market::reject_label_zh(cat, ctx.market())) + "）";
            if (!delay || o.user_cancel_requested || o.cancel_attempts || ctx.kill().latched() || ctx.kill().is_active()) {
                // A later, unattempted slice must not revive a stopped intent.
                stop_retries = !delay;
                rem = {};
                break;
            }
            rejected_ids.push_back(o.id);
            if (!retry_delay || *delay > *retry_delay) {
                retry_delay = delay;
                retry_code = rejection_wait_code(cat);
            }
        }
    }
    const std::string rem_id = item.id + "-rem";
    const std::string act = item.action == core::Action::Buy ? "買進" : "賣出";
    const std::string prefix = label_prefix.empty() ? "" : label_prefix + " ";
    std::optional<QueuedCompensationOrder> created;
    QueuedCompensationOrder fin = item;
    ctx.db().atomic([&] {
        std::string note = base_desc;
        if (stop_retries) stop_rejected_basket_leg(ctx, item);
        if (rem.is_positive() && resolve_retired(ctx, fin)) return;
        if (rem.is_positive()) {
            if (!ctx.db().get_compensation_order(rem_id)) {
                QueuedCompensationOrder r = item;
                r.id = rem_id;
                r.quantity = rem;
                if (!r.intent_id) r.intent_id = item.id;
                r.rolled_order_ids.insert(r.rolled_order_ids.end(), rejected_ids.begin(), rejected_ids.end());
                // V-07: ETF bot remainder rows belong to an already-started basket -> mark is_gap_fill = true
                if (item.custom_etf_id) r.is_gap_fill = true;
                if (item.action == core::Action::Buy && item.budget_cap_usd.is_positive())
                    r.budget_cap_usd = remaining_comp_budget(ctx, item, ctx.settings(), sent);
                r.planned_exec_qty.reset();
                r.wait_code.clear();
                r.next_retry_at.reset();
                if (retry_delay) {
                    ++r.retry_count;
                    r.wait_code = retry_code;
                    r.next_retry_at = core::format_iso_utc(ctx.now_ms() + *retry_delay * core::kMsPerSecond);
                }
                r.status = CompStatus::Queued;  // a new row
                r.cash_deferred = false;
                r.resolution_note = "前次" + prefix + "台股" + act + "拆單部分送出（已送 " + fmt_qty(sent) + "/" + fmt_qty(planned) + " 股），補排剩餘 " +
                                    fmt_qty(rem) + " 股";
                r.created_at = ctx.now_iso();
                r.resolved_at.reset();
                ctx.db().save_compensation_order(r, ctx.now_iso());
                created = r;
            }
            note = base_desc + "｜部分送出 " + fmt_qty(sent) + "/" + fmt_qty(planned) + " 股，剩餘 " + fmt_qty(rem) + " 股已另排補單 (" + rem_id + ")";
        }
        comp_transition(fin, CompStatus::Executed);
        fin.wait_code.clear();
        fin.resolution_note = note + rejection;
        if (clear_cash_deferred) fin.cash_deferred = false;
        fin.resolved_at = ctx.now_iso();
        ctx.db().save_compensation_order(fin, ctx.now_iso());
        if (item.source == storage::CompSource::CustomEtf && item.etf_trade_action == storage::EtfTradeAction::Rebalance &&
            item.action == core::Action::Sell) {
            for (const auto& o : orders_for_comp(ctx, item.id))
                if (etf::stop_failed_rebalance(ctx, o)) break;
        }
    });
    item = fin;  // commit succeeded: sync the caller's row
    ctx.touch();
    if (!created) return std::nullopt;
    Json p = Json::object();
    p["symbol"] = item.symbol;
    p["action"] = std::string(core::to_string(item.action));
    p["planned_qty"] = planned.count();
    p["sent_qty"] = sent.count();
    p["shortfall_qty"] = rem.count();
    p["remainder_comp_id"] = rem_id;
    p["reason"] = prefix + item.symbol + " " + act + "補償部分送出（已送 " + fmt_qty(sent) + "/" + fmt_qty(planned) + " 股），剩餘 " + fmt_qty(rem) +
                  " 股已重排補償佇列";
    EngineEvent ev = make_event("compensation_partial_shortfall", std::move(p));
    ctx.emit_and_notify(ev);
    return ev;
}

bool finalize_with_existing_order(EngineContext& ctx, QueuedCompensationOrder& item, const storage::OrderRecord& existing) {
    auto all = orders_for_comp(ctx, item.id);
    if (all.empty()) all.push_back(existing);
    if (close_unfilled_cancel(ctx, item, all)) return false;
    const bool unknown = std::any_of(all.begin(), all.end(), [&](const auto& o) {
        return unclear_status(o.status) ||
               (item.source == storage::CompSource::CustomEtf && !etf::confirmed_basket_leg(ctx, o));
    });
    Shares sent;
    std::size_t reached = 0;
    for (const auto& o : all) {
        const Shares dispatched = dispatched_quantity(o);
        if (!dispatched.is_positive()) continue;
        sent = sent + dispatched;
        ++reached;
    }
    Shares target = item.quantity;
    if (item.planned_exec_qty && item.planned_exec_qty->is_positive()) {
        target = *item.planned_exec_qty;
    } else if (auto db_item = ctx.db().get_compensation_order(item.id); db_item && db_item->planned_exec_qty && db_item->planned_exec_qty->is_positive()) {
        item.planned_exec_qty = db_item->planned_exec_qty;
        target = *db_item->planned_exec_qty;
    }
    // M4-Fix-2 P1-22 + V-08: cap manual SELL recovery remainder to actual remaining unreserved held shares (covers
    // both same-day T+0 locks and next-day restart unlocks, while NEVER spawning a zombie `-rem` when flat!).
    if (item.source == storage::CompSource::Spot && item.action == core::Action::Sell) {
        const auto pos = ctx.db().get_manual_position(item.symbol);
        const Shares held_now = pos ? pos->shares : Shares{};
        const Shares unres_held = max_shares(held_now - reserved_manual_sell_shares(ctx, item.symbol, item.id), Shares{});
        target = min_shares(max_shares(target, item.quantity), sent + unres_held);
    }
    const std::string ref = existing.broker_order_id.empty() ? existing.id : existing.broker_order_id;
    if (unknown) {
        item.wait_code = "unknown_reconcile";
        fail_row(ctx, item, "已有對應委託 " + ref + " 狀態不明，已停止自動重送，請人工核對" + std::string(ctx.profile().broker_check_hint()), true);
        return true;
    }
    if (reached > 0) {
        const std::string note = (reached > 1 || sent < target)
                                     ? "已偵測到對應委託共 " + std::to_string(reached) + " 筆（" + fmt_qty(sent) + "/" + fmt_qty(target) + " 股），免重複送單"
                                     : "已偵測到對應委託 " + ref + "（狀態：" + std::string(core::to_string(existing.status)) + "），免重複送單";
        if (std::any_of(all.begin(), all.end(), [](const auto& o) { return o.user_cancel_requested; })) target = sent;
        finalize_executed_with_shortfall(ctx, item, target, sent, note, false, "重啟恢復");
        return false;
    }
    if (existing.status == OrderStatus::Rejected &&
        requeue_after_broker_reject(ctx, item, existing.note, item.action,
            existing.reject_category.value_or(classify_order_rejection(existing.note)), is_protective_t3(item))) return false;
    fail_row(ctx, item, "已有對應委託 " + ref + "（終態：" + std::string(core::to_string(existing.status)) + "），不再重複送單", true);
    return false;
}

RestoreOutcome restore_or_finalize(EngineContext& ctx, QueuedCompensationOrder& item, const std::string& restore_note) {
    std::optional<storage::OrderRecord> existing;
    try {
        existing = find_existing_comp_order(ctx, item.id);
    } catch (const std::exception&) {
        return RestoreOutcome::Error;  // left `processing`: the next tick's recovery repairs it
    }
    if (existing) return finalize_with_existing_order(ctx, item, *existing) ? RestoreOutcome::FinalizedUnknown : RestoreOutcome::Finalized;
    try {
        ctx.db().atomic([&] {
            if (resolve_retired(ctx, item)) return;
            if (item.status != CompStatus::Queued) comp_transition(item, CompStatus::Queued);
            item.planned_exec_qty.reset();
            item.resolution_note = restore_note;
            item.resolved_at.reset();
            save(ctx, item);
        });
        return item.status == CompStatus::Queued ? RestoreOutcome::Restored : RestoreOutcome::Finalized;
    } catch (const std::exception&) {
        return RestoreOutcome::Error;
    }
}

RestoreOutcome requeue_waiting(EngineContext& ctx, QueuedCompensationOrder& item, const std::string& note, std::int64_t delay_sec,
                               const std::optional<std::string>& wait_code) {
    const RestoreOutcome out = restore_or_finalize(ctx, item, note);
    if (out != RestoreOutcome::Restored) {
        ctx.balance().comp_cash_defer_epoch.erase(item.id);
        return out;
    }
    item.next_retry_at = core::format_iso_utc(ctx.now_ms() + delay_sec * core::kMsPerSecond);
    item.retry_count += 1;
    // V-P1-07: explicitly overwrite or clear wait_code & sync comp_cash_defer_epoch so non-cash retries never storm!
    if (wait_code) {
        item.wait_code = *wait_code;
    } else {
        item.wait_code.clear();
    }
    if (item.wait_code == "cash_wait" || item.cash_deferred) {
        ctx.balance().comp_cash_defer_epoch[item.id] = ctx.balance().cash_epoch;
    } else {
        ctx.balance().comp_cash_defer_epoch.erase(item.id);
    }
    save(ctx, item);
    return out;
}

std::optional<EngineEvent> notify_waiting_throttled(EngineContext& ctx, const QueuedCompensationOrder& item, const std::string& why) {
    const std::string act = item.action == core::Action::Buy ? "買進" : "賣出";
    Json p = Json::object();
    p["symbol"] = item.symbol;
    p["item"] = storage::codec::encode_comp(item);
    p["reason"] = item.symbol + " 排隊" + act + " " + fmt_qty(item.quantity) + " 股尚未送出（" + py_prefix(why, 160) +
                  "），意圖保留並持續自動重試；若原因不會自行解除（例如券商端庫存已不足），請至 GridTrader 取消此排隊單";
    return emit_throttled(ctx, "compwait:" + item.intent_id.value_or(item.id), make_event("compensation_waiting_retry", std::move(p)), 1'800'000);
}

bool requeue_after_broker_reject(EngineContext& ctx, QueuedCompensationOrder& item, const std::string& message, core::Action side,
                                 core::RejectCategory category, bool allow_counting_retry) {
    const auto retry = rejection_retry_delay(item, category, allow_counting_retry);
    if (side != item.action || !retry || rejection_cooling_down(ctx, item) || ctx.kill().latched() || ctx.kill().is_active()) return false;
    auto linked = orders_for_comp(ctx, item.id);
    if (linked.empty() || std::any_of(linked.begin(), linked.end(), [&](const auto& o) {
            return o.status != OrderStatus::Rejected || o.filled_quantity.is_positive() || o.user_cancel_requested ||
                   o.cancel_attempts || !rejection_retry_delay(item, o.reject_category.value_or(category), allow_counting_retry);
        })) {
        return false;  // something reached the exchange: never re-send, finalize normally
    }
    const std::int64_t n = item.retry_count + 1;
    const std::string label(market::reject_label_zh(category, ctx.market()));
    const auto delay = *retry;
    // Detachment and the cooldown must commit together. A failed save must propagate out of atomic().
    auto queued = item;
    if (queued.status != CompStatus::Queued) comp_transition(queued, CompStatus::Queued);
    queued.planned_exec_qty.reset();
    queued.resolved_at.reset();
    queued.cash_deferred = false;
    queued.retry_count = n;
    queued.next_retry_at = core::format_iso_utc(ctx.now_ms() + delay * core::kMsPerSecond);
    queued.wait_code = rejection_wait_code(category);
    queued.resolution_note = "券商暫時拒單（" + label + "：" + py_prefix(message, 120) +
                              "），意圖保留，" + std::to_string(delay) + " 秒後自動重試";
    ctx.db().atomic([&] {
        if (resolve_retired(ctx, queued)) return;
        for (auto& o : linked) {
            o.comp_id.reset();
            if (o.idempotency_key) o.idempotency_key = "rej" + std::to_string(n) + ":" + *o.idempotency_key;
            o.note += " | 補償意圖保留重試（" + label + "）";
            ctx.db().save_order(o);
        }
        queued = ctx.db().save_compensation_order(queued, ctx.now_iso());
    });
    item = std::move(queued);
    ctx.balance().comp_cash_defer_epoch.erase(item.id);
    ctx.touch();
    return true;
}

std::vector<EngineEvent> recover_stuck_processing(EngineContext& ctx, bool* out_had_errors) {
    std::vector<EngineEvent> evs;
    std::vector<QueuedCompensationOrder> stuck;
    try {
        const auto safe = ctx.db().list_compensation_orders_safe(std::string("processing"));
        if (!safe.corrupt.empty() && out_had_errors != nullptr) *out_had_errors = true;
        for (const auto& c : safe.corrupt) {
            log_event(core::LogLevel::Error, "corrupt_processing_comp_row",
                      {{"comp_id", c.id}, {"symbol", c.label}, {"error", c.error}});
        }
        stuck = safe.valid;
    } catch (const std::exception& e) {
        if (out_had_errors != nullptr) *out_had_errors = true;
        log_event(core::LogLevel::Error, "comp_recovery_list_failed", {{"error", std::string(e.what())}});
        return evs;
    }
    for (auto& item : stuck) {
        try {
            if (auto existing = find_existing_comp_order(ctx, item.id)) {
                finalize_with_existing_order(ctx, item, *existing);
            } else {
                comp_transition(item, CompStatus::Queued);
                item.cash_deferred = false;  // V-P1-02: recovered row was in flight (Processing), never cash-deferred
                item.resolution_note = "自動修復：前次執行中斷且未送出委託，已重新排入開盤補償佇列";
                item.planned_exec_qty.reset();
                item.resolved_at.reset();
                save(ctx, item);
            }
            Json p = Json::object();
            p["item"] = storage::codec::encode_comp(item);
            evs.push_back(make_event("compensation_recovered", std::move(p)));
        } catch (const std::exception& e) {
            if (out_had_errors != nullptr) *out_had_errors = true;
            log_event(core::LogLevel::Error, "comp_recovery_failed", {{"comp_id", item.id}, {"error", std::string(e.what())}});
        }
    }
    return evs;
}

std::vector<EngineEvent> migrate_legacy_resting(EngineContext& ctx) {
    std::vector<EngineEvent> evs;
    for (const auto& c : ctx.db().migrate_legacy_resting_compensations(ctx.profile().paper, ctx.market())) {
        Json p = Json::object();
        p["item"] = storage::codec::encode_comp(c);
        evs.push_back(make_event("compensation_migrated", std::move(p)));
    }
    if (!evs.empty()) ctx.touch();
    return evs;
}

std::vector<EngineEvent> reconcile_unknown_comps(EngineContext& ctx) {
    std::vector<EngineEvent> evs;
    const auto safe = ctx.db().list_compensation_orders_safe(std::string("failed"));
    for (auto item : safe.valid) {
        const bool pending_unknown =
            item.wait_code == "unknown_reconcile" ||
            (item.wait_code.empty() && item.resolution_note.find("狀態不明") != std::string::npos);
        if (!pending_unknown) continue;
        std::vector<storage::OrderRecord> linked;
        for (auto& o : orders_for_comp(ctx, item.id)) {
            if (ctx.unsent_rollbacks().count(o.id) == 0) linked.push_back(std::move(o));
        }
        if (linked.empty()) continue;
        if (close_unfilled_cancel(ctx, item, linked)) {
            if (item.source == storage::CompSource::Bot && item.custom_etf_id && item.bot_id)
                etf::refresh_etf_bot(ctx, *item.bot_id);
            auto ev = make_event("compensation_reconciled", Json{{"action", "confirmed_cancelled"},
                {"symbol", item.symbol}, {"item", storage::codec::encode_comp(item)}, {"reason", item.resolution_note}});
            ctx.emit(ev);
            evs.push_back(std::move(ev));
            continue;
        }
        if (item.source == storage::CompSource::CustomEtf && (ctx.kill().latched() || ctx.kill().is_active())) continue;
        if (std::any_of(linked.begin(), linked.end(), [&](const auto& o) {
                return unclear_status(o.status) || (item.source == storage::CompSource::CustomEtf &&
                    (o.bot_id != item.bot_id || o.symbol != item.symbol || o.action != item.action ||
                     !etf::confirmed_basket_leg(ctx, o)));
            })) {
            continue;  // still waiting for broker API reconciliation of the linked order(s)
        }
        const bool is_pprot = item.id.rfind("comp-pprot-", 0) == 0;
        const bool is_etf_bot = item.source == storage::CompSource::Bot && item.custom_etf_id.has_value();
        const bool any_user_cancel = std::any_of(linked.begin(), linked.end(),
                                                 [](const auto& o) { return o.user_cancel_requested; });
        Shares sent, filled;
        std::size_t reached = 0;
        const storage::OrderRecord* primary = nullptr;
        for (const auto& o : linked) {
            filled = filled + o.filled_quantity;
            const Shares dispatched = dispatched_quantity(o);
            if (dispatched.is_positive()) {
                sent = sent + dispatched;
                ++reached;
                if (primary == nullptr || o.status == OrderStatus::Filled || o.status == OrderStatus::PartiallyFilled) primary = &o;
            }
        }
        if (any_user_cancel && reached == 0) continue;
        if (reached > 0 && primary != nullptr) {
            Shares target = (item.planned_exec_qty && item.planned_exec_qty->is_positive()) ? *item.planned_exec_qty : item.quantity;
            if (item.source == storage::CompSource::Spot && item.action == core::Action::Sell) {
                const auto pos = ctx.db().get_manual_position(item.symbol);
                const Shares held_now = pos ? pos->shares : Shares{};
                const Shares unres_held = max_shares(held_now - reserved_manual_sell_shares(ctx, item.symbol, item.id), Shares{});
                target = min_shares(max_shares(target, item.quantity), sent + unres_held);
            }
            // P0-1: ONLY spawn shortfall `{id}-rem` when not pprot, not ETF-bot, no operator cancel, Kill Switch inactive,
            // and owner bot/ETF is still active & matching cycle (otherwise finalize Executed with planned = sent!).
            bool allow_shortfall = !is_pprot && !is_etf_bot && !any_user_cancel &&
                                   !ctx.kill().latched() && !ctx.kill().is_active();
            if (allow_shortfall && item.source == storage::CompSource::Bot) {
                auto bot = ctx.db().get_bot(item.bot_id.value_or(""));
                allow_shortfall = bot.has_value() && !bot_paused(*bot) &&
                                  !(item.action == core::Action::Buy && bot->buy_paused) && !bot->custom_etf_id &&
                                  bot->strategy_type != storage::StrategyType::ClassicGrid &&
                                  (!item.cycle_count || *item.cycle_count == bot->cycle_count);
            } else if (allow_shortfall && item.source == storage::CompSource::CustomEtf) {
                const auto ce = etf::get_etf(ctx, item.bot_id.value_or(""));
                allow_shortfall = ce.has_value() && etf::find_constituent(*ce, etf::upper_strip(item.symbol)) != nullptr;
            }
            const Shares eff_target = allow_shortfall ? target : sent;
            const std::string ref = primary->broker_order_id.empty() ? primary->id : primary->broker_order_id;
            const std::string note = "已與券商 API 自動對帳確認委託 " + ref + "（狀態：" + order_status_zh(primary->status) +
                                     "，成交 " + fmt_qty(filled) + "/" + fmt_qty(sent) + " 股），已自動解除異常警示";
            if (auto sf = finalize_executed_with_shortfall(ctx, item, eff_target, sent, note, false, "API 自動對帳", true)) {
                evs.push_back(std::move(*sf));
            }
            if (is_etf_bot && item.bot_id) etf::refresh_etf_bot(ctx, *item.bot_id);
            wake_paused_basket_siblings(ctx, item.etf_basket_id);
            Json p = Json::object();
            p["action"] = item.status == CompStatus::CancelledUser ? "confirmed_cancelled" : "confirmed_executed";
            p["symbol"] = item.symbol;
            p["order_id"] = primary->id;
            p["broker_order_id"] = primary->broker_order_id;
            p["item"] = storage::codec::encode_comp(item);
            p["reason"] = item.resolution_note;
            EngineEvent ev = make_event("compensation_reconciled", std::move(p));
            ctx.emit(ev);
            evs.push_back(std::move(ev));
            continue;
        }
        // Zero shares reached the exchange (all linked orders are terminal Rejected and/or unlinked Cancelled with 0 fills).
        const bool all_rejected = std::all_of(linked.begin(), linked.end(), [](const auto& o) { return o.status == OrderStatus::Rejected; });
        if (!all_rejected || filled.is_positive()) continue;
        const std::string broker_rej = scrub_unknown_phrase(extract_broker_rejection_text(linked));
        const core::RejectCategory cat = linked.back().reject_category.value_or(
            broker_rej.empty() ? core::RejectCategory::Other : classify_order_rejection(broker_rej));
        const std::string label(market::reject_label_zh(cat, ctx.market()));
        const bool prot = is_protective_t3(item);
        const auto retry_delay = rejection_retry_delay(item, cat, prot);
        const std::string retry_id = item.id + "-retry";
        const bool can_retry = retry_delay && !is_pprot &&
            !ctx.db().get_compensation_order(retry_id) &&
            retry_owner_active(ctx, item, false) && std::all_of(linked.begin(), linked.end(), [&](const auto& o) {
                return !o.cancel_attempts && !o.manual_fill_reversed && o.action == item.action && o.symbol == item.symbol &&
                       rejection_retry_delay(item, o.reject_category.value_or(classify_order_rejection(o.note)), prot).has_value();
            });
        const std::string now = ctx.now_iso();
        if (can_retry) {
            const auto delay = *retry_delay;
            QueuedCompensationOrder retry = item;
            retry.id = retry_id;
            if (!retry.intent_id) retry.intent_id = item.id;
            if (is_etf_bot) retry.is_gap_fill = true;
            for (const auto& o : linked) retry.rolled_order_ids.push_back(o.id);
            if (item.planned_exec_qty && item.planned_exec_qty->is_positive())
                retry.quantity = min_shares(retry.quantity, *item.planned_exec_qty);
            retry.status = CompStatus::Queued;
            retry.planned_exec_qty.reset();
            retry.cash_deferred = false;
            retry.retry_count = item.retry_count + 1;
            retry.next_retry_at = core::format_iso_utc(ctx.now_ms() + delay * core::kMsPerSecond);
            retry.wait_code = rejection_wait_code(cat);
            retry.resolution_note = "已與券商 API 對帳確認前次委託暫時拒單（" + label + "），" + std::to_string(delay) + " 秒後自動重試";
            retry.created_at = now;
            retry.resolved_at.reset();
            bool enqueued = false;
            ctx.db().atomic([&] {
                if (resolve_retired(ctx, item) || ctx.db().get_compensation_order(retry_id)) return;
                ctx.db().save_compensation_order(retry, now);
                enqueued = true;
                item.wait_code = "reconciled";
                item.planned_exec_qty.reset();
                item.resolution_note = "已與券商 API 自動對帳確認委託遭暫時拒單（" + label + "），已自動排入重試補償單 (" + retry_id + ")";
                item.resolved_at = now;
                ctx.db().save_compensation_order(item, now);
            });
            ctx.touch();
            if (!enqueued) continue;
            const bool is_rebal_sell =
                item.etf_trade_action == storage::EtfTradeAction::Rebalance && item.action == core::Action::Sell;
            const auto buy_delay_iso =
                is_rebal_sell ? std::optional<std::string>(core::format_iso_utc(ctx.now_ms() + (delay + 5) * core::kMsPerSecond))
                              : std::nullopt;
            wake_paused_basket_siblings(ctx, item.etf_basket_id, is_rebal_sell, buy_delay_iso);
            Json p = Json::object();
            p["action"] = "requeued_after_reject";
            p["symbol"] = item.symbol;
            p["retry_comp_id"] = retry_id;
            p["item"] = storage::codec::encode_comp(item);
            p["reason"] = item.resolution_note;
            EngineEvent ev = make_event("compensation_reconciled", std::move(p));
            ctx.emit(ev);
            evs.push_back(std::move(ev));
        } else {
            item.wait_code = "reconciled";
            item.planned_exec_qty.reset();
            const std::string detail = broker_rej.empty() ? label : (label + "：" + py_prefix(broker_rej, 120));
            item.resolution_note = "已與券商 API 自動對帳確認委託遭券商拒單（未成交｜" + detail + "）";
            item.resolved_at = now;
            ctx.db().atomic([&] {
                if (resolve_retired(ctx, item)) return;
                if (!retry_delay) stop_rejected_basket_leg(ctx, item);
                save(ctx, item);
            });
            if (is_etf_bot && item.bot_id) etf::refresh_etf_bot(ctx, *item.bot_id);
            wake_paused_basket_siblings(ctx, item.etf_basket_id);
            Json p = Json::object();
            p["action"] = item.status == CompStatus::CancelledUser ? "confirmed_cancelled" : "confirmed_rejected";
            p["symbol"] = item.symbol;
            p["item"] = storage::codec::encode_comp(item);
            p["reason"] = item.resolution_note;
            EngineEvent ev = make_event("compensation_reconciled", std::move(p));
            ctx.emit(ev);
            evs.push_back(std::move(ev));
        }
    }
    return evs;
}

}  // namespace gt::engine
