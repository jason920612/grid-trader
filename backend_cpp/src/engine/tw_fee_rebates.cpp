#include "engine/cash_sync.hpp"
#include "engine/tw_settlement_fills.hpp"
#include "storage/codec_common.hpp"

#include <set>

namespace gt::engine {

namespace {
constexpr const char* kTwFeeRebateAbsorbedKv = "tw_fee_rebate_absorbed";
}  // namespace

static TwFeeRebateState fee_state(EngineContext& ctx, const storage::AppSettings& s,
                                  const broker::BrokerAccountBalance* bal, const std::string* local_exclude,
                                  bool past_only = false) {
    TwFeeRebateState st;
    if (ctx.market() != core::Market::TW || ctx.profile().paper || ctx.profile().simulated_cash) return st;
    const std::int64_t now = ctx.now_ms();
    const core::CivilDate today = core::to_taipei(now).local.date;
    const auto cal = ctx.calendar();
    std::set<std::string> posted_settle_dates;
    const bool filter_by_posted = bal != nullptr && !bal->settlement_rows.empty();
    if (filter_by_posted) {
        for (const auto& sr : bal->settlement_rows) {
            if (sr.amount.is_zero()) continue;
            if (!sr.date.empty()) {
                posted_settle_dates.insert(sr.date);
            } else if (sr.t_day && *sr.t_day >= 0 && *sr.t_day <= 5) {
                posted_settle_dates.insert(core::to_iso(cal->add_settlement_days(today, *sr.t_day)));
            }
        }
    }
    const core::Ratio one = core::Ratio::from_units(1);
    const core::Ratio discount = s.tw_fee_discount.raw() < 0 ? core::Ratio{} : (s.tw_fee_discount > one ? one : s.tw_fee_discount);
    // Reconciliation tolerates a rounding dollar. Cash available to spend uses only the actual gap.
    const Money tolerance = local_exclude ? Money{} : Money::from_units(1);
    std::set<std::string> reserved;
    if (local_exclude) {
        for (const auto& o : ctx.db().list_reserved_orders()) {
            if (o.action == core::Action::Buy && remaining(o).is_positive() &&
                o.id != *local_exclude && (local_exclude->empty() || o.broker_order_id != *local_exclude))
                reserved.insert(o.id);  // tw_remaining_buy_reserve already covers the entire commission.
        }
    }
    // Offline intervals may exceed the unsettled-payable lookback. Only the durable absorption ends a gap.
    for (const auto& [key, group] : tw_settlement_fills(ctx, *cal, now, true)) {
        const auto& [r, settle] = group;
        const bool past = settle && *settle < today;
        if (past_only && !past) continue;
        if (reserved.contains(r.order_id)) continue;
        core::Action act{};
        if (r.action == "BUY") act = core::Action::Buy;
        else if (r.action == "SELL") act = core::Action::Sell;
        else continue;
        // The broker lists active settlement dates only. A missing historical row says nothing
        // about absorption. Current and future dates still need matching posted evidence.
        if (!settle && act != core::Action::Buy) continue;
        if (filter_by_posted && (!settle || (today <= *settle && !posted_settle_dates.contains(core::to_iso(*settle)))))
            continue;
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
        const Money statutory = group.commission(notional);
        Money rec_comm = rec_fee;
        if (act == core::Action::Sell) {
            const Money disc_notional = core::mul_ratio(notional, discount, core::Round::Floor);
            rec_comm = group.commission(disc_notional);
            // The booked sell fee includes tax. For spending power, deduct only the
            // commission still owed, even if the user's minimum differs from the bank's.
            if (local_exclude || past) {
                if (const auto order = ctx.db().get_order_by_id(r.order_id)) {
                    market::TwFeeParams p;
                    p.gross_override = notional;
                    p.stock_tax_rate_pct = s.tw_stock_tax_rate_pct;
                    p.etf_tax_rate_pct = s.tw_etf_tax_rate_pct;
                    const auto leg = market::tw_leg_fee(act, r.delta_qty, order->fill_price.value_or(order->limit_price),
                                                       tw_lot_for(order->quantity), order->symbol, p);
                    rec_comm = max_money(rec_fee - leg.tax, Money{});
                }
            }
        }
        const Money row_cap = r2(max_money(statutory - rec_comm, Money{}) + (past ? Money{} : tolerance));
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
                // A filtered read must never erase amounts already absorbed on other dates.
                if (m.is_positive()) st.absorbed_by_date[k] = r2(m);
            } catch (const std::exception&) {
                st.kv_corrupt = true;
                return st;
            }
        }
    }
    return st;
}

TwFeeRebateState load_tw_fee_rebate_state(EngineContext& ctx, const storage::AppSettings& s,
                                          const broker::BrokerAccountBalance* bal, bool past_only) {
    return fee_state(ctx, s, bal, nullptr, past_only);
}

static void save_absorbed(EngineContext& ctx, const std::map<std::string, Money>& amounts) {
    Json out = Json::object();
    for (const auto& [d, amt] : amounts) out[d] = money_json(amt);
    ctx.db().set_kv(kTwFeeRebateAbsorbedKv, out.dump(), ctx.now_iso());
}

void mark_past_tw_fee_rebates_absorbed(EngineContext& ctx, const storage::AppSettings& s) {
    auto st = load_tw_fee_rebate_state(ctx, s, nullptr, true);
    if (st.kv_corrupt) return;
    bool changed = false;
    for (const auto& [date, gap] : st.budget_by_date) {
        if (!gap.is_positive() || st.absorbed_by_date[date] >= gap) continue;
        st.absorbed_by_date[date] = gap;
        changed = true;
    }
    if (changed) save_absorbed(ctx, st.absorbed_by_date);
}

Money tw_local_fee_gap(EngineContext& ctx, const storage::AppSettings& s, const std::string& exclude) {
    const auto st = fee_state(ctx, s, nullptr, &exclude);
    Money gap;
    for (const auto& [date, amount] : st.budget_by_date) {
        const auto it = st.absorbed_by_date.find(date);
        const Money paid = st.kv_corrupt || it == st.absorbed_by_date.end() ? Money{} : it->second;
        gap += max_money(amount - paid, Money{});
    }
    return r2(gap);
}

bool consume_tw_fee_rebate_budget(EngineContext& ctx, Money shortfall, const TwFeeRebateState& st) {
    if (st.kv_corrupt) return false;
    Money rem_total;
    for (const auto& [d, cap] : st.budget_by_date) {
        const auto it = st.absorbed_by_date.find(d);
        const Money used = it == st.absorbed_by_date.end() ? Money{} : it->second;
        rem_total = r2(rem_total + max_money(cap - used, Money{}));
    }
    if (shortfall < kCent || shortfall > rem_total) return false;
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
    if (!left.is_zero()) return false;
    save_absorbed(ctx, updated);
    return true;
}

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

Money tw_unabsorbed_fee_rebate_headroom(EngineContext& ctx, const storage::AppSettings& s,
                                        const broker::BrokerAccountBalance* bal) {
    if (ctx.market() != core::Market::TW || ctx.profile().paper || ctx.profile().simulated_cash) return Money{};
    const TwFeeRebateState st = load_tw_fee_rebate_state(ctx, s, bal);
    if (st.kv_corrupt || st.budget_by_date.empty()) return Money{};
    Money rem_total;
    for (const auto& [d, cap] : st.budget_by_date) {
        const auto it = st.absorbed_by_date.find(d);
        const Money used = it == st.absorbed_by_date.end() ? Money{} : it->second;
        rem_total = r2(rem_total + max_money(cap - used, Money{}));
    }
    return rem_total;
}

}  // namespace gt::engine
