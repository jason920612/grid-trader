#include "engine/downstream_snapshot.hpp"
#include "storage/execution_order.hpp"
#include "engine/us_fee_timeline.hpp"

#include "engine/tentative_price.hpp"
#include "storage/codec_common.hpp"

#include <set>

namespace gt::engine {
namespace {

using Rows = std::vector<storage::OrderFill>;
using Allocation = std::map<std::string, Money>;

void include_months(EngineContext& ctx, UsFeeHistory& history, const Rows& rows) {
    for (const auto& row : rows) {
        const auto ym = row.created_at.substr(0, 7);
        if (!history.contains(ym)) history.emplace(ym, ctx.db().monthly_fee_slices(ym));
    }
}

Money promo_part(Money used, Money gross, Money cap) {
    return min_money(gross, max_money(cap - used, Money{}));
}

// Index monthly usage once. Rate changes may move the cap between fills, but
// the volume before each execution is independent of the rates being applied.
void index_month(Allocation& used_before, const std::vector<storage::LedgerDb::FeeSlice>& slices,
                 const Allocation& replacements) {
    Money used;
    for (const auto& slice : slices) {
        if (!slice.fill_id.empty()) used_before.emplace(slice.fill_id, used);
        const auto it = replacements.find(slice.fill_id);
        used += it == replacements.end() ? slice.gross : it->second;
    }
}

Allocation usage_index(const UsFeeHistory& history, const Allocation& replacements = {}) {
    Allocation used;
    for (const auto& [month, slices] : history) index_month(used, slices, replacements);
    return used;
}

void include_prefix_months(EngineContext& ctx, const Rows& rows, Allocation& used_before) {
    for (const auto& row : rows) {
        if (!used_before.contains(row.id))
            index_month(used_before, ctx.db().monthly_fee_slices(row.created_at.substr(0, 7)), {});
        if (!used_before.contains(row.id)) throw EngineError("成交明細缺少月成交額紀錄，未更動帳款。");
    }
}

bool flat_minimum(const storage::OrderRecord& order, const storage::AppSettings& s) {
    return !s.fee_rate_pct.is_positive() && !s.overflow_fee_rate_pct.is_positive() &&
        !s.overflow_min_fee_usd.is_positive() && (order.action == core::Action::Buy ||
        (!s.taf_fee_per_share_usd.is_positive() && !s.sec_fee_rate_per_million.is_positive()));
}

// A zero-rate schedule still bills one cent per order. Match the allocation
// used by the price-correction ledger, keeping the rounding residual on the
// largest execution.
void distribute_minimum(UsFeePlan& plan, const Rows& rows, Money gross) {
    if (rows.size() < 2 || !plan.total.is_positive() || !gross.is_positive()) return;
    Money assigned;
    std::size_t largest = 0;
    plan.marginal.resize(rows.size());
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const Money share = mul_frac_2dp(plan.total, rows[i].notional_usd.raw(), gross.raw());
        plan.marginal[i] = share;
        assigned += share;
        if (rows[i].notional_usd > rows[largest].notional_usd) largest = i;
    }
    plan.marginal[largest] += plan.total - assigned;
}

// Freeze eligibility at each execution's own cap. The current rates apply to
// the two accumulated notionals, subtracting payments already made.
// A cheaper later tier never refunds an earlier commission.
UsFeePlan historical_model(EngineContext& ctx, const storage::OrderRecord& order, const Rows& rows,
                           const Allocation& used_before, const storage::AppSettings* legacy) {
    const auto first = booked_us_fee_settings(ctx, order.id);
    if (!first && !legacy) throw EngineError("缺少委託首次成交費率，未沖銷。");
    Money gross, promo;
    UsFeePlan plan;
    bool all_flat = true;
    for (const auto& f : rows) {
        const auto recorded = booked_us_fee_settings(ctx, f.id, true);
        if (!recorded && !legacy) throw EngineError("缺少逐筆成交費率，未沖銷。");
        if (!legacy && &f == &rows.front() && !same_us_fee_settings(*first, *recorded))
            throw EngineError("首筆成交費率與委託紀錄不符，未沖銷。");
        const auto& version = recorded ? *recorded : first ? *first : *legacy;
        all_flat = all_flat && flat_minimum(order, version);
        promo += promo_part(used_before.at(f.id), f.notional_usd, version.monthly_fee_cap_usd);
        gross += f.notional_usd;
        auto params = us_fee_params(version);
        params.gross_override = gross;
        params.monthly_cap = promo;
        const auto quote = market::compute_us_order_fees(order.action, f.cum_filled_qty, f.fill_price, params);
        const auto debit = max_money(quote.total_fees.money() - plan.total, Money{});
        plan.marginal.push_back(debit);
        plan.total += debit;
    }
    if (all_flat) distribute_minimum(plan, rows, gross);
    return plan;
}

bool protected_fee(const storage::OrderRecord& order) {
    if (order.fee_manually_verified) return true;
    if (!order.manual_fill_snapshot_json) return false;
    const auto snap = Json::parse(*order.manual_fill_snapshot_json, nullptr, false);
    return !snap.is_object() || (snap.contains("fee_only_manual") && snap.at("fee_only_manual") != false);
}

}  // namespace

