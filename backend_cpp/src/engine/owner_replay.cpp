#include "engine/owner_replay.hpp"

#include "core/civil_time.hpp"
#include "engine/bot_legs.hpp"
#include "engine/etf/etf_bot_plan.hpp"
#include "engine/etf/etf_bot_basket.hpp"
#include "engine/etf/fills_etf.hpp"
#include "engine/fills.hpp"
#include "engine/order_updates.hpp"
#include "engine/order_cancel.hpp"
#include "storage/codec_order.hpp"
#include "storage/execution_order.hpp"
#include "storage/codec_bot.hpp"
#include "storage/fill_attribution.hpp"
#include "storage/owner_ledger.hpp"

#include <algorithm>
#include <set>

namespace gt::engine {
namespace {
using Scope = storage::LedgerDb::OwnerFillScope;
using Rows = std::vector<storage::LedgerDb::OwnerFillChronRow>;
using Position = storage::ManualPosition;
using Order = storage::OrderRecord;

std::string seed_key(const Order& o) {
    if (!o.bot_id || o.leg_type == storage::LegType::Spot) return "spot_seed:" + o.symbol;
    return (o.leg_type == storage::LegType::CustomEtf ? "etf_seed:" : "bot_seed:") +
        *o.bot_id + ":" + std::to_string(o.cycle_count.value_or(0)) + ":" + o.symbol;
}

auto* constituent(auto& rows, const std::string& symbol) {
    const auto i = std::find_if(rows.begin(), rows.end(), [&](const auto& c) { return c.symbol == symbol; });
    return i == rows.end() ? nullptr : &*i;
}

Position opening(EngineContext& ctx, const Order& o, Scope scope, Rows& rows) {
    Position p;
    p.symbol = o.symbol;
    if (const auto cp = apply_owner_transfer_checkpoint(ctx, o, scope, rows)) {
        if (!cp->valid) throw UnreconstructiblePriceCorrRollback{};
        p.shares = Shares::of(cp->shares);
        p.pure_cost = cp->gross;
        p.total_cost_basis = cp->gross + cp->fee;
        if (p.shares.is_positive()) p.avg_cost = per_share_2dp(cp->gross, cp->shares);
    } else if (const auto seed = ctx.db().get_kv(seed_key(o)); seed && *seed != "null") {
        p = storage::codec::decode_manual_position(storage::codec::parse_json(*seed));
        if (p.symbol != o.symbol || p.shares.count() < 0) throw UnreconstructiblePriceCorrRollback{};
    }
    return p;
}

// Replay the original per-execution rounding, keeping principal separate from fee-inclusive basis.
struct Replay {
    Position pos;
    std::map<std::string, Money> realized;
    std::vector<storage::ManualRealizedPnl> sales;
};

Replay calculate(Position p, const Rows& rows, bool four_dp = false, bool reset_on_flat = false) {
    Replay result;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto& f = rows[i];
        const auto qty = f.delta_qty;
        if (!qty.is_positive()) continue;
        if (f.action == "BUY") {
            p.pure_cost = r2(held_gross(p) + f.notional_usd);
            p.shares = p.shares + qty;
            p.total_cost_basis += f.notional_usd + f.fee_usd;
            p.avg_cost = four_dp ? per_share_4dp(*p.pure_cost, p.shares.count()) : per_share_2dp(*p.pure_cost, p.shares.count());
            continue;
        }
        if (f.action != "SELL" || qty > p.shares) throw UnreconstructiblePriceCorrRollback{};
        const auto cost = p.total_cost_basis.is_positive() ? mul_frac_2dp(p.total_cost_basis, qty.count(), p.shares.count())
                                                           : notional_2dp(p.avg_cost, qty);
        const auto excess = f.reported_qty - qty;
        const Money gross = f.notional_usd - storage::excess_part(f.notional_usd, excess, f.reported_qty);
        const Money fee = f.fee_usd - storage::excess_part(f.fee_usd, excess, f.reported_qty);
        const auto profit = r2(gross - fee - cost);
        result.sales.push_back({"mpnl-" + f.fill_id, f.order_id, p.symbol, qty, p.avg_cost, f.fill_price,
                                gross, fee, profit, f.created_at});
        result.realized[f.order_id] += profit;
        p.pure_cost = gross_after_sale(held_gross(p), p.shares, qty);
        p.shares = p.shares - qty;
        p.total_cost_basis = max_money(p.total_cost_basis - cost, Money{});
        p.realized_pnl_usd += profit;
        if (!p.shares.is_positive()) {
            // A historical close would have replaced this cycle's legs and pending intents.
            if (reset_on_flat && i + 1 < rows.size()) throw UnreconstructiblePriceCorrRollback{};
            p.realized_pnl_usd = {};
            p.avg_cost = {};
        }
    }
    result.pos = p;
    return result;
}

using SaleRows = std::map<std::string, std::string>;
SaleRows sale_rows(EngineContext& ctx, const std::string& symbol) {
    SaleRows result;
    auto st = ctx.db().db().prepare("SELECT id,data FROM manual_realized_pnl WHERE symbol=?");
    st.bind_text(1, symbol);
    while (st.step()) result.emplace(st.col_text(0), st.col_text(1));
    return result;
}
}  // namespace

