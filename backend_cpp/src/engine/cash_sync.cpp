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
#include "market/settlement.hpp"
#include "storage/codec_common.hpp"

#include <algorithm>
#include <map>

namespace gt::engine {
namespace {

Money tolerance_of(const storage::AppSettings& s) { return max_money(s.cash_reconcile_tolerance_usd, kCent); }

// V-P1-02: reject cash-sync overwrite whenever recovery is incomplete, broker is degraded/resyncing, post_snap is
// non-empty, or any processing comp / in-flight bot leg / corrupt ledger row exists.
bool check_sync_blockers(EngineContext& ctx, bool allow_paper_unhealthy, std::string* out_reason) {
    const auto fail = [&](std::string msg) {
        if (out_reason) *out_reason = std::move(msg);
        return true;
    };
    if (!allow_paper_unhealthy && !ctx.broker().is_healthy()) {
        return fail("券商尚未連線或處於降級／補同步狀態，禁止覆寫本機交割戶餘額以防遲來成交雙重記帳");
    }
    if (!ctx.profile().paper && !ctx.recovery_complete()) {
        return fail("啟動復原尚未完成，禁止此時覆寫本機交割戶餘額");
    }
    if (!ctx.balance().post_snap.empty()) {
        return fail("尚有撮合後待結算之在途餘額變動（post_snap），請重新同步後再試");
    }
    const auto open_s = ctx.db().list_open_orders_safe();
    const auto rev_s = ctx.db().list_needs_review_orders_safe();
    const auto proc_s = ctx.db().list_compensation_orders_safe(std::string("processing"));
    const auto bots_s = ctx.db().list_bots_safe();
    if (!open_s.corrupt.empty() || !rev_s.corrupt.empty() || !proc_s.corrupt.empty() || !bots_s.corrupt.empty()) {
        return fail("帳本存在損毀資料列，禁止覆寫本機交割戶餘額以防帳務失真");
    }
    if (!open_s.valid.empty() || !rev_s.valid.empty()) {
        return fail("尚有 " + std::to_string(open_s.valid.size()) + " 筆在途掛單與 " + std::to_string(rev_s.valid.size()) +
                    " 筆待核對委託，禁止此時覆寫交割戶餘額以免產生假購買力");
    }
    if (!proc_s.valid.empty()) {
        return fail("尚有 " + std::to_string(proc_s.valid.size()) + " 筆執行中之補償單（processing），禁止此時覆寫交割戶餘額");
    }
    for (const auto& b : bots_s.valid) {
        for (const auto& tr : b.tranches) {
            if (tr.status == core::TrancheStatus::Staged || tr.status == core::TrancheStatus::Submitted ||
                tr.status == core::TrancheStatus::CancelPending || tr.status == core::TrancheStatus::Unknown) {
                return fail("機器人 " + b.name + " 尚有在途分批委託，禁止此時覆寫交割戶餘額");
            }
        }
        for (const auto& tp : b.tp_tiers) {
            if (tp.status == core::TierStatus::Staged || tp.status == core::TierStatus::Submitted ||
                tp.status == core::TierStatus::CancelPending || tp.status == core::TierStatus::Unknown) {
                return fail("機器人 " + b.name + " 尚有在途停利委託，禁止此時覆寫交割戶餘額");
            }
        }
    }
    return false;
}

Json base_report(EngineContext& ctx, const storage::AccountPools& p, Money reserved, Money tol) {
    Json j = Json::object();
    j["currency"] = std::string(ctx.profile().currency());
    j["local_broker_cash_usd"] = money_json(r2(p.broker_cash_usd));
    j["local_skimmed_pool_usd"] = money_json(r2(p.skimmed_cash_pool_usd));
    j["local_expected_broker_usd"] = money_json(r2(p.broker_cash_usd + p.skimmed_cash_pool_usd));
    j["local_reserved_buy_usd"] = money_json(reserved);
    j["effective_broker_cash_usd"] = nullptr;
    j["tolerance_usd"] = money_json(tol);
    j["auto_synced"] = false;
    return j;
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

// Silent conservative downward alignment for Taiwan monthly-rebate T+2 fee gap (parity with Python strategy_engine.py):
// computes strict per-trade-date statutory 0.1425% minus recorded fee (+ NT$1/fill rounding) cap and loads/consumes
// kv_store["tw_fee_rebate_absorbed"] BEFORE saving pools so crashes fail closed and external withdrawals are never masked.
constexpr const char* kTwFeeRebateAbsorbedKv = "tw_fee_rebate_absorbed";

struct TwFeeRebateState {
    std::map<std::string, Money> budget_by_date;
    std::map<std::string, Money> absorbed_by_date;
    bool kv_corrupt{false};
};

TwFeeRebateState load_tw_fee_rebate_state(EngineContext& ctx, const storage::AppSettings& s) {
    TwFeeRebateState st;
    if (ctx.market() != core::Market::TW || ctx.profile().paper || ctx.profile().simulated_cash) return st;
    const std::int64_t now = ctx.now_ms();
    const auto rows = ctx.db().list_recent_order_fills(core::format_iso_utc(now - 28 * core::kMsPerDay));
    const auto cal = ctx.calendar();
    const core::Ratio one = core::Ratio::from_units(1);
    const core::Ratio discount = s.tw_fee_discount.raw() < 0 ? core::Ratio{} : (s.tw_fee_discount > one ? one : s.tw_fee_discount);
    constexpr std::int64_t kRateNum = 1425;
    constexpr std::int64_t kRateDen = 1'000'000LL * Money::kScale;
    const Money kOneTwd = Money::from_units(1);
    for (const auto& r : rows) {
        core::Action act{};
        if (r.action == "BUY") act = core::Action::Buy;
        else if (r.action == "SELL") act = core::Action::Sell;
        else continue;
        if (!market::is_tw_equity_fill_unsettled_for_order(r.session_date, r.created_at, act, now, *cal, 0, 0)) continue;
        std::string trade_d;
        if (r.session_date.size() >= 10) {
            trade_d = r.session_date.substr(0, 10);
        } else {
            const auto ts_ms = core::parse_iso8601_utc_ms(r.created_at, core::NaiveTz::Utc);
            if (!ts_ms) continue;
            trade_d = core::to_iso(core::to_taipei(*ts_ms).local.date);
        }
        const Money notional = max_money(r.notional_usd, Money{});
        const Money rec_fee = max_money(r.fee_usd, Money{});
        const std::int64_t min_whole = r.delta_qty.count() >= 1000 ? 20 : 1;
        const std::int64_t stat_whole =
            std::max<std::int64_t>(core::mul_div_or_throw(notional.raw(), kRateNum, kRateDen, core::Round::Floor), min_whole);
        const Money statutory = Money::from_units(stat_whole);
        Money rec_comm = rec_fee;
        if (act == core::Action::Sell) {
            const Money disc_notional = core::mul_ratio(notional, discount, core::Round::Floor);
            const std::int64_t disc_whole = std::max<std::int64_t>(
                core::mul_div_or_throw(disc_notional.raw(), kRateNum, kRateDen, core::Round::Floor), min_whole);
            rec_comm = Money::from_units(disc_whole);
        }
        const Money row_cap = r2(max_money(statutory - rec_comm, Money{}) + kOneTwd);
        st.budget_by_date[trade_d] = r2(st.budget_by_date[trade_d] + row_cap);
    }
    if (const auto raw_kv = ctx.db().get_kv(kTwFeeRebateAbsorbedKv)) {
        const Json parsed = Json::parse(*raw_kv, nullptr, false);
        if (parsed.is_discarded() || !parsed.is_object()) {
            st.kv_corrupt = true;
            return st;
        }
        for (const auto& [k, v] : parsed.items()) {
            try {
                const Money m = Money::from_raw(storage::codec::number_to_raw(v, Money::kDecimals, {}, kTwFeeRebateAbsorbedKv));
                if (m.raw() < 0) {
                    st.kv_corrupt = true;
                    return st;
                }
                if (st.budget_by_date.count(k) != 0 && m.is_positive()) st.absorbed_by_date[k] = r2(m);
            } catch (const std::exception&) {
                st.kv_corrupt = true;
                return st;
            }
        }
    }
    return st;
}

bool consume_tw_fee_rebate_budget(EngineContext& ctx, Money shortfall, const TwFeeRebateState& st) {
    if (st.kv_corrupt) return false;
    Money rem_total;
    for (const auto& [d, cap] : st.budget_by_date) {
        const auto it = st.absorbed_by_date.find(d);
        const Money used = it == st.absorbed_by_date.end() ? Money{} : it->second;
        rem_total = r2(rem_total + max_money(cap - used, Money{}));
    }
    if (shortfall <= kCent || shortfall > rem_total) return false;
    Money left = r2(shortfall);
    std::map<std::string, Money> updated = st.absorbed_by_date;
    for (const auto& [d, cap] : st.budget_by_date) {
        if (!left.is_positive()) break;
        const Money used = updated.count(d) ? updated[d] : Money{};
        const Money room = r2(max_money(cap - used, Money{}));
        if (!room.is_positive()) continue;
        const Money take = r2(min_money(room, left));
        updated[d] = r2(used + take);
        left = r2(left - take);
    }
    if (left > kCent) return false;
    Json out = Json::object();
    for (const auto& [d, amt] : updated) out[d] = money_json(amt);
    ctx.db().set_kv(kTwFeeRebateAbsorbedKv, out.dump(), ctx.now_iso());
    return true;
}

struct SettledTotalEval {
    Money avail;
    Money total;
    Money pend;
    Money payable;
    Money receivable;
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
        }
        const Money local_free = r2(max_money(pools.broker_cash_usd - res.all, Money{}));
        const Money bp_headroom = us_prefunded_bp_earmark_headroom(ctx, s);
        const Money pf_buy = (bal.buy_settlements_prefunded && pf) ? pf->recent_buy_fills : ev.gate_buy;
        const std::optional<Money> pf_pay =
            (bal.buy_settlements_prefunded && pf) ? std::optional<Money>(pf->payable) : std::nullopt;
        const LiveBalanceBounds bnd = compute_live_balance_bounds(
            bal, local_free, local_expected, skimmed, res.all, res.unconfirmed, pf_buy, ev.gate_sell, ev.tw_p, us_unposted,
            bp_headroom, res.broker_open, pf_pay);
        ev.adjusted = bnd.cash_diff;
        ev.eff_total = r2(local_expected + ev.adjusted);
        ev.diff = ev.adjusted;
    } catch (const std::exception&) {
        ev.fills_failed = true;
        ev.adjusted = ev.diff;
    }
    // D01-P2-01: on unkeyed US settlement fallback, avoid auto-syncing upward with possibly double-counted T-1/T+0 sells.
    ev.sync_eff_total = ev.eff_total;
    if (!ev.fills_failed && bal.buy_settlements_prefunded && bal.total_cash && ev.us_s && ev.us_s->unkeyed_fallback &&
        ev.receivable.is_positive()) {
        const Money cons_unposted = r2(max_money(ev.us_s->future_sell - ev.receivable, Money{}));
        const Money bp_headroom = us_prefunded_bp_earmark_headroom(ctx, s);
        const PrefundedSettlementInputs cons_pf = prefunded_settlement_inputs(ctx, bal);
        ev.sync_eff_total = compute_prefunded_balance_net(ev.total, ev.avail, res.broker_open, cons_pf.payable, ev.receivable,
                                                          cons_unposted, cons_pf.recent_buy_fills, bp_headroom)
                                .settled_total;
    }
    return ev;
}

bool confirm_large_auto_sync_probe(EngineContext& ctx, const AccountProfile& prof,
                                   const storage::AccountPools& pools, const BuyReservations& res, Money confirmed_res,
                                   Money skimmed, Money local_expected, Money tol, Money first_sync_eff_total,
                                   broker::BrokerAccountBalance& in_out_bal, SettledTotalEval& in_out_ev,
                                   std::string* out_reject_reason) {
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
    if (!bal2->settlement_verified) {
        if (out_reject_reason) {
            *out_reject_reason = !bal2->settlement_error.empty() ? bal2->settlement_error : std::string("二次驗證未交割明細無法確認");
        }
        return false;
    }
    if (bal2->available_cash.is_negative()) {
        if (out_reject_reason) *out_reject_reason = "二次驗證可用餘額為負數（數值異常）";
        return false;
    }
    const SettledTotalEval ev2 = evaluate_settled_totals(ctx, prof, ctx.settings(), pools, res, confirmed_res, skimmed, local_expected, *bal2);
    const bool tw_clear2 = !ev2.tw_p || !ev2.tw_p->t0_debit_unconfirmed;
    if (ev2.fills_failed || !tw_clear2 || !ev2.total.is_positive()) {
        if (out_reject_reason) *out_reject_reason = "二次驗證交割或餘額狀態不完整";
        return false;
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

}  // namespace

void mark_tw_fee_rebate_absorbed_up_to(EngineContext& ctx, const storage::AppSettings& s, Money downward_alignment) {
    if (ctx.market() != core::Market::TW || ctx.profile().paper || ctx.profile().simulated_cash) return;
    if (downward_alignment <= kCent) return;
    const TwFeeRebateState st = load_tw_fee_rebate_state(ctx, s);
    if (st.kv_corrupt || st.budget_by_date.empty()) return;
    Money rem_total;
    for (const auto& [d, cap] : st.budget_by_date) {
        const auto it = st.absorbed_by_date.find(d);
        const Money used = it == st.absorbed_by_date.end() ? Money{} : it->second;
        rem_total = r2(rem_total + max_money(cap - used, Money{}));
    }
    const Money take = r2(min_money(downward_alignment, rem_total));
    if (take > kCent) (void)consume_tw_fee_rebate_budget(ctx, take, st);
}

CashReport build_cash_report(EngineContext& ctx, const storage::AppSettings& s, std::size_t open_orders, std::size_t needs_review) {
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
    note_settlement_verification(ctx, *bal);
    if (!bal->settlement_verified) {
        // never a false mismatch while settlements() is unknown; keep the balance as unverified for the gate
        auto& c = ctx.balance();
        c.verified.reset();
        c.unverified = bal;
        c.fail_until_mono_ms = ctx.mono_ms() + 10'000;
        rep.status = "unverified";
        rep.json["status"] = rep.status;
        rep.json["diff_usd"] = money_json(Money{});
        rep.json["adjusted_diff_usd"] = money_json(Money{});
        const std::string why = bal->settlement_error.empty() ? std::string("settlements 查詢異常") : bal->settlement_error;
        rep.json["message"] = "券商 " + settle + " 未交割款明細暫無法確認（" + why + "），暫停資金差額判定與自動對齊，待恢復後自動重對帳";
        ctx.last_cash_report() = rep;
        return rep;
    }
    seed_live_balance_cache(ctx, *bal, std::nullopt, false);
    // D01-P3-01: recompute reservations after seed_live_balance_cache may have cleared absorbed post_snap entries.
    res = buy_reservations(ctx, s, {}, true);
    confirmed_res = r2(max_money(res.all - res.unconfirmed, Money{}));
    total = r2(bal->total_cash ? *bal->total_cash : avail + confirmed_res);
    rep.json["broker_total_cash_usd"] = money_json(total);
    rep.json["local_reserved_buy_usd"] = money_json(res.all);
    SettledTotalEval ev = evaluate_settled_totals(ctx, prof, s, pools, res, confirmed_res, skimmed, local_expected, *bal);
    bool mismatch = abs_money(ev.adjusted) > tol;
    bool auto_synced = false;
    bool fee_rebate_adjusted = false;
    const bool new_live = brand_new_empty_live(ctx, pools);
    // Automatically align using the exact settlement-adjusted net cash (sync_eff_total) whenever no in-flight order/race
    // exists and TW T=0 bank debit is not unconfirmed (never hard-block normal T+1 / T+2 settlements).
    const bool tw_t0_clear = !ev.tw_p || !ev.tw_p->t0_debit_unconfirmed;
    const bool auto_sync_ready = !check_sync_blockers(ctx, prof.paper, nullptr);
    const Money candidate_cash = r2(ev.sync_eff_total - skimmed);
    const Money sync_delta = r2(candidate_cash - pools.broker_cash_usd);
    const Money min_large_jump = Money::from_units(ctx.market() == core::Market::TW ? 1500 : 50);
    const Money cap_large_jump = Money::from_units(ctx.market() == core::Market::TW ? 15000 : 500);
    const Money pct_jump = min_money(cap_large_jump, mul_frac_2dp(max_money(local_expected, Money{}), 1, 10));
    const bool large_jump = !new_live && abs_money(sync_delta) >= max_money(min_large_jump, pct_jump);
    if ((s.auto_sync_broker_cash || new_live) && auto_sync_ready && mismatch && open_orders == 0 && needs_review == 0 &&
        !ev.fills_failed && tw_t0_clear && !bal->available_cash.is_negative() && ev.total.is_positive() &&
        abs_money(sync_delta) > kCent) {
        bool confirmed = true;
        bool confirmed_two_probes = false;
        std::string reject_reason;
        if (large_jump && !prof.paper && !prof.simulated_cash) {
            confirmed = confirm_large_auto_sync_probe(ctx, prof, pools, res, confirmed_res, skimmed, local_expected, tol,
                                                      ev.sync_eff_total, *bal, ev, &reject_reason);
            confirmed_two_probes = confirmed;
        }
        if (!confirmed) {
            invalidate_live_balance_cache(ctx, true);
            const std::string clean_reason = core::text::sanitize_sensitive_text(reject_reason);
            const std::string alert_msg = "⚠️ 券商自動對帳偵測到大額資金跳動（" + cur + fmt2(pools.broker_cash_usd) + " → " + cur +
                                          fmt2(candidate_cash) + "，差額 " + signed2(sync_delta) +
                                          "），但二次即時查核未通過（" + clean_reason + "）；已拒絕覆寫本機餘額，下輪自動重查";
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
            if (confirmed_two_probes) seed_live_balance_cache(ctx, *bal, std::nullopt, false);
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
            Json e = Json::object();
            e["previous_broker_cash_usd"] = money_json(prev);
            e["new_broker_cash_usd"] = money_json(pools.broker_cash_usd);
            e["delta_usd"] = money_json(actual_delta);
            e["auto_synced"] = true;
            ctx.emit(make_event("cash_reconciled", std::move(e)));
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
    } else if (ctx.market() == core::Market::TW && !prof.simulated_cash && !prof.paper && auto_sync_ready &&
               (!ev.tw_p || !ev.tw_p->t0_debit_unconfirmed) && mismatch && open_orders == 0 && needs_review == 0 &&
               !ev.fills_failed && ev.total.is_positive() && ev.payable > kCent && ev.gate_buy <= ev.payable + kCent &&
               ev.gate_sell <= ev.receivable + kCent && ev.diff < -tol && abs_money(ev.adjusted - ev.diff) <= kCent &&
               ev.eff_total >= skimmed - kCent) {
        try {
            const TwFeeRebateState tw_st = load_tw_fee_rebate_state(ctx, s);
            const Money shortfall = r2(local_expected - ev.eff_total);
            if (!tw_st.kv_corrupt) {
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
                    Json e = Json::object();
                    e["previous_broker_cash_usd"] = money_json(prev);
                    e["new_broker_cash_usd"] = money_json(pools.broker_cash_usd);
                    e["delta_usd"] = money_json(r2(pools.broker_cash_usd - prev));
                    e["auto_synced"] = true;
                    e["fee_rebate_adjusted"] = true;
                    ctx.emit(make_event("cash_reconciled", std::move(e)));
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
    rep.json["message"] = msg;
    ctx.last_cash_report() = rep;
    return rep;
}

Json apply_verified_balance_sync(EngineContext& ctx, const broker::BrokerAccountBalance& bal,
                                 std::optional<std::uint64_t> expected_gen, bool allow_confirm, bool manual_bank_sync) {
    const AccountProfile& prof = ctx.profile();
    const std::string cur(prof.cur()), settle(prof.settle_label()), ccy(prof.currency());
    if (expected_gen && ctx.balance().gen != *expected_gen) {
        throw EngineError("同步期間帳戶資金或委託狀態已變動，請重新點擊「同步永豐銀行」以取得最新餘額");
    }
    std::string block_reason;
    if (check_sync_blockers(ctx, prof.paper, &block_reason)) throw EngineError(block_reason);
    if (core::text::ascii_upper(bal.currency) != ccy) {
        throw EngineError("券商回傳幣別為 '" + bal.currency + "'（非 " + ccy + "），已阻斷套用以防幣別錯置");
    }
    if (bal.available_cash.is_negative()) throw EngineError("券商回傳之交割戶可用餘額數值無效，已拒絕同步");
    if (bal.total_cash && bal.total_cash->is_negative()) throw EngineError("券商回傳之交割戶總餘額數值無效，已拒絕同步");
    if (!bal.settlement_verified) {
        const std::string why = bal.settlement_error.empty() ? std::string("settlements 查詢異常或幣別不明") : bal.settlement_error;
        throw EngineError("券商 " + settle + " 未交割款明細暫無法確認（" + why + "），禁止覆寫本機交割戶餘額以免產生假購買力");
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
            const Money bp_headroom = us_prefunded_bp_earmark_headroom(ctx, s);
            settled_broker_total =
                compute_prefunded_balance_net(broker_total, raw_avail, res.broker_open, pf.payable, receivable,
                                              sync_unposted_sell, pf.recent_buy_fills, bp_headroom)
                    .settled_total;
        } else {
            settled_broker_total = raw_avail;
        }
    } else if (ctx.market() == core::Market::TW && !prof.paper && !prof.simulated_cash) {
        // V-P1-02: only refuse when TW T=0 bank debit is still physically unconfirmed (10:00 debit ambiguity window);
        // for all normal T+1 / T+2 pending settlements, directly compute exact net post-settlement cash!
        const TwCombinedPayable tw_p = tw_combined_payable(ctx, bal, payable);
        if (tw_p.t0_debit_unconfirmed) {
            throw EngineError("台股今日 10:00 交割扣款尚未確認入帳狀態，請待扣款確認後再同步以避免重複扣減");
        }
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
    if (expected_gen) {
        seed_live_balance_cache(ctx, bal, expected_gen, false);
    } else {
        invalidate_live_balance_cache(ctx);
    }
    ctx.touch();
    const Json recon = reconcile_positions(ctx);
    check_cash_block_recovery_after_pool_change(ctx);
    Json p = Json::object();
    p["ok"] = true;
    p["currency"] = ccy;
    p["previous_broker_cash_usd"] = money_json(prev);
    p["new_broker_cash_usd"] = money_json(new_cash);
    p["delta_usd"] = money_json(r2(new_cash - prev));
    p["broker_total_cash_usd"] = money_json(broker_total);
    p["effective_broker_cash_usd"] = money_json(settled_broker_total);
    p["broker_available_cash_usd"] = money_json(raw_avail);
    p["pools"] = pools_json(saved);
    p["reconciliation"] = recon;
    p["manual_bank_sync"] = manual_bank_sync;
    p["message"] = "已同步永豐帳戶資金餘額：" + cur + fmt2(new_cash) + (others_unconfirmed ? "（其餘預備金欄位尚待您於錢包確認或調整）" : "");
    log_event(core::LogLevel::Info, "cash_manual_synced",
              {{"account", std::string(core::to_string(ctx.account()))},
               {"currency", ccy},
               {"previous_broker_cash_usd", fmt2(prev)},
               {"new_broker_cash_usd", fmt2(new_cash)},
               {"delta_usd", signed2(r2(new_cash - prev))},
               {"manual_bank_sync", manual_bank_sync}});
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
    bool sync_had_err = false;
    (void)sync_broker_orders(ctx, false, true, &sync_had_err);
    if (sync_had_err) throw EngineError("券商委託回報同步異常，禁止此時覆寫交割戶餘額以防遲來成交雙重記帳");
    std::string block_reason;
    if (check_sync_blockers(ctx, false, &block_reason)) throw EngineError(block_reason);
    const auto bal = ctx.broker().get_account_balance();
    if (!bal) throw EngineError("目前券商模式未回傳實盤 " + std::string(ctx.profile().currency()) + " 餘額，無法自動套用");
    return apply_verified_balance_sync(ctx, *bal, std::nullopt, false, false);
}

Json sync_broker_balance_to_pools(EngineContext& ctx) {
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
    bool sync_had_err = false;
    (void)sync_broker_orders(ctx, false, true, &sync_had_err);
    if (sync_had_err) throw EngineError("券商委託回報同步異常，禁止此時同步銀行交割戶餘額以防遲來成交雙重記帳");
    const std::uint64_t gen = ctx.balance().gen;
    const auto bal = ctx.broker().get_account_balance();
    if (!bal) throw EngineError("永豐 API 目前未回傳 " + std::string(prof.currency()) + " 銀行交割戶餘額，請確認帳戶權限或稍後重試");
    return apply_verified_balance_sync(ctx, *bal, gen, true, true);
}

}  // namespace gt::engine
