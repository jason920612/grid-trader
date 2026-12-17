// GridTrader route C - M4-A bot leg bookkeeping (see bot_legs.hpp).
#include "engine/bot_legs.hpp"

#include "engine/bot_rules.hpp"
#include "engine/calculator.hpp"
#include "engine/classic_grid_exec.hpp"
#include "engine/close_out.hpp"
#include "engine/etf/etf_bot_basket.hpp"
#include "engine/reservations.hpp"

#include <algorithm>

namespace gt::engine {
namespace {

using storage::LegType;
using TrS = core::TrancheStatus;
using TiS = core::TierStatus;

bool owns_leg(const std::optional<std::string>& staged, const storage::OrderRecord& o) {
    if (!staged || staged->empty()) return true;
    return *staged == o.id || (!o.broker_order_id.empty() && *staged == o.broker_order_id);
}

bool same_cycle(const storage::OrderRecord& o, const storage::BotConfig& bot) {
    return !o.cycle_count.has_value() || *o.cycle_count == bot.cycle_count;
}

bool any_unconfirmed_sibling(const std::vector<storage::OrderRecord>& v) {
    return std::any_of(v.begin(), v.end(), [](const storage::OrderRecord& s) {
        return s.status == core::OrderStatus::Unknown || s.status == core::OrderStatus::NeedsReview;
    });
}

std::string ref_of(const storage::OrderRecord& o) { return o.broker_order_id.empty() ? o.id : o.broker_order_id; }

}  // namespace

std::string classic_level_hold_key(const storage::BotConfig& bot, std::int64_t index) {
    return "classic_grid_hold:" + bot.id + ":" + std::to_string(bot.cycle_count) + ":" + std::to_string(index);
}

storage::TrancheState* find_tranche(storage::BotConfig& bot, std::int64_t index) {
    for (auto& t : bot.tranches) {
        if (t.index == index) return &t;
    }
    return nullptr;
}

storage::TakeProfitTierState* find_tier(storage::BotConfig& bot, std::int64_t tier) {
    for (auto& t : bot.tp_tiers) {
        if (t.tier == tier) return &t;
    }
    return nullptr;
}

std::vector<storage::OrderRecord> open_buy_orders_for_tranche_safe(EngineContext& ctx, const std::string& bot_id,
                                                                   std::int64_t tranche_index,
                                                                   std::optional<std::int64_t> cycle_count,
                                                                   const std::string& exclude_order_id, bool* out_corrupt,
                                                                   bool include_unbooked = false) {
    // V-P1-04: use _safe so a single corrupt reserved order row NEVER rolls back unrelated live fills!
    auto safe = ctx.db().list_reserved_orders_safe(include_unbooked);
    if (!safe.corrupt.empty()) {
        if (out_corrupt) *out_corrupt = true;
        log_event(core::LogLevel::Error, "reserved_orders_corrupt_in_bot_legs",
                  {{"bot_id", bot_id}, {"corrupt_count", std::to_string(safe.corrupt.size())}});
    }
    std::vector<storage::OrderRecord> out;
    for (auto& o : safe.valid) {
        if (!exclude_order_id.empty() && o.id == exclude_order_id) continue;
        if (o.bot_id.value_or("") != bot_id || o.action != core::Action::Buy || o.leg_type != LegType::Tranche ||
            o.leg_index != tranche_index) {
            continue;
        }
        if (cycle_count && o.cycle_count && *o.cycle_count != *cycle_count) continue;
        out.push_back(std::move(o));
    }
    return out;
}

std::vector<storage::OrderRecord> open_tier_sell_orders_safe(EngineContext& ctx, const storage::BotConfig& bot,
                                                             std::int64_t tier_index, bool* out_corrupt,
                                                             bool include_unbooked = false) {
    auto safe = ctx.db().list_reserved_orders_safe(include_unbooked);
    if (!safe.corrupt.empty()) {
        if (out_corrupt) *out_corrupt = true;
        log_event(core::LogLevel::Error, "reserved_orders_corrupt_in_bot_legs",
                  {{"bot_id", bot.id}, {"corrupt_count", std::to_string(safe.corrupt.size())}});
    }
    std::vector<storage::OrderRecord> out;
    for (auto& o : safe.valid) {
        if (o.bot_id.value_or("") == bot.id && o.action == core::Action::Sell && o.leg_type == LegType::TpTier &&
            o.leg_index == tier_index && same_cycle(o, bot)) {
            out.push_back(std::move(o));
        }
    }
    return out;
}

Shares remaining_tranche_shares(EngineContext& ctx, const storage::BotConfig& bot, const storage::TrancheState& tr) {
    Shares reserved;
    for (const auto& o : open_buy_orders_for_tranche_safe(ctx, bot.id, tr.index, bot.cycle_count, {}, nullptr, true))
        reserved = reserved + reserved_quantity(ctx, o);
    return max_shares(tr.planned_shares - tr.filled_shares - reserved, Shares{});
}

std::vector<storage::OrderRecord> open_buy_orders_for_tranche(EngineContext& ctx, const std::string& bot_id,
                                                              std::int64_t tranche_index,
                                                              std::optional<std::int64_t> cycle_count,
                                                              const std::string& exclude_order_id) {
    return open_buy_orders_for_tranche_safe(ctx, bot_id, tranche_index, cycle_count, exclude_order_id, nullptr);
}

std::vector<storage::OrderRecord> open_tier_sell_orders(EngineContext& ctx, const storage::BotConfig& bot,
                                                        std::int64_t tier_index, bool include_unbooked) {
    return open_tier_sell_orders_safe(ctx, bot, tier_index, nullptr, include_unbooked);
}

bool bot_exit_active(const storage::BotConfig& bot) noexcept {
    if (bot.tp_tiers.size() >= 3 && bot.tp_tiers[2].exit_active && bot.tp_tiers[2].status != TiS::Filled) return true;
    if (bot.custom_etf_id && bot.tp_tiers.size() >= 3 && bot.tp_tiers[2].tier == 3 &&
        bot.tp_tiers[2].etf_fired_date.has_value() && bot.tp_tiers[2].status != TiS::Filled) {
        return true;
    }
    return false;
}

core::BotStatus derive_active_bot_status(const storage::BotConfig& bot) noexcept {
    if (bot.trailing_armed && bot.total_shares.is_positive()) return core::BotStatus::Trailing;
    if (bot.total_shares.is_positive()) return core::BotStatus::Holding;
    return core::BotStatus::Monitoring;
}

core::TierStatus idle_tier_status(EngineContext& ctx, const storage::BotConfig& bot,
                                  const storage::TakeProfitTierState& tier, const std::string& exclude_order_id) {
    bool has_corrupt = false;
    auto sibs = open_tier_sell_orders_safe(ctx, bot, tier.tier, &has_corrupt);
    const bool t3_exit = tier.tier == 3 && tier.exit_active;
    // M5-Fix P1-B: a prior-day vanished exit row under review is dead at the broker - never an unclear sibling of an
    // active exit (it would freeze the protective exit as `unknown`)
    sibs.erase(std::remove_if(sibs.begin(), sibs.end(),
                              [&](const storage::OrderRecord& o) {
                                  return o.id == exclude_order_id || (t3_exit && stale_exit_review_row(ctx, o));
                              }),
               sibs.end());
    if (!sibs.empty()) {
        if (any_unconfirmed_sibling(sibs)) return TiS::Unknown;
        return (tier.tier == 3 && tier.exit_active) ? TiS::Exiting : TiS::Submitted;
    }
    if (tier.tier == 3 && tier.exit_active && bot.total_shares.is_positive()) return TiS::Exiting;
    if (tier.tier != 3 && tier.planned_shares.is_positive() && tier.filled_shares >= tier.planned_shares) return TiS::Filled;
    if (has_corrupt) return TiS::Unknown;  // V-P1-04: conservatively lock leg instead of rolling back fills
    return (tier.tier == 3 && bot.trailing_armed) ? TiS::Armed : TiS::Waiting;
}

void refresh_tp_tiers(EngineContext& ctx, storage::BotConfig& bot, bool reset) {
    calc::TpTierInput in{bot.total_shares, bot.avg_cost, bot.tp1_pct, bot.tp2_pct, bot.trailing_stop_pct,
                         bot.trailing_high_price, bot.trailing_armed, reset ? nullptr : &bot.tp_tiers, ctx.market(),
                         bot.symbol};
    auto tiers = calc::compute_tp_tiers(in);
    bot.tp_tiers = std::move(tiers);
}

void relock_or_release_tranche(EngineContext& ctx, const storage::BotConfig& bot, storage::TrancheState& tr,
                               const std::string& exclude_order_id, core::TrancheStatus fallback) {
    bool has_corrupt = false;
    const auto sibs = open_buy_orders_for_tranche_safe(ctx, bot.id, tr.index, bot.cycle_count, exclude_order_id, &has_corrupt);
    if (!sibs.empty()) {
        set_tranche_status(tr, any_unconfirmed_sibling(sibs) ? TrS::Unknown : TrS::Submitted);
        tr.staged_order_id = ref_of(sibs.front());
        return;
    }
    if (has_corrupt && fallback != TrS::Filled) {
        set_tranche_status(tr, TrS::Unknown);  // V-P1-04: conservatively lock leg instead of rolling back fills
        return;
    }
    set_tranche_status(tr, fallback);
    tr.staged_order_id.reset();
    tr.staged_at.reset();
}

void set_bot_leg_status(EngineContext& ctx, const storage::OrderRecord& order, LegStatus status,
                        const std::optional<std::string>& staged_order_id) {
    if (!order.bot_id || order.bot_id->empty()) return;
    auto bot = ctx.db().get_bot(*order.bot_id);
    if (!bot || !same_cycle(order, *bot)) return;
    if (bot->custom_etf_id) {
        etf::refresh_basket_status(ctx, *bot);  // M4-C1: basket status derived from the orders
        ctx.db().save_bot(*bot, ctx.now_iso());
        return;
    }
    bool changed = false;
    if (order.leg_type == LegType::Tranche) {
        const TrS to = status == LegStatus::Unknown ? TrS::Unknown
                                                    : (status == LegStatus::CancelPending ? TrS::CancelPending : TrS::Submitted);
        for (auto& tr : bot->tranches) {
            if (tr.index != order.leg_index || tr.status == TrS::Filled || !owns_leg(tr.staged_order_id, order)) continue;
            if (status == LegStatus::Filled) {
                const bool done = !tr.planned_shares.is_positive() || tr.filled_shares >= tr.planned_shares;
                relock_or_release_tranche(ctx, *bot, tr, order.id, done ? TrS::Filled : TrS::Waiting);
                changed = true;
                continue;
            }
            set_tranche_status(tr, to);
            if (staged_order_id) tr.staged_order_id = staged_order_id->empty() ? std::nullopt : staged_order_id;
            changed = true;
        }
    } else if (order.leg_type == LegType::TpTier) {
        const TiS to = status == LegStatus::Unknown ? TiS::Unknown
                                                    : (status == LegStatus::CancelPending ? TiS::CancelPending : TiS::Submitted);
        for (auto& t : bot->tp_tiers) {
            if (t.tier != order.leg_index || t.status == TiS::Filled || !owns_leg(t.staged_order_id, order)) continue;
            if (status == LegStatus::Filled) {
                if (t.tier == 3 && t.exit_active) {
                    if (!bot->total_shares.is_positive()) { set_tier_status(t, TiS::Filled); t.exit_active = false; }
                    else if (t.status == TiS::Unknown) { set_tier_status(t, TiS::Exiting); }
                    t.staged_order_id.reset(); t.staged_at.reset();
                } else {
                    auto left = open_tier_sell_orders(ctx, *bot, t.tier);
                    left.erase(std::remove_if(left.begin(), left.end(), [&](const auto& o) { return o.id == order.id; }), left.end());
                    if (!left.empty()) {
                        set_tier_status(t, any_unconfirmed_sibling(left) ? TiS::Unknown : TiS::Submitted);
                        t.staged_order_id = ref_of(left.front());
                    } else {
                        const bool done = !t.planned_shares.is_positive() || t.filled_shares >= t.planned_shares;
                        set_tier_status(t, done ? TiS::Filled : idle_tier_status(ctx, *bot, t, order.id));
                        t.staged_order_id.reset(); t.staged_at.reset();
                    }
                }
                changed = true;
                continue;
            }
            if (t.tier == 3 && t.exit_active && status == LegStatus::Unknown && stale_exit_review_row(ctx, order)) {
                // M5-Fix P1-B: a prior-day exit order that vanished (needs review) is dead at the broker: Tier 3 stays
                // `exiting` and drops the stale staged id, so the 08:30 carry-over / next tick keeps protecting
                set_tier_status(t, TiS::Exiting);
                t.staged_order_id.reset();
                t.staged_at.reset();
                changed = true;
                continue;
            }
            if (t.tier == 3 && t.exit_active && status != LegStatus::Unknown) {
                if (t.status == TiS::Unknown) {
                    set_tier_status(t, status == LegStatus::CancelPending ? TiS::CancelPending : TiS::Exiting);
                    if (staged_order_id) t.staged_order_id = staged_order_id->empty() ? std::nullopt : staged_order_id;
                    changed = true;
                }
                continue;  // a cancel never ends `exiting`
            }
            set_tier_status(t, to);
            if (staged_order_id) t.staged_order_id = staged_order_id->empty() ? std::nullopt : staged_order_id;
            changed = true;
        }
    }
    if (changed) ctx.db().save_bot(*bot, ctx.now_iso());
}

void revert_bot_leg_after_cancel(EngineContext& ctx, const storage::OrderRecord& order) {
    if (!order.bot_id || order.bot_id->empty() || order.leg_type == LegType::CustomEtf) return;
    auto bot = ctx.db().get_bot(*order.bot_id);
    if (!bot || !same_cycle(order, *bot)) return;
    if (bot->custom_etf_id) {
        // M4-C1: a basket's status is derived from its real orders
        etf::refresh_basket_status(ctx, *bot);
        ctx.db().save_bot(*bot, ctx.now_iso());
        return;
    }
    if (bot->strategy_type == storage::StrategyType::ClassicGrid) {
        if (revert_classic_grid_leg_after_cancel(*bot, order)) ctx.db().save_bot(*bot, ctx.now_iso());
        return;
    }
    bool changed = false;
    const auto revertable_tr = [](TrS s) {
        return s == TrS::Submitted || s == TrS::Staged || s == TrS::CancelPending || s == TrS::Unknown;
    };
    if (order.leg_type == LegType::Tranche) {
        for (auto& tr : bot->tranches) {
            if (tr.index != order.leg_index || !revertable_tr(tr.status) || !owns_leg(tr.staged_order_id, order)) continue;
            const bool done = tr.planned_shares.is_positive() && tr.filled_shares >= tr.planned_shares;
            relock_or_release_tranche(ctx, *bot, tr, order.id, done ? TrS::Filled : TrS::Waiting);
            changed = true;
        }
    } else if (order.leg_type == LegType::TpTier) {
        for (auto& t : bot->tp_tiers) {
            const bool revertable = t.status == TiS::Submitted || t.status == TiS::Staged || t.status == TiS::CancelPending ||
                                    t.status == TiS::Unknown || t.status == TiS::Exiting;
            if (t.tier != order.leg_index || !revertable) continue;
            if (!owns_leg(t.staged_order_id, order) && t.status != TiS::Exiting) {
                auto left = open_tier_sell_orders(ctx, *bot, t.tier);
                const bool sibs_left = std::any_of(left.begin(), left.end(), [&](const auto& o) { return o.id != order.id; });
                if (sibs_left) continue;
            }
            set_tier_status(t, idle_tier_status(ctx, *bot, t, order.id));
            if (t.status == TiS::Waiting || t.status == TiS::Armed || t.status == TiS::Filled || t.status == TiS::Exiting) {
                auto left = open_tier_sell_orders(ctx, *bot, t.tier);
                const bool open_left = std::any_of(left.begin(), left.end(), [&](const auto& o) { return o.id != order.id; });
                if (!open_left) {
                    t.staged_order_id.reset();
                    t.staged_at.reset();
                }
            }
            changed = true;
        }
        if (changed && bot->strategy_type == storage::StrategyType::WideGrid && bot->total_shares.is_positive()) {
            refresh_tp_tiers(ctx, *bot);
        }
    }
    if (changed) ctx.db().save_bot(*bot, ctx.now_iso());
}

}  // namespace gt::engine