void bind_execution_cycle(EngineContext& ctx, Order& order, const std::string& execution_time) {
    if (order.cycle_count || !order.bot_id || order.leg_type == storage::LegType::Spot ||
        order.leg_type == storage::LegType::CustomEtf) return;
    const auto owner = ctx.db().get_bot(*order.bot_id);
    if (!owner) return;
    if (owner->cycle_count > 1) {
        // A legacy order without a cycle is safe to assign only when both
        // creation and execution demonstrably follow the previous close.
        const auto prior = ctx.db().list_owner_fills_chronological(
            order.symbol, owner->id, owner->cycle_count - 1, Scope::RegularBot);
        if (prior.empty() || prior.back().action != "SELL") throw UnreconstructiblePriceCorrRollback{};
        const auto closed = core::parse_iso8601_utc_ms(prior.back().created_at, core::NaiveTz::Utc);
        const auto created = core::parse_iso8601_utc_ms(order.created_at, core::NaiveTz::Utc);
        const auto filled = core::parse_iso8601_utc_ms(execution_time, core::NaiveTz::Utc);
        if (!closed || !created || !filled || *closed >= *created || *closed >= *filled)
            throw UnreconstructiblePriceCorrRollback{};
    }
    if (!order.filled_quantity.is_positive()) order.cycle_count = owner->cycle_count;
}

// The order's cycle is immutable. Keep just the last flat boundary per
// bot so a delayed report can recover its original plan after a restart.
void remember_cycle_close(EngineContext& ctx, const storage::BotConfig& bot, const std::string& fill_id) {
    if (fill_id.empty()) return;
    const Json close{{"fill", fill_id}, {"plan", storage::codec::bot_to_text(bot)}};
    ctx.db().set_kv("cycle_close:" + bot.id, close.dump(), ctx.now_iso());
}

void recover_buy_cycle(EngineContext& ctx, storage::BotConfig& bot, const Order& order,
                       const std::string& fill_id, bool chronological) {
    if (!order.cycle_count || *order.cycle_count == bot.cycle_count) return;
    const auto key = "cycle_close:" + bot.id;
    const auto raw = ctx.db().get_kv(key);
    if (!chronological || !raw || *order.cycle_count != bot.cycle_count - 1 ||
        bot.strategy_type != storage::StrategyType::WideGrid || bot.total_shares.is_positive() ||
        !bot.total_cost_basis.is_zero()) throw UnreconstructiblePriceCorrRollback{};

    // RegularBot covers all symbols for this owner, including basket legs.
    const auto timeline = [&](std::int64_t cycle) {
        return ctx.db().list_owner_fills_chronological(order.symbol, bot.id, cycle, Scope::RegularBot);
    };
    if (!timeline(bot.cycle_count).empty()) throw UnreconstructiblePriceCorrRollback{};
    for (const auto& rows : {ctx.db().list_open_orders(), ctx.db().list_needs_review_orders()})
        for (const auto& o : rows)
            if (o.bot_id == bot.id && o.id != order.id && o.cycle_count != order.cycle_count)
                throw UnreconstructiblePriceCorrRollback{};
    for (const auto& c : ctx.db().list_compensation_orders())
        if (c.bot_id == bot.id && c.cycle_count != order.cycle_count) throw UnreconstructiblePriceCorrRollback{};

    storage::BotConfig prior;
    std::string close_id;
    try {
        const auto close = Json::parse(*raw);
        close_id = close.at("fill").get<std::string>();
        prior = storage::codec::bot_from_text(close.at("plan").get<std::string>());
    } catch (const std::exception&) { throw UnreconstructiblePriceCorrRollback{}; }
    const auto rows = timeline(*order.cycle_count);
    const auto inserted = std::find_if(rows.begin(), rows.end(), [&](const auto& f) { return f.fill_id == fill_id; });
    if (inserted == rows.end() || inserted->order_id != order.id || inserted->action != "BUY" ||
        rows.back().fill_id != close_id || rows.back().action != "SELL" || prior.id != bot.id ||
        ctx.db().get_kv("unverified_fill_time:" + rows.back().order_id) ||
        prior.cycle_count != *order.cycle_count || prior.symbol != bot.symbol || prior.custom_etf_id != bot.custom_etf_id ||
        prior.skim_ratio_pct != bot.skim_ratio_pct || prior.total_shares.is_positive())
        throw UnreconstructiblePriceCorrRollback{};

    // Restore plan state only. Keep current account totals and live controls.
    bot.cycle_count = prior.cycle_count;
    bot.reference_high = prior.reference_high;
    bot.t1_anchor_price = prior.t1_anchor_price;
    bot.anchor_mode = prior.anchor_mode;
    bot.buy_drops_pct = std::move(prior.buy_drops_pct);
    bot.tranches = std::move(prior.tranches);
    bot.tp_tiers = std::move(prior.tp_tiers);
    bot.trailing_high_price = prior.trailing_high_price;
    bot.trailing_armed = false;
    for (auto& tr : bot.tranches) {
        if (tr.status == core::TrancheStatus::Filled || tr.status == core::TrancheStatus::Skipped) continue;
        relock_or_release_tranche(ctx, bot, tr, order.id, core::TrancheStatus::Waiting);
    }
    for (auto& tier : bot.tp_tiers) {
        if (tier.status == core::TierStatus::Filled || !open_tier_sell_orders(ctx, bot, tier.tier).empty()) continue;
        tier.status = core::TierStatus::Waiting;
        tier.staged_order_id.reset();
        tier.staged_at.reset();
        tier.pending_reprice = false;
    }
    ctx.db().delete_kv(key);
}

