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
        out.total_unsettled_sell = receivable;
        return out;
    }
    const std::int64_t now = ctx.now_ms();
    const core::CivilDate today = core::to_new_york(now).local.date;
    const std::string today_iso = core::to_iso(today);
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
    bool any_keyed = false;
    for (const auto& row : bal.settlement_rows) {
        if (!row.amount.is_positive() || row.date.empty()) continue;
        broker_by_date[row.date] += row.amount;
        any_keyed = true;
    }
    if (any_keyed) {
        std::set<std::string> dates;
        for (const auto& [d, _] : local_by_date) dates.insert(d);
        for (const auto& [d, _] : broker_by_date) dates.insert(d);
        Money unposted, total_u;
        for (const auto& d : dates) {
            const Money loc = local_by_date.count(d) ? local_by_date[d] : Money{};
            const Money brk = broker_by_date.count(d) ? broker_by_date[d] : Money{};
            // V-P1-01: if d == today_iso is absent from keyed broker rows, today's T-1 sell already settled into total_cash!
            if (d > today_iso) {
                unposted += mmax(loc - brk, Money{});
                total_u += mmax(brk, loc);
            } else {
                total_u += brk;
            }
        }
        out.unposted_sell_credit = r2(unposted);
        out.total_unsettled_sell = r2(mmax(total_u, receivable));
        out.t0_sell = r2(t0_sell);
        out.future_sell = r2(future_sell);
        return out;
    }
    // V-P1-01 + V-P1-02: unkeyed broker receivable absorbs T-1 sells first; any excess offsets today's T+0 future sells
    // (write paths in cash_sync.cpp separately apply conservative max(future_sell - receivable, 0) to prevent cash minting).
    const Money recv_for_future = mmax(receivable - t0_sell, Money{});
    const Money unposted_future = mmax(future_sell - recv_for_future, Money{});
    out.unposted_sell_credit = r2(unposted_future);
    out.total_unsettled_sell = r2(receivable + unposted_future);
    out.t0_sell = r2(t0_sell);
    out.future_sell = r2(future_sell);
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
    bool any_keyed = false;
    for (const auto& row : bal.settlement_rows) {
        if (!row.amount.is_negative() || row.date.empty()) continue;
        broker_by_date[row.date] += -row.amount;
        any_keyed = true;
    }
    out.keyed = any_keyed;
    if (any_keyed) {
        std::set<std::string> dates;
        for (const auto& [d, _] : local_by_date) dates.insert(d);
        for (const auto& [d, _] : broker_by_date) dates.insert(d);
        Money brk_eff, unposted;
        for (const auto& d : dates) {
            const Money loc = local_by_date.count(d) ? local_by_date[d] : Money{};
            const Money brk = broker_by_date.count(d) ? broker_by_date[d] : Money{};
            if (d > today_iso) {
                brk_eff += brk;
                unposted += mmax(loc - brk, Money{});
            } else if (d == today_iso && !post_rth_open) {
                // Pre-open overnight window on settlement day: SinoPac may not have debited total_cash yet if payable exists.
                brk_eff += brk;
            }
        }
        out.effective_payable = r2(brk_eff);
        out.unposted_future_buy = r2(unposted);
        return out;
    }
    if (!bal.settlement_verified) {
        // Ledger-compensated fallback (settlements() endpoint outage): no broker payable row is available, so
        // pre-open T-1 buys (t0_buy) may still be un-debited from raw_tot and held in raw_tot - raw_avail until RTH open.
        // compute_prefunded_balance_net() caps local_unposted_buy by implied_unapplied, automatically deducting t0_buy
        // if and only if SinoPac still holds it in raw_tot - raw_avail.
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
    out.effective_payable = r2(eff_pay);
    out.unposted_future_buy = r2(mmax(out.future_buy - pay_for_future, Money{}));
    return out;
}

PrefundedSettlementInputs prefunded_settlement_inputs(EngineContext& ctx, const broker::BrokerAccountBalance& bal) {
    PrefundedSettlementInputs in;
    if (ctx.market() == core::Market::US && !ctx.profile().paper && !ctx.profile().simulated_cash) {
        in.us_sell = us_sell_settlement(ctx, bal);
        in.unposted_sell = in.us_sell->unposted_sell_credit;
    }
    if (bal.buy_settlements_prefunded) {
        const UsBuySettlement us_b = us_buy_settlement(ctx, bal);
        in.payable = us_b.effective_payable;
        in.recent_buy_fills = r2(us_b.effective_payable + us_b.unposted_future_buy);
    } else {
        const Money pend = r2(bal.pending_settlement);
        in.payable = r2(mmax(bal.pending_payable, mmax(-pend, Money{})));
    }
    return in;
}

PrefundedBalanceNet compute_prefunded_balance_net(Money raw_tot, Money raw_avail, Money broker_open_res, Money payable,
                                                  Money receivable, Money unposted_sell_credit,
                                                  Money recent_buy_fills, Money bp_earmark_headroom) {
    PrefundedBalanceNet p;
    const Money sell_credit = r2(receivable + unposted_sell_credit);
    // D01-P1-01: buying_power (`raw_avail`) = raw_tot - unapplied_buy - broker_open_res - bp_earmark_headroom + credited_sell;
    // subtract ONLY at-broker open buy earmarks (never local Queued comps) + 0.15%/intraday earmark headroom.
    const Money bp_headroom = r2(mmax(bp_earmark_headroom, Money{}));
    const Money implied_unapplied = r2(mmax(raw_tot + sell_credit - raw_avail - broker_open_res - bp_headroom, Money{}));
    p.unapplied_broker_payable = r2(mmin(payable, implied_unapplied));
    const Money rem_implied = r2(mmax(implied_unapplied - p.unapplied_broker_payable, Money{}));
    p.local_unposted_buy = r2(mmin(mmax(recent_buy_fills - payable, Money{}), rem_implied));
    p.effective_payable = r2(p.unapplied_broker_payable + p.local_unposted_buy);
    p.effective_broker_total = r2(raw_tot + receivable - p.unapplied_broker_payable);
    p.settled_total = r2(p.effective_broker_total + unposted_sell_credit - p.local_unposted_buy);
    return p;
}

}  // namespace gt::engine
