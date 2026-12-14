// GridTrader route C - M4-A settlement cash reconciliation & broker cash sync (see cash_sync.hpp).
#include "engine/cash_sync.hpp"

#include "core/civil_time.hpp"
#include "core/fixed.hpp"
#include "core/log.hpp"
#include "core/text.hpp"
#include "engine/cash_gate.hpp"
#include "engine/order_sync.hpp"
#include "engine/reconcile.hpp"
#include "engine/reservations.hpp"
#include "engine/settlement_fallback.hpp"
#include "market/settlement.hpp"
#include "storage/codec_common.hpp"

#include <algorithm>
#include <map>

namespace gt::engine {
namespace {

void keep_fallback_cache(EngineContext& ctx, const broker::BrokerAccountBalance& bal) {
    auto& c = ctx.balance();
    c.verified.reset();
    c.unverified = bal;
    c.settlement_fallback_active = true;
    c.fail_until_mono_ms = ctx.mono_ms() + 10'000;
}

Money tolerance_of(const storage::AppSettings& s) { return max_money(s.cash_reconcile_tolerance_usd, kCent); }

// V-P1-02 + CRO-P1-05: reject cash-sync overwrite on incomplete recovery, unhealthy broker, blocking post_snap,
// processing comp, corrupt rows, or ambiguous in-flight legs; allow safe resting orders per RestingSyncPolicy.
bool check_sync_blockers(EngineContext& ctx, bool allow_paper_unhealthy, std::string* out_reason,
                         RestingSyncPolicy pol = {}, bool prefunded = false) {
    const auto fail = [&](std::string msg) {
        if (out_reason) *out_reason = std::move(msg);
        return true;
    };
    if (!allow_paper_unhealthy && !ctx.broker().is_healthy())
        return fail("券商尚未連線或處於降級／補同步狀態，禁止覆寫本機交割戶餘額以防遲來成交雙重記帳");
    if (!ctx.profile().paper && !ctx.recovery_complete()) return fail("啟動復原尚未完成，禁止此時覆寫本機交割戶餘額");
    const auto open_s = ctx.db().list_open_orders_safe();
    const auto rev_s = ctx.db().list_needs_review_orders_safe();
    const auto proc_s = ctx.db().list_compensation_orders_safe(std::string("processing"));
    const auto bots_s = ctx.db().list_bots_safe();
    if (!open_s.corrupt.empty() || !rev_s.corrupt.empty() || !proc_s.corrupt.empty() || !bots_s.corrupt.empty())
        return fail("帳本存在損毀資料列，禁止覆寫本機交割戶餘額以防帳務失真");
    if (has_blocking_post_snap(ctx, !prefunded && pol.allow_safe_buy, open_s.valid))
        return fail("剛送出或剛成交的委託正等待券商更新最新餘額，請約 30–60 秒後再試");
    std::size_t blocking_open = 0;
    for (const auto& o : open_s.valid) {
        const bool ok_side = o.action == core::Action::Sell ? pol.allow_safe_sell : pol.allow_safe_buy;
        if (!ok_side || !is_tw_resting_order_safe(o)) ++blocking_open;
    }
    if (blocking_open > 0 || !rev_s.valid.empty()) {
        return fail("尚有 " + std::to_string(blocking_open) + " 筆在途掛單與 " + std::to_string(rev_s.valid.size()) +
                    " 筆待核對委託，禁止此時覆寫交割戶餘額以免產生假購買力");
    }
    if (!proc_s.valid.empty())
        return fail("尚有 " + std::to_string(proc_s.valid.size()) + " 筆預約單正在送出中，請稍候數秒待券商回報後再同步");
    for (const auto& b : bots_s.valid) {
        for (const auto& tr : b.tranches) {
            if (tr.status == core::TrancheStatus::Staged || tr.status == core::TrancheStatus::CancelPending ||
                tr.status == core::TrancheStatus::Unknown || (!pol.allow_safe_buy && tr.status == core::TrancheStatus::Submitted))
                return fail("機器人 " + b.name + " 尚有在途分批委託，禁止此時覆寫交割戶餘額");
        }
        for (const auto& tp : b.tp_tiers) {
            if (tp.status == core::TierStatus::Staged || tp.status == core::TierStatus::CancelPending ||
                tp.status == core::TierStatus::Unknown || (!pol.allow_safe_sell && tp.status == core::TierStatus::Submitted))
                return fail("機器人 " + b.name + " 尚有在途停利委託，禁止此時覆寫交割戶餘額");
        }
    }
    return false;
}

Json base_report(EngineContext& ctx, const storage::AccountPools& p, Money reserved, Money tol) {
    return Json{{"currency", std::string(ctx.profile().currency())},
                {"local_broker_cash_usd", money_json(r2(p.broker_cash_usd))},
                {"local_skimmed_pool_usd", money_json(r2(p.skimmed_cash_pool_usd))},
                {"local_expected_broker_usd", money_json(r2(p.broker_cash_usd + p.skimmed_cash_pool_usd))},
                {"local_reserved_buy_usd", money_json(reserved)},
                {"effective_broker_cash_usd", nullptr},
                {"tolerance_usd", money_json(tol)},
                {"auto_synced", false}};
}

bool brand_new_empty_live(EngineContext& ctx, const storage::AccountPools& p) {
    if (!core::is_live(ctx.account()) || p.balance_confirmed != false) return false;
    for (const Money m : {p.broker_cash_usd, p.emergency_cash_usd, p.sgov_parked_usd, p.skimmed_cash_pool_usd}) {
        if (abs_money(m) > kCent) return false;
    }
    const auto bots = ctx.db().list_bots_safe();
    const auto manual = ctx.db().list_manual_positions_safe();
    const auto etfs = ctx.db().list_custom_etfs_safe();
    return bots.valid.empty() && bots.corrupt.empty() && manual.valid.empty() && manual.corrupt.empty() && etfs.valid.empty() &&
           etfs.corrupt.empty() && ctx.db().list_orders(1).empty();
}

struct SettledTotalEval {
    Money avail;
    Money total;
    Money pend;
    Money payable;
    Money receivable;
    Money verified_payable;
    Money effective_payable;
    Money eff_total;
    Money sync_eff_total;
    Money diff;
    Money adjusted;
    std::optional<TwCombinedPayable> tw_p;
    std::optional<UsSellSettlement> us_s;
    Money gate_buy;
    Money gate_sell;
    bool fills_failed{false};
};

SettledTotalEval evaluate_settled_totals(EngineContext& ctx, const AccountProfile& prof, const storage::AppSettings& s,
                                         const storage::AccountPools& pools, const BuyReservations& res, Money confirmed_res,
                                         Money skimmed, Money local_expected, const broker::BrokerAccountBalance& bal) {
    SettledTotalEval ev;
    ev.avail = r2(bal.available_cash);
    ev.total = r2(bal.total_cash ? *bal.total_cash : ev.avail + confirmed_res);
    ev.pend = r2(bal.pending_settlement);
    ev.payable = r2(max_money(bal.pending_payable, max_money(-ev.pend, Money{})));
    ev.receivable = r2(max_money(bal.pending_receivable, max_money(ev.pend, Money{})));
    ev.verified_payable = ev.payable;
    ev.eff_total = r2(ev.total + ev.pend);
    ev.diff = r2(ev.eff_total - local_expected);
    ev.adjusted = ev.diff;
    try {
        const auto gate = recent_unsettled_fill_cashflows(ctx, 0, 0);
        ev.gate_buy = gate.first;
        ev.gate_sell = gate.second;
        if (!bal.buy_settlements_prefunded && ctx.market() == core::Market::TW && !prof.paper && !prof.simulated_cash) {
            ev.tw_p = tw_combined_payable(ctx, bal, ev.payable);
        }
        std::optional<Money> us_unposted;
        std::optional<PrefundedSettlementInputs> pf;
        if (bal.buy_settlements_prefunded ||
            (ctx.market() == core::Market::US && !prof.paper && !prof.simulated_cash)) {
            pf = prefunded_settlement_inputs(ctx, bal);
            ev.us_s = pf->us_sell;
            us_unposted = pf->unposted_sell;
            if (bal.buy_settlements_prefunded) ev.verified_payable = pf->payable;
        }
        const Money local_free = r2(max_money(pools.broker_cash_usd - res.all, Money{}));
        const Money bp_headroom = us_prefunded_bp_earmark_headroom(ctx, s);
        const Money pf_buy = (bal.buy_settlements_prefunded && pf) ? pf->recent_buy_fills : ev.gate_buy;
        const std::optional<Money> pf_pay =
            (bal.buy_settlements_prefunded && pf) ? std::optional<Money>(pf->payable) : std::nullopt;
        const LiveBalanceBounds bnd = compute_live_balance_bounds(
            bal, local_free, local_expected, skimmed, res.all, res.unconfirmed, pf_buy, ev.gate_sell, ev.tw_p, us_unposted,
            bp_headroom, res.broker_open, pf_pay);
        if (ev.tw_p && ev.tw_p->has_adjusted_broker_payable) {
            ev.payable = min_money(ev.payable, ev.tw_p->adjusted_broker_payable);
        }
        if (ev.tw_p && ev.tw_p->has_adjusted_broker_receivable) {
            ev.receivable = min_money(ev.receivable, ev.tw_p->adjusted_broker_receivable);
        }
        ev.effective_payable = bnd.effective_payable;
        ev.adjusted = bnd.cash_diff;
        ev.eff_total = r2(local_expected + ev.adjusted);
        ev.diff = ev.adjusted;
    } catch (const std::exception&) {
        ev.fills_failed = true;
        ev.adjusted = ev.diff;
    }
    // D01-P2-01 + audit D01-P2-1: when syncing pools.broker_cash_usd, exclude limit-vs-fill price spread on fills AND
    // on unkeyed US sell fallback use conservative future_sell - receivable so EOD spread release cannot mint cash.
    ev.sync_eff_total = ev.eff_total;
    if (!ev.fills_failed && bal.buy_settlements_prefunded && bal.total_cash) {
        const Money cons_unposted =
            (ev.us_s && ev.us_s->unkeyed_fallback && ev.receivable.is_positive())
                ? r2(max_money(ev.us_s->future_sell - ev.receivable, Money{}))
                : (ev.us_s ? ev.us_s->unposted_sell_credit : Money{});
        const Money sync_bp_headroom = us_prefunded_bp_earmark_headroom(ctx, s, {}, false);
        const PrefundedSettlementInputs cons_pf = prefunded_settlement_inputs(ctx, bal);
        ev.sync_eff_total = compute_prefunded_balance_net(ev.total, ev.avail, res.broker_open, cons_pf.payable, ev.receivable,
                                                          cons_unposted, cons_pf.recent_buy_fills, sync_bp_headroom)
                                .settled_total;
    }
    return ev;
}

bool confirm_large_auto_sync_probe(EngineContext& ctx, const AccountProfile& prof,
                                   const storage::AccountPools& pools, const BuyReservations& res, Money confirmed_res,
                                   Money skimmed, Money local_expected, Money tol, Money first_sync_eff_total,
                                   bool allow_fallback, broker::BrokerAccountBalance& in_out_bal,
                                   SettledTotalEval& in_out_ev, std::string* out_reject_reason) {
    std::optional<broker::BrokerAccountBalance> bal2;
    std::string err_msg;
    try {
        bal2 = ctx.broker().get_account_balance();
    } catch (const std::exception& ex) {
        err_msg = core::text::sanitize_sensitive_text(ex.what());
    }
    if (!bal2) {
        if (out_reject_reason) *out_reject_reason = err_msg.empty() ? std::string("二次驗證餘額失敗") : err_msg;
        return false;
    }
    if (core::text::ascii_upper(bal2->currency) != prof.currency()) {
        if (out_reject_reason) {
            *out_reject_reason = "二次驗證幣別不一致（" + core::text::sanitize_sensitive_text(bal2->currency) + "）";
        }
        return false;
    }
    bool probe2_fallback = false;
    if (!bal2->settlement_verified) {
        if (!allow_fallback || !bal2->buy_settlements_prefunded || !bal2->total_cash) {
            if (out_reject_reason) {
                *out_reject_reason = !bal2->settlement_error.empty() ? bal2->settlement_error : std::string("二次驗證未交割明細無法確認");
            }
            return false;
        }
        const auto fb2 = evaluate_settlement_fallback(ctx, *bal2, {true, true, std::nullopt, 0});
        if (!fb2.allowed) {
            if (out_reject_reason) *out_reject_reason = "二次驗證補償核對未通過（" + fb2.reason + "）";
            return false;
        }
        probe2_fallback = true;
    }
    if (bal2->available_cash.is_negative()) {
        if (out_reject_reason) *out_reject_reason = "二次驗證可用餘額為負數（數值異常）";
        return false;
    }
    const storage::AppSettings s = ctx.settings();
    const SettledTotalEval ev2 = evaluate_settled_totals(ctx, prof, s, pools, res, confirmed_res, skimmed, local_expected, *bal2);
    const bool tw_clear2 = !ev2.tw_p || !ev2.tw_p->t0_debit_unconfirmed;
    if (ev2.fills_failed || !tw_clear2 || !ev2.total.is_positive()) {
        if (out_reject_reason) *out_reject_reason = "二次驗證交割或餘額狀態不完整";
        return false;
    }
    if (probe2_fallback) {
        if (ev2.us_s && ev2.us_s->unposted_sell_credit.is_positive()) {
            if (out_reject_reason) *out_reject_reason = "二次驗證期間存在未入帳賣出款，暫停補償自動對齊";
            return false;
        }
        if (const auto hold_err2 = check_us_fallback_hold_within_tol(
                ctx, s, *bal2, ev2.effective_payable, ev2.us_s ? ev2.us_s->unposted_sell_credit : Money{}, {}, res, tol, true)) {
            if (out_reject_reason) *out_reject_reason = *hold_err2;
            return false;
        }
    }
    const Money probe_tol = min_money(tol, Money::from_units(ctx.market() == core::Market::TW ? 100 : 5));
    if (abs_money(ev2.sync_eff_total - first_sync_eff_total) > probe_tol || abs_money(ev2.adjusted) <= tol) {
        if (out_reject_reason) {
            *out_reject_reason = "二次驗證有效餘額不一致或已回復（" + std::string(prof.cur()) + fmt2(first_sync_eff_total) +
                                 " vs " + std::string(prof.cur()) + fmt2(ev2.sync_eff_total) + "）";
        }
        return false;
    }
    in_out_bal = *bal2;
    in_out_ev = ev2;
    return true;
}

broker::BrokerAccountBalance fetch_and_recheck_balance(EngineContext& ctx, std::uint64_t& out_gen,
                                                       const char* sync_err_msg, const std::string& no_bal_msg) {
    bool sync_had_err = false;
    try {
        (void)sync_broker_orders(ctx, false, true, &sync_had_err);
    } catch (const std::exception&) {
        sync_had_err = true;
    }
    if (sync_had_err) throw EngineError(sync_err_msg);
    out_gen = ctx.balance().gen;
    const auto bal = ctx.broker().get_account_balance();
    if (!bal) throw EngineError(no_bal_msg);
    std::string recheck_err;
    if (!recheck_tw_resting_orders_after_balance(ctx, *bal, out_gen, &recheck_err)) throw EngineError(recheck_err);
    return *bal;
}

}  // namespace

CashReport build_cash_report(EngineContext& ctx, const storage::AppSettings& s, std::size_t open_orders,
                             std::size_t needs_review, std::optional<bool> prefetched_positions_matched,
                             std::size_t prefetched_positions_checked) {
    const AccountProfile& prof = ctx.profile();
    const std::string cur(prof.cur()), ccy_zh(prof.ccy_zh()), settle(prof.settle_label());
    storage::AccountPools pools = ctx.pools();
    BuyReservations res = buy_reservations(ctx, s, {}, true);
    Money confirmed_res = r2(max_money(res.all - res.unconfirmed, Money{}));
    // D01-P2-5: defensively clamp skimmed >= 0 so corrupt/negative skimmed can never inflate broker_cash_usd
    const Money skimmed = r2(max_money(pools.skimmed_cash_pool_usd, Money{}));
    const Money tol = tolerance_of(s);
    CashReport rep;
    rep.tolerance = tol;
    rep.json = base_report(ctx, pools, res.all, tol);
    const std::uint64_t bal_gen_before = ctx.balance().gen;
    std::optional<broker::BrokerAccountBalance> bal;
    if (!prof.simulated_cash) {
        try {
            bal = ctx.broker().get_account_balance();
        } catch (const std::exception&) {
            bal.reset();
        }
        if (bal && core::text::ascii_upper(bal->currency) != prof.currency()) bal.reset();  // never misread a currency
    }
    if (!bal) {
        rep.supported = false;
        rep.status = "unsupported";
        rep.json["supported"] = false;
        rep.json["status"] = rep.status;
        rep.json["message"] = prof.simulated_cash ? "模擬帳號以本機模擬資金池為準，不與券商餘額對帳"
                                                  : "券商目前未回傳明確 " + std::string(prof.currency()) +
                                                        " 交割戶餘額（已安全停用自動對帳以防幣別誤讀）";
        ctx.last_cash_report() = rep;
        return rep;
    }
    rep.supported = true;
    rep.json["supported"] = true;
    const Money avail = r2(bal->available_cash);
    Money total = r2(bal->total_cash ? *bal->total_cash : avail + confirmed_res);
    Money local_expected = r2(pools.broker_cash_usd + skimmed);
    rep.local_expected = local_expected;
    rep.json["broker_available_cash_usd"] = money_json(avail);
    rep.json["broker_total_cash_usd"] = money_json(total);
    bool using_fallback = false;
    SettlementFallbackVerdict fb_verdict;
    if (!bal->settlement_verified) {
        SettlementFallbackOptions fb_opt;
        fb_opt.force_fresh_trades = true;
        fb_opt.prefetched_positions_matched = prefetched_positions_matched;
        fb_opt.prefetched_positions_checked = prefetched_positions_checked;
        fb_verdict = evaluate_settlement_fallback(ctx, *bal, fb_opt);
        auto& c = ctx.balance();
        c.verified.reset();
        c.unverified = bal;
        c.fail_until_mono_ms = ctx.mono_ms() + 10'000;
        if (!fb_verdict.allowed) {
            note_settlement_verification(ctx, *bal, false, fb_verdict.reason, fb_verdict.positions_checked, fb_verdict.trades_checked);
            rep.status = "unverified";
            rep.json["status"] = rep.status;
            rep.json["diff_usd"] = money_json(Money{});
            rep.json["adjusted_diff_usd"] = money_json(Money{});
            const std::string why = bal->settlement_error.empty() ? std::string("settlements 查詢異常") : bal->settlement_error;
            const std::string fb_why = fb_verdict.reason.empty() ? std::string() : ("；補償核對未通過：" + fb_verdict.reason);
            rep.json["message"] = "券商 " + settle + " 未交割款明細暫無法確認（" + why + fb_why + "），暫停資金差額判定與自動對齊，待恢復後自動重對帳";
            ctx.last_cash_report() = rep;
            return rep;
        }
        using_fallback = true;
        absorb_post_snap_from_balance(ctx, *bal);
    } else {
        if (const auto zero_err = reject_verified_zero_balance_maintenance(ctx, *bal)) {
            rep.status = "unverified";
            rep.json["status"] = rep.status;
            rep.json["diff_usd"] = money_json(Money{});
            rep.json["adjusted_diff_usd"] = money_json(Money{});
            rep.json["message"] = *zero_err;
            ctx.last_cash_report() = rep;
            return rep;
        }
        note_settlement_verification(ctx, *bal, false);
        seed_live_balance_cache(ctx, *bal, std::nullopt, false);
    }
    // D01-P3-01: recompute reservations after seed_live_balance_cache / absorb_post_snap may have cleared post_snap entries.
    res = buy_reservations(ctx, s, {}, true);
    confirmed_res = r2(max_money(res.all - res.unconfirmed, Money{}));
    total = r2(bal->total_cash ? *bal->total_cash : avail + confirmed_res);
    rep.json["broker_total_cash_usd"] = money_json(total);
    rep.json["local_reserved_buy_usd"] = money_json(res.all);
    SettledTotalEval ev = evaluate_settled_totals(ctx, prof, s, pools, res, confirmed_res, skimmed, local_expected, *bal);
    {
        const Money unp = ev.us_s ? ev.us_s->unposted_sell_credit : Money{};
        const std::optional<std::string> hold_err =
            (using_fallback && ev.fills_failed)
                ? std::optional<std::string>("無法讀取近期成交明細以驗證未明圈存")
                : validate_balance_maintenance_or_fallback_hold(ctx, s, *bal, local_expected, ev.verified_payable,
                                                                ev.effective_payable, unp, {}, res, tol, using_fallback, true);
        if (hold_err) {
            if (using_fallback) note_settlement_verification(ctx, *bal, false, *hold_err);
            rep.status = "unverified";
            rep.json["status"] = rep.status;
            rep.json["diff_usd"] = money_json(Money{});
            rep.json["adjusted_diff_usd"] = money_json(Money{});
            const std::string why = bal->settlement_error.empty() ? std::string("settlements 查詢異常") : bal->settlement_error;
            rep.json["message"] = using_fallback
                                      ? ("券商 " + settle + " 未交割款明細暫無法確認（" + why + "；" + *hold_err +
                                         "），暫停資金差額判定與自動對齊，待恢復後自動重對帳")
                                      : *hold_err;
            ctx.last_cash_report() = rep;
            return rep;
        }
        if (using_fallback) {
            note_settlement_verification(ctx, *bal, true, "", fb_verdict.positions_checked, fb_verdict.trades_checked);
        }
    }
    bool mismatch = abs_money(ev.adjusted) > tol;
    bool auto_synced = false;
    bool fee_rebate_adjusted = false;
    const bool new_live = brand_new_empty_live(ctx, pools);
    // Automatically align using the exact settlement-adjusted net cash (sync_eff_total) whenever no in-flight order/race
    // exists and TW T=0 bank debit is not unconfirmed (never hard-block normal T+1 / T+2 settlements).
    const bool tw_t0_clear = !ev.tw_p || !ev.tw_p->t0_debit_unconfirmed;
    const RestingSyncPolicy rpol = resting_sync_policy(ctx, *bal);
    const bool any_resting_ok = rpol.allow_safe_sell || rpol.allow_safe_buy;
    const bool auto_sync_ready = !check_sync_blockers(ctx, prof.paper, nullptr, rpol, bal->buy_settlements_prefunded);
    const Money candidate_cash = r2(ev.sync_eff_total - skimmed);
    const Money sync_delta = r2(candidate_cash - pools.broker_cash_usd);
    const Money min_large_jump = Money::from_units(ctx.market() == core::Market::TW ? 1500 : 50);
    const Money cap_large_jump = Money::from_units(ctx.market() == core::Market::TW ? 15000 : 500);
    const Money pct_jump = min_money(cap_large_jump, mul_frac_2dp(max_money(local_expected, Money{}), 1, 10));
    const bool large_jump = !new_live && abs_money(sync_delta) >= max_money(min_large_jump, pct_jump);
    const bool fb_auto_ok = !using_fallback ||
                            (bal->buy_settlements_prefunded && bal->total_cash.has_value() && !ev.fills_failed &&
                             !(ev.us_s && ev.us_s->unposted_sell_credit.is_positive()) &&
                             us_fallback_unexplained_hold(ctx, s, res, *bal, ev.effective_payable) <= tol);
    if ((s.auto_sync_broker_cash || new_live) && auto_sync_ready && fb_auto_ok && mismatch &&
        (open_orders == 0 || any_resting_ok) && needs_review == 0 && !ev.fills_failed && tw_t0_clear &&
        !bal->available_cash.is_negative() && ev.total.is_positive() && abs_money(sync_delta) > kCent) {
        bool confirmed = true;
        bool confirmed_two_probes = false;
        std::string reject_reason;
        if ((large_jump || using_fallback) && !prof.paper && !prof.simulated_cash) {
            confirmed = confirm_large_auto_sync_probe(ctx, prof, pools, res, confirmed_res, skimmed, local_expected, tol,
                                                      ev.sync_eff_total, using_fallback, *bal, ev, &reject_reason);
            confirmed_two_probes = confirmed;
        }
        // CRO-P1-04 + CRO-P1-05: recheck resting TW/US orders after balance IPC(s) so an intraday fill cannot double-book.
        if (confirmed && any_resting_ok && (open_orders > 0 || !ctx.db().list_open_orders_safe().valid.empty())) {
            const RestingSyncPolicy rpol_after = resting_sync_policy(ctx, *bal);
            if (!recheck_tw_resting_orders_after_balance(ctx, *bal, bal_gen_before, &reject_reason) ||
                check_sync_blockers(ctx, prof.paper, &reject_reason, rpol_after, bal->buy_settlements_prefunded)) {
                confirmed = false;
            }
        }
        if (!confirmed) {
            invalidate_live_balance_cache(ctx, true);
            if (using_fallback && !bal->settlement_verified) keep_fallback_cache(ctx, *bal);
            const std::string clean_reason = core::text::sanitize_sensitive_text(reject_reason);
            const std::string alert_prefix =
                large_jump ? "⚠️ 券商自動對帳偵測到大額資金跳動（" : "⚠️ 券商自動對帳同步前複核未通過（";
            const std::string alert_msg = alert_prefix + cur + fmt2(pools.broker_cash_usd) + " → " + cur +
                                          fmt2(candidate_cash) + "，差額 " + signed2(sync_delta) +
                                          "），原因：" + clean_reason + "；已拒絕覆寫本機餘額，下輪自動重查";
            log_event(core::LogLevel::Info, "cash_auto_sync_rejected_unconfirmed",
                      {{"account", std::string(core::to_string(ctx.account()))},
                       {"currency", std::string(prof.currency())},
                       {"previous_broker_cash_usd", fmt2(pools.broker_cash_usd)},
                       {"candidate_broker_cash_usd", fmt2(candidate_cash)},
                       {"delta_usd", signed2(sync_delta)},
                       {"broker_avail", fmt2(ev.avail)},
                       {"broker_total", fmt2(ev.total)},
                       {"pending_payable", fmt2(ev.payable)},
                       {"pending_receivable", fmt2(ev.receivable)},
                       {"settlements_count", static_cast<std::int64_t>(bal->settlement_rows.size())},
                       {"reason", clean_reason}});
            ctx.emit(make_event("cash_auto_sync_unconfirmed_alert",
                                Json{{"account", std::string(core::to_string(ctx.account()))},
                                     {"currency", std::string(prof.currency())},
                                     {"previous_broker_cash_usd", money_json(pools.broker_cash_usd)},
                                     {"candidate_broker_cash_usd", money_json(candidate_cash)},
                                     {"delta_usd", money_json(sync_delta)},
                                     {"message", alert_msg}}));
        } else {
            if (confirmed_two_probes && bal->settlement_verified) seed_live_balance_cache(ctx, *bal, std::nullopt, false);
            const Money prev = pools.broker_cash_usd;
            pools.broker_cash_usd = r2(ev.sync_eff_total - skimmed);  // P2-01: preserve negative overdraft when broker_total < skimmed
            const Money actual_delta = r2(pools.broker_cash_usd - prev);
            ctx.db().atomic([&] {
                if (new_live) {
                    pools.total_capital_usd = max_money(r2(pools.total_capital_usd), pools.broker_cash_usd);
                    pools = ctx.save_pools(pools, true);
                } else {
                    pools = ctx.save_pools(pools);
                }
                if (prev > pools.broker_cash_usd) {
                    mark_tw_fee_rebate_absorbed_up_to(ctx, s, r2(prev - pools.broker_cash_usd));
                }
            });
            // Preserve Rule 6 unverified/fallback markers across save_pools() invalidation when still in fallback.
            if (!bal->settlement_verified) {
                keep_fallback_cache(ctx, *bal);
            } else {
                using_fallback = false;
                note_settlement_verification(ctx, *bal, false);
                seed_live_balance_cache(ctx, *bal, std::nullopt, false);
            }
            auto_synced = true;
            ev.eff_total = ev.sync_eff_total;
            local_expected = r2(pools.broker_cash_usd + skimmed);
            ev.diff = r2(ev.eff_total - local_expected);
            ev.adjusted = ev.diff;
            mismatch = abs_money(ev.adjusted) > tol;
            log_event(core::LogLevel::Info, "cash_auto_synced",
                      {{"account", std::string(core::to_string(ctx.account()))},
                       {"currency", std::string(prof.currency())},
                       {"previous_broker_cash_usd", fmt2(prev)},
                       {"new_broker_cash_usd", fmt2(pools.broker_cash_usd)},
                       {"delta_usd", signed2(actual_delta)},
                       {"broker_avail", fmt2(ev.avail)},
                       {"broker_total", fmt2(ev.total)},
                       {"pending_payable", fmt2(ev.payable)},
                       {"pending_receivable", fmt2(ev.receivable)},
                       {"eff_total", fmt2(ev.eff_total)},
                       {"settlements_count", static_cast<std::int64_t>(bal->settlement_rows.size())},
                       {"large_jump", large_jump},
                       {"confirmed_two_probes", confirmed_two_probes},
                       {"new_live", new_live}});
            ctx.emit(make_event("cash_reconciled",
                                Json{{"previous_broker_cash_usd", money_json(prev)},
                                     {"new_broker_cash_usd", money_json(pools.broker_cash_usd)},
                                     {"delta_usd", money_json(actual_delta)},
                                     {"auto_synced", true}}));
            if (large_jump) {
                const std::string jump_msg =
                    "⚠️ 自動對齊大額資金變動（二次查核一致）：" + cur + fmt2(prev) + " → " + cur +
                    fmt2(pools.broker_cash_usd) + "（差額 " + signed2(actual_delta) + "｜券商可用 " + cur + fmt2(ev.avail) +
                    "／總餘額 " + cur + fmt2(ev.total) + "）";
                ctx.emit(make_event("cash_auto_sync_large_delta_alert",
                                    Json{{"account", std::string(core::to_string(ctx.account()))},
                                         {"currency", std::string(prof.currency())},
                                         {"previous_broker_cash_usd", money_json(prev)},
                                         {"new_broker_cash_usd", money_json(pools.broker_cash_usd)},
                                         {"delta_usd", money_json(actual_delta)},
                                         {"broker_avail", money_json(ev.avail)},
                                         {"broker_total", money_json(ev.total)},
                                         {"eff_total", money_json(ev.eff_total)},
                                         {"message", jump_msg}}));
            }
            check_cash_block_recovery_after_pool_change(ctx);
        }
    } else if (!using_fallback && ctx.market() == core::Market::TW && !prof.simulated_cash && !prof.paper && auto_sync_ready &&
               (!ev.tw_p || !ev.tw_p->t0_debit_unconfirmed) && mismatch && (open_orders == 0 || any_resting_ok) &&
               needs_review == 0 && !ev.fills_failed && ev.total.is_positive() &&
               ((!bal->settlement_rows.empty() && ev.tw_p && ev.tw_p->has_reconcile_net) ||
                (bal->settlement_rows.empty() && ev.payable > kCent && ev.gate_buy <= ev.payable + kCent &&
                 ev.gate_sell <= ev.receivable + kCent)) &&
               ev.diff < -tol && abs_money(ev.adjusted - ev.diff) <= kCent && ev.eff_total >= skimmed - kCent) {
        try {
            const bool tw_recheck_ok =
                !(any_resting_ok && (open_orders > 0 || !ctx.db().list_open_orders_safe().valid.empty())) ||
                (recheck_tw_resting_orders_after_balance(ctx, *bal, bal_gen_before, nullptr) &&
                 !check_sync_blockers(ctx, prof.paper, nullptr, rpol, bal->buy_settlements_prefunded));
            const TwFeeRebateState tw_st = load_tw_fee_rebate_state(ctx, s, &*bal);
            const Money shortfall = r2(local_expected - ev.eff_total);
            if (tw_recheck_ok && !tw_st.kv_corrupt) {
                const Money prev = pools.broker_cash_usd;
                storage::AccountPools next_pools = pools;
                next_pools.broker_cash_usd = r2(max_money(ev.eff_total - skimmed, Money{}));
                bool aligned = false;
                ctx.db().atomic([&] {
                    if (consume_tw_fee_rebate_budget(ctx, shortfall, tw_st)) {
                        next_pools = ctx.save_pools(next_pools);
                        aligned = true;
                    }
                });
                if (aligned) {
                    pools = next_pools;
                    auto_synced = true;
                    fee_rebate_adjusted = true;
                    local_expected = r2(pools.broker_cash_usd + skimmed);
                    ev.diff = r2(ev.eff_total - local_expected);
                    ev.adjusted = ev.diff;
                    mismatch = abs_money(ev.adjusted) > tol;
                    log_event(core::LogLevel::Info, "tw_fee_rebate_cash_aligned",
                              {{"previous_broker_cash_usd", fmt2(prev)},
                               {"new_broker_cash_usd", fmt2(pools.broker_cash_usd)},
                               {"delta_usd", signed2(r2(pools.broker_cash_usd - prev))}});
                    ctx.emit(make_event("cash_reconciled",
                                        Json{{"previous_broker_cash_usd", money_json(prev)},
                                             {"new_broker_cash_usd", money_json(pools.broker_cash_usd)},
                                             {"delta_usd", money_json(r2(pools.broker_cash_usd - prev))},
                                             {"auto_synced", true},
                                             {"fee_rebate_adjusted", true}}));
                    check_cash_block_recovery_after_pool_change(ctx);
                }
            }
        } catch (const std::exception& ex) {
            log_event(core::LogLevel::Warn, "tw_fee_rebate_cash_align_failed", {{"error", ex.what()}});
        }
    }
    std::string msg;
    if (auto_synced) {
        msg = "已自動對齊券商" + ccy_zh + "餘額 " + cur + fmt2(ev.eff_total);
    } else if (mismatch) {
        msg = "交割戶" + ccy_zh + "資金不符：券商 " + cur + fmt2(ev.eff_total) + " vs 本機預期 " + cur + fmt2(local_expected) +
              "（差額 " + signed2(ev.adjusted) + "）";
    } else {
        msg = "交割戶" + ccy_zh + "資金一致（券商 " + cur + fmt2(ev.eff_total) + "，可用 " + cur + fmt2(ev.avail) + "）";
    }
    if (using_fallback && !bal->settlement_verified) {
        msg += "（未交割明細端點暫時異常，已以即時餘額＋持倉／帳本補償對帳）";
    }
    const CashReport& prev_rep = ctx.last_cash_report();
    if (mismatch && (prev_rep.status != "mismatch" || abs_money(prev_rep.diff - ev.diff) > kCent)) {
        log_event(core::LogLevel::Info, "cash_reconcile_mismatch",
                  {{"account", std::string(core::to_string(ctx.account()))},
                   {"currency", std::string(prof.currency())},
                   {"broker_avail", fmt2(ev.avail)},
                   {"broker_total", fmt2(ev.total)},
                   {"pending_payable", fmt2(ev.payable)},
                   {"pending_receivable", fmt2(ev.receivable)},
                   {"eff_total", fmt2(ev.eff_total)},
                   {"local_expected", fmt2(local_expected)},
                   {"adjusted_diff", signed2(ev.adjusted)}});
    }
    rep.status = auto_synced ? "synced" : (mismatch ? "mismatch" : "matched");
    rep.diff = ev.diff;
    rep.adjusted_diff = ev.adjusted;
    rep.local_expected = local_expected;
    rep.json = base_report(ctx, pools, res.all, tol);
    rep.json["supported"] = true;
    rep.json["status"] = rep.status;
    rep.json["broker_available_cash_usd"] = money_json(ev.avail);
    rep.json["broker_total_cash_usd"] = money_json(ev.total);
    rep.json["effective_broker_cash_usd"] = money_json(ev.eff_total);
    rep.json["pending_settlement_usd"] = money_json(ev.pend);
    rep.json["pending_payable_usd"] = money_json(ev.payable);
    rep.json["pending_receivable_usd"] = money_json(ev.receivable);
    rep.json["diff_usd"] = money_json(ev.diff);
    rep.json["adjusted_diff_usd"] = money_json(ev.adjusted);
    rep.json["auto_synced"] = auto_synced;
    if (fee_rebate_adjusted) rep.json["fee_rebate_adjusted"] = true;
    if (using_fallback && !bal->settlement_verified) rep.json["settlement_fallback"] = true;
    if (ev.tw_p && ev.tw_p->t0_debit_unconfirmed) {
        rep.json["tw_t0_debit_unconfirmed"] = true;
        rep.json["tw_t0_pending_amount_twd"] = money_json(ev.tw_p->t0_pending_amount);
        rep.json["tw_t0_pending_side"] = ev.tw_p->t0_pending_side;
        rep.json["tw_t0_manual_confirm_recommended"] = (mismatch || !ev.tw_p->t0_before_10);
    }
    rep.json["message"] = msg;
    ctx.last_cash_report() = rep;
    return rep;
}

Json apply_verified_balance_sync(EngineContext& ctx, const broker::BrokerAccountBalance& bal,
                                 std::optional<std::uint64_t> expected_gen, bool allow_confirm, bool manual_bank_sync,
                                 bool confirm_tw_t0_settled) {
    const AccountProfile& prof = ctx.profile();
    const std::string cur(prof.cur()), settle(prof.settle_label()), ccy(prof.currency());
    if (expected_gen && ctx.balance().gen != *expected_gen) {
        throw EngineError("同步期間帳戶資金或委託狀態已變動，請重新點擊「同步永豐銀行」以取得最新餘額");
    }
    if (core::text::ascii_upper(bal.currency) != ccy) {
        throw EngineError("券商回傳幣別為 '" + bal.currency + "'（非 " + ccy + "），已阻斷套用以防幣別錯置");
    }
    if (bal.available_cash.is_negative()) throw EngineError("券商回傳之交割戶可用餘額數值無效，已拒絕同步");
    if (bal.total_cash && bal.total_cash->is_negative()) throw EngineError("券商回傳之交割戶總餘額數值無效，已拒絕同步");
    // CRO-P1-05: absorb expired/matched post_snap on valid non-zero balances before checking blockers (preserving 0.00 guard).
    if (!bal.available_cash.is_zero() || (bal.total_cash && !bal.total_cash->is_zero())) {
        absorb_post_snap_from_balance(ctx, bal);
    }
    std::string block_reason;
    const RestingSyncPolicy rpol = resting_sync_policy(ctx, bal);
    if (check_sync_blockers(ctx, prof.paper, &block_reason, rpol, bal.buy_settlements_prefunded)) throw EngineError(block_reason);
    bool using_fallback = false;
    if (!bal.settlement_verified) {
        const auto fb = evaluate_settlement_fallback(ctx, bal, {true, true, std::nullopt, 0});
        if (!fb.allowed || !bal.buy_settlements_prefunded || !bal.total_cash) {
            const std::string why = bal.settlement_error.empty() ? std::string("settlements 查詢異常或幣別不明") : bal.settlement_error;
            const std::string extra = !fb.allowed && !fb.reason.empty()
                                          ? ("；補償核對未通過：" + fb.reason)
                                          : (!bal.buy_settlements_prefunded ? std::string("；非預扣制帳戶不支援缺明細覆寫") : std::string());
            throw EngineError("券商 " + settle + " 未交割款明細暫無法確認（" + why + extra + "），禁止覆寫本機交割戶餘額以免產生假購買力");
        }
        using_fallback = true;
    }
    const Money pend = r2(bal.pending_settlement);
    const Money payable = r2(max_money(bal.pending_payable, max_money(-pend, Money{})));
    const Money receivable = r2(max_money(bal.pending_receivable, max_money(pend, Money{})));
    const storage::AppSettings s = ctx.settings();
    const BuyReservations res = buy_reservations(ctx, s, {}, true);
    const Money confirmed_res = r2(max_money(res.all - res.unconfirmed, Money{}));
    const Money raw_avail = r2(bal.available_cash);
    const Money broker_total = r2(bal.total_cash ? *bal.total_cash : raw_avail + confirmed_res);

    // Directly compute exact post-settlement net cash instead of hard-blocking normal T+1 / T+2 settlements!
    Money settled_broker_total = broker_total;
    if (bal.buy_settlements_prefunded) {
        // D01-P1-01 + P2-01: unified prefunded net calculation matching compute_live_balance_bounds; conservative
        // unposted sell deduction on unkeyed fallback so already-settled T-1 sells are never double-counted.
        const PrefundedSettlementInputs pf = prefunded_settlement_inputs(ctx, bal);
        const auto& us_s = pf.us_sell;
        if (bal.total_cash) {
            const Money sync_unposted_sell = (us_s && us_s->unkeyed_fallback)
                                                 ? r2(max_money(us_s->future_sell - receivable, Money{}))
                                                 : pf.unposted_sell.value_or(Money{});
            const Money bp_headroom = us_prefunded_bp_earmark_headroom(ctx, s, {}, false);
            const PrefundedBalanceNet pn =
                compute_prefunded_balance_net(broker_total, raw_avail, res.broker_open, pf.payable, receivable,
                                              sync_unposted_sell, pf.recent_buy_fills, bp_headroom);
            if (!using_fallback) {
                const storage::AccountPools cur_p = ctx.pools();
                const Money cur_loc =
                    r2(max_money(cur_p.broker_cash_usd, Money{}) + max_money(cur_p.skimmed_cash_pool_usd, Money{}));
                if (const auto zero_err = detect_suspected_zero_balance_maintenance(ctx, bal, cur_loc, pf.payable, tolerance_of(s))) {
                    mark_zero_balance_maintenance_unverified(ctx, bal, *zero_err);
                    throw EngineError(*zero_err);
                }
            } else {
                if (sync_unposted_sell.is_positive()) {
                    throw EngineError("目前尚有未交割賣出成交，且券商未交割明細異常，暫不支援補償覆寫交割戶餘額");
                }
                const Money uhold = us_fallback_unexplained_hold(ctx, s, res, bal, pn.effective_payable,
                                                                 r2(receivable + sync_unposted_sell));
                if (uhold > tolerance_of(s)) {
                    throw EngineError("偵測到未明購買力圈存差額（" + cur + fmt2(uhold) + "），補償模式禁止覆寫本機交割戶餘額");
                }
            }
            settled_broker_total = pn.settled_total;
        } else {
            settled_broker_total = raw_avail;
        }
    } else if (ctx.market() == core::Market::TW && !prof.paper && !prof.simulated_cash) {
        if (confirm_tw_t0_settled) {
            std::string cerr;
            if (!confirm_tw_t0_settlement_manually(ctx, bal, &cerr)) throw EngineError(cerr);
        }
        const TwCombinedPayable tw_p = tw_combined_payable(ctx, bal, payable);
        if (tw_p.t0_debit_unconfirmed) throw EngineError(tw_t0_unconfirmed_message(ctx, false));
        settled_broker_total =
            tw_p.has_reconcile_net ? r2(broker_total + tw_p.net_for_reconcile) : r2(broker_total + receivable - tw_p.recorded);
    } else {
        const auto nominal = recent_unsettled_fill_cashflows(ctx, 0, 0);
        const Money eff_pay = max_money(payable, nominal.first);
        const Money eff_recv = max_money(receivable, nominal.second);
        settled_broker_total = r2(broker_total + eff_recv - eff_pay);
    }

    storage::AccountPools pools = ctx.pools();
    const Money prev = r2(pools.broker_cash_usd);
    const Money skimmed = max_money(pools.skimmed_cash_pool_usd, Money{});
    const Money new_cash = r2(settled_broker_total - skimmed);  // P2-01: preserve negative overdraft when settled < skimmed
    const bool others_unconfirmed = pools.balance_confirmed != true &&
                                    (abs_money(pools.emergency_cash_usd) > kCent || abs_money(pools.sgov_parked_usd) > kCent ||
                                     abs_money(pools.skimmed_cash_pool_usd) > kCent);
    const std::optional<bool> confirm = (allow_confirm && !others_unconfirmed) ? std::optional<bool>(true) : std::nullopt;
    pools.broker_cash_usd = new_cash;
    if (manual_bank_sync) {
        pools.total_capital_usd = max_money(r2(pools.total_capital_usd), r2(new_cash + pools.emergency_cash_usd + pools.sgov_parked_usd));
    }
    storage::AccountPools saved;
    ctx.db().atomic([&] {
        saved = ctx.save_pools(pools, confirm);
        if (prev > new_cash) mark_tw_fee_rebate_absorbed_up_to(ctx, s, r2(prev - new_cash));
    });
    if (using_fallback) keep_fallback_cache(ctx, bal);
    else if (expected_gen) seed_live_balance_cache(ctx, bal, expected_gen, false);
    else invalidate_live_balance_cache(ctx);
    ctx.touch();
    const Json recon = reconcile_positions(ctx);
    check_cash_block_recovery_after_pool_change(ctx);
    Json p = {{"ok", true}, {"currency", ccy},
              {"previous_broker_cash_usd", money_json(prev)}, {"new_broker_cash_usd", money_json(new_cash)},
              {"delta_usd", money_json(r2(new_cash - prev))}, {"broker_total_cash_usd", money_json(broker_total)},
              {"effective_broker_cash_usd", money_json(settled_broker_total)}, {"broker_available_cash_usd", money_json(raw_avail)},
              {"pools", pools_json(saved)}, {"reconciliation", recon}, {"manual_bank_sync", manual_bank_sync},
              {"message", "已同步永豐帳戶資金餘額：" + cur + fmt2(new_cash) +
                              (others_unconfirmed ? "（其餘預備金欄位尚待您於錢包確認或調整）" : "")}};
    log_event(core::LogLevel::Info, "cash_manual_synced",
              {{"account", std::string(core::to_string(ctx.account()))}, {"currency", ccy},
               {"previous_broker_cash_usd", fmt2(prev)}, {"new_broker_cash_usd", fmt2(new_cash)},
               {"delta_usd", signed2(r2(new_cash - prev))}, {"manual_bank_sync", manual_bank_sync}});
    ctx.emit(make_event("cash_reconciled", p));
    return p;
}

Json apply_broker_cash_sync(EngineContext& ctx) {
    if (ctx.profile().simulated_cash) throw EngineError("模擬帳號沒有真實銀行餘額，請直接在錢包手動調整模擬資金");
    // V-P1-02: enforce is_healthy() + recovery_complete() + fresh sync_broker_orders before overwriting local cash!
    if (!ctx.broker().is_healthy()) {
        const std::string m = ctx.broker().get_status().message;
        throw EngineError("券商尚未連線或處於降級／補同步狀態（" + (m.empty() ? std::string("請稍後重試") : m) +
                          "），禁止覆寫交割戶餘額以防遲來成交雙重記帳");
    }
    if (!ctx.recovery_complete()) throw EngineError("啟動復原尚未完成，禁止此時覆寫交割戶餘額");
    std::uint64_t gen = 0;
    const auto bal = fetch_and_recheck_balance(
        ctx, gen, "券商委託回報同步異常，禁止此時覆寫交割戶餘額以防遲來成交雙重記帳",
        "目前券商模式未回傳實盤 " + std::string(ctx.profile().currency()) + " 餘額，無法自動套用");
    return apply_verified_balance_sync(ctx, bal, std::nullopt, false, false);
}

Json sync_broker_balance_to_pools(EngineContext& ctx, bool confirm_tw_t0_settled) {
    const AccountProfile& prof = ctx.profile();
    if (prof.paper) throw EngineError("紙上模擬帳號沒有外部券商銀行餘額，請直接手動調整資金池");
    if (!core::is_live(ctx.account())) {
        throw EngineError(std::string("永豐模擬環境不提供真實銀行交割戶餘額，請直接在錢包手動調整模擬資金；真實銀行現金請切換至「") +
                          (prof.tw() ? "永豐台股實盤" : "永豐美股實盤") + "」讀取");
    }
    if (!ctx.broker().is_healthy()) {
        const std::string m = ctx.broker().get_status().message;
        throw EngineError("券商尚未連線（" + (m.empty() ? std::string("請先檢查 API Key 與 CA 憑證設定") : m) + "），無法讀取銀行交割戶餘額");
    }
    if (!ctx.recovery_complete()) throw EngineError("啟動復原尚未完成，禁止此時同步銀行交割戶餘額");
    std::uint64_t gen = 0;
    const auto bal = fetch_and_recheck_balance(
        ctx, gen, "券商委託回報同步異常，禁止此時同步銀行交割戶餘額以防遲來成交雙重記帳",
        "永豐 API 目前未回傳 " + std::string(prof.currency()) + " 銀行交割戶餘額，請確認帳戶權限或稍後重試");
    return apply_verified_balance_sync(ctx, bal, gen, true, true, confirm_tw_t0_settled);
}

}  // namespace gt::engine