market::UsFeeParams us_fee_params(const storage::AppSettings& st) {
    market::UsFeeParams p;
    p.monthly_cap = st.monthly_fee_cap_usd;
    p.promo_fee_rate_pct = st.fee_rate_pct;
    p.overflow_fee_rate_pct = st.overflow_fee_rate_pct;
    p.overflow_min_fee = st.overflow_min_fee_usd;
    p.taf_per_share = st.taf_fee_per_share_usd;
    p.taf_max = st.taf_max_fee_usd;
    p.sec_rate_per_million = st.sec_fee_rate_per_million;
    return p;
}

UsFeeHistory us_fee_history(EngineContext& ctx, const Rows& rows) {
    UsFeeHistory history;
    if (!ctx.profile().tw()) include_months(ctx, history, rows);
    return history;
}

UsFeeInsertion us_fee_before_insert(EngineContext& ctx, const std::string& created_at,
                                      const std::optional<std::string>& deal_seq, const std::string& order_id) {
    UsFeeInsertion result;
    if (ctx.profile().tw()) return result;
    const auto month = created_at.substr(0, 7);
    auto rows = ctx.db().monthly_fee_slices(month);
    Money used;
    bool displaced = false;
    for (const auto& row : rows) {
        if (storage::execution_key(row) > storage::execution_key(created_at, deal_seq, order_id)) {
            displaced = true;
            continue;
        }
        used += row.gross;
    }
    result.used_before = used;
    if (displaced) result.displaced.emplace(month, std::move(rows));
    return result;
}

static Money booked_promo(EngineContext& ctx, const storage::OrderRecord& order, Money cap, const Rows& rows) {
    if (rows.empty()) return promo_part(ctx.monthly_volume(order.id, order.id), order.notional_usd, cap);
    const auto used = usage_index(us_fee_history(ctx, rows));
    Money result;
    const auto first = booked_us_fee_settings(ctx, order.id);
    for (const auto& row : rows) {
        const auto saved = booked_us_fee_settings(ctx, row.id, true);
        const Money limit = saved ? saved->monthly_fee_cap_usd : first ? first->monthly_fee_cap_usd : cap;
        result += promo_part(used.at(row.id), row.notional_usd, limit);
    }
    return result;
}

Money booked_us_promo(EngineContext& ctx, const storage::OrderRecord& order, Money cap) {
    return booked_promo(ctx, order, cap, ctx.db().list_order_fills(order.id));
}

