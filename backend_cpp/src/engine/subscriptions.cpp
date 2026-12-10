// GridTrader route C - M4-B desired quote stream subscriptions (see subscriptions.hpp).
#include "engine/subscriptions.hpp"

#include "engine/bot_rules.hpp"
#include "engine/position_protections.hpp"

#include <algorithm>
#include <set>

namespace gt::engine {
namespace {

bool odd(Shares s) { return s.count() % Shares::kTwLot != 0; }

void add_unique(std::vector<std::string>& v, std::set<std::string>& seen, const std::string& s) {
    if (!s.empty() && seen.insert(s).second) v.push_back(s);
}

}  // namespace

Json SubscriptionPlan::to_json() const {
    Json j = Json::object();
    j["symbols"] = symbols;
    j["priority"] = priority;
    j["odd_lot"] = odd_lot;
    j["added"] = added;
    j["removed"] = removed;
    j["dropped"] = dropped;
    j["budget"] = budget;
    j["streams"] = streams;
    return j;
}

SubscriptionPlan plan_subscriptions(EngineContext& ctx, const std::vector<std::string>& watchlist, std::int64_t stream_budget) {
    SubscriptionPlan plan;
    plan.budget = std::max<std::int64_t>(stream_budget, 0);
    const bool tw = ctx.market() == core::Market::TW;
    std::set<std::string> pri_s, held_s, watch_s, odd_s;
    std::vector<std::string> pri, held, watch;
    const auto mark_odd = [&](const std::string& sym) {
        if (tw) odd_s.insert(sym);
    };
    for (const auto& b : ctx.db().list_bots_safe().valid) {
        if (b.custom_etf_id) continue;
        const bool active = !bot_paused(b) || is_exit_only_cooldown(b) || is_classic_grid_wait_edit_exit_eligible(b);
        if (active) add_unique(pri, pri_s, b.symbol);
        if (b.total_shares.is_positive()) add_unique(held, held_s, b.symbol);
        if (odd(b.total_shares) || active) mark_odd(b.symbol);
    }
    for (const auto& o : ctx.db().list_open_orders_safe().valid) {
        add_unique(pri, pri_s, o.symbol);
        if (o.quantity.count() < Shares::kTwLot) mark_odd(o.symbol);
    }
    for (const char* st : {"queued", "processing", "resting_limit"}) {
        for (const auto& c : ctx.db().list_compensation_orders_safe(std::string(st)).valid) {
            add_unique(pri, pri_s, c.symbol);
            if (odd(c.quantity)) mark_odd(c.symbol);
        }
    }
    for (const auto& m : ctx.db().list_manual_positions_safe().valid) {
        if (!m.shares.is_positive()) continue;
        add_unique(held, held_s, m.symbol);
        if (odd(m.shares)) mark_odd(m.symbol);
    }
    for (const auto& sym : active_protection_symbols(ctx)) {
        const auto pos = ctx.db().get_manual_position(sym);
        if (!pos || !pos->shares.is_positive()) continue;
        add_unique(pri, pri_s, sym);
        if (odd(pos->shares)) mark_odd(sym);
    }
    for (const auto& w : watchlist) add_unique(watch, watch_s, w);
    std::sort(pri.begin(), pri.end());
    std::sort(held.begin(), held.end());
    std::set<std::string> seen;
    std::vector<std::string> ordered;
    for (const auto* group : {&pri, &held, &watch}) {
        for (const auto& s : *group) add_unique(ordered, seen, s);
    }
    std::set<std::string> chosen;
    for (const auto& s : ordered) {
        const std::int64_t cost = 1 + (odd_s.count(s) != 0 ? 2 : 0);
        if (plan.streams + cost > plan.budget) {
            plan.dropped.push_back(s);
            continue;
        }
        plan.streams += cost;
        plan.symbols.push_back(s);
        chosen.insert(s);
        if (odd_s.count(s) != 0) plan.odd_lot.push_back(s);
        if (pri_s.count(s) != 0 || held_s.count(s) != 0) plan.priority.push_back(s);
    }
    const auto& cur = ctx.runtime().last_subscriptions;
    const std::set<std::string> cur_s(cur.begin(), cur.end());
    for (const auto& s : plan.symbols) {
        if (cur_s.count(s) == 0) plan.added.push_back(s);
    }
    for (const auto& s : cur) {
        if (chosen.count(s) == 0) plan.removed.push_back(s);
    }
    return plan;
}

bool subscription_apply_needed(EngineContext& ctx, const SubscriptionPlan& plan) {
    if (plan.changed()) return true;
    try {
        return ctx.broker().subscription_epoch() != ctx.runtime().applied_subscription_epoch;
    } catch (const std::exception&) {
        return false;
    }
}

std::int64_t apply_subscriptions(EngineContext& ctx, const SubscriptionPlan& plan) {
    if (!subscription_apply_needed(ctx, plan)) return static_cast<std::int64_t>(ctx.runtime().last_subscriptions.size());
    std::int64_t n = 0;
    std::uint64_t epoch = 0;
    bool applied = false;
    try {
        epoch = ctx.broker().subscription_epoch();  // read BEFORE the sync: a loss during it re-applies next cycle
        n = ctx.broker().sync_subscriptions(plan.symbols, plan.priority, plan.odd_lot);
        // M5-Fix P2-12: an unhealthy broker answered early (nothing subscribed), and an adapter that could not apply the
        // whole set (a failed subscribe, streams lost meanwhile) moved its epoch: neither is remembered as applied, so
        // the SAME plan is pushed again on the next cycle instead of leaving those streams dead
        applied = ctx.broker().is_healthy() && ctx.broker().subscription_epoch() == epoch;
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Warn, "subscription_sync_failed", {{"error", std::string(e.what())}});
        return 0;  // not remembered: retried on the next cycle
    }
    if (!applied) {
        log_event(core::LogLevel::Debug, "subscription_sync_incomplete", {{"subscribed_count", n}});
        return n;  // not remembered: retried on the next cycle
    }
    ctx.runtime().last_subscriptions = plan.symbols;
    ctx.runtime().applied_subscription_epoch = epoch;
    Json p = plan.to_json();
    p["subscribed_count"] = n;
    ctx.emit(make_event("subscriptions_synced", std::move(p)));
    return n;
}

}  // namespace gt::engine