void remember_opening_position(EngineContext& ctx, const Order& o) {
    const auto key = seed_key(o);
    if (ctx.db().get_kv(key)) return;
    Position p;
    p.symbol = o.symbol;
    Scope scope = Scope::ManualSpot;
    const auto copy = [&](const auto& c, Shares qty) {
        p.shares = qty;
        p.pure_cost = held_gross(c);
        p.total_cost_basis = c.total_cost_basis;
        p.avg_cost = c.avg_cost;
    };
    if (o.bot_id && o.leg_type != storage::LegType::Spot) {
        if (o.leg_type == storage::LegType::CustomEtf) {
            scope = Scope::CustomEtf;
            if (const auto etf = ctx.db().get_custom_etf(*o.bot_id))
                if (const auto* c = constituent(etf->constituents, o.symbol)) copy(*c, c->shares);
        } else if (const auto bot = ctx.db().get_bot(*o.bot_id)) {
            scope = bot->custom_etf_id ? Scope::EtfBotConstituent : Scope::RegularBot;
            if (!bot->custom_etf_id) copy(*bot, bot->total_shares);
            else if (const auto* c = constituent(bot->etf_constituents, o.symbol)) copy(*c, c->shares);
        } else return;
    } else if (const auto pos = ctx.db().get_manual_position(o.symbol)) p = *pos;
    // An upgraded ledger with existing executions must not seed the same shares a second time.
    const bool seed = p.shares.is_positive() && ctx.db().list_owner_fills_chronological(
        o.symbol, o.bot_id, o.cycle_count, scope).empty();
    if (seed && scope == Scope::RegularBot && o.bot_id) {
        const auto bot = ctx.db().get_bot(*o.bot_id);
        if (bot && bot->classic_grid) {
            const auto basis = load_cg_lv_basis(ctx, *o.bot_id);
            Json levels = Json::array();
            for (const auto& lv : bot->classic_grid->levels) {
                const Money gross = basis.contains(lv.index) ? basis.at(lv.index) : notional_2dp(lv.entry_price, lv.holding_shares);
                levels.push_back(Json::array({lv.holding_shares.count(), gross.raw(), lv.entry_fee_usd.raw()}));
            }
            ctx.db().set_kv("levels:" + key, levels.dump(), ctx.now_iso());
        }
    }
    ctx.db().set_kv(key, seed ? storage::codec::dump_json(storage::codec::owner_ledger_json(p)) : "null", ctx.now_iso());
}