namespace {
struct Exposure {
    Money all{}, local{}, broker{};
    void add(const PendingUsBuy& b, Money net) {
        all += net;
        if (b.unconfirmed) local += net;
        if (b.broker_open) broker += net;
    }
};

Exposure worst_exposure(const std::vector<PendingUsBuy>& buys, Money cap, const storage::AppSettings& settings) {
    Money total;
    for (const auto& b : buys) total += b.gross;
    const bool compete = total > cap && buys.size() > 1;
    const auto net = [&](const PendingUsBuy& b, Money available) {
        auto p = us_fee_params(settings);
        p.gross_override = b.booked + b.gross;
        p.monthly_cap = b.promo + min_money(available, b.gross);
        // A partial execution on either side of the cap can leave even the first order
        // with an overflow minimum. Charge that minimum once, less any commission paid.
        auto fee = market::compute_us_order_fees(core::Action::Buy, Shares::of(1), {}, p).commission.money();
        if (compete && b.gross.is_positive()) fee = max_money(fee, p.overflow_min_fee);
        return b.gross + max_money(fee - b.paid, Money{});
    };
    Exposure base;
    if (!compete || !cap.is_positive() || settings.fee_rate_pct == settings.overflow_fee_rate_pct) {
        for (const auto& b : buys) {
            base.add(b, net(b, cap));
            cap = max_money(cap - b.gross, Money{});
        }
        return base;
    }
    // First evaluate whole-order permutations. Orders insensitive to quota
    // can absorb the discount at no cost.
    struct Choice { const PendingUsBuy* buy; Money full, none; };
    std::vector<Choice> variable;
    Money flexible;
    Exposure bound;
    for (const auto& b : buys) {
        const auto full = net(b, b.gross), none = net(b, {});
        base.add(b, none);
        bound.add(b, max_money(full, none));
        if (full == none) flexible += b.gross;
        else variable.push_back({&b, full, none});
    }
    if (variable.empty()) return base;
    const bool prefer_promo = settings.fee_rate_pct > settings.overflow_fee_rate_pct;
    const Money quota = prefer_promo ? min_money(cap, total - flexible) : max_money(cap - flexible, Money{});
    if (quota.is_zero()) return base;
    const auto better = [](const Exposure& x, const Exposure& y) {
        return std::tie(x.all, x.local) > std::tie(y.all, y.local);
    };
    Exposure best;
    // Bound resource use for a very large book. The independent per-order ceilings
    // remain conservative if a highly fragmented subset table would exhaust memory.
    std::size_t work = 0;
    for (const auto& cross : variable) {
        std::map<Money, Exposure> states{{Money{}, base}};
        for (const auto& v : variable) {
            if (&v == &cross) continue;
            // Insert larger keys only after stepping past them. Each order may be used once.
            for (auto it = states.end(); it != states.begin();) {
                --it;
                if (++work > 200000) return bound;
                const Money next = it->first + v.buy->gross;
                if (next > quota) continue;
                Exposure choice = it->second;
                choice.add(*v.buy, v.full - v.none);
                auto& slot = states[next];
                if (better(choice, slot)) slot = choice;
            }
        }
        for (const auto& [used, partial] : states) {
            if (quota - used > cross.buy->gross) continue;
            auto result = partial;
            result.add(*cross.buy, net(*cross.buy, quota - used) - cross.none);
            if (better(result, best)) best = result;
        }
    }
    if (variable.size() < 2) return best;

    // Several orders can straddle the cap. Across those orders the raw
    // percentage charge is linear in the *total* quota assigned. Each order
    // can round up by at most half a cent. Bound any extra floor/paid-fee
    // effect at its cheapest endpoint, where that effect is largest.
    const auto charge = [](Money gross, Ratio rate, core::Round mode) {
        return Money::from_raw(core::mul_div_or_throw(gross.raw(), rate.raw(), 100 * Ratio::kScale, mode));
    };
    const auto promo = settings.fee_rate_pct, overflow = settings.overflow_fee_rate_pct;
    const auto half = Money::from_raw(kCent.raw() / 2);
    const auto upper = [&](auto include, Money limit) {
        Money fixed, gross, booked, paid, prior_promo, cushion;
        bool clamped = false;
        for (const auto& b : buys) {
            if (!include(b)) continue;
            const auto full = net(b, b.gross), none = net(b, {});
            if (full == none) { fixed += full; continue; }
            gross += b.gross;
            booked += b.booked;
            prior_promo += b.promo;
            paid += b.paid;
            const auto low = charge(b.promo, promo, core::Round::Floor) +
                             charge(b.booked - b.promo, overflow, core::Round::Floor) +
                             charge(b.gross, core::min_of(promo, overflow), core::Round::Floor);
            const auto floor = max_money(b.paid, max_money(kCent, settings.overflow_min_fee_usd));
            const auto slack = max_money(half, floor - low);
            clamped = clamped || slack > half;
            cushion += slack;
        }
        const auto share = prefer_promo ? min_money(cap, gross) : max_money(cap - (total - gross), Money{});
        const auto raw = charge(prior_promo + share, promo, core::Round::Ceil) +
                         charge(booked + gross - prior_promo - share, overflow, core::Round::Ceil) + cushion;
        auto cents = raw.raw() / kCent.raw();
        // Equality requires every variable fee to be a half-even tie rounded
        // upward. Their sum must then be even, before deducting paid fees.
        if (!clamped && raw.raw() % kCent.raw() == 0 && cents % 2 != 0) --cents;
        return min_money(limit, fixed + gross + kCent.times(cents) - paid);
    };
    best.all = max_money(best.all, upper([](const auto&) { return true; }, bound.all));
    best.local = max_money(best.local, upper([](const auto& b) { return b.unconfirmed; }, bound.local));
    best.broker = max_money(best.broker, upper([](const auto& b) { return b.broker_open; }, bound.broker));
    return best;
}

}  // namespace

