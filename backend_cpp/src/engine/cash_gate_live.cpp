// GridTrader route C - Dashboard read-only effective free cash calculation sharing compute_bounds_for_balance.
#include "engine/cash_gate.hpp"

#include "core/civil_time.hpp"
#include "engine/settlement_fallback.hpp"
#include "storage/codec_common.hpp"

namespace gt::engine {
namespace {

struct BalanceCandidate {
    std::optional<broker::BrokerAccountBalance> bal;
    bool using_fallback{false};
    std::optional<Money> fallback_avail;
    bool strict_zero_done{false};
};

std::optional<Money> money_field(const Json& j, const char* k) {
    if (!j.is_object() || !j.contains(k) || !j[k].is_number()) return std::nullopt;
    return Money::from_raw(storage::codec::number_to_raw(j[k], Money::kDecimals, {}, k));
}

BalanceCandidate resolve_balance_candidate(EngineContext& ctx, const storage::AppSettings& s,
                                           bool supports_live_balance) {
    constexpr std::int64_t kBalanceTtlMs = 30'000;
    BalanceCandidate c;
    const auto& bc = ctx.balance();
    const bool strict_live = s.strict_live_balance_check && supports_live_balance;
    const std::int64_t now_m = ctx.mono_ms();
    bool tw_10am_crossed = false;
    if (ctx.market() == core::Market::TW && bc.verified && bc.verified_utc_ms > 0) {
        const auto snap_tp = core::to_taipei(bc.verified_utc_ms).local;
        const auto now_tp = core::to_taipei(ctx.now_ms()).local;
        tw_10am_crossed = (snap_tp.date != now_tp.date) || (snap_tp.time.hour < 10 && now_tp.time.hour >= 10);
    }
    if (bc.verified && !tw_10am_crossed && now_m - bc.verified_mono_ms < kBalanceTtlMs) {
        c.bal = bc.verified;
        return c;
    }
    if (now_m < bc.fail_until_mono_ms) {
        if (!strict_live) { c.bal = bc.unverified; return c; }
        if (bc.unverified) { c.bal = bc.unverified; c.using_fallback = true; return c; }
        c.strict_zero_done = true;
        return c;
    }
    const CashReport& rep = ctx.last_cash_report();
    if (rep.status == "unverified") {
        if (!strict_live) { c.bal = bc.unverified; return c; }
        if (bc.unverified) { c.bal = bc.unverified; c.using_fallback = true; return c; }
        c.fallback_avail = money_field(rep.json, "broker_available_cash_usd");
        c.strict_zero_done = true;
        return c;
    }
    if (rep.supported && money_field(rep.json, "broker_available_cash_usd").has_value()) {
        bool rep_tw_10am_crossed = false;
        if (ctx.market() == core::Market::TW && rep.utc_ms > 0) {
            const auto rep_tp = core::to_taipei(rep.utc_ms).local;
            const auto now_tp = core::to_taipei(ctx.now_ms()).local;
            rep_tw_10am_crossed = (rep_tp.date != now_tp.date) || (rep_tp.time.hour < 10 && now_tp.time.hour >= 10);
        }
        const bool rep_fresh = rep.mono_ms > 0 && now_m - rep.mono_ms < kBalanceTtlMs && !rep_tw_10am_crossed;
        if (!rep_fresh) {
            c.fallback_avail = money_field(rep.json, "broker_available_cash_usd");
            if (strict_live) c.strict_zero_done = true;
            return c;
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
        c.bal = std::move(b);
        return c;
    }
    if (strict_live) c.strict_zero_done = true;
    return c;
}

}  // namespace

SettlementFallbackOptions prefetch_dashboard_balance_fallback(
    EngineContext& ctx, const storage::AppSettings& s, bool supports_live_balance, bool reservation_degraded) {
    SettlementFallbackOptions opt;
    if (ctx.profile().paper || ctx.profile().simulated_cash || reservation_degraded) return opt;
    const bool strict_live = s.strict_live_balance_check && supports_live_balance;
    if (!strict_live) return opt;
    const BalanceCandidate c = resolve_balance_candidate(ctx, s, supports_live_balance);
    if (!c.bal || (c.bal->settlement_verified && !c.using_fallback)) return opt;
    if (c.bal->settlement_payload_malformed || !c.bal->buy_settlements_prefunded || !c.bal->total_cash.has_value()) return opt;
    if (!ctx.broker().is_healthy() || !ctx.recovery_complete()) return opt;
    const auto& bc = ctx.balance();
    const std::int64_t now_m = ctx.mono_ms();
    const std::int64_t sess_gen = ctx.broker().session_generation();
    if (bc.fallback_verified_mono_ms > 0 && (now_m - bc.fallback_verified_mono_ms) < 30'000 &&
        bc.fallback_session_gen == sess_gen && bc.fallback_bal_gen == bc.gen) {
        return opt;
    }
    if (now_m < bc.fallback_fail_until_mono_ms && bc.fallback_session_gen == sess_gen) return opt;
    opt.has_prefetched_rpc = true;
    opt.prefetched_session_gen = sess_gen;
    try {
        opt.prefetched_trades = ctx.broker().list_all_trades();
    } catch (const std::exception&) {
        opt.prefetched_trades.reset();
        return opt;
    }
    if (!ctx.broker().is_healthy() || ctx.broker().session_generation() != sess_gen) {
        opt.prefetched_trades.reset();
        return opt;
    }
    opt.prefetched_incomplete_batch = ctx.broker().has_incomplete_batch();
    if (opt.prefetched_incomplete_batch) return opt;
    try {
        opt.prefetched_positions = ctx.broker().list_positions();
    } catch (const std::exception&) {
        opt.prefetched_positions.reset();
        return opt;
    }
    if (!ctx.broker().is_healthy() || ctx.broker().session_generation() != sess_gen) {
        opt.prefetched_positions.reset();
    }
    return opt;
}

DashboardBalanceSnapshot evaluate_dashboard_live_balance(
    EngineContext& ctx, const storage::PortfolioSnapshot& snap, const storage::AppSettings& s,
    const BuyReservations& res, bool supports_live_balance, bool reservation_degraded,
    const SettlementFallbackOptions& fb_opt, const std::map<std::string, Px>* pre_unit_prices) {
    DashboardBalanceSnapshot out;
    if (ctx.profile().paper || ctx.profile().simulated_cash) return out;
    if (reservation_degraded) { out.effective_free = Money{}; return out; }
    const bool strict_live = s.strict_live_balance_check && supports_live_balance;
    const BalanceCandidate cand = resolve_balance_candidate(ctx, s, supports_live_balance);
    if (cand.strict_zero_done) {
        out.broker_available = cand.fallback_avail;
        out.effective_free = Money{};
        return out;
    }
    if (!cand.bal) { out.broker_available = cand.fallback_avail; return out; }
    const broker::BrokerAccountBalance bal = *cand.bal;
    bool using_fallback = cand.using_fallback;
    if ((using_fallback || !bal.settlement_verified) && strict_live) {
        if (!evaluate_settlement_fallback(ctx, bal, fb_opt).allowed) {
            out.broker_available = r2(max_money(bal.available_cash, Money{}));
            out.effective_free = Money{};
            return out;
        }
        using_fallback = true;
    }
    const Money skimmed = r2(max_money(snap.pools.skimmed_cash_pool_usd, Money{}));
    const Money local_free = r2(max_money(snap.pools.broker_cash_usd - res.all, Money{}));
    const Money local_expected = r2(snap.pools.broker_cash_usd + skimmed);
    const Money tol = max_money(s.cash_reconcile_tolerance_usd.is_zero() ? Money::from_units(1) : s.cash_reconcile_tolerance_usd, kCent);
    auto env = compute_bounds_for_balance(ctx, s, bal, local_free, local_expected, skimmed, res, {}, tol, using_fallback,
                                          true, std::nullopt, std::nullopt, pre_unit_prices);
    out.broker_available = r2(max_money(bal.available_cash, Money{}));
    if (!env || env->maint_err) {
        if (strict_live) out.effective_free = Money{};
        return out;
    }
    out.effective_free = env->bounds.effective_free;
    return out;
}

}  // namespace gt::engine