bool replay_spot(EngineContext& ctx, Order& o, const std::string& inserted_id, CorrectionCapture* correction) {
    if (o.bot_id && o.leg_type != storage::LegType::Spot) return false;
    auto rows = ctx.db().list_owner_fills_chronological(o.symbol, {}, {}, Scope::ManualSpot);
    if (rows.empty() || (!inserted_id.empty() && rows.back().fill_id == inserted_id)) return false;
    const auto seed = opening(ctx, o, Scope::ManualSpot, rows);
    const auto replay = calculate(seed, rows);
    const auto current = ctx.db().get_manual_position(o.symbol);
    Shares expected = current ? current->shares : Shares{};
    if (!inserted_id.empty()) {
        const auto f = std::find_if(rows.begin(), rows.end(), [&](const auto& row) { return row.fill_id == inserted_id; });
        if (f == rows.end()) throw UnreconstructiblePriceCorrRollback{};
        // A historical buy is replayed instead of applying it to current holdings.
        // A sale first books any excess and its cashflow, then restates owned proceeds.
        if (f->action == "BUY") expected = expected + f->delta_qty;
    }
    if (replay.pos.shares != expected) throw UnreconstructiblePriceCorrRollback{};
    if (expected.is_positive()) ctx.db().save_manual_position(replay.pos, ctx.now_iso());
    else ctx.db().delete_manual_position(o.symbol);
    if (correction) correction->held_gross_delta += held_gross(replay.pos) - (current ? held_gross(*current) : Money{});
    const bool reviewing = correction && correction->defer_cascade;
    const auto before = reviewing ? sale_rows(ctx, o.symbol) : SaleRows{};
    ctx.db().restate_manual_sales(replay.sales);
    if (reviewing && !before.empty()) {
        for (const auto& [id, text] : sale_rows(ctx, o.symbol)) {
            const auto old = before.find(id);
            if (old != before.end() && old->second != text)
                correction->restated_sales.push_back(Json{{"pre", old->second}, {"post", text}});
        }
    }
    for (const auto& [id, profit] : replay.realized) {
        auto sell = ctx.db().get_order_by_id(id);
        if (!sell || sell->action != core::Action::Sell || sell->symbol != o.symbol) throw UnreconstructiblePriceCorrRollback{};
        if (id == o.id) o.booked_realized_profit_usd = profit;
        if (sell->booked_realized_profit_usd == profit) continue;
        if (reviewing && o.action == core::Action::Buy)
            correction->affected_sell_orders.emplace_back(id, sell->booked_realized_profit_usd,
                sell->booked_skimmed_profit_usd, profit, sell->booked_skimmed_profit_usd);
        sell->booked_realized_profit_usd = profit;
        ctx.db().save_order(*sell);
    }
    return true;
}

Money restore_spot_sales(EngineContext& ctx, const Order& order, const Json& changes) {
    if (changes.empty()) return {};
    const auto current = sale_rows(ctx, order.symbol);
    std::vector<storage::ManualRealizedPnl> restore;
    std::set<std::string> ids;
    Money delta;
    for (const auto& change : changes) {
        const auto prior = storage::codec::decode_manual_pnl(storage::codec::parse_json(change.at("pre").get<std::string>()));
        const auto text = change.at("post").get<std::string>();
        const auto post = storage::codec::decode_manual_pnl(storage::codec::parse_json(text));
        if (!ids.insert(prior.id).second || prior.id != post.id || prior.symbol != order.symbol ||
            post.symbol != order.symbol || prior.order_id != post.order_id || prior.shares_sold != post.shares_sold ||
            !current.contains(prior.id) || current.at(prior.id) != text)
            throw EngineError("人工核對後的現股賣出明細已變動，無法沖銷。");
        delta += post.realized_pnl_usd - prior.realized_pnl_usd;
        restore.push_back(prior);
    }
    ctx.db().restate_manual_sales(restore);
    return delta;
}

