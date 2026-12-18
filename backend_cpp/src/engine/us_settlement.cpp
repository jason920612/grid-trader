// GridTrader route C - US prefunded (H-account T+1) settlement netting (see us_settlement.hpp).
#include "engine/us_settlement.hpp"

#include "core/civil_time.hpp"
#include "market/settlement.hpp"

#include <map>
#include <set>
#include <string>

namespace gt::engine {
namespace {

Money mmax(Money a, Money b) { return a > b ? a : b; }
Money mmin(Money a, Money b) { return a < b ? a : b; }

}  // namespace

UsSellSettlement us_sell_settlement(EngineContext& ctx, const broker::BrokerAccountBalance& bal) {
    UsSellSettlement out;
    const Money pend = r2(bal.pending_settlement);
    const Money receivable = r2(mmax(bal.pending_receivable, mmax(pend, Money{})));
    if (ctx.profile().paper || ctx.market() != core::Market::US) {
        out.effective_receivable = receivable;
        out.total_unsettled_sell = receivable;
        return out;
    }
    const std::int64_t now = ctx.now_ms();
    const auto ny_dt = core::to_new_york(now).local;
    const core::CivilDate today = ny_dt.date;
    const std::string today_iso = core::to_iso(today);
    const bool post_rth_open = ny_dt.time.hour > 9 || (ny_dt.time.hour == 9 && ny_dt.time.minute >= 30);
    const auto rows = ctx.db().list_recent_order_fills(core::format_iso_utc(now - 28 * core::kMsPerDay));
    std::map<std::string, Money> local_by_date;
    Money t0_sell, future_sell;
    for (const auto& r : rows) {
        if (r.action != "SELL") continue;
        const auto settle = market::us_equity_fill_settlement_date_for_order(r.session_date, r.created_at, 0, 0);
        if (!settle || *settle < today) continue;
        const Money net = mmax(r.notional_usd - r.fee_usd, Money{});
        if (*settle == today) {
            t0_sell += net;
            local_by_date[today_iso] += net;
        } else {
            future_sell += net;
            local_by_date[core::to_iso(*settle)] += net;
        }
    }
    std::map<std::string, Money> broker_by_date;
    Money unkeyed_recv;
    bool any_keyed = false;
    for (const auto& row : bal.settlement_rows) {
        if (!row.amount.is_positive()) continue;
        if (row.date.empty()) {
            unkeyed_recv += row.amount;
            continue;
        }
        any_keyed = true;
        if (row.date < today_iso) continue;  // P1-01 (D01): discard expired prior-day residual rows
        broker_by_date[row.date] += row.amount;
    }
    out.t0_sell = r2(t0_sell);
    out.future_sell = r2(future_sell);
    if (any_keyed) {
        std::set<std::string> dates;
        for (const auto& [d, _] : local_by_date) dates.insert(d);
        for (const auto& [d, _] : broker_by_date) dates.insert(d);
        Money unposted, total_u, future_brk, t0_brk;
        for (const auto& d : dates) {
            if (d < today_iso) continue;
            const Money loc = local_by_date.count(d) ? local_by_date[d] : Money{};
            const Money brk = broker_by_date.count(d) ? broker_by_date[d] : Money{};
            if (d > today_iso) {
                unposted += mmax(loc - brk, Money{});
                total_u += mmax(brk, loc);
                future_brk += brk;
            } else if (!post_rth_open) {
                // P1-01 (D01): today_ny receivable before 09:30 NY may not be posted into total_cash yet;
                // route via t0_broker_receivable so compute_prefunded_balance_net verifies BP headroom.
                t0_brk += brk;
                total_u += brk;
            }
        }
        // D01-P2-01: never drop unkeyed positive rows when mixed with keyed settlement_rows.
        out.unposted_sell_credit = r2(unposted);
        out.effective_receivable = r2(future_brk);
        out.t0_broker_receivable = r2(t0_brk + unkeyed_recv);
        out.total_unsettled_sell = r2(total_u + unkeyed_recv);
        return out;
    }
    if (!bal.settlement_verified) {
        out.unposted_sell_credit = r2(future_sell);
        out.effective_receivable = Money{};
        out.t0_broker_receivable = Money{};
        out.total_unsettled_sell = r2(post_rth_open ? future_sell : t0_sell + future_sell);
        out.unkeyed_fallback = true;
        return out;
    }
    // V-P1-01 + V-P1-02 + P1-01 (D01): unkeyed broker receivable absorbs T-1 sells first; once RTH opens (>= 09:30 NY),
    // T-1 sells already settled into total_cash. Route remaining non-future unkeyed receivable via t0_broker_receivable
    // so compute_prefunded_balance_net credits it iff buying_power headroom confirms it is unposted in total_cash.
    const Money recv_for_future = mmax(receivable - out.t0_sell, Money{});
    const Money unposted_future = mmax(future_sell - recv_for_future, Money{});
    const Money future_brk = mmin(recv_for_future, future_sell);
    const Money residual_unkeyed = post_rth_open ? mmax(recv_for_future - future_brk, Money{}) : mmax(receivable - future_brk, Money{});
    out.unposted_sell_credit = r2(unposted_future);
    out.effective_receivable = r2(future_brk);
    out.t0_broker_receivable = r2(residual_unkeyed);
    out.total_unsettled_sell = r2(post_rth_open ? recv_for_future + unposted_future : receivable + unposted_future);
    out.unkeyed_fallback = true;
    return out;
}

UsBuySettlement us_buy_settlement(EngineContext& ctx, const broker::BrokerAccountBalance& bal) {
    UsBuySettlement out;
    const Money pend = r2(bal.pending_settlement);
    const Money payable = r2(mmax(bal.pending_payable, mmax(-pend, Money{})));
    if (ctx.profile().paper || ctx.market() != core::Market::US) {
        out.effective_payable = payable;
        return out;
    }
    const std::int64_t now = ctx.now_ms();
    const auto ny_dt = core::to_new_york(now).local;
    const core::CivilDate today = ny_dt.date;
    const std::string today_iso = core::to_iso(today);
    const bool post_rth_open = ny_dt.time.hour > 9 || (ny_dt.time.hour == 9 && ny_dt.time.minute >= 30);
    const auto rows = ctx.db().list_recent_order_fills(core::format_iso_utc(now - 28 * core::kMsPerDay));
    std::map<std::string, Money> local_by_date;
    Money t0_buy, future_buy;
    for (const auto& r : rows) {
        if (r.action != "BUY") continue;
        const Money net = r2(r.notional_usd + r.fee_usd);
        const auto settle = market::us_equity_fill_settlement_date_for_order(r.session_date, r.created_at, 0, 0);
        if (!settle) {
            log_event(core::LogLevel::Warn, "us_buy_fill_unparseable_date",
                      {{"order_id", r.order_id}, {"session_date", r.session_date}, {"created_at", r.created_at}});
            future_buy += net;
            continue;
        }
        if (*settle < today) continue;
        if (*settle == today) {
            t0_buy += net;
            local_by_date[today_iso] += net;
        } else {
            future_buy += net;
            local_by_date[core::to_iso(*settle)] += net;
        }
    }
    out.t0_buy = r2(t0_buy);
    out.future_buy = r2(future_buy);
    std::map<std::string, Money> broker_by_date;
    Money unkeyed_pay;
    bool any_keyed = false;
    for (const auto& row : bal.settlement_rows) {
        if (!row.amount.is_negative()) continue;
        if (row.date.empty()) {
            unkeyed_pay += -row.amount;
            continue;
        }
        any_keyed = true;
        if (row.date < today_iso) continue;
        broker_by_date[row.date] += -row.amount;
    }
    out.keyed = any_keyed;
    if (any_keyed) {
        std::set<std::string> dates;
        for (const auto& [d, _] : local_by_date) dates.insert(d);
        for (const auto& [d, _] : broker_by_date) dates.insert(d);
        Money fut_brk, t0_brk, fut_unposted;
        for (const auto& d : dates) {
            if (d < today_iso) continue;
            const Money loc = local_by_date.count(d) ? local_by_date[d] : Money{};
            const Money brk = broker_by_date.count(d) ? broker_by_date[d] : Money{};
            if (d > today_iso) {
                fut_brk += brk;
                fut_unposted += mmax(loc - brk, Money{});
            } else if (d == today_iso && !post_rth_open) {
                // Pre-open overnight window on settlement day: SinoPac may not have debited total_cash yet if payable exists.
                t0_brk += brk;
            }
        }
        // D01-P2-01: preserve unkeyed negative rows when mixed with keyed rows; track guaranteed-unapplied d > today_ny separately.
        out.future_broker_payable = r2(fut_brk);
        out.future_local_unposted = r2(fut_unposted);
        out.effective_payable = r2(fut_brk + t0_brk + unkeyed_pay);
        out.unposted_future_buy = r2(fut_unposted);
        return out;
    }
    if (!bal.settlement_verified) {
        // Ledger-compensated fallback (settlements() endpoint outage): d > today_ny future_buy is guaranteed unapplied
        // to raw_tot (allocated BEFORE stale_bp), while pre-open t0_buy is capped after stale_bp isolation.
        out.future_broker_payable = Money{};
        out.future_local_unposted = out.future_buy;
        out.effective_payable = Money{};
        out.unposted_future_buy = post_rth_open ? out.future_buy : r2(out.t0_buy + out.future_buy);
        return out;
    }
    // Unkeyed settlements(): once RTH has opened on T+1 (or settlements() cleared T-1), SinoPac total_cash already
    // debited t0_buy overnight; t0_buy must NOT be re-deducted when expired/cancelled DAY orders hold raw_avail!
    const bool t0_settled = post_rth_open || !payable.is_positive();
    const Money unapplied_t0 = t0_settled ? Money{} : out.t0_buy;
    const Money eff_pay = t0_settled ? mmax(payable - out.t0_buy, Money{}) : payable;
    const Money pay_for_future = mmax(eff_pay - unapplied_t0, Money{});
    out.future_broker_payable = r2(pay_for_future);
    out.future_local_unposted = r2(mmax(out.future_buy - pay_for_future, Money{}));
    out.effective_payable = r2(eff_pay);
    out.unposted_future_buy = out.future_local_unposted;
    return out;
}

PrefundedSettlementInputs prefunded_settlement_inputs(EngineContext& ctx, const broker::BrokerAccountBalance& bal) {
    PrefundedSettlementInputs in;
    const Money pend = r2(bal.pending_settlement);
    const Money raw_recv = r2(mmax(bal.pending_receivable, mmax(pend, Money{})));
    in.receivable = raw_recv;
    if (ctx.market() == core::Market::US && !ctx.profile().paper && !ctx.profile().simulated_cash) {
        in.us_sell = us_sell_settlement(ctx, bal);
        in.unposted_sell = in.us_sell->unposted_sell_credit;
        in.receivable = in.us_sell->effective_receivable;
        in.t0_receivable = in.us_sell->t0_broker_receivable;
    }
    if (bal.buy_settlements_prefunded) {
        const UsBuySettlement us_b = us_buy_settlement(ctx, bal);
        in.payable = us_b.effective_payable;
        in.future_payable = us_b.future_broker_payable;
        in.future_local_buy = us_b.future_local_unposted;
        in.recent_buy_fills = r2(us_b.effective_payable + us_b.unposted_future_buy);
    } else {
        in.payable = r2(mmax(bal.pending_payable, mmax(-pend, Money{})));
    }
    return in;
}

PrefundedBalanceNet compute_prefunded_balance_net(Money raw_tot, Money raw_avail, Money broker_open_res, Money payable,
                                                  Money receivable, Money unposted_sell_credit,
                                                  Money recent_buy_fills, Money bp_earmark_headroom,
                                                  Money stale_expired_bp, Money t0_receivable,
                                                  Money future_payable, Money future_local_buy) {
    PrefundedBalanceNet p;
    const Money bp_headroom = r2(mmax(bp_earmark_headroom, Money{}));
    const Money stale_bp = r2(mmax(stale_expired_bp, Money{}));
    const Money future_sell_credit = r2(receivable + unposted_sell_credit);
    const Money total_local_buy = r2(mmax(recent_buy_fills - payable, Money{}));
    const Money fut_brk = r2(mmin(mmax(future_payable, Money{}), mmax(payable, Money{})));
    const Money fut_loc = r2(mmin(mmax(future_local_buy, Money{}), total_local_buy));
    const Money t0_brk = r2(mmax(payable - fut_brk, Money{}));
    const Money t0_loc = r2(mmax(total_local_buy - fut_loc, Money{}));
    // P1-01 + NEW-P1-02 (with companion anti-minting guard): include +bp_headroom+stale_bp in bp_above_tot ONLY when
    // base_bp_above_tot > kCent proves unposted cash exists (never mints cash when SinoPac clears net payable without 0.15% hold).
    const Money base_bp_above_tot = r2(mmax(
        raw_avail + broker_open_res + fut_brk + fut_loc - raw_tot - future_sell_credit, Money{}));
    const Money bp_above_tot =
        base_bp_above_tot > kCent ? r2(base_bp_above_tot + bp_headroom + stale_bp) : base_bp_above_tot;
    const Money unposted_t0_recv = r2(mmin(mmax(t0_receivable, Money{}), bp_above_tot));
    const Money eff_receivable = r2(receivable + unposted_t0_recv);
    const Money sell_credit = r2(eff_receivable + unposted_sell_credit);
    // D01-P1-01 + P1-02 + NEW-P1-01 + 2026-12-18 fix: allocate implied_gross (WITHOUT subtracting bp_headroom or stale_bp)
    // to guaranteed-unapplied d > today_ny future buys FIRST; subtract provisional 0.15% bp_headroom and stale_bp ONLY
    // from residual when inferring ambiguous pre-open T=0 buys.
    const Money implied_gross =
        r2(mmax(raw_tot + sell_credit - raw_avail - broker_open_res, Money{}));
    const Money unapplied_fut_brk = r2(mmin(fut_brk, implied_gross));
    const Money rem_after_fut_brk = r2(mmax(implied_gross - unapplied_fut_brk, Money{}));
    const Money local_fut_buy = r2(mmin(fut_loc, rem_after_fut_brk));
    const Money rem_for_t0 = r2(mmax(rem_after_fut_brk - local_fut_buy - bp_headroom - stale_bp, Money{}));
    const Money unapplied_t0_brk = r2(mmin(t0_brk, rem_for_t0));
    const Money rem_after_t0_brk = r2(mmax(rem_for_t0 - unapplied_t0_brk, Money{}));
    const Money local_t0_buy = r2(mmin(t0_loc, rem_after_t0_brk));
    p.unapplied_broker_payable = r2(unapplied_fut_brk + unapplied_t0_brk);
    p.local_unposted_buy = r2(local_fut_buy + local_t0_buy);
    p.effective_payable = r2(p.unapplied_broker_payable + p.local_unposted_buy);
    p.effective_receivable = eff_receivable;
    p.effective_broker_total = r2(raw_tot + eff_receivable - p.unapplied_broker_payable);
    p.settled_total = r2(p.effective_broker_total + unposted_sell_credit - p.local_unposted_buy);
    return p;
}

}  // namespace gt::engine