void reserve_us_buys(EngineContext& ctx, const storage::AppSettings& s, std::vector<PendingUsBuy>& pending,
                     BuyReservations& reserves, UsBuyBook* us_book) {
    // Explicit net budgets are already reserved. Their gross can compete for the same quota.
    Money cap = max_money(s.monthly_fee_cap_usd - ctx.monthly_volume(), Money{});
    if (s.fee_rate_pct <= s.overflow_fee_rate_pct) cap = max_money(cap - reserves.open_buy_gross, Money{});
    for (const auto& buy : pending) reserves.open_buy_gross += buy.gross;
    const auto without = worst_exposure(pending, cap, s);
    reserves.all += without.all;
    reserves.unconfirmed += without.local;
    reserves.broker_open += without.broker;
    if (us_book) *us_book = {std::move(pending), cap, without.all};
}

Money UsBuyBook::incremental(Money gross, const storage::AppSettings& settings) const {
    if (!gross.is_positive()) return {};
    auto with_candidate = pending;
    with_candidate.push_back({gross, true, false});
    return worst_exposure(with_candidate, remaining_cap, settings).all - reserved;
}

Money next_fill_fee(EngineContext& ctx, const storage::OrderRecord& order, Shares delta, Px price,
                    Money gross, const storage::AppSettings& settings, Money extra_monthly_volume,
                    std::optional<Money> used_before) {
    if (ctx.profile().tw()) {
        FeeArgs fa;
        fa.order_type = to_core_order_type(order.order_type, order.tif);
        fa.tif = to_core_tif(order.tif);
        fa.actual_lot = tw_lot_for(order.quantity);
        fa.gross_override = order.filled_quantity.is_positive() ? r2(order.notional_usd + gross) : gross;
        const auto quote = ctx.calc_fees(order.action, order.filled_quantity + delta, price, order.symbol, fa, &settings);
        return max_money(quote.total_fees - order.booked_fee_usd, Money{});
    }
    auto params = us_fee_params(settings);
    const auto cap = settings.monthly_fee_cap_usd;
    Money used = used_before ? *used_before : ctx.monthly_volume();
    Money promo;
    if (order.filled_quantity.is_positive()) {
        const auto rows = ctx.db().list_order_fills(order.id);
        promo = booked_promo(ctx, order, cap, rows);
        // Imported partials consume quota at their original date, without a writable fill row.
        if (rows.empty() && (order.created_at.empty() || order.created_at.substr(0, 7) == ctx.year_month()))
            used = ctx.monthly_volume(order.id) + order.notional_usd;
    }
    params.gross_override = order.filled_quantity.is_positive() ? gross + order.notional_usd : gross;
    params.monthly_cap = promo + promo_part(used + max_money(extra_monthly_volume, Money{}), gross, cap);
    const auto quote = market::compute_us_order_fees(order.action, order.filled_quantity + delta, price, params);
    return max_money(quote.total_fees.money() - order.booked_fee_usd, Money{});
}

void verify_downstream_us_fees(EngineContext& ctx, const std::string& origin, const UsFeeHistory& history) {
    auto used = usage_index(history);
    std::set<std::string> checked;
    for (const auto& [month, slices] : history) {
        bool downstream = false;
        for (const auto& slice : slices) {
            if (slice.order_id == origin) {
                downstream = true;
                continue;
            }
            if (!downstream || !checked.insert(slice.order_id).second) continue;
            const auto order = ctx.db().get_order_by_id(slice.order_id);
            const auto rows = ctx.db().list_order_fills(slice.order_id);
            if (!order || rows.empty() || !booked_fills_match(*order, rows) || order->manual_fill_reversed)
                throw EngineError("後續成交與帳本不符，未沖銷。");
            include_prefix_months(ctx, rows, used);
            const auto plan = historical_model(ctx, *order, rows, used, nullptr);
            if (order->booked_fee_usd != plan.total || !std::equal(rows.begin(), rows.end(), plan.marginal.begin(),
                    [](const auto& row, Money fee) { return row.fee_usd == fee; }))
                throw EngineError("後續逐筆手續費無法依原費率還原，未沖銷。");
        }
    }
}