namespace {
// Replay ClassicGrid per level. Principal and entry fees have independent
// rounding and each recorded sale allocation must still be possible.
Replay replay_levels(EngineContext& ctx, const Order& o, storage::BotConfig& bot, Rows& rows) {
    if (!bot.classic_grid) throw UnreconstructiblePriceCorrRollback{};
    const auto edit = load_cg_edit_checkpoint(ctx, bot.id, o.cycle_count);
    if (edit) {
        // The saved levels replace the entire prefix. A corrected order or
        // execution sequence straddling the edit cannot use those levels.
        const auto post = std::find_if(rows.begin(), rows.end(), [&](const auto& f) { return f.rowid > edit->cutoff_rowid; });
        if (post == rows.end() || std::any_of(rows.begin(), post, [&](const auto& f) { return f.order_id == o.id; }) ||
            std::any_of(post, rows.end(), [&](const auto& f) { return f.rowid <= edit->cutoff_rowid; }))
            throw UnreconstructiblePriceCorrRollback{};
        rows.erase(rows.begin(), post);
    }
    auto& grid = *bot.classic_grid;
    const auto seed = edit ? Json::array() : Json::parse(ctx.db().get_kv("levels:" + seed_key(o)).value_or("[]"), nullptr, false);
    if (!seed.is_array() || (!seed.empty() && seed.size() != grid.levels.size())) throw UnreconstructiblePriceCorrRollback{};
    std::map<std::string, Money> sold;
    std::map<std::string, Shares> allocated;
    std::map<std::int64_t, Money> basis;
    Replay replay;
    auto& pos = replay.pos;
    pos.pure_cost = Money{};
    for (std::size_t i = 0; i < grid.levels.size(); ++i) {
        auto& lv = grid.levels[i];
        if (lv.index != static_cast<std::int64_t>(i)) throw UnreconstructiblePriceCorrRollback{};
        Shares held;
        Money gross, fee;
        if (!seed.empty()) {
            const auto& data = seed.at(i);
            if (!data.is_array() || data.size() != 3) throw UnreconstructiblePriceCorrRollback{};
            held = Shares::of(data.at(0).get<std::int64_t>());
            gross = Money::from_raw(data.at(1).get<std::int64_t>());
            fee = Money::from_raw(data.at(2).get<std::int64_t>());
        }
        auto level = rows;
        if (const auto start = filter_cg_level_fills(ctx, o, lv.index, level)) {
            held = Shares::of(start->shares);
            gross = start->basis;
            fee = start->fee;
        }
        for (const auto& f : level) {
            allocated[f.fill_id] = allocated[f.fill_id] + f.delta_qty;
            if (f.action == "BUY") {
                gross += f.notional_usd;
                fee += f.fee_usd;
                held = held + f.delta_qty;
            } else {
                if (f.action != "SELL" || f.delta_qty > held || !held.is_positive()) throw UnreconstructiblePriceCorrRollback{};
                const auto g = mul_frac_2dp(gross, f.delta_qty.count(), held.count());
                const auto fees = mul_frac_2dp(fee, f.delta_qty.count(), held.count());
                sold[f.fill_id] += g + fees;
                held = held - f.delta_qty;
                gross -= g;
                fee -= fees;
            }
        }
        if (held != lv.holding_shares) throw UnreconstructiblePriceCorrRollback{};
        lv.entry_price = held.is_positive() ? per_share_2dp(gross, held.count()) : Px{};
        lv.entry_fee_usd = fee;
        basis[lv.index] = gross;
        pos.shares = pos.shares + held;
        *pos.pure_cost += gross;
        pos.total_cost_basis += gross + fee;
    }
    for (const auto& f : rows) {
        if (allocated[f.fill_id] != f.reported_qty) throw UnreconstructiblePriceCorrRollback{};
        if (f.action == "SELL") {
            const auto profit = f.notional_usd - f.fee_usd - sold.at(f.fill_id);
            replay.realized[f.order_id] += profit;
            replay.sales.push_back({"mpnl-" + f.fill_id, f.order_id, o.symbol, f.delta_qty,
                per_share_2dp(sold.at(f.fill_id), f.delta_qty.count()), f.fill_price,
                f.notional_usd, f.fee_usd, profit, f.created_at});
        }
    }
    if (pos.shares.is_positive()) pos.avg_cost = per_share_2dp(*pos.pure_cost, pos.shares.count());
    save_cg_lv_basis(ctx, bot.id, basis);
    return replay;
}

// Only rewrite the new, still uncommitted sale. Older exits retain their audit
// trail and any change to their profit is posted as a separate adjustment.
void restate_inserted_sale(EngineContext& ctx, const Order& o, const Replay& replay, const std::string& inserted,
                           FillResult& result, std::int64_t start, Money& profit, Money& skim, Money added_skim) {
    const auto sale = std::find_if(replay.sales.begin(), replay.sales.end(), [&](const auto& row) {
        return row.id == "mpnl-" + inserted;
    });
    auto entries = ctx.db().list_ledger_after_rowid(start);
    if (sale == replay.sales.end() || entries.size() != 1 || entries.front().bot_id != o.bot_id ||
        entries.front().shares_sold != sale->shares_sold) throw UnreconstructiblePriceCorrRollback{};
    auto& cf = entries.front();
    profit -= sale->realized_pnl_usd - cf.realized_profit_usd;
    skim -= added_skim;
    cf.avg_cost = sale->avg_cost;
    cf.created_at = sale->created_at;
    cf.realized_profit_usd = sale->realized_pnl_usd;
    cf.profit_skimmed_usd += added_skim;
    cf.profit_compounded_usd = (o.leg_type == storage::LegType::CustomEtf ? cf.realized_profit_usd :
        max_money(cf.realized_profit_usd, Money{})) - cf.profit_skimmed_usd;
    cf.principal_returned_usd = cf.gross_proceeds_usd - cf.fee_usd - cf.profit_compounded_usd - cf.profit_skimmed_usd;
    const auto data = storage::codec::encode_cashflow(cf);
    ctx.db().db().prepare("UPDATE cashflow_ledger SET data=?,created_at=? WHERE id=? AND rowid>?")
        .bind_text(1, storage::codec::dump_json(data)).bind_text(2, cf.created_at).bind_text(3, cf.id).bind(4, start).run();
    if (ctx.db().db().changes() != 1) throw UnreconstructiblePriceCorrRollback{};
    if (result.event.payload.contains("ledger")) result.event.payload["ledger"] = data;
    for (auto& alert : result.alerts) {
        if (alert.type != "custom_etf_order_filled") continue;
        alert.payload["order"] = order_json(o);
        alert.payload["realized_pnl_usd"] = money_json(cf.realized_profit_usd);
    }
}
}  // namespace

