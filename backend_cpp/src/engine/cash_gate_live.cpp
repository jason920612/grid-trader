// GridTrader route C - Dashboard read-only effective free cash calculation sharing compute_bounds_for_balance.
#include "engine/cash_gate.hpp"

#include "core/civil_time.hpp"
#include "engine/settlement_fallback.hpp"
#include "storage/codec_common.hpp"

namespace gt::engine {

DashboardBalanceSnapshot evaluate_dashboard_live_balance(
    EngineContext& ctx, const storage::PortfolioSnapshot& snap, const storage::AppSettings& s,
    const BuyReservations& res, bool supports_live_balance, bool reservation_degraded) {
    constexpr std::int64_t kBalanceTtlMs = 30'000;
    DashboardBalanceSnapshot out;
    if (ctx.profile().paper || ctx.profile().simulated_cash) return out;
    if (reservation_degraded) { out.effective_free = Money{}; return out; }
    const auto& bc = ctx.balance();
    const bool strict_live = s.strict_live_balance_check && supports_live_balance;
    const std::int64_t now_m = ctx.mono_ms();
    bool tw_10am_crossed = false;
    if (ctx.market() == core::Market::TW && bc.verified && bc.verified_utc_ms > 0) {
        const auto snap_tp = core::to_taipei(bc.verified_utc_ms).local;
        const auto now_tp = core::to_taipei(ctx.now_ms()).local;
        tw_10am_crossed = (snap_tp.date != now_tp.date) || (snap_tp.time.hour < 10 && now_tp.time.hour >= 10);
    }
    std::optional<broker::BrokerAccountBalance> bal;
    bool using_fallback = false;
    const auto money_field = [](const Json& j, const char* k) -> std::optional<Money> {
        if (!j.is_object() || !j.contains(k) || !j[k].is_number()) return std::nullopt;
        return Money::from_raw(storage::codec::number_to_raw(j[k], Money::kDecimals, {}, k));
    };
    if (bc.verified && !tw_10am_crossed && now_m - bc.verified_mono_ms < kBalanceTtlMs) {
        bal = bc.verified;
    } else if (now_m < bc.fail_until_mono_ms) {
        if (!strict_live) bal = bc.unverified;
        else if (bc.unverified && evaluate_settlement_fallback(ctx, *bc.unverified, {}).allowed) {
            bal = bc.unverified; using_fallback = true;
        } else {
            if (bc.unverified) out.broker_available = r2(max_money(bc.unverified->available_cash, Money{}));
            out.effective_free = Money{};
            return out;
        }
    } else {
        const CashReport& rep = ctx.last_cash_report();
        if (rep.status == "unverified") {
            if (!strict_live) bal = bc.unverified;
            else if (bc.unverified && evaluate_settlement_fallback(ctx, *bc.unverified, {}).allowed) {
                bal = bc.unverified; using_fallback = true;
            } else {
                out.broker_available = money_field(rep.json, "broker_available_cash_usd");
                out.effective_free = Money{};
                return out;
            }
        } else if (rep.supported && money_field(rep.json, "broker_available_cash_usd").has_value()) {
            bool rep_tw_10am_crossed = false;
            if (ctx.market() == core::Market::TW && rep.utc_ms > 0) {
                const auto rep_tp = core::to_taipei(rep.utc_ms).local;
                const auto now_tp = core::to_taipei(ctx.now_ms()).local;
                rep_tw_10am_crossed = (rep_tp.date != now_tp.date) || (rep_tp.time.hour < 10 && now_tp.time.hour >= 10);
            }
            const bool rep_fresh = rep.mono_ms > 0 && now_m - rep.mono_ms < kBalanceTtlMs && !rep_tw_10am_crossed;
            if (!rep_fresh) {
                out.broker_available = money_field(rep.json, "broker_available_cash_usd");
                if (strict_live) out.effective_free = Money{};
                return out;
            }
            const bool rep_fallback = rep.json.value("settlement_fallback", false);
            broker::BrokerAccountBalance b;
            b.available_cash = *money_field(rep.json, "broker_available_cash_usd");
            b.total_cash = money_field(rep.json, "broker_total_cash_usd");
            b.pending_settlement = money_field(rep.json, "pending_settlement_usd").value_or(Money{});
            b.pending_payable = money_field(rep.json, "pending_payable_usd").value_or(Money{});
            b.pending_receivable = money_field(rep.json, "pending_receivable_usd").value_or(Money{});
            b.buy_settlements_prefunded = bc.verified ? bc.verified->buy_settlements_prefunded
                : (bc.unverified ? bc.unverified->buy_settlements_prefunded : (!ctx.profile().tw() && ctx.profile().shioaji));
            b.settlement_verified = !rep_fallback;
            b.currency = rep.json.value("currency", std::string(ctx.profile().currency()));
            bal = std::move(b);
        } else if (strict_live) {
            out.effective_free = Money{};
            return out;
        }
    }
    if (!bal) return out;
    if (!bal->settlement_verified && strict_live && !using_fallback) {
        if (!evaluate_settlement_fallback(ctx, *bal, {}).allowed) {
            out.broker_available = r2(max_money(bal->available_cash, Money{}));
            out.effective_free = Money{};
            return out;
        }
        using_fallback = true;
    }
    const Money skimmed = r2(max_money(snap.pools.skimmed_cash_pool_usd, Money{}));
    const Money local_free = r2(max_money(snap.pools.broker_cash_usd - res.all, Money{}));
    const Money local_expected = r2(snap.pools.broker_cash_usd + skimmed);
    const Money tol = max_money(s.cash_reconcile_tolerance_usd.is_zero() ? Money::from_units(1) : s.cash_reconcile_tolerance_usd, kCent);
    auto env = compute_bounds_for_balance(ctx, s, *bal, local_free, local_expected, skimmed, res, {}, tol, using_fallback, true);
    out.broker_available = r2(max_money(bal->available_cash, Money{}));
    if (!env || env->maint_err) {
        if (strict_live) out.effective_free = Money{};
        return out;
    }
    out.effective_free = env->bounds.effective_free;
    return out;
}

}  // namespace gt::engine
