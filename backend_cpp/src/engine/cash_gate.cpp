// GridTrader route C - M4-A anti-default buying-power hard gate (see cash_gate.hpp).
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"
#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "engine/settlement_fallback.hpp"
#include "market/settlement.hpp"
#include <algorithm>

namespace gt::engine {
namespace {

constexpr std::int64_t kBalanceTtlMs = 30'000;
constexpr std::int64_t kBalanceFailTtlMs = 10'000;
const Money kFiveCents = Money::from_raw(500);

Money mmax(Money a, Money b) { return max_money(a, b); }
Money mmin(Money a, Money b) { return min_money(a, b); }

std::string buf_text(const AccountProfile& p, Ratio buf, Money eff_required) {
    if (!buf.is_positive()) return "";
    return "（含 " + fmt_g(buf) + "% 安全緩衝後需 " + std::string(p.cur()) + fmt2(eff_required) + "）";
}

std::string sym_key(const std::string& symbol) {
    const std::string k(core::text::py_strip(core::text::ascii_upper(symbol)));
    return k.empty() ? "ALL" : k;
}

CashGateResult base_result(Money req_net, Money eff_required, Ratio buf, Money local_free) {
    CashGateResult g;
    g.required_net = req_net;
    g.effective_required = eff_required;
    g.buffer_pct = buf;
    g.local_free = local_free;
    return g;
}

void fail_cache(EngineContext& ctx, const std::optional<broker::BrokerAccountBalance>& unverified) {
    auto& c = ctx.balance();
    c.unverified = unverified;
    c.fail_until_mono_ms = ctx.mono_ms() + kBalanceFailTtlMs;
}

void prune_expired_blocked_requirements(EngineContext& ctx) {
    auto& st = ctx.cash_block();
    if (st.blocked.empty() && st.insufficient.empty()) return;
    const bool had_acct = !st.blocked.empty() || st.active;
    const bool had_any = had_acct || !st.insufficient.empty();
    const std::int64_t now_m = ctx.mono_ms();
    for (auto* m : {&st.blocked, &st.insufficient}) {
        for (auto it = m->begin(); it != m->end();) it = (now_m - it->second.updated_mono_ms) < 120'000 ? std::next(it) : m->erase(it);
    }
    if (had_acct && st.blocked.empty()) { st.active = false; st.last_reason.clear(); }
    if (!had_any || !st.blocked.empty() || !st.insufficient.empty()) return;
    Json p = Json::object();
    p["reason"] = "先前攔截的買進需求已逾時且未再觸發（尚未重新確認" + std::string(ctx.profile().pool_zh()) + "餘額；下次買進前仍會執行防違約檢查）。";
    const EngineEvent ev = make_event("buy_cash_block_expired", std::move(p));
    const bool push = st.alert_notified;
    st.alert_notified = false;
    ctx.emit(ev);
    if (push) ctx.notify({ev});
}

void flush_pending_cash_recovery(EngineContext& ctx) {
    auto& st = ctx.cash_block();
    if (!st.pending_recovery) return;
    if (st.active) { st.pending_recovery.reset(); return; }
    const std::int64_t now_m = ctx.mono_ms();
    if (st.last_recovery_alert_mono && now_m - *st.last_recovery_alert_mono < 60'000) return;
    const EngineEvent ev = *st.pending_recovery;
    st.pending_recovery.reset();
    st.last_recovery_alert_mono = now_m;
    st.last_alert_mono.clear();
    st.alert_notified = false;
    ctx.emit_and_notify(ev);
}

}  // namespace

std::optional<ComputedBalanceEnv> compute_bounds_for_balance(
    EngineContext& ctx, const storage::AppSettings& s, const broker::BrokerAccountBalance& bal,
    Money local_free, Money local_expected_total, Money skimmed, const BuyReservations& res,
    const ReservationExclusions& ex, Money tol, bool using_settlement_fallback, bool read_only,
    std::optional<Money> precomputed_sell_fills, std::optional<Money> precomputed_buy_fills,
    const std::map<std::string, Px>* pre_unit_prices) {
    const AccountProfile& prof = ctx.profile();
    const bool tw_un = !bal.buy_settlements_prefunded && ctx.market() == core::Market::TW && !prof.paper && !prof.simulated_cash;
    const bool us_pf_on = bal.buy_settlements_prefunded || (ctx.market() == core::Market::US && !prof.paper && !prof.simulated_cash);
    Money r_buy = precomputed_buy_fills.value_or(Money{}), r_sell = precomputed_sell_fills.value_or(Money{});
    std::optional<TwCombinedPayable> tw_p;
    std::optional<PrefundedSettlementInputs> us_pf;
    try {
        if (!precomputed_buy_fills || !precomputed_sell_fills) {
            const auto rec = recent_unsettled_fill_cashflows(ctx);
            r_buy = rec.first; r_sell = rec.second;
        }
        if (tw_un) tw_p = tw_combined_payable(ctx, bal, r2(mmax(bal.pending_payable, mmax(-r2(bal.pending_settlement), Money{}))));
        if (us_pf_on) us_pf = prefunded_settlement_inputs(ctx, bal);
    } catch (const std::exception&) {
        return std::nullopt;
    }
    const bool use_us = bal.buy_settlements_prefunded && us_pf.has_value();
    const auto pf_pay = use_us ? std::optional<Money>(us_pf->payable) : std::nullopt;
    const auto pf_recv = use_us ? std::optional<Money>(us_pf->receivable) : std::nullopt;
    const Money pf_t0_recv = use_us ? us_pf->t0_receivable : Money{};
    const Money unp = us_pf && us_pf->unposted_sell ? *us_pf->unposted_sell : Money{};
    const Money stale_bp = us_verified_stale_expired_buy_earmark(
        ctx, s, bal, res.broker_open, r2(pf_recv.value_or(Money{}) + pf_t0_recv + unp));
    LiveBalanceBounds bnd = compute_live_balance_bounds(
        bal, local_free, local_expected_total, skimmed, res.all, res.unconfirmed, use_us ? us_pf->recent_buy_fills : r_buy,
        r_sell, tw_p, us_pf ? us_pf->unposted_sell : std::nullopt,
        us_prefunded_bp_earmark_headroom(ctx, s, ex, false, pre_unit_prices),
        res.broker_open, pf_pay, stale_bp, pf_recv, pf_t0_recv, use_us ? us_pf->future_payable : Money{},
        use_us ? us_pf->future_local_buy : Money{}, res.tw_overlap);
    const Money vpay = pf_pay ? *pf_pay : bnd.effective_payable;
    auto err = validate_balance_maintenance_or_fallback_hold(
        ctx, s, bal, local_expected_total, vpay, bnd.effective_payable, unp, ex, res, tol, using_settlement_fallback, read_only);
    return ComputedBalanceEnv{std::move(bnd), std::move(err)};
}

bool supports_live_balance_check(EngineContext& ctx) {
    if (ctx.profile().simulated_cash) return false;
    try {
        return ctx.broker().supports_live_balance_check();
    } catch (const std::exception&) {
        return false;
    }
}

void invalidate_live_balance_cache(EngineContext& ctx, bool clear_post_snap) {
    auto& c = ctx.balance();
    ++c.gen;
    c.verified.reset();
    c.unverified.reset();
    c.fail_until_mono_ms = 0;
    c.fallback_verified_mono_ms = 0;
    c.fallback_fail_until_mono_ms = 0;
    c.stale_expired_buy_earmark = Money{};
    c.stale_expired_checked_mono_ms = 0;
    c.cash_backoff_until.clear();  // M5-Fix P1-A: the cash picture changed -> cash-blocked legs may try again at once
    ++c.cash_epoch;                // V-P1-3: wake cash-deferred compensation rows immediately on cash/balance change
    if (clear_post_snap) {
        c.post_snap.clear();
        c.last_observed_avail.reset();
        c.last_observed_earmark.reset();
    }
}

bool is_cash_block(BlockCode code) noexcept {
    return code == BlockCode::InsufficientCash || code == BlockCode::BalanceUnavailable || code == BlockCode::CashMismatch;
}

void note_cash_block_backoff(EngineContext& ctx, const std::string& bot_id, std::int64_t leg_index) {
    ctx.balance().cash_backoff_until[std::make_pair(bot_id, leg_index)] = ctx.mono_ms() + kCashBlockBackoffMs;
}

bool cash_block_backoff_active(EngineContext& ctx, const std::string& bot_id, std::int64_t leg_index) {
    auto& m = ctx.balance().cash_backoff_until;
    if (m.empty()) return false;  // the normal path: no blocked leg on this account
    const auto it = m.find(std::make_pair(bot_id, leg_index));
    if (it == m.end()) return false;
    if (ctx.mono_ms() < it->second) return true;
    m.erase(it);  // expired: the leg goes through the gateway (and the cash gate) again
    return false;
}

void clear_cash_block_backoff(EngineContext& ctx) noexcept { ctx.balance().cash_backoff_until.clear(); }

std::pair<Money, Money> recent_unsettled_fill_cashflows(EngineContext& ctx, std::int64_t buy_extra_business_days,
                                                        std::int64_t buy_extra_calendar_days) {
    if (ctx.profile().paper) return {Money{}, Money{}};
    const std::int64_t now = ctx.now_ms();
    const std::int64_t lookback_days = std::max<std::int64_t>(28, 7 + std::max<std::int64_t>(buy_extra_calendar_days, 0));
    const auto rows = ctx.db().list_recent_order_fills(core::format_iso_utc(now - lookback_days * core::kMsPerDay));
    const auto cal = ctx.calendar();
    Money buy_net, sell_net;
    for (const auto& r : rows) {
        core::Action act{};
        if (r.action == "BUY") {
            act = core::Action::Buy;
        } else if (r.action == "SELL") {
            act = core::Action::Sell;
        } else {
            continue;
        }
        const bool unsettled =
            ctx.market() == core::Market::TW
                ? market::is_tw_equity_fill_unsettled_for_order(r.session_date, r.created_at, act, now, *cal,
                                                                buy_extra_business_days, buy_extra_calendar_days)
                : market::is_us_equity_fill_unsettled_for_order(r.session_date, r.created_at, act, now,
                                                                buy_extra_business_days, buy_extra_calendar_days);
        if (!unsettled) continue;
        if (act == core::Action::Buy) {
            buy_net += r.notional_usd + r.fee_usd;
        } else {
            sell_net += ctx.market() == core::Market::TW ? r.notional_usd - r.fee_usd : mmax(r.notional_usd - r.fee_usd, Money{});
        }
    }
    return {r2(buy_net), r2(sell_net)};
}

// (US settlement helpers are in us_settlement.cpp; buy_cash_reserve_net & has_unabsorbed_filled_post_snap in reservations.cpp;
//  note_settlement_verification in settlement_fallback.cpp.)

void absorb_post_snap_from_balance(EngineContext& ctx, const broker::BrokerAccountBalance& bal) {
    auto& c = ctx.balance();
    const std::int64_t now_m = ctx.mono_ms();
    const Money avail = bal.available_cash;
    const std::optional<Money> new_earmark =
        bal.total_cash ? std::optional<Money>(mmax(*bal.total_cash - avail, Money{})) : std::nullopt;
    if (!c.post_snap.empty()) {
        if (!bal.buy_settlements_prefunded) {
            c.post_snap.clear();  // CRO-P2-01: TW T+2 never deducts acc_balance on order/fill
        } else {
            const Money drop = c.last_observed_avail ? mmax(*c.last_observed_avail - avail, Money{}) : Money{};
            Money increase = new_earmark ? (c.last_observed_earmark ? mmax(*new_earmark - *c.last_observed_earmark, Money{}) : *new_earmark) : Money{};
            Money credit = mmax(drop, increase);
            std::vector<std::pair<std::string, PostSnapBuy>> kept;
            for (auto& [oid, meta] : c.post_snap) {
                const Money est_net = meta.est_net.is_zero() ? meta.est_gross : meta.est_net;
                const bool absorbed = credit >= mmax(meta.est_gross - kFiveCents, Money{});
                if (!meta.recorded_at_avail) {
                    if (new_earmark && absorbed) {
                        credit = mmax(credit - (credit >= est_net - kFiveCents ? est_net : meta.est_gross), Money{});
                        continue;
                    }
                    if (meta.closed_pending_drop && now_m - meta.submit_mono_ms >= 60'000) continue;
                    PostSnapBuy upd = meta;
                    upd.recorded_at_avail = avail;
                    kept.emplace_back(oid, upd);
                    continue;
                }
                if (absorbed) {
                    credit = mmax(credit - (credit >= est_net - kFiveCents ? est_net : meta.est_gross), Money{});
                    continue;
                }
                if (meta.closed_pending_drop && now_m - meta.submit_mono_ms >= 60'000) continue;
                // D11-P2-02: expire open !closed_pending_drop post_snap after >= 90s on a healthy non-zero balance
                // snapshot once the order is confirmed resting (or terminal/absent) so concurrent releases cannot
                // wedge sync / deficit-ack forever.
                if (!meta.closed_pending_drop && now_m - meta.submit_mono_ms >= 90'000 &&
                    (!avail.is_zero() || (bal.total_cash && !bal.total_cash->is_zero()))) {
                    const auto ord = ctx.db().get_order_by_id(oid);
                    const bool settled_resting = !ord || ord->status == core::OrderStatus::Submitted ||
                                                 ord->status == core::OrderStatus::PartiallyFilled ||
                                                 core::is_terminal(ord->status);
                    if (settled_resting) continue;
                }
                kept.emplace_back(oid, meta);
            }
            c.post_snap = std::move(kept);
        }
    }
    c.last_observed_avail = avail;
    c.last_observed_earmark = new_earmark;
}

void seed_live_balance_cache(EngineContext& ctx, const broker::BrokerAccountBalance& bal,
                             std::optional<std::uint64_t> expected_gen, bool read_only) {
    if (core::text::ascii_upper(bal.currency) != ctx.profile().currency() || !bal.settlement_verified) return;
    auto& c = ctx.balance();
    if (expected_gen && *expected_gen != c.gen) return;
    const std::int64_t now_m = ctx.mono_ms();
    const bool recovered_from_unverified =
        c.unverified.has_value() || c.fail_until_mono_ms > 0 || c.settlement_fallback_active;
    // D01-P1-02: never lock a potentially un-deducted balance into the 30s cache while post_snap is unabsorbed.
    if (read_only && !c.post_snap.empty()) return;
    c.verified = bal;
    c.verified_mono_ms = now_m;
    c.verified_utc_ms = ctx.now_ms();
    c.unverified.reset();
    c.settlement_fallback_active = false;
    c.fallback_verified_mono_ms = 0;
    c.fallback_fail_until_mono_ms = 0;
    c.stale_expired_buy_earmark = Money{};
    c.stale_expired_checked_mono_ms = 0;
    c.fail_until_mono_ms = 0;
    if (recovered_from_unverified) {
        c.cash_backoff_until.clear();
        ++c.cash_epoch;
    }
    if (!read_only) absorb_post_snap_from_balance(ctx, bal);
}

std::pair<std::optional<broker::BrokerAccountBalance>, std::string> live_balance_cached(EngineContext& ctx, bool force_refresh,
                                                                                         bool read_only,
                                                                                         bool respect_fail_cache,
                                                                                         bool throttle_force) {
    if (ctx.profile().paper) return {std::nullopt, "paper"};
    if (ctx.profile().simulated_cash) return {std::nullopt, "simulated"};
    auto& c = ctx.balance();
    const std::int64_t now_m = ctx.mono_ms();
    // M5-Fix P1-A: an engine-internal forced refresh within 10 s of the last forced one does not reach the broker: it
    // answers what the forced call would have answered from memory - a failed refresh keeps failing closed through the
    // 10 s fail cache - else it is an ordinary cached read (a cache miss: nothing verified / expired / invalidated, still
    // fetches).  A user-initiated refresh is never throttled.
    if (force_refresh && throttle_force && c.last_forced_refresh_mono &&
        now_m - *c.last_forced_refresh_mono < kForcedRefreshThrottleMs) {
        force_refresh = false;
        if (respect_fail_cache && now_m < c.fail_until_mono_ms) {
            if (c.unverified) return {c.unverified, "cached_unverified"};
            return {std::nullopt, "unavailable"};
        }
    }
    bool tw_10am_crossed = false;
    if (ctx.market() == core::Market::TW && c.verified && c.verified_utc_ms > 0) {
        const auto snap_tp = core::to_taipei(c.verified_utc_ms).local;
        const auto now_tp = core::to_taipei(ctx.now_ms()).local;
        tw_10am_crossed = (snap_tp.date != now_tp.date) || (snap_tp.time.hour < 10 && now_tp.time.hour >= 10);
    }
    if (!force_refresh && c.verified && !tw_10am_crossed && now_m - c.verified_mono_ms < kBalanceTtlMs) {
        return {c.verified, "cached"};
    }
    if ((!force_refresh || respect_fail_cache) && now_m < c.fail_until_mono_ms) {
        if (c.unverified) return {c.unverified, "cached_unverified"};
        return {std::nullopt, "unavailable"};
    }
    if (force_refresh) c.last_forced_refresh_mono = now_m;  // M5-Fix P1-A: user or internal, the broker answers now
    const std::uint64_t fetch_gen = c.gen;
    std::optional<broker::BrokerAccountBalance> bal;
    try {
        bal = ctx.broker().get_account_balance();
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Warn, "live_balance_failed", {{"error", std::string(e.what())}});
        bal.reset();
    }
    if (!bal || core::text::ascii_upper(bal->currency) != ctx.profile().currency()) {
        fail_cache(ctx, std::nullopt);
        return {std::nullopt, "unavailable"};
    }
    if (!bal->settlement_verified) {
        c.verified.reset();
        fail_cache(ctx, bal);
        const auto fb = evaluate_settlement_fallback(ctx, *bal, {});
        note_settlement_verification(ctx, *bal, fb.allowed, fb.reason, fb.positions_checked, fb.trades_checked);
        if (fb.allowed && !read_only) absorb_post_snap_from_balance(ctx, *bal);
        return {bal, "live"};
    }
    if (reject_verified_zero_balance_maintenance(ctx, *bal)) return {bal, "live"};
    note_settlement_verification(ctx, *bal, false);
    seed_live_balance_cache(ctx, *bal, fetch_gen, read_only);
    return {bal, "live"};
}

LiveBalanceBounds compute_live_balance_bounds(const broker::BrokerAccountBalance& b, Money local_free,
                                              Money local_expected_total, Money skimmed, Money all_res, Money unconf_res,
                                              Money recent_buy_fills, Money recent_sell_fills,
                                              std::optional<TwCombinedPayable> tw_payable,
                                              std::optional<Money> unposted_sell_override,
                                              Money bp_earmark_headroom,
                                              std::optional<Money> broker_open_res,
                                              std::optional<Money> prefunded_payable_override,
                                              Money stale_expired_bp,
                                              std::optional<Money> prefunded_receivable_override,
                                              Money prefunded_t0_receivable,
                                              Money prefunded_future_payable,
                                              Money prefunded_future_local_buy, TwFeeOverlap tw_overlap) {
    LiveBalanceBounds o;
    const Money raw_avail = b.available_cash;
    o.broker_available = r2(mmax(raw_avail, Money{}));
    const Money confirmed_res = mmax(all_res - unconf_res, Money{});
    o.pending_settlement = r2(b.pending_settlement);
    const Money payable = r2(mmax(b.pending_payable, mmax(-o.pending_settlement, Money{})));
    const Money receivable = r2(mmax(b.pending_receivable, mmax(o.pending_settlement, Money{})));
    o.effective_receivable = receivable;
    const Money unposted_sell_credit =
        tw_payable ? tw_payable->unposted_sell_only :
        unposted_sell_override ? r2(mmax(*unposted_sell_override, Money{})) : mmax(recent_sell_fills - receivable, Money{});
    const bool use_tw_union = !b.buy_settlements_prefunded && tw_payable.has_value();
    // Only the bank bounds already include the filled statutory fee. Keep local cash and reconciliation unchanged.
    const Money tw_unconfirmed = mmax(unconf_res - tw_overlap.unconfirmed, Money{});
    Money for_mismatch;
    if (b.total_cash) {
        const Money raw_tot = *b.total_cash;
        o.broker_earmark = r2(mmax(raw_tot - raw_avail, Money{}));
        const Money unexplained_hold = mmax(raw_tot - raw_avail - confirmed_res, Money{});
        if (use_tw_union) {
            // Wave 0 P0-1 + P0-2: TW T+2 post-settlement bank balances still include unposted T+0 buys and
            // distinct settlement dates (T=0, T=1, T=2). Never cap unposted buys by `adjusted_excess` (which masks
            // external withdrawals); reserve statutory 0.1425% payable for free buying power while comparing
            // recorded-fee per-date union against local_expected_total for cash_diff.
            const Money tw_bp = tw_payable->has_adjusted_broker_payable
                                    ? mmin(payable, tw_payable->adjusted_broker_payable)
                                    : payable;
            const Money safe_statutory = r2(mmax(tw_bp, tw_payable->statutory));
            const Money safe_recorded = r2(mmax(tw_bp, tw_payable->recorded));
            o.effective_broker_total = tw_payable->has_reconcile_net
                                           ? r2(raw_tot + tw_payable->net_for_reconcile)
                                           : r2(raw_tot + receivable - safe_statutory);
            o.effective_payable = safe_statutory;
            const Money payable_for_avail = r2(mmax(safe_statutory - unexplained_hold, Money{}));
            const Money avail_bound = r2(mmax(raw_avail - skimmed - tw_unconfirmed - payable_for_avail, Money{}));
            const Money tot_settled = r2(raw_tot - skimmed - o.effective_payable);
            const Money tot_bound = r2(mmax(tot_settled - mmax(all_res - tw_overlap.all, Money{}), Money{}));
            o.effective_free = mmin(local_free, mmin(avail_bound, tot_bound));
            for_mismatch = tw_payable->has_reconcile_net
                               ? r2(raw_tot + tw_payable->net_for_reconcile)
                               : r2(raw_tot + receivable + unposted_sell_credit - safe_recorded);
        } else {
            // Prefunded accounts (SinoPac US H-account 複委託): use unified PrefundedBalanceNet so simultaneous
            // buy payables + pre-credited sells recover exact unapplied buy deductions without double-deducting.
            if (b.buy_settlements_prefunded) {
                const Money open_at_broker = broker_open_res ? r2(mmax(*broker_open_res, Money{})) : all_res;
                const Money eff_pay = prefunded_payable_override ? r2(mmax(*prefunded_payable_override, Money{})) : payable;
                const Money eff_recv_in = prefunded_receivable_override ? r2(mmax(*prefunded_receivable_override, Money{})) : receivable;
                const PrefundedBalanceNet pn = compute_prefunded_balance_net(
                    raw_tot, raw_avail, open_at_broker, eff_pay, eff_recv_in, unposted_sell_credit, recent_buy_fills,
                    bp_earmark_headroom, stale_expired_bp, prefunded_t0_receivable,
                    prefunded_future_payable, prefunded_future_local_buy);
                o.effective_broker_total = pn.effective_broker_total;
                o.effective_payable = pn.effective_payable;
                o.effective_receivable = pn.effective_receivable;
                const Money unposted_for_avail = r2(mmax(pn.local_unposted_buy - unexplained_hold, Money{}));
                const Money unbooked_res = r2(mmax(unconf_res, mmax(all_res - open_at_broker, Money{})));
                const Money avail_bound = r2(mmax(raw_avail - skimmed - unbooked_res - unposted_for_avail, Money{}));
                const Money tot_settled = r2(raw_tot - skimmed - o.effective_payable);
                const Money tot_bound = r2(mmax(tot_settled - all_res, Money{}));
                o.effective_free = mmin(local_free, mmin(avail_bound, tot_bound));
                for_mismatch = pn.settled_total;
            } else {
                // Post-settlement accounts without per-date union keep strict full deduction of `payable`.
                o.effective_broker_total = r2(raw_tot + receivable - payable);
                const Money adjusted_excess = mmax(o.effective_broker_total + unposted_sell_credit - local_expected_total, Money{});
                const Money local_unposted = r2(mmin(mmax(recent_buy_fills - payable, Money{}), adjusted_excess));
                o.effective_payable = r2(payable + local_unposted);
                const Money unposted_for_avail = r2(mmax(local_unposted - unexplained_hold, Money{}));
                const Money avail_bound = r2(mmax(raw_avail - skimmed - unconf_res - unposted_for_avail, Money{}));
                const Money tot_settled = r2(raw_tot - skimmed - o.effective_payable);
                const Money tot_bound = r2(mmax(tot_settled - all_res, Money{}));
                o.effective_free = mmin(local_free, mmin(avail_bound, tot_bound));
                for_mismatch = r2(o.effective_broker_total + unposted_sell_credit - local_unposted);
            }
        }
    } else if (use_tw_union) {
        const Money tw_bp = tw_payable->has_adjusted_broker_payable
                                ? mmin(payable, tw_payable->adjusted_broker_payable)
                                : payable;
        const Money safe_statutory = r2(mmax(tw_bp, tw_payable->statutory));
        const Money safe_recorded = r2(mmax(tw_bp, tw_payable->recorded));
        o.effective_payable = safe_statutory;
        const Money avail_bound = r2(mmax(raw_avail - skimmed - tw_unconfirmed - safe_statutory, Money{}));
        o.effective_free = mmin(local_free, avail_bound);
        o.effective_broker_total = tw_payable->has_reconcile_net
                                       ? r2(raw_avail + confirmed_res + tw_payable->net_for_reconcile)
                                       : r2(raw_avail + confirmed_res + receivable - safe_statutory);
        for_mismatch = tw_payable->has_reconcile_net
                           ? r2(raw_avail + confirmed_res + tw_payable->net_for_reconcile)
                           : r2(raw_avail + confirmed_res + receivable + unposted_sell_credit - safe_recorded);
    } else {
        // V-P1-02 + V-P1-03: on prefunded brokers without total_cash, buying_power (`raw_avail`) ALREADY credits
        // unsettled sell proceeds (`receivable` AND same-day `unposted_sell_credit`), so NEVER add either again!
        const Money recv_no_tot = b.buy_settlements_prefunded ? Money{} : receivable;
        const Money sell_credit_no_tot = b.buy_settlements_prefunded ? Money{} : unposted_sell_credit;
        const Money avail_excess =
            mmax(raw_avail + confirmed_res + recv_no_tot + sell_credit_no_tot - local_expected_total, Money{});
        const Money unapplied = r2(mmin(mmax(payable, recent_buy_fills), avail_excess));
        o.effective_payable = mmax(payable, unapplied);
        const Money avail_bound = r2(mmax(raw_avail - skimmed - unconf_res - unapplied, Money{}));
        o.effective_free = mmin(local_free, avail_bound);
        o.effective_broker_total = r2(raw_avail + confirmed_res + recv_no_tot - unapplied);
        for_mismatch = r2(o.effective_broker_total + sell_credit_no_tot);
    }
    o.cash_diff = r2(for_mismatch - local_expected_total);
    if (o.cash_diff.is_negative()) o.effective_free = mmin(o.effective_free, r2(mmax(local_free + o.cash_diff, Money{})));
    return o;
}

bool has_active_cash_deficit_mismatch(EngineContext& ctx) {
    const CashReport& r = ctx.last_cash_report();
    if (!(r.supported && r.status == "mismatch")) return false;
    const Money diff = r.adjusted_diff ? *r.adjusted_diff : r.diff;
    if (!diff.is_negative()) return false;
    const Money tol = mmax(r.tolerance.is_zero() ? Money::from_units(1) : r.tolerance, kCent);
    const Money floor_min = Money::from_units(ctx.market() == core::Market::TW ? 500 : 25);
    const Money hard = mmax(mmax(tol, floor_min), mul_frac_2dp(r.local_expected, 1, 1000));
    return diff < -hard;
}

CashGateResult evaluate_buy_cash_gate(EngineContext& ctx, Money required_net, const CashGateOptions& opt) {
    const storage::AppSettings s = ctx.settings();
    const AccountProfile& prof = ctx.profile();
    const auto pools = ctx.pools();
    const Money req_net = r2(mmax(required_net, Money{}));
    const Ratio buf = core::max_of(s.buy_cash_buffer_pct, Ratio{});
    const Money eff_required = with_pct_2dp(req_net, buf);
    const Money skimmed = r2(mmax(pools.skimmed_cash_pool_usd, Money{}));
    const std::string cur(prof.cur());
    const std::string ccy_zh(prof.ccy_zh());
    const std::string settle(prof.settle_label());
    Money bot_wait, bot_res;
    const auto local_reason = [&](Money all_res, Money local_free) {
        const std::string bot_txt = bot_res > kCent ? (" 及運行中機器人預留 " + cur + fmt2(bot_res)) : "";
        const std::string hint = bot_res > kCent ? "；若需動用請先暫停機器人或於設定關閉網格預備金保護" : "";
        return std::string(prof.pool_zh()) + "自由可用" + ccy_zh + "不足（需 " + cur + fmt2(req_net) + buf_text(prof, buf, eff_required) +
               "，扣除圈存 " + cur + fmt2(all_res) + bot_txt + " 後僅剩 " + cur + fmt2(local_free) + hint + "）";
    };
    const auto block = [&](CashGateResult g, BlockCode code, std::string reason, bool only_bot_res = false) {
        g.allowed = false;
        g.block_code = code;
        g.reason = std::move(reason);
        g.blocked_only_by_bot_reserve = only_bot_res;
        if (opt.notify_on_block && !only_bot_res) emit_buy_cash_blocked_throttled(ctx, opt.symbol, g.reason, code, req_net);
        if (!opt.read_only && code == BlockCode::InsufficientCash) maybe_emit_buy_cash_recovered(ctx, g, "");
        return g;
    };
    if (opt.reserve_active_bots && (s.protect_active_bot_reserve || opt.read_only)) {
        try {
            bot_wait = active_bots_waiting_reserve(ctx, s);
            if (s.protect_active_bot_reserve) bot_res = bot_wait;
        } catch (const std::exception&) {
            if (s.protect_active_bot_reserve) {
                CashGateResult g = base_result(req_net, eff_required, buf, Money{});
                g.balance_source = "unavailable";
                return block(g, BlockCode::BalanceUnavailable,
                             "防違約安全閘門：無法讀取運行中機器人預留資金（帳本異常），已暫停手動買進");
            }
        }
    }
    const auto unpriced = [&](const BuyReservations& res, Money local_free) {
        CashGateResult g = base_result(req_net, eff_required, buf, local_free);
        g.balance_source = "unavailable";
        return block(g, BlockCode::BalanceUnavailable,
                     "防違約安全閘門：有 " + std::to_string(res.unpriced_buys) + " 筆在途市價買單無法確認圈存價格（無參考價），為防止違約交割已暫停買進");
    };
    if (prof.paper) {
        const BuyReservations res =
            opt.precomputed_reservations ? *opt.precomputed_reservations : buy_reservations(ctx, s, opt.ex, opt.read_only);
        const Money raw_local = r2(mmax(pools.broker_cash_usd - res.all, Money{}));
        const Money local_free = r2(mmax(raw_local - bot_res, Money{}));
        if (res.unpriced_buys > 0) return unpriced(res, local_free);  // M4-Fix-1 P0-1: never a NT$0 reservation
        CashGateResult g = base_result(req_net, eff_required, buf, local_free);
        g.effective_free = local_free;
        g.active_bots_waiting = bot_wait;
        g.active_bots_reserve = bot_res;
        g.balance_source = "paper";
        g.allowed = local_free >= eff_required;
        const bool only_bot = bot_res > kCent && raw_local >= eff_required;
        if (!g.allowed) return block(g, BlockCode::InsufficientCash, local_reason(res.all, local_free), only_bot);
        return g;
    }
    const bool need_force = opt.force_refresh_broker || (!opt.read_only && has_active_cash_deficit_mismatch(ctx));
    // M5-Fix P1-A: only a user-initiated refresh (force_refresh_broker / a user action) bypasses the 10 s throttle
    const bool throttle_force = !opt.force_refresh_broker && !opt.user_initiated;
    auto [bal, src] = live_balance_cached(ctx, need_force, opt.read_only, opt.respect_fail_cache, throttle_force);
    // M5-Fix P2-1: a balance fetched just now ("live") went through seed_live_balance_cache, which may have pruned a
    // post-snapshot BUY the broker already absorbed - precomputed reservations would still count it as unconfirmed (a
    // double subtraction: false cash_mismatch / shortfall) -> recompute; a cached hit keeps the precomputed hot path
    BuyReservations res = opt.precomputed_reservations && src != "live" ? *opt.precomputed_reservations
                                                                        : buy_reservations(ctx, s, opt.ex, opt.read_only);
    Money local_free = r2(mmax(pools.broker_cash_usd - res.all, Money{}));
    Money prot_local = r2(mmax(local_free - bot_res, Money{}));
    if (res.unpriced_buys > 0) return unpriced(res, prot_local);  // M4-Fix-1 P0-1: never a NT$0 reservation
    const bool strict = s.strict_live_balance_check && supports_live_balance_check(ctx);
    const auto unavailable = [&](const std::string& msg) {
        CashGateResult g = base_result(req_net, eff_required, buf, prot_local);
        g.active_bots_waiting = bot_wait;
        g.active_bots_reserve = bot_res;
        g.balance_source = "unavailable";
        return block(g, BlockCode::BalanceUnavailable, msg);
    };
    if (!bal) {
        if (strict) {
            return unavailable("防違約安全閘門：目前無法即時向券商 API 驗證" + ccy_zh +
                               "可用餘額，為防止違約交割已暫停買進（待餘額查詢恢復後自動解除，賣出與停利不受影響）");
        }
        const Money gap = tw_local_fee_gap(ctx, s, opt.ex.order_id);
        local_free = mmax(local_free - gap, Money{});
        prot_local = mmax(local_free - bot_res, Money{});
        CashGateResult g = base_result(req_net, eff_required, buf, prot_local);
        g.effective_free = prot_local;
        g.active_bots_waiting = bot_wait;
        g.active_bots_reserve = bot_res;
        g.balance_source = "local_only";
        g.allowed = prot_local >= eff_required;
        const bool only_bot = bot_res > kCent && local_free >= eff_required;
        if (!g.allowed) return block(g, BlockCode::InsufficientCash, local_reason(res.all + gap, prot_local), only_bot);
        return g;
    }
    bool using_settlement_fallback = false;
    if (!bal->settlement_verified && strict) {
        const auto fb = evaluate_settlement_fallback(ctx, *bal, {});
        if (!fb.allowed) {
            const std::string why = bal->settlement_error.empty()
                                        ? std::string("券商未交割明細查詢異常或欄位不明")
                                        : core::text::user_facing_broker_error(bal->settlement_error);
            const std::string fb_why = fb.reason.empty() ? std::string() : ("；補償核對未通過：" + fb.reason);
            return unavailable("防違約安全閘門：目前無法確認券商 " + settle + " 未交割應付款明細（" + why + fb_why +
                               "），為防止違約交割已暫停買進（待查詢恢復後自動解除，賣出與停利不受影響）");
        }
        using_settlement_fallback = true;
    }
    const Money local_expected_total = r2(pools.broker_cash_usd + skimmed);
    const Money tol = mmax(s.cash_reconcile_tolerance_usd.is_zero() ? Money::from_units(1) : s.cash_reconcile_tolerance_usd, kCent);
    const Money floor_min = Money::from_units(ctx.market() == core::Market::TW ? 500 : 25);
    const Money tw_fee_hr = ctx.market() == core::Market::TW ? tw_unabsorbed_fee_rebate_headroom(ctx, s, &*bal) : Money{};
    const Money hard_lock_tol = r2(mmax(mmax(tol, floor_min), mul_frac_2dp(local_expected_total, 1, 1000)) + tw_fee_hr);
    std::pair<Money, Money> recent;
    try {
        recent = recent_unsettled_fill_cashflows(ctx);
    } catch (const std::exception&) {
        return unavailable("防違約安全閘門：無法讀取近期成交明細以驗證 " + settle +
                           " 應付款，為防止違約交割已暫停買進（待資料庫恢復後自動解除，賣出與停利不受影響）");
    }
    auto env = compute_bounds_for_balance(ctx, s, *bal, local_free, local_expected_total, skimmed, res, opt.ex, tol,
                                          using_settlement_fallback, opt.read_only, recent.second, recent.first);
    if (!env) {
        return unavailable("防違約安全閘門：無法讀取近期成交明細以驗證 " + settle +
                           " 應付款，為防止違約交割已暫停買進（待資料庫恢復後自動解除，賣出與停利不受影響）");
    }
    if (env->maint_err) {
        return unavailable("防違約安全閘門：" + *env->maint_err + "，已暫停買進（待查詢恢復或查核通過後自動解除）");
    }
    LiveBalanceBounds bnd = std::move(env->bounds);
    bool deficit = s.block_buy_on_cash_mismatch && bnd.cash_diff < -hard_lock_tol;
    Money prot_eff = r2(mmax(bnd.effective_free - bot_res, Money{}));
    if (!opt.read_only && src == "cached" && (deficit || (prot_eff < eff_required && eff_required <= prot_local))) {
        auto [fresh, fresh_src] = live_balance_cached(ctx, true, false, opt.respect_fail_cache, throttle_force);
        const bool same_cached = fresh_src == "cached";
        if (!fresh) {
            if (strict) {
                return unavailable("防違約安全閘門：即時重查券商" + ccy_zh +
                                   "餘額失敗，為防止違約交割已暫停買進（待餘額查詢恢復後自動解除，賣出與停利不受影響）");
            }
        } else if (!same_cached) {
            if (!fresh->settlement_verified && strict) {
                const auto fb2 = evaluate_settlement_fallback(ctx, *fresh, {});
                if (!fb2.allowed) {
                    const std::string why = fresh->settlement_error.empty()
                                                ? std::string("券商未交割明細查詢失敗")
                                                : core::text::user_facing_broker_error(fresh->settlement_error);
                    const std::string fb_why = fb2.reason.empty() ? std::string() : ("；補償核對未通過：" + fb2.reason);
                    return unavailable("防違約安全閘門：即時重查券商 " + settle + " 未交割應付款明細失敗（" + why + fb_why +
                                       "），為防止違約交割已暫停買進（待查詢恢復後自動解除，賣出與停利不受影響）");
                }
                using_settlement_fallback = true;
            } else if (fresh->settlement_verified) {
                using_settlement_fallback = false;
            }
            bal = fresh;
            src = fresh_src;
            res = buy_reservations(ctx, s, opt.ex, false);
            local_free = r2(mmax(pools.broker_cash_usd - res.all, Money{}));
            prot_local = r2(mmax(local_free - bot_res, Money{}));
            if (res.unpriced_buys > 0) return unpriced(res, prot_local);
            auto env2 = compute_bounds_for_balance(ctx, s, *bal, local_free, local_expected_total, skimmed, res, opt.ex,
                                                   tol, using_settlement_fallback, false, recent.second);
            if (!env2) {
                return unavailable("防違約安全閘門：重查後無法讀取近期成交明細以驗證 " + settle +
                                   " 應付款，為防止違約交割已暫停買進（待資料庫恢復後自動解除，賣出與停利不受影響）");
            }
            if (env2->maint_err) {
                return unavailable("防違約安全閘門：" + *env2->maint_err + "，已暫停買進（待查詢恢復或查核通過後自動解除）");
            }
            bnd = std::move(env2->bounds);
            deficit = s.block_buy_on_cash_mismatch && bnd.cash_diff < -hard_lock_tol;
            prot_eff = r2(mmax(bnd.effective_free - bot_res, Money{}));
        }
    }
    CashGateResult g = base_result(req_net, eff_required, buf, prot_local);
    g.broker_available = bnd.broker_available;
    g.broker_earmark = bnd.broker_earmark;
    g.effective_free = prot_eff;
    g.active_bots_waiting = bot_wait;
    g.active_bots_reserve = bot_res;
    g.balance_source = using_settlement_fallback ? (src == "live" ? "live_ledger_fallback" : "cached_ledger_fallback") : src;
    if (deficit) {
        return block(g, BlockCode::CashMismatch,
                     "防違約安全閘門：券商實盤" + ccy_zh + "（" + cur + fmt2(bnd.effective_broker_total) + "，可用 " + cur +
                         fmt2(bnd.broker_available) + "）低於本機帳本（" + cur + fmt2(local_expected_total) + "，短少 " +
                         signed2(bnd.cash_diff) +
                         "），已暫停買進以防違約交割（待補足資金或對帳一致後自動恢復；若為自行轉出資金或銀行扣費，請至「資金錢包 → 填寫原因並解除警示」單向對齊）");
    }
    g.allowed = prot_eff >= eff_required;
    if (g.allowed) return g;
    std::vector<std::string> parts;
    if (bnd.effective_payable > kCent) {
        parts.push_back("未交割應付 -" + cur + fmt2(bnd.effective_payable));
    } else if (abs_money(bnd.pending_settlement) > kCent) {
        parts.push_back("未交割款 " + cur + signed2(bnd.pending_settlement));
    }
    if (skimmed > kCent) parts.push_back("抽水保留 " + cur + fmt2(skimmed));
    if (bot_res > kCent) parts.push_back("運行中機器人預留 " + cur + fmt2(bot_res));
    std::string extra;
    for (std::size_t i = 0; i < parts.size(); ++i) extra += (i == 0 ? "，" : "／") + parts[i];
    const std::string bot_hint = bot_res > kCent ? "；若需動用請先暫停機器人或於設定關閉網格預備金保護" : "";
    const bool only_bot = bot_res > kCent && bnd.effective_free >= eff_required;
    return block(g, BlockCode::InsufficientCash,
                 "防違約安全閘門攔截買進：自由" + ccy_zh + "不足（需 " + cur + fmt2(req_net) + buf_text(prof, buf, eff_required) +
                     "，有效可用" + ccy_zh + "僅 " + cur + fmt2(prot_eff) + "；本機扣除圈存 " + cur + fmt2(prot_local) +
                     "／券商即時可用 " + cur + fmt2(bnd.broker_available) + extra + bot_hint + "）",
                 only_bot);
}

void emit_buy_cash_blocked_throttled(EngineContext& ctx, const std::string& symbol, const std::string& reason,
                                     BlockCode code, Money required_net) {
    auto& st = ctx.cash_block();
    const std::string key = sym_key(symbol);
    const std::string code_s(to_string(code));
    const std::int64_t now_m = ctx.mono_ms();
    const CashBlockState::Requirement req{r2(mmax(required_net, Money{})), code_s, now_m, reason};
    // D11-P1-1: Single-order InsufficientCash only emits a non-blocking notice; NEVER freeze global free cash.
    if (code == BlockCode::InsufficientCash) {
        st.insufficient[key] = req;
    } else {
        st.blocked[key] = req;
        st.active = true;
        st.last_reason = reason;
    }
    st.pending_recovery.reset();
    const std::string alert_key = key + ":" + code_s;
    const auto it = st.last_alert_mono.find(alert_key);
    if (it != st.last_alert_mono.end() && now_m - it->second < 600'000) return;
    st.last_alert_mono[alert_key] = now_m;
    st.alert_notified = true;
    Json p = Json::object();
    p["symbol"] = symbol;
    p["block_code"] = code_s;
    p["reason"] = reason;
    ctx.emit_and_notify(make_event("buy_blocked_insufficient_cash", std::move(p)));
}

void maybe_emit_buy_cash_recovered(EngineContext& ctx, const CashGateResult& gate, const std::string& symbol) {
    prune_expired_blocked_requirements(ctx);
    auto& st = ctx.cash_block();
    const bool acct_ok = gate.allowed || gate.block_code == BlockCode::InsufficientCash;
    if (!acct_ok || !st.has_any()) { flush_pending_cash_recovery(ctx); return; }
    const std::string key(core::text::py_strip(core::text::ascii_upper(symbol)));
    const AccountProfile& prof = ctx.profile();
    const std::string cur(prof.cur()), ccy_zh(prof.ccy_zh());
    const auto prune_insuff = [&](auto& m) {
        for (auto it = m.begin(); it != m.end();) {
            const bool hit = (!key.empty() && it->first == key) ||
                             with_pct_2dp(it->second.required_net, gate.buffer_pct) <= gate.effective_free;
            it = hit ? m.erase(it) : std::next(it);
        }
    };
    // Account-level lock is resolved: drop all st.blocked, demoting still-unaffordable items to non-blocking insufficient.
    for (auto& [k, req] : st.blocked) {
        const bool ok_now = (!key.empty() && k == key) || with_pct_2dp(req.required_net, gate.buffer_pct) <= gate.effective_free;
        if (!ok_now && !st.insufficient.contains(k)) {
            const std::string rsn = (!gate.reason.empty() && (k == key || st.blocked.size() == 1))
                ? gate.reason
                : ("單筆買進金額超出目前可用" + ccy_zh + "（需 " + cur + fmt2(req.required_net) + "，有效可用 " + cur +
                   fmt2(gate.effective_free) + "）");
            st.insufficient.emplace(k, CashBlockState::Requirement{req.required_net, "insufficient_cash", req.updated_mono_ms, rsn});
        }
    }
    st.blocked.clear();
    st.active = false;
    st.last_reason.clear();
    if (gate.allowed) prune_insuff(st.insufficient);
    else if (!key.empty()) st.insufficient.erase(key);
    if (!st.insufficient.empty()) return;
    Json p = Json::object();
    p["effective_free_cash_usd"] = money_json(gate.effective_free);
    p["reason"] = prof.tw() ? std::string(prof.pool_zh()) + "有效可用台幣已恢復至 NT$" + fmt0(gate.effective_free) +
                                  "，防違約安全閘門已自動恢復買進運作。"
                            : std::string(prof.pool_zh()) + "有效可用美元已恢復至 " + std::string(prof.cur()) +
                                  fmt2(gate.effective_free) + "，防違約安全閘門已自動恢復買進運作。";
    EngineEvent ev = make_event("buy_cash_recovered", std::move(p));
    const std::int64_t now_m = ctx.mono_ms();
    if (st.last_recovery_alert_mono && now_m - *st.last_recovery_alert_mono < 60'000) {
        st.pending_recovery = std::move(ev);  // keep the block throttle; flushed once 60 s passed
        return;
    }
    st.pending_recovery.reset();
    st.last_recovery_alert_mono = now_m;
    st.last_alert_mono.clear();
    st.alert_notified = false;
    ctx.emit_and_notify(ev);
}

void check_cash_block_recovery_after_pool_change(EngineContext& ctx) {
    prune_expired_blocked_requirements(ctx);
    auto& st = ctx.cash_block();
    if (!st.has_any()) { flush_pending_cash_recovery(ctx); return; }
    Money max_req;
    for (const auto* m : {&st.blocked, &st.insufficient}) {
        for (const auto& [k, v] : *m) max_req = mmax(max_req, v.required_net);
    }
    CashGateOptions o;
    o.read_only = true;
    const CashGateResult g = evaluate_buy_cash_gate(ctx, max_req, o);
    if (g.allowed || g.block_code == BlockCode::InsufficientCash) maybe_emit_buy_cash_recovered(ctx, g, "");
}

void notify_local_buy_reservation_released(EngineContext& ctx) noexcept {
    auto& c = ctx.balance();
    c.cash_backoff_until.clear();
    ++c.cash_epoch;
    try {
        check_cash_block_recovery_after_pool_change(ctx);
    } catch (...) {
    }
}

}  // namespace gt::engine