etf::ReopeningBuys etf::detach_reopening_buys(EngineContext& ctx, storage::BotConfig& bot,
                                               const Order& sale, const FillDelta& d) {
    if (!d.check_chronology || !bot.auto_reset_cycle || bot.strategy_type != storage::StrategyType::WideGrid ||
        sale.cycle_count != bot.cycle_count || bot.total_shares <= d.qty) return {};
    const auto all = ctx.db().list_owner_fills_chronological(sale.symbol, bot.id, sale.cycle_count, Scope::RegularBot);
    const auto close = std::find_if(all.begin(), all.end(), [&](const auto& f) { return f.fill_id == d.fill_id; });
    if (close == all.end() || close + 1 == all.end()) return {};
    Shares later;
    for (auto it = close + 1; it != all.end(); ++it) {
        if (it->action != "BUY") return {};
        later = later + it->delta_qty;
    }
    if (later + d.qty != bot.total_shares) return {};
    const auto when = core::parse_iso8601_utc_ms(close->created_at, core::NaiveTz::Utc);
    if (!when || close->reported_qty != d.qty || close->delta_qty != d.qty ||
        ctx.db().get_kv("unverified_fill_time:" + sale.id) ||
        ctx.db().get_kv("bot_transfer_ckpt:" + bot.id + ":" + std::to_string(bot.cycle_count)))
        throw UnreconstructiblePriceCorrRollback{};

    std::map<std::string, Order> orders;
    std::set<std::string> symbols;
    std::map<std::string, Rows> prefix;
    std::map<std::string, Shares> reopened;
    std::map<std::string, Money> basis, fees;
    ReopeningBuys buys;
    for (auto it = all.begin(); it != all.end(); ++it) {
        if (!orders.contains(it->order_id)) {
            const auto record = ctx.db().get_order_by_id(it->order_id);
            if (!record || record->cycle_count != sale.cycle_count || record->bot_id != sale.bot_id ||
                !booked_fills_match(*record, ctx.db().list_order_fills(record->id))) throw UnreconstructiblePriceCorrRollback{};
            orders.emplace(it->order_id, *record);
        }
        const auto& order = orders.at(it->order_id);
        const auto& sym = order.symbol;
        symbols.insert(sym);
        if (!constituent(bot.etf_constituents, sym) || it->reported_qty != it->delta_qty || !it->delta_qty.is_positive())
            throw UnreconstructiblePriceCorrRollback{};
        if (it <= close) {
            if (it != close) prefix[sym].push_back(*it);
            continue;
        }
        const auto time = core::parse_iso8601_utc_ms(it->created_at, core::NaiveTz::Utc);
        if (!time || *time <= *when || order.tentative_fill_price || order.action != core::Action::Buy ||
            ctx.db().get_kv("unverified_fill_time:" + order.id) ||
            std::any_of(all.begin(), close + 1, [&](const auto& f) { return f.order_id == order.id; }))
            throw UnreconstructiblePriceCorrRollback{};
        reopened[sym] = reopened[sym] + it->delta_qty;
        basis[sym] += it->notional_usd + it->fee_usd;
        fees[sym] += it->fee_usd;
        buys.emplace_back(order, FillDelta{it->delta_qty, it->fill_price, it->notional_usd, it->fee_usd,
                                          it->cum_filled_qty == order.quantity, it->fill_id, false});
    }
    // A single-symbol history retains the existing conservative cycle guard.
    if (symbols.size() < 2) throw UnreconstructiblePriceCorrRollback{};
    for (auto& c : bot.etf_constituents) {
        auto source = sale;
        source.symbol = c.symbol;
        auto& rows = prefix[c.symbol];
        const auto seed = opening(ctx, source, Scope::EtfBotConstituent, rows);
        const auto old = calculate(seed, rows, true).pos;
        const Shares expected = c.symbol == sale.symbol ? d.qty : Shares{};
        if (old.shares != expected || old.shares + reopened[c.symbol] != c.shares ||
            old.total_cost_basis + basis[c.symbol] != c.total_cost_basis || c.fees_paid_usd < fees[c.symbol])
            throw UnreconstructiblePriceCorrRollback{};
        c.shares = old.shares;
        c.avg_cost = old.avg_cost;
        c.pure_cost = old.pure_cost;
        c.total_cost_basis = old.total_cost_basis;
        c.fees_paid_usd -= fees[c.symbol];
        bot.fees_paid_usd -= fees[c.symbol];
        bot.total_cost_basis -= basis[c.symbol];
    }
    bot.total_shares = d.qty;
    for (auto& [buy, delta] : buys) {
        if (!core::is_terminal(buy.status) && buy.quantity > buy.filled_quantity)
            remember_cycle_cancel(ctx, bot.id, buy.id);
        buy.cycle_count = bot.cycle_count + 1;
        ctx.db().save_order(buy);
        ctx.db().set_kv(seed_key(buy), "null", ctx.now_iso());
    }
    return buys;
}

