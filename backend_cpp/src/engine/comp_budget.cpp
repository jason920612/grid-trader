#include "engine/comp_budget.hpp"

#include "engine/cash_gate.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/reservations.hpp"
#include "engine/tw_settlement_fills.hpp"

namespace gt::engine {
namespace {
using storage::QueuedCompensationOrder;

Money committed(EngineContext& ctx, const storage::OrderRecord& o, const storage::AppSettings& s, Money open_gross) {
    const bool filled = o.filled_quantity.is_positive();
    const Money gross = filled ? o.notional_usd : Money{};
    const Money fee = filled ? o.booked_fee_usd : Money{};
    const Money spent = gross + fee;
    if (ctx.profile().tw()) {
        if (!core::is_terminal(o.status) && remaining(o).is_positive())
            return spent + tw_remaining_buy_reserve(ctx, o, o.limit_price, s);
        return filled ? gross + max_money(fee, tw_settlement_commission(o.quantity, gross)) : Money{};
    }
    if (core::is_terminal(o.status)) return spent;
    FeeArgs fa;
    fa.extra_monthly_volume = open_gross;
    const auto full = buy_cash_reserve_net(ctx, o.quantity, o.limit_price, o.symbol, fa, s);
    return max_money(full, spent + notional_2dp(o.limit_price, remaining(o)));
}
}  // namespace

bool has_comp_budget_cap(EngineContext& ctx, const QueuedCompensationOrder& item) {
    if (item.budget_cap_usd.is_positive() || item.basket_budget_usd.has_value()) return true;
    if (!budget_child(item)) return false;
    if (item.etf_basket_id && !item.etf_basket_id->empty()) {
        for (const auto& c : ctx.db().list_compensation_orders_by_basket(*item.etf_basket_id)) {
            if (c.source == item.source && c.action == item.action && c.bot_id == item.bot_id &&
                (c.budget_cap_usd.is_positive() || c.basket_budget_usd.has_value()))
                return true;
        }
    }
    for (const auto& id : item.rolled_order_ids) {
        const auto o = ctx.db().get_order_by_id(id);
        if (!o || !o->comp_id || *o->comp_id == item.id) continue;
        if (const auto parent = ctx.db().get_compensation_order(*o->comp_id);
            parent && (parent->budget_cap_usd.is_positive() || parent->basket_budget_usd.has_value()))
            return true;
    }
    return false;
}

Money remaining_comp_budget(EngineContext& ctx, const QueuedCompensationOrder& item,
                            const storage::AppSettings& s, Shares reported_sent) {
    Money basket_used, leg_used, root_used, root_cap, legacy_cap;
    const auto open_gross = ctx.profile().tw() ? Money{} : buy_reservations(ctx, s).open_buy_gross;
    const bool basket = item.etf_basket_id && !item.etf_basket_id->empty();
    auto siblings = basket ? ctx.db().list_compensation_orders_by_basket(*item.etf_basket_id)
                           : std::vector<QueuedCompensationOrder>{item};
    bool linked = false;
    for (const auto& c : siblings) {
        if (c.source != item.source || c.action != core::Action::Buy || c.bot_id != item.bot_id) continue;
        if (!budget_child(c)) {
            legacy_cap += c.budget_cap_usd;
            if (c.symbol == item.symbol) root_cap += c.budget_cap_usd;
        }
        for (const auto& o : orders_for_comp(ctx, c.id)) {
            const auto used = committed(ctx, o, s, open_gross);
            basket_used += used;
            if (c.symbol == item.symbol) root_used += used;
            if (c.id == item.id) {
                leg_used += used;
                linked = true;
            }
        }
    }
    // Older shortfall records can identify the sent quantity without a linked order.
    if (!linked && reported_sent.is_positive()) {
        const auto price = item.max_buy_limit_price.value_or(item.original_trigger_price);
        if (!price.is_positive()) return {};
        const auto used = buy_cash_reserve_net(ctx, reported_sent, price, item.symbol, {}, s);
        leg_used += used;
        root_used += used;
        basket_used += used;
    }
    Money left = item.budget_cap_usd - leg_used;
    if (item.basket_budget_usd || (basket && legacy_cap.is_positive()))
        left = min_money(left, item.basket_budget_usd.value_or(legacy_cap) - basket_used);
    if (root_cap.is_positive()) left = min_money(left, root_cap - root_used);
    return max_money(left, Money{});
}

Money reduced_comp_budget(EngineContext& ctx, const QueuedCompensationOrder& item, Shares quantity,
                          const storage::AppSettings& settings) {
    Money cap = item.budget_cap_usd;
    for (const auto& id : item.rolled_order_ids) {
        const auto o = ctx.db().get_order_by_id(id);
        if (!o || !o->comp_id || *o->comp_id == item.id) continue;
        if (const auto parent = ctx.db().get_compensation_order(*o->comp_id); parent && parent->budget_cap_usd.is_positive())
            cap = min_money(cap, remaining_comp_budget(ctx, *parent, settings));
    }
    const auto price = item.max_buy_limit_price.value_or(item.original_trigger_price);
    if (!price.is_positive() || item.cap_mode == storage::CapMode::BestOpen) return cap;
    return min_money(cap, buy_cash_reserve_net(ctx, quantity, price, item.symbol, {}, settings));
}

}  // namespace gt::engine