UsFeePlan corrected_us_fees(EngineContext& ctx, const storage::OrderRecord& order,
                            const Rows& rows, const UsFeeHistory& history, Money target,
                            const std::vector<std::pair<Px, Money>>& chunks, const storage::AppSettings& settings,
                            bool require_history) {
    Rows updated = rows;
    Allocation replacement;
    Money previous;
    for (std::size_t i = 0; i < updated.size(); ++i) {
        auto& row = updated[i];
        const Money cumulative = chunks.empty()
            ? mul_frac_2dp(target, row.cum_filled_qty.count(), order.filled_quantity.count())
            : previous + chunks.at(i).second;
        row.notional_usd = cumulative - previous;
        replacement.emplace(row.id, row.notional_usd);
        previous = cumulative;
    }
    try {
        return historical_model(ctx, order, updated, usage_index(history, replacement), require_history ? nullptr : &settings);
    } catch (const EngineError&) { throw UnreconstructiblePriceCorrRollback{}; }
}

void redistribute_us_minimum(EngineContext& ctx, storage::OrderRecord& order, const storage::AppSettings& s) {
    if (ctx.profile().tw() || !flat_minimum(order, s) || protected_fee(order) || !order.fill_price) return;
    const auto rows = ctx.db().list_order_fills(order.id);
    if (rows.size() < 2 || order.booked_fee_usd != kCent) return;
    for (const auto& row : rows) {
        const auto saved = booked_us_fee_settings(ctx, row.id, true);
        if (!saved || !flat_minimum(order, *saved)) return;
    }
    UsFeePlan plan;
    plan.total = order.booked_fee_usd;
    distribute_minimum(plan, rows, order.notional_usd);
    if (std::equal(rows.begin(), rows.end(), plan.marginal.begin(),
                   [](const auto& f, Money fee) { return f.fee_usd == fee; })) return;
    bool aborted = false;
    const auto changed = apply_tentative_price_correction(ctx, order, *order.fill_price, &s, false,
        plan.total, false, {}, {}, nullptr, nullptr, &aborted, true, {}, &plan.marginal);
    if (aborted || !changed) throw UnreconstructiblePriceCorrRollback{};
}