void replay_owner(EngineContext& ctx, Order& o, const std::string& inserted_id, FillResult* result, std::int64_t ledger_start) {
    if (!o.bot_id || o.leg_type == storage::LegType::Spot) return;
    const bool custom = o.leg_type == storage::LegType::CustomEtf;
    auto bot = custom ? std::nullopt : ctx.db().get_bot(*o.bot_id);
    auto etf = custom ? ctx.db().get_custom_etf(*o.bot_id) : std::nullopt;
    if (!bot && !etf) return;
    const bool basket = bot && bot->custom_etf_id;
    if (basket && bot->auto_reset_cycle && bot->strategy_type == storage::StrategyType::WideGrid &&
        bot->cycle_count == o.cycle_count) {
        // RegularBot spans ALL constituents of this owner and cycle. Walk back
        // from the booked total so even imported opening holdings are included.
        // Check before the symbol-local fast path: only B may have traded after A.
        const auto all = ctx.db().list_owner_fills_chronological(o.symbol, o.bot_id, o.cycle_count, Scope::RegularBot);
        Shares held = bot->total_shares;
        bool later_buy = false;
        for (auto it = all.rbegin(); it != all.rend(); ++it) {
            if (!it->delta_qty.is_positive()) continue;
            if (it->action == "BUY") {
                if (it->delta_qty > held) throw UnreconstructiblePriceCorrRollback{};
                held = held - it->delta_qty;
                later_buy = true;
            } else if (it->action == "SELL") {
                if (later_buy && !held.is_positive()) throw UnreconstructiblePriceCorrRollback{};
                held = held + it->delta_qty;
            }
        }
    }
    const auto scope = custom ? Scope::CustomEtf : basket ? Scope::EtfBotConstituent : Scope::RegularBot;
    auto rows = ctx.db().list_owner_fills_chronological(o.symbol, o.bot_id, o.cycle_count, scope);
    const auto late = std::find_if(rows.begin(), rows.end(), [&](const auto& f) { return f.fill_id == inserted_id; });
    if (!inserted_id.empty()) {
        if (late == rows.end()) throw UnreconstructiblePriceCorrRollback{};
        if (late + 1 == rows.end() || std::none_of(late, rows.end(), [](const auto& f) { return f.action == "SELL"; })) return;
        if (late->reported_qty != late->delta_qty) throw UnreconstructiblePriceCorrRollback{};
    }
    if (bot && (bot->cycle_count != o.cycle_count ||
        (o.action == core::Action::Sell && ctx.db().get_kv("bot_transfer_ckpt:" + bot->id + ":" + std::to_string(bot->cycle_count)))))
        throw UnreconstructiblePriceCorrRollback{};
    const bool grid = bot && bot->strategy_type == storage::StrategyType::ClassicGrid;
    auto* c = custom ? constituent(etf->constituents, o.symbol)
                     : basket ? constituent(bot->etf_constituents, o.symbol) : nullptr;
    if ((custom || basket) && !c) throw UnreconstructiblePriceCorrRollback{};
    const bool reset_on_flat = !basket && bot && bot->auto_reset_cycle && bot->strategy_type == storage::StrategyType::WideGrid;
    const auto seed = opening(ctx, o, scope, rows);
    const auto corrected = grid ? replay_levels(ctx, o, *bot, rows) : calculate(seed, rows, basket, reset_on_flat);
    BuyReplaySplit split;
    const auto initial_skim = o.booked_skimmed_profit_usd;
    for (const auto& [id, pnl] : corrected.realized) {
        const auto sale = ctx.db().get_order_by_id(id);
        if (!sale || sale->bot_id != o.bot_id || sale->symbol != o.symbol || sale->action != core::Action::Sell ||
            !booked_fills_match(*sale, ctx.db().list_order_fills(id))) throw UnreconstructiblePriceCorrRollback{};
        const auto diff = pnl - sale->booked_realized_profit_usd;
        if (grid && sale->leg_type == storage::LegType::TpTier && sale->leg_index >= 0)
            bot->classic_grid->realized_grid_profit_usd += diff;
        if (diff.is_zero()) continue;
        split.sell_order_deltas.emplace_back(id, diff);
        split.realized_pnl_diff += diff;
    }
    auto pools = ctx.pools();
    Money skim;
    if (custom || basket) {
        if (c->shares != corrected.pos.shares || c->total_cost_basis + split.realized_pnl_diff != corrected.pos.total_cost_basis)
            throw UnreconstructiblePriceCorrRollback{};
        c->total_cost_basis = corrected.pos.total_cost_basis;
        c->pure_cost = corrected.pos.pure_cost;
        c->avg_cost = corrected.pos.avg_cost;
        c->realized_pnl_usd += split.realized_pnl_diff;
        for (const auto& [id, diff] : split.sell_order_deltas) {
            auto sell = ctx.db().get_order_by_id(id).value();
            if (basket) {
                const auto delta = etf::basket_skim_delta(ctx, *bot, sell, diff, pools.skimmed_cash_pool_usd);
                sell.booked_skimmed_profit_usd += delta;
                pools.skimmed_cash_pool_usd += delta;
                bot->skimmed_profit_usd += delta;
                skim += delta;
            }
            sell.booked_realized_profit_usd += diff;
            ctx.db().save_order(sell);
        }
        if (custom) {
            etf->realized_pnl_usd += split.realized_pnl_diff;
            ctx.db().save_custom_etf(*etf, ctx.now_iso());
        } else {
            const auto prior = bot->total_cost_basis;
            bot->total_cost_basis += split.realized_pnl_diff;
            if (prior.is_positive()) bot->avg_cost = Px::from_raw(core::mul_div_or_throw(
                bot->avg_cost.raw(), bot->total_cost_basis.raw(), prior.raw(), core::Round::HalfEven));
            etf::rebuild_etf_tiers(*bot);
            etf::refresh_basket_status(ctx, *bot);
        }
    } else {
        if (bot->total_shares != corrected.pos.shares || bot->total_cost_basis + split.realized_pnl_diff != corrected.pos.total_cost_basis)
            throw UnreconstructiblePriceCorrRollback{};
        skim = apply_buy_replay_skim(ctx, *bot, pools, split, nullptr);
        bot->pure_cost = corrected.pos.pure_cost;
        bot->avg_cost = corrected.pos.avg_cost;
        bot->total_cost_basis = corrected.pos.total_cost_basis;
        if (bot->strategy_type == storage::StrategyType::WideGrid) refresh_tp_tiers(ctx, *bot);
    }
    if (bot) {
        bot->realized_profit_usd += split.realized_pnl_diff;
        ctx.db().save_bot(*bot, ctx.now_iso());
    }
    pools.broker_cash_usd -= skim;
    if (!skim.is_zero()) ctx.save_pools(pools);
    if (o.action == core::Action::Sell) o = ctx.db().get_order_by_id(o.id).value();
    if (result) {
        result->broker_cash = pools.broker_cash_usd;
        result->event.payload["order"] = order_json(o);
        if (bot) result->event.payload["bot"] = bot_json(*bot);
        if (result->event.payload.contains("broker_cash_usd")) result->event.payload["broker_cash_usd"] = money_json(result->broker_cash);
        if (o.action == core::Action::Sell)
            restate_inserted_sale(ctx, o, corrected, inserted_id, *result, ledger_start, split.realized_pnl_diff, skim,
                                  o.booked_skimmed_profit_usd - initial_skim);
    }
    if (!split.realized_pnl_diff.is_zero() || !skim.is_zero()) {
        storage::CashflowEntry cf;
        cf.id = new_id("cf-", 8);
        cf.bot_id = *o.bot_id;
        cf.bot_name = bot ? bot->name : etf->name;
        cf.symbol = o.symbol;
        cf.cycle_count = o.cycle_count.value_or(1);
        cf.tier_label = "依成交時間重算賣出成本";
        cf.created_at = ctx.now_iso();
        cf.realized_profit_usd = split.realized_pnl_diff;
        cf.principal_returned_usd = -split.realized_pnl_diff;
        cf.profit_skimmed_usd = skim;
        cf.profit_compounded_usd = split.realized_pnl_diff - skim;
        ctx.db().save_ledger_entry(cf);
    }
}

}  // namespace gt::engine
