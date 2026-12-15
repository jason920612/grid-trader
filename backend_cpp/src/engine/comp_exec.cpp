// GridTrader route C - M4-B compensation queue processor (see comp_exec.hpp).
#include "engine/comp_exec.hpp"

#include "core/text.hpp"
#include "engine/bot_eval_sell.hpp"
#include "engine/bot_legs.hpp"
#include "engine/bot_rules.hpp"
#include "engine/calculator.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/comp_queue.hpp"
#include "engine/corp_action_check.hpp"
#include "engine/disposition.hpp"
#include "engine/etf/etf_bot_queue.hpp"
#include "engine/etf/etf_comp.hpp"
#include "engine/manual_orders.hpp"
#include "engine/order_guards.hpp"
#include "engine/previews.hpp"
#include "engine/t1_lock.hpp"
#include "storage/codec_comp.hpp"

#include <algorithm>
#include <set>

namespace gt::engine {
namespace {

using core::CompStatus;
using storage::QueuedCompensationOrder;

struct Pass {
    EngineContext& ctx;
    OrderGateway& gw;
    storage::AppSettings s;
    market::MarketSessionInfo sess;
    bool preopen{false};
    bool force{false};
    std::set<std::string> fifo_ex;
    std::vector<EngineEvent>& events;
};

void save(EngineContext& ctx, QueuedCompensationOrder& c) {
    c = ctx.db().save_compensation_order(c, ctx.now_iso());
    ctx.touch();
}

void close_row(Pass& x, QueuedCompensationOrder& item, CompStatus to, const std::string& note, bool alert) {
    comp_transition(item, to);
    if (!(to == CompStatus::Failed && item.wait_code == "unknown_reconcile")) item.planned_exec_qty.reset();
    item.cash_deferred = false;
    item.resolution_note = note;
    item.resolved_at = x.ctx.now_iso();
    save(x.ctx, item);
    if (alert) x.events.push_back(emit_compensation_failed(x.ctx, item));
}

// Update a still-queued row in place (wait code / note) without claiming it.
void note_waiting(Pass& x, QueuedCompensationOrder& item, const std::string& wait_code, const std::string& note) {
    if (item.wait_code == wait_code) return;
    item.wait_code = wait_code;
    item.resolution_note = note;
    x.ctx.db().update_compensation_order_if_status(item, CompStatus::Queued);
    x.ctx.touch();
}

void mark_rested(Pass& x, QueuedCompensationOrder& item) {
    if (!item.rested_et_date) item.rested_et_date = x.sess.et_date_str;
    item.rested_during_real_rth = item.rested_during_real_rth || x.sess.can_execute_rth_now;
}

LegRun submit_spot_legs(Pass& x, const QueuedCompensationOrder& item, Shares qty, Px limit, storage::TifType tif, const std::string& note,
                        Px ref, std::optional<Px> mkt_anchor = std::nullopt, std::int64_t reprice_attempts = 0,
                        bool adjust_odd_lot = false) {
    LegRun run;
    run.requested = qty;
    if (item.action == core::Action::Sell && x.ctx.profile().tw()) {
        // M4-Fix-2 P1-21 (red-team P1-5): a disposition stock reserves the stock (圈券) BEFORE the queued manual SELL;
        // a failed reservation sends nothing and settle() re-queues the intent for 2 minutes (disposition_reserve_failed)
        const ReserveResult rr = ensure_disposition_sell_reserve(x.ctx, item.symbol, qty);
        if (!rr.ok) {
            run.event = "disposition_reserve_failed";
            run.kind = SubmitKind::Blocked;
            run.block_code = BlockCode::InsufficientShares;
            run.message = disposition_reserve_failed_text(item.symbol, rr.message);
            return run;
        }
    }
    const auto legs = plan_legs(x.ctx, item.action, qty, item.symbol, limit, ref, adjust_odd_lot);
    for (std::size_t i = 0; i < legs.size(); ++i) {
        SubmitIntent in;
        in.draft.leg_type = storage::LegType::Spot;
        in.draft.bot_name = "手動現股交易";
        in.draft.comp_id = item.id;
        in.draft.symbol = item.symbol;
        in.draft.action = item.action;
        in.draft.order_type = storage::OrderKind::Lmt;
        in.draft.tif = tif;
        in.draft.quantity = legs[i].quantity;
        in.draft.limit_price = legs[i].limit_price;
        in.draft.mkt_reprice_anchor_price = mkt_anchor;
        in.draft.reprice_attempts = reprice_attempts;
        in.draft.idempotency_key = legs.size() > 1 ? "comp:" + item.id + "|twleg|" + std::to_string(i) : "comp:" + item.id;
        in.draft.note = legs.size() > 1 ? note + "（整股＋零股一次送齊 " + std::to_string(i + 1) + "/" + std::to_string(legs.size()) + "）" : note;
        in.origin = OrderOrigin::Compensation;
        in.exclude_comp_id = item.id;
        in.ex.comp_ids = x.fifo_ex;
        in.lock_leg = false;
        SubmitOutcome out = x.gw.submit(std::move(in));
        const bool ok = out.kind == SubmitKind::Submitted || out.kind == SubmitKind::Filled;
        absorb_leg(run, std::move(out), i == 0);
        if (!ok) break;
    }
    return run;
}

void settle(Pass& x, QueuedCompensationOrder& item, LegRun& run, Shares planned, const std::string& desc) {
    EngineContext& ctx = x.ctx;
    for (const auto& e : run.events) x.events.push_back(e);
    const std::string act = item.action == core::Action::Buy ? "買進" : "賣出";
    if (run.empty()) {
        requeue_waiting(ctx, item, "尚未送出委託（目前無可送出股數），保留於佇列待重試", 60);
        return;
    }
    if (run.event == "buy_held_disposition") {
        requeue_waiting(ctx, item, run.message, 300, std::string("disposition_buy_hold"));
        return;
    }
    if (run.event == "disposition_reserve_failed") {
        if (requeue_waiting(ctx, item, run.message + "（意圖保留，2 分鐘後自動重試）", 120, std::string("disposition_reserve_failed")) ==
            RestoreOutcome::Restored) {
            notify_waiting_throttled(ctx, item, run.message);
        }
        return;
    }
    if (run.unknown) {
        item.wait_code = "unknown_reconcile";
        close_row(x, item, CompStatus::Failed, "開盤" + act + "補償狀態不明（已鎖定待對帳，不重送）：" + run.message, true);
        return;
    }
    if (run.kind == SubmitKind::Blocked) {
        const BlockCode code = run.block_code.value_or(BlockCode::InvalidOrder);
        switch (code) {
            case BlockCode::KillSwitch: restore_or_finalize(ctx, item, "緊急急停攔截，保留於開盤補償佇列待解除急停後處理"); return;
            case BlockCode::InsufficientCash:
            case BlockCode::BalanceUnavailable:
            case BlockCode::CashMismatch:
                // P2-3 + V-P1-3: anti-default blocks wait in the queue with backoff to avoid Event-mode SQLite storms;
                // comp_cash_defer_epoch wakes the row immediately as soon as pools or live balance cache changes.
                item.cash_deferred = (code == BlockCode::InsufficientCash);
                mark_rested(x, item);
                ctx.balance().comp_cash_defer_epoch[item.id] = ctx.balance().cash_epoch;
                requeue_waiting(ctx, item,
                                run.message.empty() ? "防違約安全閘門攔截，保留於佇列待自動恢復" : run.message,
                                code == BlockCode::InsufficientCash ? 60 : 30, std::string("cash_wait"));
                return;
            case BlockCode::BrokerUnhealthy:
            case BlockCode::RecoveryPending:
            case BlockCode::BrokerMismatch:
                requeue_waiting(ctx, item, "券商暫時離線或尚未完成對帳，保留於開盤補償佇列待重試", 30);
                return;
            case BlockCode::InsufficientShares:
                // V-08: if manual spot position is already flat, close sell comp immediately instead of keeping a 30-day zombie!
                if (item.source == storage::CompSource::Spot && item.action == core::Action::Sell &&
                    !manual_sell_lock(ctx, item.symbol, item.id).held.is_positive()) {
                    close_row(x, item, CompStatus::ExpiredUnfilled, "手動現股庫存已歸零，終止預約賣出補償單（防誤賣後續新倉）", false);
                    return;
                }
                [[fallthrough]];
            case BlockCode::MarketClosed:
            case BlockCode::InvalidOrder:
            case BlockCode::PriceBand:
            case BlockCode::RejectBackoff: {
                std::optional<std::string> wc;
                if (code == BlockCode::PriceBand) wc = "band_wait";
                if (code == BlockCode::InsufficientShares && ctx.profile().tw()) wc = "t1_locked";
                if (requeue_waiting(ctx, item, "尚未送出委託：" + run.message + "（意圖保留，60 秒後自動重試）", 60, wc) == RestoreOutcome::Restored) {
                    if (auto ev = notify_waiting_throttled(ctx, item, run.message)) x.events.push_back(*ev);
                }
                return;
            }
        }
        return;
    }
    if (run.kind == SubmitKind::Rejected && !run.sent.is_positive()) {
        const auto cat = run.reject_category.value_or(core::RejectCategory::Other);
        if (requeue_after_broker_reject(ctx, item, run.message, item.action, cat)) return;  // red-team P1-10
        close_row(x, item, CompStatus::Failed, "開盤" + act + "補償遭券商拒單：" + run.message, true);
        return;
    }
    if (auto ev = finalize_executed_with_shortfall(ctx, item, planned, run.sent, desc, false, {}, true)) x.events.push_back(*ev);
    Json p = Json::object();
    p["item"] = storage::codec::encode_comp(item);
    p["result"] = run.to_json();
    x.events.push_back(make_event("compensation_executed", std::move(p)));
    ctx.emit(x.events.back());
}

void exec_buy(Pass& x, QueuedCompensationOrder& item, const feeds::Quote& quote, Px open_price, bool manual_intent) {
    EngineContext& ctx = x.ctx;
    const std::string cur(ctx.profile().cur());
    const bool tw = ctx.profile().tw();
    const Px orig = item.original_trigger_price;
    const bool is_best_open_buy = item.source == storage::CompSource::Spot && item.cap_mode == storage::CapMode::BestOpen;
    const bool manual_lmt_buy = item.source == storage::CompSource::Spot && item.order_type == storage::OrderKind::Lmt && item.max_buy_limit_price;
    Px new_lmt;
    std::optional<Px> cap_px_opt;
    bool resting_at_cap = false;
    bool preopen_user_lmt = false;
    std::string cap_lbl;
    const auto [ld, lu] = tw ? tw_price_limits(ctx, item.symbol) : std::pair<std::optional<Px>, std::optional<Px>>{};
    if (is_best_open_buy) {
        new_lmt = best_open_marketable_price(ctx, item.symbol, core::Action::Buy, item.quantity, open_price, 0, open_price);
    } else {
        new_lmt = round_market_price(ctx, scale_pct(open_price, item.slippage_limit_pct, true, core::Round::Ceil), item.symbol, core::Round::Ceil,
                                     true, core::Action::Buy);
        Px buy_cap;
        if (item.cap_mode == storage::CapMode::RefPlusPct || (item.order_type == storage::OrderKind::Mkt && !item.max_buy_limit_price)) {
            Px ref_day;
            try {
                ref_day = ctx.broker().get_reference_price(item.symbol).value_or(Px{});
            } catch (const std::exception&) {
                ref_day = Px{};
            }
            if (!ref_day.is_positive()) ref_day = quote.prev_close.is_positive() ? quote.prev_close : orig;
            buy_cap = scale_pct(ref_day, item.max_chase_pct, true, core::Round::Floor);
            cap_lbl = std::string(tw ? "參考價" : "前收盤價") + " +" + fmt_g(item.max_chase_pct) + "% 當日上限";
        } else if (item.max_buy_limit_price) {
            buy_cap = *item.max_buy_limit_price;
            cap_lbl = manual_lmt_buy ? "指定限價上限" : "原目標價上限";
        } else {
            buy_cap = scale_pct(orig, item.max_chase_pct, true, core::Round::Floor);
            cap_lbl = "原觸發價 +" + fmt_g(item.max_chase_pct) + "% 上限";
        }
        const Px cap_px = round_market_price(ctx, buy_cap, item.symbol, core::Round::Floor, false, std::nullopt);
        cap_px_opt = cap_px;
        resting_at_cap = new_lmt > cap_px;  // Wave 2 (A1): a gap above the cap rests AT the cap, never cancelled
        new_lmt = core::min_of(new_lmt, cap_px);
        preopen_user_lmt = x.preopen && manual_intent && item.order_type == storage::OrderKind::Lmt && item.max_buy_limit_price &&
                           item.cap_mode != storage::CapMode::RefPlusPct;
        if (preopen_user_lmt) {
            new_lmt = cap_px;  // P1-9: the user's own limit joins the 09:00 auction as is (clamped to limit-up)
            if (lu && lu->is_positive() && new_lmt > *lu) new_lmt = round_market_price(ctx, *lu, item.symbol, core::Round::Floor, false, std::nullopt);
        }
    }
    if (tw && ld && ld->is_positive() && new_lmt < *ld) {
        requeue_waiting(ctx, item,
                        std::string(x.preopen ? "今日參考價 " : "開盤價 ") + cur + fmt2(open_price) + "｜買進上限 " + cur + fmt2(new_lmt) +
                            " 低於今日跌停 " + cur + fmt2(*ld) + "，跨日排隊待價位進入漲跌停範圍",
                        60, std::string("band_wait"));
        return;
    }
    Shares qty = item.quantity;
    storage::TifType tif = normalize_tif_for_market(ctx.market(), item.tif);
    std::string trim;
    if ((resting_at_cap || is_best_open_buy) && (tif == storage::TifType::Ioc || tif == storage::TifType::Fok)) {
        tif = default_tif(ctx);
        trim = is_best_open_buy ? ("（改為 " + std::string(storage::enum_name(tif)) + " 以最佳保護限價掛單並自動追價）")
                                : ("（改為 " + std::string(storage::enum_name(tif)) + " 於上限掛單等回落）");
    }
    if (is_best_open_buy && new_lmt.is_positive()) {
        // Anti-default cash safety: if opening price rose above free cash, safely trim qty to affordable shares
        // without overdrafting or bypassing unverifiable/mismatch balance guards!
        ReservationExclusions ex;
        ex.comp_ids = x.fifo_ex;
        ex.comp_ids.insert(item.id);
        const Money open_buy_gross = buy_reservations(ctx, x.s, ex, true).open_buy_gross;
        FeeArgs fa;
        fa.extra_monthly_volume = open_buy_gross;
        fa.order_type = core::OrderType::Lmt;
        fa.tif = to_core_tif(tif);
        const Money gate_req = buy_cash_reserve_net(ctx, qty, new_lmt, item.symbol, fa, x.s);
        CashGateOptions go;
        go.ex = ex;
        go.symbol = item.symbol;
        go.notify_on_block = false;
        go.read_only = true;
        go.reserve_active_bots = true;
        const CashGateResult gate = evaluate_buy_cash_gate(ctx, gate_req, go);
        if (!gate.allowed && gate.block_code == BlockCode::InsufficientCash) {
            const Shares max_aff = max_buyable_shares(ctx, new_lmt, gate.effective_free, gate.buffer_pct, open_buy_gross, item.symbol, x.s);
            if (max_aff.is_positive() && max_aff < qty) {
                trim += "（開盤價走高，依實際可用現金自動調整為 " + fmt_qty(max_aff) + "/" + fmt_qty(qty) + " 股）";
                qty = max_aff;
            }
        }
    } else if (item.budget_cap_usd.is_positive() && open_price > orig && !manual_lmt_buy && new_lmt.is_positive()) {
        const Ratio fee = calc::effective_buy_fee_rate(ctx.market(), x.s);
        const std::int64_t per_share = core::mul_div_or_throw(new_lmt.raw(), Ratio::kScale + fee.raw(), Ratio::kScale, core::Round::Ceil);
        qty = min_shares(qty, Shares::of(item.budget_cap_usd.raw() / std::max<std::int64_t>(per_share, 100)));
    }
    if (tw && (tif == storage::TifType::Ioc || tif == storage::TifType::Fok) && qty.is_positive() && qty.count() % Shares::kTwLot != 0) {
        if (qty.count() >= Shares::kTwLot) {
            qty = Shares::tw_lots(qty.count() / Shares::kTwLot);
        } else {
            tif = storage::TifType::Rod;  // P2-11: an odd remainder of an IOC / FOK rests as ROD
        }
    }
    if (!qty.is_positive()) {
        close_row(x, item, CompStatus::Failed, "開盤重算後預算不足 1 股，已終止補償", true);
        return;
    }
    const Ratio gap = pct_diff_2dp(open_price, orig);
    const std::string open_lbl = x.preopen ? "今日參考價" : "開盤價";
    std::string desc;
    if (is_best_open_buy) {
        desc = "開盤市價最佳承接（開盤 " + cur + fmt2(open_price) + "，保護限價 " + cur + fmt2(new_lmt) + "，未成交自動追價）";
    } else if (resting_at_cap) {
        desc = open_lbl + " " + cur + fmt2(open_price) + " 高於" + cap_lbl + "，嚴守上限 " + cur + fmt2(new_lmt) + " 掛" + (ctx.profile().paper ? "" : "真實") +
               "限價單等回落（不取消，未成交每個交易日續掛）";
    } else if (preopen_user_lmt) {
        desc = "台股盤前以指定限價 " + cur + fmt2(new_lmt) + " 直接掛出參與 09:00 開盤集合競價（成交價不高於限價）";
    } else if (gap.is_negative()) {
        desc = std::string(x.preopen ? "今日參考價低於原觸發" : "開盤跳空折價") + " 改以更甜價 " + cur + fmt2(new_lmt) + " 承接";
    } else {
        desc = "開盤補償重定價 " + cur + fmt2(new_lmt);
    }
    desc += trim;
    if (qty != item.quantity) {
        item.planned_exec_qty = qty;  // crash recovery knows the exact planned quantity; the row keeps its quantity
        save(ctx, item);
    }
    LegRun run;
    if (item.source == storage::CompSource::Spot) {
        const bool adjust_odd = is_best_open_buy && !x.preopen;
        run = submit_spot_legs(x, item, qty, new_lmt, tif, "開盤補償｜" + desc + (item.note.empty() ? "" : "｜" + item.note), quote.price,
                               is_best_open_buy ? std::optional<Px>(open_price) : std::nullopt, 0, adjust_odd);
    } else {
        auto bot = ctx.db().get_bot(item.bot_id.value_or(""));
        if (!bot) return close_row(x, item, CompStatus::Failed, "機器人已不存在", false);
        if (bot->custom_etf_id) {
            return close_row(x, item, CompStatus::Failed, "自組 ETF 機器人委託禁止進入單股補償管線（Fail-Closed 防錯標買進）", true);
        }
        if (bot->strategy_type == storage::StrategyType::ClassicGrid) {
            return close_row(x, item, CompStatus::Failed, "普通網格委託由網格引擎動態掛單，禁止進入開盤補償管線（Fail-Closed 防重複買進）", true);
        }
        if (bot_paused(*bot)) {
            if (is_exit_only_cooldown(*bot)) {
                restore_or_finalize(ctx, item, "機器人拒單冷卻中，保留開盤買進補償待自動恢復");
                return;
            }
            return close_row(x, item, CompStatus::CancelledUser, "機器人已暫停，取消開盤買進補償", false);
        }
        if (item.cycle_count && *item.cycle_count != bot->cycle_count) {
            return close_row(x, item, CompStatus::CancelledUser,
                             "屬於舊輪次（第 " + std::to_string(*item.cycle_count) + " 輪 != 第 " + std::to_string(bot->cycle_count) + " 輪），取消開盤買進補償", false);
        }
        std::optional<std::int64_t> tr_idx;
        if (item.leg_type == storage::LegType::Tranche) {
            const bool is_rem = item.id.size() > 4 && item.id.compare(item.id.size() - 4, 4, "-rem") == 0;
            const auto* tr = find_tranche(*bot, item.leg_index);
            const bool status_ok = tr != nullptr && (tr->status == core::TrancheStatus::Waiting ||
                                                     (is_rem && tr->status == core::TrancheStatus::Submitted));
            if (!status_ok) {
                return close_row(x, item, CompStatus::CancelledUser,
                                 "對應第 " + std::to_string(item.leg_index) + " 批已處於 " + (tr ? std::string(core::to_string(tr->status)) : std::string("無效")) +
                                     " 狀態，略過重複買進", false);
            }
            const auto open_buys = open_buy_orders_for_tranche(ctx, bot->id, tr->index, bot->cycle_count);
            if (is_rem) {
                // P1-14: a TW split shortfall `-rem` row coexists with its already-Submitted Leg 0 sibling;
                // defer if any sibling is unclear, otherwise send only the true remaining shortfall.
                if (any_unclear(open_buys)) {
                    requeue_waiting(ctx, item, "第 " + std::to_string(item.leg_index) + " 批首腿尚待券商確認，暫緩拆單補單", 60);
                    return;
                }
                qty = min_shares(qty, remaining_tranche_shares(ctx, *bot, *tr));
                if (!qty.is_positive()) {
                    return close_row(x, item, CompStatus::CancelledUser,
                                     "第 " + std::to_string(item.leg_index) + " 批剩餘缺口股數為 0，略過重複買進", false);
                }
            } else {
                qty = min_shares(qty, max_shares(tr->planned_shares - tr->filled_shares, Shares{}));
                if (!open_buys.empty() || !qty.is_positive()) {
                    return close_row(x, item, CompStatus::CancelledUser, "第 " + std::to_string(item.leg_index) + " 批已有在途委託或已買滿，略過重複買進", false);
                }
            }
            if (qty != item.quantity && item.planned_exec_qty != qty) {
                item.planned_exec_qty = qty;
                save(ctx, item);
            }
            tr_idx = item.leg_index;
        }
        BuyExec args;
        args.tranche_index = tr_idx;
        args.quantity = qty;
        args.limit = new_lmt;
        args.note = "開盤補償｜" + desc;
        args.comp_id = item.id;
        args.idempotency_key = "comp:" + item.id;
        args.exclude_comp_ids = x.fifo_ex;
        args.resting = resting_at_cap || preopen_user_lmt || x.preopen;
        args.price_cap = cap_px_opt;
        run = execute_buy_all_legs(ctx, x.gw, bot->id, args);
    }
    settle(x, item, run, qty, desc);
}

void exec_sell(Pass& x, QueuedCompensationOrder& item, const feeds::Quote& quote, Px open_price, bool manual_intent, bool trailing) {
    EngineContext& ctx = x.ctx;
    const std::string cur(ctx.profile().cur());
    std::optional<storage::BotConfig> bot;
    std::optional<Px> floor;
    Shares qty = item.planned_exec_qty.value_or(item.quantity);
    if (item.source == storage::CompSource::Bot) {
        bot = ctx.db().get_bot(item.bot_id.value_or(""));
        if (!bot || !bot->total_shares.is_positive()) return close_row(x, item, CompStatus::Failed, "機器人無可賣持倉", false);
        if (bot->custom_etf_id) {
            return close_row(x, item, CompStatus::Failed, "自組 ETF 機器人委託禁止進入單股補償管線（Fail-Closed）", true);
        }
        if (bot->strategy_type == storage::StrategyType::ClassicGrid) {
            return close_row(x, item, CompStatus::Failed, "普通網格委託由網格引擎動態執行，禁止進入開盤補償賣出管線（Fail-Closed）", true);
        }
        if (bot_paused(*bot) && !is_exit_only_cooldown(*bot)) return close_row(x, item, CompStatus::CancelledUser, "機器人已暫停，取消開盤賣出補償", false);
        // D04-P1-4: enforce cycle_count, tier status, remaining_tier_shares & open_tier_sell_orders symmetrically with exec_buy
        if (item.cycle_count && *item.cycle_count != bot->cycle_count) {
            return close_row(x, item, CompStatus::CancelledUser,
                             "屬於舊輪次（第 " + std::to_string(*item.cycle_count) + " 輪 != 第 " + std::to_string(bot->cycle_count) +
                                 " 輪），取消開盤賣出補償",
                             false);
        }
        if (item.leg_type == storage::LegType::TpTier) {
            const bool is_rem = item.id.size() > 4 && item.id.compare(item.id.size() - 4, 4, "-rem") == 0;
            const auto* tier = find_tier(*bot, item.leg_index);
            if (tier == nullptr || tier->status == core::TierStatus::Filled) {
                return close_row(x, item, CompStatus::CancelledUser,
                                 "對應第 " + std::to_string(item.leg_index) + " 階停利已處於 " +
                                     (tier ? std::string(core::to_string(tier->status)) : std::string("無效")) + " 狀態，略過重複賣出",
                                 false);
            }
            const auto open_sells = open_tier_sell_orders(ctx, *bot, tier->tier);
            if (is_rem) {
                // P1-14: a TW split shortfall `-rem` row coexists with its already-Submitted Leg 0 sibling;
                // compute true remaining shortfall instead of blindly cancelling!
                if (any_unclear(open_sells)) {
                    requeue_waiting(ctx, item, "第 " + std::to_string(tier->tier) + " 階首腿尚待券商確認，暫緩拆單補賣", 60);
                    return;
                }
                const Shares avail_rem = (!trailing && tier->tier != 3)
                                             ? remaining_tier_shares(ctx, *bot, *tier)
                                             : free_bot_sell_shares(ctx, *bot, {}, item.id);
                qty = min_shares(qty, avail_rem);
            } else {
                if (!open_sells.empty()) {
                    return close_row(x, item, CompStatus::CancelledUser,
                                     "第 " + std::to_string(tier->tier) + " 階停利已有在途賣單，略過重複賣出", false);
                }
                if (!trailing && tier->tier != 3) {
                    qty = min_shares(qty, remaining_tier_shares(ctx, *bot, *tier));
                } else {
                    qty = min_shares(qty, bot->total_shares);
                }
            }
            if (!qty.is_positive()) {
                return close_row(x, item, CompStatus::CancelledUser,
                                 "第 " + std::to_string(tier->tier) + " 階停利剩餘可賣股數為 0，略過重複賣出", false);
            }
        } else {
            qty = min_shares(qty, bot->total_shares);
            if (!qty.is_positive()) return close_row(x, item, CompStatus::Failed, "機器人無可賣持倉", false);
        }
        if (trailing && bot->trailing_armed && bot->trailing_high_price.is_positive()) {
            const Px stop = stop_line(*bot);
            if (open_price > stop) {
                // an off-hours trailing trigger must still hold at the open: recovered above the line -> keep holding
                close_row(x, item, CompStatus::ExpiredUnfilled,
                          "開盤價 " + cur + fmt2(open_price) + " 已站回移動停利線 " + cur + fmt2(stop) + " 之上，非正規盤觸發失效，不賣出並續行追蹤停利", false);
                Json p = Json::object();
                p["item"] = storage::codec::encode_comp(item);
                x.events.push_back(make_event("trailing_stop_comp_released", std::move(p)));
                ctx.emit(x.events.back());
                return;
            }
        }
        if (!trailing && item.leg_type == storage::LegType::TpTier) {
            // Wave 2 (A2-comp): a take-profit rests at its floor (target, never below the round-trip cost)
            Px f = core::max_of(item.min_sell_floor_price.value_or(Px{}), item.original_trigger_price);
            if (x.s.protect_sell_avg_cost && bot->avg_cost.is_positive()) {
                const Ratio rt = calc::effective_roundtrip_cost_rate(ctx.market(), x.s, bot->symbol);
                f = core::max_of(f, round_market_price(ctx, mul_px(bot->avg_cost, Ratio::kScale + rt.raw(), Ratio::kScale, core::Round::Ceil), bot->symbol,
                                                       core::Round::Ceil, false, std::nullopt));
            }
            if (f.is_positive()) floor = f;
        }
    } else if (item.order_type == storage::OrderKind::Lmt && item.min_sell_floor_price) {
        floor = *item.min_sell_floor_price;
    }
    const bool pprot_sl_preopen = x.preopen && item.action == core::Action::Sell && trailing &&
                                  item.id.rfind("comp-pprot-", 0) == 0;
    const bool is_best_open_sell = !pprot_sl_preopen && item.source == storage::CompSource::Spot && item.cap_mode == storage::CapMode::BestOpen;
    const Ratio slip = trailing ? core::max_of(item.slippage_limit_pct, kExitSlipPct) : item.slippage_limit_pct;
    Px new_lmt = is_best_open_sell
                     ? best_open_marketable_price(ctx, item.symbol, core::Action::Sell, qty, open_price, 0, open_price)
                     : round_market_price(ctx, scale_pct(open_price, slip, false, core::Round::Floor), item.symbol, core::Round::Floor, true,
                                          core::Action::Sell);
    if (pprot_sl_preopen) {
        // V-P1-13: TW 08:30 pre-open protective stop-loss rests ROD at today's limit-down to guarantee opening-auction exit.
        const auto [ld_pre, lu_pre] = tw_price_limits(ctx, item.symbol);
        (void)lu_pre;
        if (ld_pre && ld_pre->is_positive()) {
            new_lmt = round_market_price(ctx, *ld_pre, item.symbol, core::Round::Ceil, true, core::Action::Sell);
        }
    }
    bool resting_at_floor = false;
    bool preopen_user_floor = false;
    std::optional<Px> floor_px_opt;
    if (floor && !trailing && !is_best_open_sell) {
        const Px floor_px = round_market_price(ctx, *floor, item.symbol, core::Round::Ceil, false, std::nullopt);
        floor_px_opt = floor_px;
        resting_at_floor = floor_px > new_lmt;
        new_lmt = core::max_of(new_lmt, floor_px);
        if (x.preopen && manual_intent && item.order_type == storage::OrderKind::Lmt && item.min_sell_floor_price) {
            const auto [ld0, lu0] = tw_price_limits(ctx, item.symbol);
            (void)lu0;
            new_lmt = (ld0 && ld0->is_positive()) ? core::max_of(floor_px, *ld0) : floor_px;
            new_lmt = round_market_price(ctx, new_lmt, item.symbol, core::Round::Ceil, false, std::nullopt);
            preopen_user_floor = true;
        }
        if (ctx.profile().tw()) {
            const auto [ld1, lu1] = tw_price_limits(ctx, item.symbol);
            (void)ld1;
            if (lu1 && lu1->is_positive() && new_lmt > *lu1) {
                requeue_waiting(ctx, item,
                                std::string(x.preopen ? "今日參考價 " : "開盤價 ") + cur + fmt2(open_price) + "｜賣出底價 " + cur + fmt2(new_lmt) +
                                    " 高於今日漲停 " + cur + fmt2(*lu1) + "，跨日排隊待價位進入漲跌停範圍",
                                60, std::string("band_wait"));
                return;
            }
        }
    }
    std::string desc;
    if (is_best_open_sell) {
        desc = "開盤市價最佳賣出（開盤 " + cur + fmt2(open_price) + "，保護限價 " + cur + fmt2(new_lmt) + "，未成交自動調價）";
    } else if (preopen_user_floor) {
        desc = "台股盤前以指定限價 " + cur + fmt2(new_lmt) + " 直接掛出參與 09:00 開盤集合競價（成交價不低於限價）";
    } else if (resting_at_floor) {
        desc = std::string(x.preopen ? "今日參考價 " : "開盤價 ") + cur + fmt2(open_price) + " 低於賣出底價，改掛" + (ctx.profile().paper ? "" : "真實") + "限價 " +
               cur + fmt2(new_lmt) + " 等反彈（不取消、不降價，未成交每個交易日續掛）";
    } else if (trailing) {
        desc = "移動停利開盤立即執行（開盤 " + cur + fmt2(open_price) + "，可成交限價 " + cur + fmt2(new_lmt) + "）";
    } else {
        desc = "開盤補償賣出限價 " + cur + fmt2(new_lmt);
    }
    if (qty != item.quantity && item.planned_exec_qty != qty) {
        item.planned_exec_qty = qty;
        save(ctx, item);
    }
    LegRun run;
    if (item.source == storage::CompSource::Spot) {
        storage::TifType sell_tif = normalize_tif_for_market(ctx.market(), item.tif);
        if (is_best_open_sell && (sell_tif == storage::TifType::Ioc || sell_tif == storage::TifType::Fok)) sell_tif = default_tif(ctx);
        const bool adjust_odd = (is_best_open_sell || trailing) && !x.preopen;
        run = submit_spot_legs(x, item, qty, new_lmt, sell_tif, "開盤補償｜" + desc + (item.note.empty() ? "" : "｜" + item.note), quote.price,
                               is_best_open_sell ? std::optional<Px>(open_price) : std::nullopt, 0, adjust_odd);
    } else {
        SellExec args;
        if (item.leg_type == storage::LegType::TpTier) args.tier_index = item.leg_index;
        args.quantity = qty;
        args.limit = new_lmt;
        args.note = "開盤補償｜" + desc;
        args.comp_id = item.id;
        args.idempotency_key = "comp:" + item.id;
        args.resting = resting_at_floor || preopen_user_floor || x.preopen;
        args.price_floor = floor_px_opt;
        args.quote_ref = quote.price;
        run = execute_sell_all_legs(ctx, x.gw, bot->id, args);
    }
    // M4-Fix-2 P1-22 + V-08: cap Spot SELL remainder strictly to actual remaining unreserved held shares (covers
    // T+0 locks & partial TW splits while NEVER spawning a 30-day zombie `-rem` row when shares were already sold!)
    Shares settle_planned = qty;
    if (item.source == storage::CompSource::Spot) {
        const auto pos = ctx.db().get_manual_position(item.symbol);
        const Shares held_now = pos ? pos->shares : Shares{};
        const Shares unres_held = max_shares(held_now - reserved_manual_sell_shares(ctx, item.symbol, item.id), Shares{});
        settle_planned = min_shares(max_shares(item.quantity, qty), run.sent + unres_held);
    }
    settle(x, item, run, settle_planned, desc);
}

void process_item(Pass& x, QueuedCompensationOrder item) {
    EngineContext& ctx = x.ctx;
    // V-P1-3: skip future-dated or backed-off rows BEFORE hitting SQLite order lookups (except cash-deferred rows
    // whose cash_epoch advanced since deferral).
    if (!x.force && item.target_et_date && !x.sess.et_date_str.empty() && *item.target_et_date > x.sess.et_date_str) return;
    if (!x.force && iso_in_future(ctx, item.next_retry_at)) {
        const auto cit = ctx.balance().comp_cash_defer_epoch.find(item.id);
        const bool cash_woken = (item.cash_deferred || item.wait_code == "cash_wait") &&
                                cit != ctx.balance().comp_cash_defer_epoch.end() && cit->second != ctx.balance().cash_epoch;
        if (!cash_woken) return;
    }
    if (auto existing = find_existing_comp_order(ctx, item.id)) {
        finalize_with_existing_order(ctx, item, *existing);
        return;
    }
    // P0-1: defensive re-check against all rolled original orders before claiming so a delayed fill on any
    // rolled parent order can NEVER cause a duplicate buy/sell on the next trading day.
    if (!item.rolled_order_ids.empty()) {
        Shares orig_rem_sum;
        bool any_found = false;
        for (const auto& oid : item.rolled_order_ids) {
            if (const auto orig = ctx.db().get_order_by_id(oid)) {
                any_found = true;
                orig_rem_sum = orig_rem_sum + remaining(*orig);
            }
        }
        if (any_found) {
            if (!orig_rem_sum.is_positive()) {
                close_row(x, item, CompStatus::CancelledUser, "原委託已全數成交，作廢隔日續掛補償單（防重複送單）", false);
                return;
            }
            if (orig_rem_sum < item.quantity) {
                const Shares old_qty = item.quantity;
                if (item.action == core::Action::Buy && item.budget_cap_usd.is_positive()) {
                    if (item.cap_mode != storage::CapMode::BestOpen && item.max_buy_limit_price && item.max_buy_limit_price->is_positive()) {
                        item.budget_cap_usd = buy_cash_reserve_net(ctx, orig_rem_sum, *item.max_buy_limit_price, item.symbol, {}, x.s);
                    } else if (old_qty.is_positive()) {
                        item.budget_cap_usd = mul_frac_2dp(item.budget_cap_usd, orig_rem_sum.count(), old_qty.count());
                    }
                }
                item.quantity = orig_rem_sum;
                save(ctx, item);
            }
        }
    }
    if (item.source == storage::CompSource::Bot) {
        auto bot = ctx.db().get_bot(item.bot_id.value_or(""));
        if (bot && bot->custom_etf_id) {
            close_row(x, item, CompStatus::Failed, "自組 ETF 機器人委託禁止進入單股補償管線（Fail-Closed 防錯標買進）", true);
            return;
        }
        if (bot && bot_paused(*bot)) {
            if (bot->pause_reason.value_or("") == "auto_reject_cooldown") {
                if (item.action != core::Action::Sell) return;  // Wave 1 (4): the cooldown suspends buys only
            } else {
                return close_row(x, item, CompStatus::CancelledUser, "機器人已暫停，取消開盤補償送單", false);
            }
        }
        if (bot && bot->buy_paused && item.action == core::Action::Buy) {
            return close_row(x, item, CompStatus::CancelledUser, "機器人已停止加碼（只賣不買），取消開盤買進補償", false);
        }
        if (bot && item.action == core::Action::Buy && bot_exit_active(*bot)) return;  // red-team P1-1
    }
    const bool manual_intent = item.source == storage::CompSource::Spot || item.leg_type == storage::LegType::ManualBot;
    const bool pprot_sl_preopen = x.preopen && item.action == core::Action::Sell && item.is_trailing_stop &&
                                  item.id.rfind("comp-pprot-", 0) == 0;
    const auto user_limit = item.action == core::Action::Buy ? item.max_buy_limit_price : item.min_sell_floor_price;
    if (x.preopen && manual_intent && !pprot_sl_preopen && !x.force && (item.order_type == storage::OrderKind::Mkt || !user_limit)) {
        // P1-9: a market intent waits for 09:00's first REAL trade instead of resting at yesterday's close
        // (V-P1-13: protective stop-loss comp-pprot-* rows execute at 08:30 via today's limit-down instead).
        note_waiting(x, item, "preopen_wait", "台股盤前（08:30–09:00）尚無真實成交價：市價意圖延至 09:00 首筆真實成交後以保護限價送出");
        return;
    }
    // P1-2: defer TW comp-pprot-* while corporate-action exit freeze or pending-verify is active (even before ref loads)!
    if (ctx.market() == core::Market::TW && item.id.rfind("comp-pprot-", 0) == 0 &&
        corp_action_exit_frozen(ctx, prot_exit_freeze_key(item.symbol))) {
        note_waiting(x, item, "corp_action_frozen", "除權息檢核未確認或凍結中，暫緩執行保護委託");
        return;
    }
    const auto quote = safe_quote(ctx, item.symbol);
    if (!quote) return;
    Px open_price;
    if (x.preopen) {
        Px ref;
        try {
            ref = ctx.broker().get_reference_price(item.symbol).value_or(Px{});
        } catch (const std::exception&) {
            ref = Px{};
        }
        if (!ref.is_positive() && !ctx.profile().paper) return;
        open_price = ref.is_positive() ? ref : (quote->prev_close.is_positive() ? quote->prev_close : quote->price);
        if (!open_price.is_positive() || quote->is_halted) return;
    } else {
        // V-P1-13 + P1-02 + CRO-P1-03 + P1-04 (D12): sell comps allow exit-grade; active/rolled/BestOpen buy comps allow US thin-RTH.
        const bool buy_thin = item.source == storage::CompSource::Spot || item.cap_mode == storage::CapMode::BestOpen ||
                              !item.rolled_order_ids.empty();
        const bool tradable = item.action == core::Action::Sell
                                  ? (quote_exit_tradable(ctx, *quote, x.sess) && us_exit_trigger_grade(ctx, *quote, x.sess))
                                  : ((quote_tradable(ctx, *quote, true) && us_trigger_grade(ctx, *quote, x.sess)) ||
                                     (buy_thin && x.sess.is_rth && us_thin_rth_tradable(ctx, *quote, x.sess)));
        if (!tradable) return;
        open_price = quote->price;
    }
    const bool trailing = item.is_trailing_stop || (item.source == storage::CompSource::Bot && item.action == core::Action::Sell &&
                                                    item.leg_type == storage::LegType::TpTier && item.leg_index == 3);
    if (item.action == core::Action::Buy && disposition_blocks_buy(ctx, item.symbol, item.quantity)) {
        note_waiting(x, item, "disposition_buy_hold", item.symbol + " 為需預收款之處置股，暫停買進（意圖保留，解除處置後自動恢復）");
        if (item.bot_id) {
            if (auto b = ctx.db().get_bot(*item.bot_id); b && !b->custom_etf_id) {
                if (auto ev = sync_bot_disposition_hold(ctx, *b, true)) x.events.push_back(*ev);
            }
        }
        return;
    }
    if (item.action == core::Action::Sell && item.source == storage::CompSource::Spot) {
        // V-08: check full SellLockReport for BOTH US & TW Spot sells; close immediately when position is flat!
        const SellLockReport lk = manual_sell_lock(ctx, item.symbol, item.id);
        if (!lk.held.is_positive()) {
            close_row(x, item, CompStatus::ExpiredUnfilled, "手動現股庫存已歸零，終止預約賣出補償單（防誤賣後續新倉）", false);
            return;
        }
        if (!lk.sellable.is_positive()) {
            if (ctx.profile().tw() && lk.t0_locked.is_positive()) {
                note_waiting(x, item, "t1_locked", "台股當日買進股數不可當日賣出，已保留賣出意圖，次一交易日 08:30 自動出場");
            } else if (lk.reserved.is_positive() || (lk.broker_cap && !lk.broker_cap->is_positive())) {
                item.next_retry_at = core::format_iso_utc(ctx.now_ms() + 60'000);
                note_waiting(x, item, "shares_reserved", "手動現股目前全數由其他在途賣單圈存中，暫留佇列待釋放後重試");
            } else {
                close_row(x, item, CompStatus::ExpiredUnfilled, "手動現股已無可賣庫存，終止預約賣出補償單", false);
            }
            return;
        }
        if (lk.sellable < item.quantity) item.planned_exec_qty = lk.sellable;
    } else if (item.action == core::Action::Sell && ctx.profile().tw()) {
        // Wave 2 (A3): shares bought today are never sold today -> the intent waits for the next 08:30
        const auto b = ctx.db().get_bot(item.bot_id.value_or(""));
        const Shares free = b ? bot_sell_lock(ctx, *b, item.id).sellable : Shares{};
        const bool holds = b && b->total_shares.is_positive();
        if (!free.is_positive() && holds) {
            note_waiting(x, item, "t1_locked", "台股當日買進股數不可當日賣出，已保留賣出意圖，次一交易日 08:30 自動出場");
            return;
        }
    }
    if (!ctx.db().claim_compensation_order(item.id, CompStatus::Queued)) return;
    comp_transition(item, CompStatus::Processing);  // mirrors the atomic claim (Queued -> Processing) in memory
    item.cash_deferred = false;  // V-P1-02: mirror DB claim_compensation_order clear in memory so saves never resurrect stale flag
    item.wait_code.clear();      // V-P1-07: clear stale wait_code & old cash defer epoch on claim
    ctx.balance().comp_cash_defer_epoch.erase(item.id);
    if (item.planned_exec_qty) save(ctx, item);
    try {
        if (item.action == core::Action::Buy) {
            exec_buy(x, item, *quote, open_price, manual_intent);
        } else {
            exec_sell(x, item, *quote, open_price, manual_intent, trailing);
        }
    } catch (const std::exception& e) {
        // P1-1: never blindly re-queue: an order that reached the broker finalizes the row
        if (auto existing = find_existing_comp_order(ctx, item.id)) {
            finalize_with_existing_order(ctx, item, *existing);
            return;
        }
        const std::string friendly = core::text::user_facing_broker_error(e.what());
        if (requeue_waiting(ctx, item, "尚未送出委託：執行異常（" + friendly + "，意圖保留，5 分鐘後自動重試）", 300) == RestoreOutcome::Restored) {
            notify_waiting_throttled(ctx, item, friendly);
        }
    }
}

std::vector<EngineEvent> run_pass(EngineContext& ctx, OrderGateway& gw, bool force, const std::string& symbol) {
    std::vector<EngineEvent> events;
    // V-P1-16: defense-in-depth — never run housekeeping (recover_stuck_processing) or execute comps before startup recovery finishes.
    if (!ctx.recovery_complete()) return events;
    const storage::AppSettings s = ctx.settings();
    const market::MarketSessionInfo sess = ctx.session(&s);
    for (auto& e : queue_housekeeping(ctx, sess)) events.push_back(std::move(e));
    if (ctx.kill().latched() || ctx.kill().is_active(s.kill_switch)) return events;
    if (!force && !sess.can_execute_rth_now) return events;
    if (symbol.empty()) {
        // M4-C1: custom-ETF basket rows (manual ETF trades + ETF-bot baskets) run through the ETF engine
        for (auto& e : etf::process_custom_etf_compensations(ctx, gw, force)) events.push_back(std::move(e));
        for (auto& e : etf::process_etf_bot_compensations(ctx, gw, force)) events.push_back(std::move(e));
    }
    std::vector<QueuedCompensationOrder> queued;
    for (auto& c : ctx.db().list_compensation_orders(std::string("queued"))) {
        if (c.custom_etf_id || c.source == storage::CompSource::CustomEtf) continue;  // ETF baskets: the ETF engine
        if (!symbol.empty() && c.symbol != symbol) continue;
        queued.push_back(std::move(c));
    }
    if (queued.empty()) return events;
    if (!ctx.profile().paper && !ctx.broker().is_healthy()) return events;  // P1-2: never claim while disconnected
    std::sort(queued.begin(), queued.end(),
              [](const auto& a, const auto& b) { return a.created_at != b.created_at ? a.created_at < b.created_at : a.id < b.id; });
    for (std::size_t i = 0; i < queued.size(); ++i) {
        auto live = ctx.db().get_compensation_order(queued[i].id);
        if (!live || live->status != CompStatus::Queued) continue;
        Pass x{ctx, gw, s, sess, ctx.profile().tw() && sess.is_preopen_auction, force, {live->id}, events};
        for (std::size_t k = i + 1; k < queued.size(); ++k) {
            if (queued[k].action == core::Action::Buy) x.fifo_ex.insert(queued[k].id);  // R2 P2-B: FIFO, never deadlock
        }
        try {
            process_item(x, *live);
        } catch (const std::exception& e) {
            ctx.runtime().last_eval_errors.push_back("comp " + live->id + ": " + e.what());
            log_event(core::LogLevel::Error, "compensation_item_failed", {{"comp_id", live->id}, {"error", std::string(e.what())}});
        }
    }
    return events;
}

}  // namespace

std::vector<EngineEvent> process_compensation_queue(EngineContext& ctx, OrderGateway& gw, bool force_simulate_open) {
    return run_pass(ctx, gw, force_simulate_open, {});
}

std::vector<EngineEvent> process_compensation_symbol(EngineContext& ctx, OrderGateway& gw, const std::string& symbol) {
    return run_pass(ctx, gw, false, symbol);
}

}  // namespace gt::engine
