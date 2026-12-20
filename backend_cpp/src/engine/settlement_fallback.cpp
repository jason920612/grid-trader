// GridTrader route C - Bank-grade ledger-compensated settlement fallback (see settlement_fallback.hpp).
#include "engine/settlement_fallback.hpp"
#include "broker/broker_message.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "engine/cash_gate.hpp"
#include "engine/close_out.hpp"
#include "engine/position_protections.hpp"
#include "engine/us_settlement.hpp"
#include "market/settlement.hpp"

#include <map>
#include <set>

namespace gt::engine {
namespace {

constexpr std::int64_t kFallbackCacheTtlMs = 60'000;
constexpr std::int64_t kFallbackFailTtlMs = 10'000;
const Ratio kShareEps = Ratio::from_raw(100);  // 1e-6 share

Json ratio_json(Ratio r) { return storage::codec::raw_to_json(r.raw(), Ratio::kDecimals); }
Ratio abs_ratio(Ratio r) { return r.is_negative() ? -r : r; }
Money fallback_tolerance(const storage::AppSettings& s) noexcept {
    return max_money(s.cash_reconcile_tolerance_usd.is_zero() ? Money::from_units(1) : s.cash_reconcile_tolerance_usd,
                     kCent);
}

bool is_broker_working(broker::TradeStatus s) noexcept {
    switch (s) {
        case broker::TradeStatus::Submitted:
        case broker::TradeStatus::PartiallyFilled:
        case broker::TradeStatus::Unknown:
            return true;
        case broker::TradeStatus::Filled:
        case broker::TradeStatus::Cancelled:
        case broker::TradeStatus::Rejected:
            return false;
    }
    return true;
}

bool is_local_closed_unfilled(core::OrderStatus s) noexcept {
    switch (s) {
        case core::OrderStatus::Cancelled:
        case core::OrderStatus::Rejected:
        case core::OrderStatus::Expired:
            return true;
        case core::OrderStatus::PendingSubmit:
        case core::OrderStatus::Submitted:
        case core::OrderStatus::PartiallyFilled:
        case core::OrderStatus::Filled:
        case core::OrderStatus::CancelPending:
        case core::OrderStatus::Unknown:
        case core::OrderStatus::NeedsReview:
            return false;
    }
    return false;
}

std::string norm_sf_sym(std::string_view raw, bool tw) {
    std::string s = core::text::ascii_upper(core::text::py_strip(raw));
    if (tw) {
        if (s.size() > 4 && s.compare(s.size() - 4, 4, ".TWO") == 0) return s.substr(0, s.size() - 4);
        if (s.size() > 3 && s.compare(s.size() - 3, 3, ".TW") == 0) return s.substr(0, s.size() - 3);
    }
    return s;
}

std::string trade_day_iso(EngineContext& ctx, const broker::BrokerTradeStatus& tr) {
    if (tr.order_datetime_ms) {
        const auto d = ctx.market() == core::Market::TW ? core::to_taipei(*tr.order_datetime_ms).local.date
                                                        : core::to_new_york(*tr.order_datetime_ms).local.date;
        return core::to_iso(d);
    }
    return (tr.trade_date_ymd.size() == 10 && tr.trade_date_ymd[4] == '-' && tr.trade_date_ymd[7] == '-') ? tr.trade_date_ymd
                                                                                                           : std::string();
}

bool trade_matches_local_day_and_id(EngineContext& ctx, const broker::BrokerTradeStatus& tr,
                                    const storage::OrderRecord& local, bool require_trade_day) {
    // R12-06: require affirmative non-empty symbol, action, positive order_qty AND proven exchange day!
    if (tr.identity_conflict || tr.deal_conflict) return false;
    const bool tw = ctx.market() == core::Market::TW;
    if (tr.symbol.empty() || norm_sf_sym(tr.symbol, tw) != norm_sf_sym(local.symbol, tw)) return false;
    if (!tr.has_action || tr.action != local.action) return false;
    if (!tr.order_qty.is_positive() || tr.order_qty != local.quantity) return false;
    const std::string tday = trade_day_iso(ctx, tr);
    if (require_trade_day && tday.empty()) return false;
    if (!tday.empty()) {
        const std::string eff = local.effective_et_date.value_or("");
        const std::string sub = local.submitted_et_date.value_or("");
        if (!eff.empty() || !sub.empty()) {
            const bool m1 = eff.size() >= 10 && eff.substr(0, 10) == tday;
            const bool m2 = sub.size() >= 10 && sub.substr(0, 10) == tday;
            if (!m1 && !m2) return false;
        } else if (const auto sd = order_session_date(ctx, local); !sd || core::to_iso(*sd) != tday) {
            return false;
        }
    }
    return true;
}

std::optional<storage::OrderRecord> find_unique_local_order_for_trade(EngineContext& ctx,
                                                                      const broker::BrokerTradeStatus& tr,
                                                                      bool require_trade_day = false) {
    if (tr.broker_order_id.empty()) return std::nullopt;
    const auto cands = ctx.db().list_orders_by_broker_id(tr.broker_order_id);
    if (cands.empty()) return std::nullopt;
    const bool multi = cands.size() > 1U;
    std::optional<storage::OrderRecord> hit;
    for (const auto& o : cands) {
        if (!trade_matches_local_day_and_id(ctx, tr, o, require_trade_day || multi)) continue;
        if (hit) return std::nullopt;  // ambiguous -> fail closed!
        hit = o;
    }
    return hit;
}

bool is_post_close_stale_expired_echo(EngineContext& ctx, const broker::BrokerTradeStatus& tr,
                                      const storage::OrderRecord& local) {
    // R11-03 (P0): require proven matching exchange day, symbol, action & quantity before classifying a broker working
    // row as yesterday's expired local buy's stale buying-power hold!
    if (local.status != core::OrderStatus::Expired) return false;
    if (local.tif != storage::TifType::Day && local.tif != storage::TifType::Rod) return false;
    if (tr.has_fractional_fill || tr.filled_qty != local.filled_quantity) return false;
    if (tr.status != broker::TradeStatus::Submitted && tr.status != broker::TradeStatus::PartiallyFilled) {
        return false;
    }
    if (!trade_matches_local_day_and_id(ctx, tr, local, /*require_trade_day=*/true)) return false;
    return order_session_closed(ctx, local);
}

storage::AppSettings us_statutory_bp_settings(const storage::AppSettings& s) {
    constexpr core::Ratio kUsStatutoryBpRatePct = core::Ratio::from_raw(15'000'000);  // SinoPac US 0.15% standard
    storage::AppSettings s_bp = s;
    if (s_bp.fee_rate_pct < kUsStatutoryBpRatePct) s_bp.fee_rate_pct = kUsStatutoryBpRatePct;
    return s_bp;
}

Px order_unit_price_for_bp(const storage::OrderRecord& o, Money total_fallback, Shares qty_fallback) {
    if (o.limit_price.is_positive()) return o.limit_price;
    if (total_fallback.is_positive() && qty_fallback.is_positive()) {
        return Px::from_raw(core::div_round_or_throw(total_fallback.raw(), qty_fallback.count(), core::Round::Ceil));
    }
    return Px{};
}

Money accumulate_stale_expired_buy_bp(EngineContext& ctx, const storage::OrderRecord& local,
                                      const storage::AppSettings& s_local, const storage::AppSettings& s_bp,
                                      Money monthly, Money& running) {
    if (ctx.market() != core::Market::US || local.action != core::Action::Buy) return Money{};
    const Shares rem = max_shares(local.quantity - local.filled_quantity, Shares{});
    const Px unit = order_unit_price_for_bp(local, local.notional_usd, local.quantity);
    if (!rem.is_positive() || !unit.is_positive()) return Money{};
    FeeArgs fa;
    fa.monthly_base = monthly;
    fa.extra_monthly_volume = running;
    const FeeQuote lq = ctx.calc_fees(core::Action::Buy, rem, unit, local.symbol, fa, &s_local);
    const FeeQuote bq = ctx.calc_fees(core::Action::Buy, rem, unit, local.symbol, fa, &s_bp);
    running += lq.gross;
    return r2(max_money(bq.net_settlement, lq.net_settlement));
}

bool has_unparseable_recent_us_buy_fill(EngineContext& ctx, std::int64_t now_ms) {
    const auto rows = ctx.db().list_recent_order_fills(core::format_iso_utc(now_ms - 28 * core::kMsPerDay));
    for (const auto& r : rows) {
        if (r.action != "BUY") continue;
        if (!market::us_equity_fill_settlement_date_for_order(r.session_date, r.created_at, 0, 0)) return true;
    }
    return false;
}

}  // namespace

PositionMatchResult compute_position_mismatches(const std::vector<storage::BotConfig>& bots,
                                                const std::vector<storage::ManualPosition>& manuals,
                                                const std::vector<storage::CustomEtf>& etfs,
                                                const std::vector<broker::BrokerPosition>& positions) {
    PositionMatchResult out;
    std::map<std::string, Shares> local;
    for (const auto& b : bots) {
        if (b.custom_etf_id) {
            for (const auto& c : b.etf_constituents) {
                if (c.shares.is_positive()) local[c.symbol] = local[c.symbol] + c.shares;
            }
        } else if (b.total_shares.is_positive()) {
            local[b.symbol] = local[b.symbol] + b.total_shares;
        }
    }
    for (const auto& mp : manuals) {
        if (mp.shares.is_positive()) local[mp.symbol] = local[mp.symbol] + mp.shares;
    }
    for (const auto& etf : etfs) {
        for (const auto& c : etf.constituents) {
            if (c.shares.is_positive()) local[c.symbol] = local[c.symbol] + c.shares;
        }
    }
    std::map<std::string, Ratio> broker_exact;
    std::map<std::string, std::optional<Shares>> yd;
    for (const auto& bp : positions) {
        const std::string sym = core::text::ascii_upper(bp.symbol);
        broker_exact[sym] = broker_exact[sym] + Ratio::from_units(bp.quantity.count()) + bp.fractional_quantity;
        yd[sym] = bp.yd_quantity;
    }
    std::set<std::string> syms;
    for (const auto& [k, _] : local) syms.insert(k);
    for (const auto& [k, _] : broker_exact) syms.insert(k);
    out.checked = syms.size();
    for (const auto& sym : syms) {
        const Ratio loc = Ratio::from_units(local.count(sym) != 0 ? local[sym].count() : 0);
        const Ratio brk = broker_exact.count(sym) != 0 ? broker_exact[sym] : Ratio{};
        const Ratio diff = brk - loc;
        if (abs_ratio(diff) <= kShareEps) continue;
        const Ratio whole = Ratio::from_raw((brk.raw() / Ratio::kScale) * Ratio::kScale);
        const Ratio frac = brk - whole;
        Json item = Json::object();
        item["symbol"] = sym;
        item["local_shares"] = local.count(sym) != 0 ? local[sym].count() : 0;
        if (abs_ratio(frac) > kShareEps) {
            item["broker_shares"] = ratio_json(core::round_to(brk, 6, core::Round::HalfEven));
            item["diff_shares"] = ratio_json(core::round_to(diff, 6, core::Round::HalfEven));
            item["fractional_remainder"] = ratio_json(core::round_to(frac, 6, core::Round::HalfEven));
        } else {
            item["broker_shares"] = brk.raw() / Ratio::kScale;
            item["diff_shares"] = diff.raw() / Ratio::kScale;
        }
        if (yd.count(sym) != 0 && yd[sym]) item["yd_quantity"] = yd[sym]->count();
        out.mismatches.push_back(std::move(item));
    }
    return out;
}

Money us_unsettled_buy_bp_headroom(EngineContext& ctx, const storage::AppSettings& s, const ReservationExclusions& ex) {
    if (ctx.market() != core::Market::US || ctx.profile().paper || ctx.profile().simulated_cash) return Money{};
    const storage::AppSettings s_bp = us_statutory_bp_settings(s);

    std::set<std::string> post_snap_ids;
    for (const auto& [oid, meta] : ctx.balance().post_snap) {
        if (!meta.closed_pending_drop) post_snap_ids.insert(oid);
    }
    const Money monthly = ctx.monthly_volume();
    Money running;
    Money headroom;
    for (const auto& o : ctx.db().list_reserved_orders()) {
        if (!ex.order_id.empty() && (o.id == ex.order_id || o.broker_order_id == ex.order_id)) continue;
        if (o.action != core::Action::Buy) continue;
        const bool at_broker =
            post_snap_ids.count(o.id) == 0 &&
            (o.status == core::OrderStatus::Submitted || o.status == core::OrderStatus::PartiallyFilled ||
             o.status == core::OrderStatus::CancelPending);
        if (!at_broker) continue;
        const Shares rem = max_shares(o.quantity - o.filled_quantity, Shares{});
        if (!rem.is_positive()) continue;
        const Px unit = order_unit_price_for_bp(o, o.notional_usd, o.quantity);
        if (!unit.is_positive()) continue;
        FeeArgs fa;
        fa.monthly_base = monthly;
        fa.extra_monthly_volume = running;
        const FeeQuote local_q = ctx.calc_fees(core::Action::Buy, rem, unit, o.symbol, fa, &s);
        const FeeQuote bp_q = ctx.calc_fees(core::Action::Buy, rem, unit, o.symbol, fa, &s_bp);
        running += local_q.gross;
        headroom = r2(headroom + max_money(r2(bp_q.net_settlement - local_q.net_settlement), Money{}));
    }

    const std::int64_t now = ctx.now_ms();
    const auto ny_dt = core::to_new_york(now).local;
    const core::CivilDate today_ny = ny_dt.date;
    const bool post_rth_open = ny_dt.time.hour > 9 || (ny_dt.time.hour == 9 && ny_dt.time.minute >= 30);
    struct FillAgg {
        Shares qty;
        Money notional;
        Money fee;
        bool future_settle{false};
    };
    std::map<std::string, FillAgg> unsettled_buys;
    for (const auto& f : ctx.db().list_recent_order_fills(core::format_iso_utc(now - 28 * core::kMsPerDay))) {
        if (f.action != "BUY") continue;
        if (!ex.order_id.empty() && f.order_id == ex.order_id) continue;
        const auto settle = market::us_equity_fill_settlement_date_for_order(f.session_date, f.created_at, 0, 0);
        if (!settle) continue;
        const bool is_future = *settle > today_ny;
        const bool is_preopen_t0 = *settle == today_ny && !post_rth_open;
        if (!is_future && !is_preopen_t0) continue;
        FillAgg& a = unsettled_buys[f.order_id];
        a.qty = a.qty + f.delta_qty;
        a.notional = r2(a.notional + f.notional_usd);
        a.fee = r2(a.fee + f.fee_usd);
        if (is_future) a.future_settle = true;
    }
    for (const auto& [oid, a] : unsettled_buys) {
        if (!a.qty.is_positive()) continue;
        const auto ord = ctx.db().get_order_by_id(oid);
        if (!ord || ord->action != core::Action::Buy) continue;
        if (!ex.order_id.empty() && (ord->id == ex.order_id || ord->broker_order_id == ex.order_id)) continue;
        // D01-P2-1: overnight T-1 fills only count 0.15% fee-rate delta on actual fill cost (no limit-fill spread).
        Px res_px = a.future_settle ? ord->limit_price : Px{};
        if (!res_px.is_positive()) {
            const Money unit_src = a.future_settle ? ord->notional_usd : a.notional;
            const Shares unit_qty = a.future_settle ? ord->quantity : a.qty;
            if (unit_src.is_positive() && unit_qty.is_positive()) {
                res_px = Px::from_raw(core::div_round_or_throw(unit_src.raw(), unit_qty.count(), core::Round::Ceil));
            }
        }
        if (!res_px.is_positive()) continue;
        FeeArgs fa_f;
        fa_f.exclude_order_id = ord->id;
        const FeeQuote bp_q = ctx.calc_fees(core::Action::Buy, a.qty, res_px, ord->symbol, fa_f, &s_bp);
        const Money booked = r2(a.notional + a.fee);
        headroom = r2(headroom + max_money(r2(bp_q.net_settlement - booked), Money{}));
    }
    return headroom;
}

Money us_verified_stale_expired_buy_earmark(EngineContext& ctx, const storage::AppSettings& s,
                                            const broker::BrokerAccountBalance& bal, Money broker_open_res,
                                            Money pending_sell_credit) {
    if (ctx.market() != core::Market::US || ctx.profile().paper || ctx.profile().simulated_cash) return Money{};
    if (!bal.buy_settlements_prefunded || !bal.total_cash) return Money{};
    auto& c = ctx.balance();
    const std::int64_t now_m = ctx.mono_ms();
    const std::int64_t sess_gen = ctx.broker().session_generation();
    // NEW-P1-02: return O(1) fallback-cached stale earmark before gap check so pre-open sell credits never hide it.
    if (c.fallback_verified_mono_ms > 0 && (now_m - c.fallback_verified_mono_ms) < kFallbackCacheTtlMs &&
        c.fallback_session_gen == sess_gen && c.fallback_bal_gen == c.gen) {
        return r2(max_money(c.stale_expired_buy_earmark, Money{}));
    }
    const Money gap = r2(*bal.total_cash + max_money(pending_sell_credit, Money{}) - bal.available_cash);
    if (gap <= r2(max_money(broker_open_res, Money{}) + kCent)) return Money{};
    if (!bal.settlement_verified) return Money{};
    if (c.stale_expired_checked_mono_ms > 0 && (now_m - c.stale_expired_checked_mono_ms) < kFallbackCacheTtlMs &&
        c.stale_expired_session_gen == sess_gen && c.stale_expired_bal_gen == c.gen) {
        return r2(max_money(c.stale_expired_buy_earmark, Money{}));
    }
    if (!ctx.broker().is_healthy() || !ctx.recovery_complete()) return Money{};
    std::vector<broker::BrokerTradeStatus> trades;
    try {
        trades = ctx.broker().list_all_trades();
    } catch (const std::exception&) {
        return Money{};
    }
    if (ctx.broker().has_incomplete_batch() || !ctx.broker().is_healthy() || ctx.broker().session_generation() != sess_gen) return Money{};
    const storage::AppSettings s_bp = us_statutory_bp_settings(s);
    const Money monthly = ctx.monthly_volume();
    Money running, total_bp;
    std::set<std::string> seen;
    for (const auto& tr : trades) {
        if (tr.broker_order_id.empty()) continue;
        // R11-03 (P0): day- and identity-verified unique match (never let a new-day recycled external order consume rem_for_t0!).
        const auto local = find_unique_local_order_for_trade(ctx, tr, /*require_trade_day=*/true);
        if (!local || !is_post_close_stale_expired_echo(ctx, tr, *local)) continue;
        if (!seen.insert(local->id).second) continue;
        total_bp = r2(total_bp + accumulate_stale_expired_buy_bp(ctx, *local, s, s_bp, monthly, running));
    }
    c.stale_expired_checked_mono_ms = now_m;
    c.stale_expired_session_gen = sess_gen;
    c.stale_expired_bal_gen = c.gen;
    c.stale_expired_buy_earmark = total_bp;
    return total_bp;
}

Money us_fallback_unexplained_hold(EngineContext& ctx, const storage::AppSettings& s, const BuyReservations& full_res,
                                   const broker::BrokerAccountBalance& bal, Money effective_payable, Money sell_credit) {
    if (!bal.buy_settlements_prefunded || !bal.total_cash) return Money{};
    const Money raw_tot = r2(*bal.total_cash);
    const Money raw_avail = r2(bal.available_cash);
    const Money bp_headroom = us_unsettled_buy_bp_headroom(ctx, s);
    // P1-02 (D12): compute_prefunded_balance_net already subtracted stale_expired_bp before deriving
    // effective_payable, so effective_payable and stale_expired_bp are strictly disjoint (zero double-count).
    const Money stale_expired_bp =
        ctx.balance().fallback_verified_mono_ms > 0
            ? r2(max_money(ctx.balance().stale_expired_buy_earmark, Money{}))
            : Money{};
    const Money explained =
        r2(full_res.broker_open + max_money(effective_payable, Money{}) + bp_headroom + stale_expired_bp);
    const Money down_hold = r2(max_money(raw_tot + sell_credit - raw_avail - explained, Money{}));
    const Money up_surplus = r2(max_money(raw_avail - (raw_tot + sell_credit), Money{}));
    return max_money(down_hold, up_surplus);
}

std::optional<std::string> detect_suspected_zero_balance_maintenance(EngineContext& ctx,
                                                                     const broker::BrokerAccountBalance& bal,
                                                                     Money local_cash,
                                                                     Money verified_or_unsettled_payable,
                                                                     Money tol) {
    if (core::text::ascii_upper(bal.currency) != ctx.profile().currency()) return std::nullopt;
    const bool zero_avail = bal.available_cash.is_zero();
    const bool zero_total = !bal.total_cash || bal.total_cash->is_zero();
    if (!zero_avail || !zero_total) return std::nullopt;
    const std::string cur(ctx.profile().cur());
    if (!bal.settlement_verified) {
        const Money min_guard = max_money(tol, Money::from_units(ctx.market() == core::Market::TW ? 500 : 25));
        if (local_cash > min_guard || verified_or_unsettled_payable > tol) {
            return "券商交割戶同時回傳可用與總餘額皆為 0.00（與本機帳本 " + cur + fmt2(local_cash) +
                   " 差額過大，疑似夜間／假日銀行例行維護），暫停帳本補償試算並保持買進鎖定";
        }
        return std::nullopt;
    }
    if (bal.buy_settlements_prefunded && bal.total_cash && verified_or_unsettled_payable > tol) {
        return "券商回傳可用與總餘額皆為 0.00，但已確認仍有未交割買進應付款 " + cur +
               fmt2(verified_or_unsettled_payable) + "（疑似銀行例行維護），暫停對帳覆寫並保持買進鎖定";
    }
    return std::nullopt;
}

void mark_zero_balance_maintenance_unverified(EngineContext& ctx, const broker::BrokerAccountBalance& bal,
                                              const std::string& reason) {
    auto& c = ctx.balance();
    const std::int64_t now_m = ctx.mono_ms();
    // CRO-P3-02: never slide fail_until_mono_ms forward when hitting cached_unverified inside the 10s fail window.
    const bool refresh_fail_ttl = c.verified.has_value() || c.fail_until_mono_ms == 0 || now_m >= c.fail_until_mono_ms;
    c.verified.reset();
    c.unverified = bal;
    c.settlement_fallback_active = false;
    c.stale_expired_buy_earmark = Money{};
    c.stale_expired_checked_mono_ms = 0;
    if (refresh_fail_ttl) c.fail_until_mono_ms = now_m + kFallbackFailTtlMs;
    c.last_fallback_log_mono_ms.reset();
    c.last_fallback_log_reason.clear();
    if (!c.last_settle_warn_mono_ms || c.last_settle_warn_reason != reason ||
        (now_m - *c.last_settle_warn_mono_ms) >= 60'000) {
        c.last_settle_warn_mono_ms = now_m;
        c.last_settle_warn_reason = reason;
        log_event(core::LogLevel::Warn, "settlement_unverified",
                  {{"account", std::string(core::to_string(ctx.account()))},
                   {"currency", bal.currency},
                   {"reason", reason}});
    }
}

std::optional<std::string> reject_verified_zero_balance_maintenance(EngineContext& ctx,
                                                                      const broker::BrokerAccountBalance& bal) {
    if (!bal.settlement_verified || !bal.buy_settlements_prefunded || !bal.total_cash || !bal.available_cash.is_zero() ||
        !bal.total_cash->is_zero()) {
        return std::nullopt;
    }
    const storage::AccountPools cur_pools = ctx.pools();
    const Money local_cash = r2(max_money(cur_pools.broker_cash_usd, Money{}) +
                                max_money(cur_pools.skimmed_cash_pool_usd, Money{}));
    Money vpay = r2(max_money(bal.pending_payable, max_money(-r2(bal.pending_settlement), Money{})));
    try {
        vpay = prefunded_settlement_inputs(ctx, bal).payable;
    } catch (const std::exception&) {
    }
    if (const auto zero_err =
            detect_suspected_zero_balance_maintenance(ctx, bal, local_cash, vpay, fallback_tolerance(ctx.settings()))) {
        mark_zero_balance_maintenance_unverified(ctx, bal, *zero_err);
        return zero_err;
    }
    return std::nullopt;
}

std::optional<std::string> validate_balance_maintenance_or_fallback_hold(
    EngineContext& ctx, const storage::AppSettings& s, const broker::BrokerAccountBalance& bal, Money local_cash,
    Money verified_payable, Money effective_payable, Money unposted_sell, const ReservationExclusions& cur_ex,
    const BuyReservations& cur_res, Money tol, bool using_fallback, bool read_only) {
    if (!using_fallback) {
        if (bal.settlement_verified) {
            if (const auto zero_err = detect_suspected_zero_balance_maintenance(ctx, bal, local_cash, verified_payable, tol)) {
                mark_zero_balance_maintenance_unverified(ctx, bal, *zero_err);
                return zero_err;
            }
        }
        return std::nullopt;
    }
    return check_us_fallback_hold_within_tol(ctx, s, bal, effective_payable, unposted_sell, cur_ex, cur_res, tol,
                                             read_only);
}

std::optional<std::string> check_us_fallback_hold_within_tol(EngineContext& ctx, const storage::AppSettings& s,
                                                             const broker::BrokerAccountBalance& bal,
                                                             Money effective_payable, Money unposted_sell,
                                                             const ReservationExclusions& cur_ex,
                                                             const BuyReservations& cur_res, Money tol,
                                                             bool read_only) {
    const bool has_excl = !cur_ex.order_id.empty() || !cur_ex.comp_ids.empty() || cur_ex.staged_bot_leg.has_value();
    const BuyReservations full_res = has_excl ? buy_reservations(ctx, s, {}, read_only) : cur_res;
    const Money pend = r2(bal.pending_settlement);
    const Money recv = r2(max_money(bal.pending_receivable, max_money(pend, Money{})));
    const Money sell_credit = r2(recv + max_money(unposted_sell, Money{}));
    const Money uhold = us_fallback_unexplained_hold(ctx, s, full_res, bal, effective_payable, sell_credit);
    if (uhold <= tol) return std::nullopt;
    ctx.balance().settlement_fallback_active = false;
    return "補償模式偵測到未明購買力圈存或外部差額（" + std::string(ctx.profile().cur()) + fmt2(uhold) + "）";
}

SettlementFallbackVerdict evaluate_settlement_fallback(EngineContext& ctx, const broker::BrokerAccountBalance& bal,
                                                       const SettlementFallbackOptions& opt) {
    if (bal.settlement_verified) return {};
    const AccountProfile& prof = ctx.profile();
    if (prof.paper || prof.simulated_cash) return {false, 0, 0, "模擬帳戶不適用實盤補償模式"};
    if (bal.settlement_payload_malformed) {
        return {false, 0, 0, "券商交割明細回傳格式異常（非端點失效），禁止啟用補償計算"};
    }
    if (!ctx.broker().is_healthy() || !ctx.recovery_complete()) {
        return {false, 0, 0, "券商尚未健康連線或啟動復原未完成"};
    }
    if (core::text::ascii_upper(bal.currency) != prof.currency()) {
        return {false, 0, 0, "券商回傳幣別與帳戶不符"};
    }
    if (bal.available_cash.is_negative() || (bal.total_cash && bal.total_cash->is_negative())) {
        return {false, 0, 0, "券商回傳之餘額為負數"};
    }
    // P1-01: post-settlement accounts (e.g. TW T+2) do NOT reserve pending obligations in bank cash; FORBIDDEN in fallback!
    if (!bal.buy_settlements_prefunded || !bal.total_cash.has_value()) {
        return {false, 0, 0, "僅預扣制帳戶且具備總餘額／購買力欄位時支援帳本補償；非預扣制帳戶維持嚴格鎖定以防違約交割"};
    }
    const storage::AccountPools cur_pools = ctx.pools();
    const Money local_cash = r2(max_money(cur_pools.broker_cash_usd, Money{}) +
                                max_money(cur_pools.skimmed_cash_pool_usd, Money{}));
    Money recent_buy;
    try {
        recent_buy = recent_unsettled_fill_cashflows(ctx, 0, 0).first;
    } catch (const std::exception&) {
        return {false, 0, 0, "無法讀取近期成交明細以驗證餘額與交割狀態"};
    }
    if (const auto zero_err =
            detect_suspected_zero_balance_maintenance(ctx, bal, local_cash, recent_buy, fallback_tolerance(ctx.settings()))) {
        return {false, 0, 0, *zero_err};
    }

    const auto open_safe = ctx.db().list_open_orders_safe();
    const auto review_safe = ctx.db().list_needs_review_orders_safe();
    const auto bots_safe = ctx.db().list_bots_safe();
    const auto manual_safe = ctx.db().list_manual_positions_safe();
    const auto etfs_safe = ctx.db().list_custom_etfs_safe();
    const auto comps_safe = ctx.db().list_compensation_orders_safe();
    const auto prot_corrupt = list_corrupt_position_protections(ctx);
    const std::size_t corrupt_total = open_safe.corrupt.size() + review_safe.corrupt.size() + bots_safe.corrupt.size() +
                                      manual_safe.corrupt.size() + etfs_safe.corrupt.size() + comps_safe.corrupt.size() +
                                      prot_corrupt.size();
    if (corrupt_total > 0) return {false, 0, 0, "本機帳本偵測到損毀紀錄，禁止啟用補償計算"};
    if (!review_safe.valid.empty()) return {false, 0, 0, "尚有待人工核對跨日委託，禁止啟用補償計算"};
    for (const auto& o : open_safe.valid) {
        if (o.status == core::OrderStatus::Unknown) return {false, 0, 0, "尚有狀態不明之在途委託，禁止啟用補償計算"};
    }

    const std::int64_t now_utc = ctx.now_ms();
    if (ctx.market() == core::Market::US) {
        const auto ny_dt = core::to_new_york(now_utc).local;
        const bool post_rth_open = ny_dt.time.hour > 9 || (ny_dt.time.hour == 9 && ny_dt.time.minute >= 30);
        try {
            if (has_unparseable_recent_us_buy_fill(ctx, now_utc)) {
                return {false, 0, 0, "近期美股買進成交紀錄存在無法解析之交割日期，禁止啟用補償計算"};
            }
            const UsSellSettlement us_s = us_sell_settlement(ctx, bal);
            if (!post_rth_open && us_s.t0_sell.is_positive()) {
                return {false, 0, 0, "美股今日開盤前仍有 T+1 賣出交割款入帳狀態未確認，暫停補償計算"};
            }
        } catch (const std::exception&) {
            return {false, 0, 0, "無法讀取近期成交明細以驗證美股賣出交割狀態"};
        }
    }

    auto& c = ctx.balance();
    const std::int64_t now_m = ctx.mono_ms();
    const std::int64_t sess_gen = opt.prefetched_session_gen.value_or(ctx.broker().session_generation());
    const bool need_fresh = opt.force_fresh_positions || opt.force_fresh_trades || opt.prefetched_positions_matched.has_value();
    if (!need_fresh) {
        if (c.fallback_verified_mono_ms > 0 && (now_m - c.fallback_verified_mono_ms) < kFallbackCacheTtlMs &&
            c.fallback_session_gen == sess_gen && c.fallback_bal_gen == c.gen) {
            return {true, c.fallback_positions_checked, c.fallback_trades_checked, ""};
        }
        if (now_m < c.fallback_fail_until_mono_ms && c.fallback_session_gen == sess_gen) {
            return {false, 0, 0, c.fallback_fail_reason.empty() ? std::string("補償核對暫時未通過") : c.fallback_fail_reason};
        }
    }

    const auto fail_and_cache = [&](std::string why) -> SettlementFallbackVerdict {
        c.fallback_verified_mono_ms = 0;
        c.fallback_fail_until_mono_ms = now_m + kFallbackFailTtlMs;
        c.fallback_session_gen = sess_gen;
        c.stale_expired_buy_earmark = Money{};
        c.stale_expired_checked_mono_ms = 0;
        c.fallback_fail_reason = why;
        return {false, 0, 0, std::move(why)};
    };

    // Pillar 2: verify broker trade records are reachable and 100% accounted for in local ledger.
    std::vector<broker::BrokerTradeStatus> trades;
    bool incomplete_batch = false;
    if (opt.has_prefetched_rpc) {
        if (!opt.prefetched_trades) return fail_and_cache("無法取得券商委託紀錄（連線異常）");
        trades = *opt.prefetched_trades;
        incomplete_batch = opt.prefetched_incomplete_batch;
    } else {
        try {
            trades = ctx.broker().list_all_trades();
        } catch (const std::exception& ex) {
            return fail_and_cache("無法取得券商委託紀錄（" + broker::broker_error_message(ex.what()) + "）");
        }
        if (!ctx.broker().is_healthy() || ctx.broker().session_generation() != sess_gen) {
            return fail_and_cache("查詢委託紀錄後券商連線降級或世代變更");
        }
        incomplete_batch = ctx.broker().has_incomplete_batch();
    }
    if (incomplete_batch) return fail_and_cache("券商委託清單不完整，待對帳完成後再試。");
    Money stale_expired_buy_bp;
    std::set<std::string> seen_stale_expired_ids;
    std::optional<storage::AppSettings> stale_s_local, stale_s_bp;
    Money stale_monthly, stale_running;
    for (const auto& tr : trades) {
        const bool zero_terminal = (tr.status == broker::TradeStatus::Cancelled || tr.status == broker::TradeStatus::Rejected) &&
                                   !tr.filled_qty.is_positive() && !tr.has_fractional_fill;
        if (zero_terminal) {
            for (const auto& o : open_safe.valid) {
                if (tr.broker_order_id.empty() || tr.broker_order_id != o.broker_order_id) continue;
                if (o.status != core::OrderStatus::Submitted && o.status != core::OrderStatus::PartiallyFilled &&
                    o.status != core::OrderStatus::CancelPending) continue;
                if (!tr.order_qty.is_positive() && trade_day_iso(ctx, tr) == o.effective_et_date.value_or(o.submitted_et_date.value_or("")))
                    return fail_and_cache("券商結案紀錄缺少原委託股數，無法核實掛單。保留圈存並暫停補償，請核對券商紀錄。");
                if (trade_matches_local_day_and_id(ctx, tr, o, true))
                    return fail_and_cache("券商回報委託未成交且已結束，本機仍在掛單或等待撤單。保留圈存並暫停補償，請待自動對帳後核對。");
            }
            continue;
        }
        if (tr.has_fractional_fill) {
            return fail_and_cache("券商委託紀錄包含碎股成交（" + core::text::sanitize_sensitive_text(tr.symbol) + "），禁止補償計算");
        }
        if (tr.broker_order_id.empty()) {
            return fail_and_cache("券商委託紀錄缺少委託編號，無法與本機帳本比對");
        }
        // R12-06: require affirmative exchange day + identity in settlement fallback too!
        const auto local = find_unique_local_order_for_trade(ctx, tr, /*require_trade_day=*/true);
        if (!local) {
            const std::string tag = tr.symbol.empty() ? tr.broker_order_id : tr.symbol;
            return fail_and_cache("偵測到本機帳本未紀錄、缺少交易日或跨日同號無法唯一確認之券商委託（" +
                                  core::text::sanitize_sensitive_text(tag) + "），禁止補償計算");
        }
        if (local->status == core::OrderStatus::Unknown || local->status == core::OrderStatus::NeedsReview) {
            return fail_and_cache("對應本機委託狀態待核對，禁止補償計算");
        }
        if (tr.filled_qty > local->filled_quantity) {
            return fail_and_cache("券商已有尚未入帳之成交股數（" + core::text::sanitize_sensitive_text(tr.symbol) + "），待委託同步完成後再試");
        }
        if (tr.status == broker::TradeStatus::Filled && !local->filled_quantity.is_positive()) {
            return fail_and_cache("券商回報已成交但本機尚未入帳，禁止補償計算");
        }
        if (is_broker_working(tr.status) && local->status == core::OrderStatus::Filled) {
            const std::string sym_tag =
                core::text::sanitize_sensitive_text(tr.symbol.empty() ? tr.broker_order_id : tr.symbol);
            return fail_and_cache("券商仍回報「" + sym_tag +
                                  "」委託進行中但本機已註記全數成交，狀態矛盾暫停帳本補償（系統將持續對帳，或請至券商 App 確認）");
        }
        if (is_broker_working(tr.status) && is_local_closed_unfilled(local->status)) {
            if (!is_post_close_stale_expired_echo(ctx, tr, *local)) {
                const std::string sym_tag =
                    core::text::sanitize_sensitive_text(tr.symbol.empty() ? tr.broker_order_id : tr.symbol);
                return fail_and_cache("券商仍回報「" + sym_tag +
                                      "」委託進行中但本機已註記撤單或失效，為防重複扣款暫停帳本補償（系統將持續對帳，或請至券商 App 確認該單是否已撤銷）");
            }
            if (ctx.market() == core::Market::US && local->action == core::Action::Buy &&
                seen_stale_expired_ids.insert(local->id).second) {
                if (!stale_s_local) {
                    stale_s_local = ctx.settings();
                    stale_s_bp = us_statutory_bp_settings(*stale_s_local);
                    stale_monthly = ctx.monthly_volume();
                }
                stale_expired_buy_bp = r2(
                    stale_expired_buy_bp +
                    accumulate_stale_expired_buy_bp(ctx, *local, *stale_s_local, *stale_s_bp, stale_monthly, stale_running));
            }
        }
    }

    // Pillar 3: verify broker live positions are reachable and match local holdings (0 integer & 0 fractional diff).
    std::size_t pos_checked = 0;
    if (opt.prefetched_positions_matched.has_value() && !opt.force_fresh_positions) {
        if (!*opt.prefetched_positions_matched) {
            return fail_and_cache("券商即時持倉查詢失敗或與本機帳本不一致，禁止補償計算");
        }
        pos_checked = opt.prefetched_positions_checked;
    } else {
        std::optional<std::vector<broker::BrokerPosition>> positions;
        if (opt.has_prefetched_rpc) {
            positions = opt.prefetched_positions;
        } else {
            try {
                positions = ctx.broker().list_positions();
            } catch (const std::exception&) {
                positions.reset();
            }
            if (!ctx.broker().is_healthy() || ctx.broker().session_generation() != sess_gen) {
                return fail_and_cache("查詢即時持倉後券商連線降級或世代變更");
            }
        }
        if (!positions) return fail_and_cache("無法取得券商即時持倉清單，禁止補償計算");
        const PositionMatchResult pm =
            compute_position_mismatches(bots_safe.valid, manual_safe.valid, etfs_safe.valid, *positions);
        if (!pm.mismatches.empty()) {
            return fail_and_cache("券商即時持倉與本機帳本不符（" + std::to_string(pm.mismatches.size()) + " 檔），禁止補償計算");
        }
        pos_checked = pm.checked;
    }

    c.fallback_verified_mono_ms = now_m;
    c.fallback_fail_until_mono_ms = 0;
    c.fallback_session_gen = sess_gen;
    c.fallback_bal_gen = c.gen;
    c.fallback_positions_checked = pos_checked;
    c.fallback_trades_checked = trades.size();
    c.stale_expired_buy_earmark = stale_expired_buy_bp;
    c.stale_expired_checked_mono_ms = now_m;
    c.stale_expired_session_gen = sess_gen;
    c.stale_expired_bal_gen = c.gen;
    c.fallback_fail_reason.clear();
    return {true, pos_checked, trades.size(), ""};
}

void note_settlement_verification(EngineContext& ctx, const broker::BrokerAccountBalance& bal,
                                  bool fallback_active, const std::string& fallback_blocked_reason,
                                  std::size_t fallback_positions_checked, std::size_t fallback_trades_checked) {
    auto& c = ctx.balance();
    const std::int64_t now_m = ctx.mono_ms();
    const std::string acct(core::to_string(ctx.account()));
    if (!bal.settlement_verified) {
        const std::string reason = bal.settlement_error.empty() ? std::string("unknown") : bal.settlement_error;
        if (fallback_active) {
            c.settlement_fallback_active = true;
            c.last_settle_warn_mono_ms.reset();
            c.last_settle_warn_reason.clear();
            if (!c.last_fallback_log_mono_ms || c.last_fallback_log_reason != reason ||
                (now_m - *c.last_fallback_log_mono_ms) >= 60'000) {
                c.last_fallback_log_mono_ms = now_m;
                c.last_fallback_log_reason = reason;
                log_event(core::LogLevel::Info, "settlement_fallback_active",
                          {{"account", acct},
                           {"currency", bal.currency},
                           {"reason", reason},
                           {"positions_checked", static_cast<std::int64_t>(fallback_positions_checked)},
                           {"trades_checked", static_cast<std::int64_t>(fallback_trades_checked)}});
            }
            return;
        }
        c.settlement_fallback_active = false;
        c.last_fallback_log_mono_ms.reset();
        c.last_fallback_log_reason.clear();
        if (!c.last_settle_warn_mono_ms || c.last_settle_warn_reason != reason ||
            (now_m - *c.last_settle_warn_mono_ms) >= 60'000) {
            c.last_settle_warn_mono_ms = now_m;
            c.last_settle_warn_reason = reason;
            if (fallback_blocked_reason.empty()) {
                log_event(core::LogLevel::Warn, "settlement_unverified",
                          {{"account", acct}, {"currency", bal.currency}, {"reason", reason}});
            } else {
                log_event(core::LogLevel::Warn, "settlement_unverified",
                          {{"account", acct},
                           {"currency", bal.currency},
                           {"reason", reason},
                           {"fallback_blocked_reason", fallback_blocked_reason}});
            }
        }
        return;
    }
    if (!c.last_settle_warn_reason.empty() || c.unverified.has_value() || c.settlement_fallback_active ||
        !c.last_fallback_log_reason.empty()) {
        c.last_settle_warn_mono_ms.reset();
        c.last_settle_warn_reason.clear();
        c.settlement_fallback_active = false;
        c.last_fallback_log_mono_ms.reset();
        c.last_fallback_log_reason.clear();
        c.fallback_verified_mono_ms = 0;
        c.fallback_fail_until_mono_ms = 0;
        c.stale_expired_buy_earmark = Money{};
        c.stale_expired_checked_mono_ms = 0;
        log_event(core::LogLevel::Info, "settlement_verified_recovered",
                  {{"account", acct},
                   {"currency", bal.currency},
                   {"rows", static_cast<std::int64_t>(bal.settlement_rows.size())}});
    }
}

}  // namespace gt::engine