static void cascade(EngineContext& ctx, const std::string& origin, const UsFeeHistory& before,
                    const storage::AppSettings& settings, const Allocation& replacements,
                    Json* journal, const std::set<std::string>& restored, bool reversing = false) {
    if (before.empty()) return;
    // Which prefixes moved is independent of any one account's rate or cap.
    // A later order can have a different cap as well as a different commission.
    Allocation old_used, new_used;
    std::set<std::string> seen{origin};
    std::vector<std::string> affected;
    for (const auto& [month, rows] : before) {
        Money used;
        for (const auto& row : rows) {
            if (!row.fill_id.empty()) old_used.emplace(row.fill_id, used);
            used += row.gross;
        }
        used = {};
        const auto current = ctx.db().monthly_fee_slices(month);
        for (const auto& row : current) {
            if (!row.fill_id.empty()) {
                new_used.emplace(row.fill_id, used);
                const auto old = old_used.find(row.fill_id);
                if ((restored.contains(row.order_id) || (old != old_used.end() && old->second != used)) &&
                    seen.insert(row.order_id).second)
                    affected.push_back(row.order_id);
            }
            const auto replacement = replacements.find(row.fill_id);
            used += replacement == replacements.end() ? row.gross : replacement->second;
        }
    }
    const auto review = [&](const std::string& id, std::optional<Money> booked, const Rows& rows, const UsFeePlan* plan) {
        Json pending{{"status", "needs_review"}, {"order_id", id}, {"origin_order_id", origin},
                     {"booked_fee_usd", booked ? money_json(*booked) : Json(nullptr)},
                     {"expected_fee_usd", plan ? money_json(plan->total) : Json(nullptr)},
                     {"message", "歷史成交改變手續費級距，無法還原費差分攤，請核對持倉成本及現金。"}};
        if (plan) {
            for (std::size_t i = 0; i < rows.size(); ++i)
                pending["fills"][rows[i].id] = money_json(plan->marginal.at(i));
        }
        ctx.db().set_kv("us_fee_review:" + id, pending.dump(), ctx.now_iso());
        ctx.emit(make_event("us_fee_needs_review", std::move(pending)));
    };
    for (const auto& id : affected) {
        std::optional<storage::OrderRecord> o;
        Rows rows;
        try {
            o = ctx.db().get_order_by_id(id);
            if (o && o->id == id && protected_fee(*o)) continue;
        } catch (const storage::codec::CodecError&) {
            if (reversing) throw EngineError("後續成交資料損毀，未沖銷。");
        }
        try {
            rows = ctx.db().list_order_fills(id);
        } catch (const storage::codec::CodecError&) {
            if (reversing) throw EngineError("後續成交明細損毀，未沖銷。");
        }
        const bool decoded = o && o->id == id;
        const bool unsafe = !decoded || o->manual_fill_reversed || !o->fill_price || rows.empty() || !booked_fills_match(*o, rows);
        if (unsafe && reversing) throw EngineError("後續成交資料不完整，未沖銷。");
        if (rows.empty() || (!decoded && rows.front().action != "BUY" && rows.front().action != "SELL")) {
            review(id, decoded ? std::optional(o->booked_fee_usd) : std::nullopt, rows, nullptr);
            continue;
        }
        // A damaged order can still be priced from its immutable executions. Never apply this synthetic view.
        if (!decoded) {
            o.emplace();
            o->id = id;
            o->action = rows.front().action == "BUY" ? core::Action::Buy : core::Action::Sell;
            for (const auto& f : rows) o->booked_fee_usd += f.fee_usd;
        }
        const auto saved = booked_us_fee_settings(ctx, id);
        if (!saved && reversing) throw EngineError("後續成交缺少入帳時的美股費率，無法安全沖銷。");
        const auto& effective = saved ? *saved : settings;
        bool shifted = false;
        for (const auto& row : rows) {
            const auto old = old_used.find(row.id);
            const auto cur = new_used.find(row.id);
            if (old == old_used.end() || cur == new_used.end() || old->second == cur->second) continue;
            const auto version = booked_us_fee_settings(ctx, row.id, true);
            const auto cap = version ? version->monthly_fee_cap_usd : effective.monthly_fee_cap_usd;
            if (promo_part(old->second, row.notional_usd, cap) != promo_part(cur->second, row.notional_usd, cap)) {
                shifted = true;
                break;
            }
        }
        if (!shifted && !restored.contains(id)) continue;
        include_prefix_months(ctx, rows, new_used);
        const auto plan = historical_model(ctx, *o, rows, new_used, reversing ? nullptr : &effective);
        bool changed = plan.total != o->booked_fee_usd;
        for (std::size_t i = 0; !changed && i < rows.size(); ++i)
            changed = rows[i].fee_usd != plan.marginal[i];
        if (!changed) continue;
        if (unsafe) {
            review(id, o->booked_fee_usd, rows, &plan);
            continue;
        }
        if (journal) remember_downstream(ctx, *o, *journal);
        // Owner replay can reject incomplete historical allocations. Discard only that
        // order's writes on explicit refusal. SQLite and other errors abort the whole edit.
        const bool applied = ctx.db().db().try_savepoint([&] {
            bool aborted = false;
            const auto event = apply_tentative_price_correction(ctx, *o, *o->fill_price, &effective, false,
                plan.total, false, {}, {}, nullptr, nullptr, &aborted, true, {}, &plan.marginal);
            return !aborted && event.has_value();
        });
        if (!applied) {
            if (journal || reversing) throw EngineError("無法還原後續成交成本，已取消本次核對。");
            review(id, o->booked_fee_usd, rows, &plan);
        }
    }
}

void cascade_us_fees(EngineContext& ctx, const std::string& origin, const UsFeeHistory& before,
                     const storage::AppSettings& settings, Json* journal, bool require_history) {
    try {
        cascade(ctx, origin, before, settings, {}, journal, {}, require_history);
    } catch (const EngineError&) {
        if (require_history) throw UnreconstructiblePriceCorrRollback{};
        throw;
    }
}

void cascade_us_fees_for_reversal(EngineContext& ctx, const std::string& origin, const UsFeeHistory& before,
                                  const storage::AppSettings& settings, const Allocation& restored_gross,
                                  const std::set<std::string>& restored) {
    cascade(ctx, origin, before, settings, restored_gross, nullptr, restored, true);
}

}  // namespace gt::engine
