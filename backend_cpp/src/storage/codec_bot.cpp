// GridTrader route C - bot model codecs (see codec_bot.hpp).  Field order = backend/models.py declaration order.
#include "storage/owner_ledger.hpp"
#include "storage/codec_bot.hpp"

#include "storage/codec_etf.hpp"

namespace gt::storage::codec {
namespace {

template <class T, class F>
std::vector<T> list_of(const Reader& r, const char* key, F&& decode) {
    const Json* v = r.raw(key);
    if (v == nullptr) return {};
    if (!v->is_array()) r.fail(key, "input should be a valid list");
    std::vector<T> out;
    std::size_t i = 0;
    for (const auto& e : *v) out.push_back(decode(e, r.ctx() + "." + key + "[" + std::to_string(i++) + "]"));
    return out;
}

template <class T, class F>
Json array_of(const std::vector<T>& v, F&& encode) {
    Json a = Json::array();
    for (const auto& x : v) a.push_back(encode(x));
    return a;
}

}  // namespace

EtfBasketLeg decode_basket_leg(const Json& j, const std::string& ctx) {
    const Reader r(j, ctx);
    EtfBasketLeg l;
    l.symbol = r.str("symbol");
    l.name_zh = r.str("name_zh", "");
    l.target_weight_pct = r.dec<Ratio>("target_weight_pct", Ratio{});
    l.est_price = r.dec<Px>("est_price", Px{});
    l.est_cost_usd = r.dec<Money>("est_cost_usd", Money{});
    l.planned_shares = r.shares("planned_shares", 0);
    l.filled_shares = r.shares("filled_shares", 0);
    l.filled_value_usd = r.dec<Money>("filled_value_usd", Money{});
    l.attempts = r.integer("attempts", 0);
    l.last_error = r.str("last_error", "");
    l.halt_reason = r.str("halt_reason", "");
    l.user_hold_date = r.opt_str("user_hold_date");
    return l;
}

Json encode_basket_leg(const EtfBasketLeg& l) {
    Writer w;
    w.str("symbol", l.symbol).str("name_zh", l.name_zh).dec("target_weight_pct", l.target_weight_pct);
    w.dec("est_price", l.est_price).dec("est_cost_usd", l.est_cost_usd).shares("planned_shares", l.planned_shares);
    w.shares("filled_shares", l.filled_shares).dec("filled_value_usd", l.filled_value_usd);
    w.integer("attempts", l.attempts).str("last_error", l.last_error).str("halt_reason", l.halt_reason);
    w.opt_str("user_hold_date", l.user_hold_date);
    return w.take();
}

TrancheState decode_tranche(const Json& j, const std::string& ctx) {
    const Reader r(j, ctx);
    TrancheState t;
    t.index = r.integer("index");
    t.weight_pct = r.dec<Ratio>("weight_pct");
    t.drop_pct = r.dec<Ratio>("drop_pct");
    t.trigger_price = r.dec<Px>("trigger_price");
    t.allocated_usd = r.dec<Money>("allocated_usd");
    t.planned_shares = r.shares("planned_shares");
    t.filled_shares = r.shares("filled_shares", 0);
    t.fill_price = r.opt_dec<Px>("fill_price");
    t.filled_at = r.opt_str("filled_at");
    t.staged_order_id = r.opt_str("staged_order_id");
    t.staged_at = r.opt_str("staged_at");
    t.distance_pct = r.opt_dec<Ratio>("distance_pct");
    t.user_hold_date = r.opt_str("user_hold_date");
    t.immediate_cap_pct = r.opt_dec<Ratio>("immediate_cap_pct");
    t.immediate_anchor_price = r.opt_dec<Px>("immediate_anchor_price");
    t.immediate_anchor_date = r.opt_str("immediate_anchor_date");
    t.etf_legs = list_of<EtfBasketLeg>(r, "etf_legs", decode_basket_leg);
    t.etf_basket_id = r.opt_str("etf_basket_id");
    t.etf_fired_date = r.opt_str("etf_fired_date");
    t.etf_fired_nav = r.opt_dec<Px>("etf_fired_nav");
    t.status = r.en<core::TrancheStatus>("status", core::TrancheStatus::Waiting);
    return t;
}

Json encode_tranche(const TrancheState& t) {
    Writer w;
    w.integer("index", t.index).dec("weight_pct", t.weight_pct).dec("drop_pct", t.drop_pct);
    w.dec("trigger_price", t.trigger_price).dec("allocated_usd", t.allocated_usd);
    w.shares("planned_shares", t.planned_shares).shares("filled_shares", t.filled_shares);
    w.opt_dec("fill_price", t.fill_price).opt_str("filled_at", t.filled_at);
    w.opt_str("staged_order_id", t.staged_order_id).opt_str("staged_at", t.staged_at);
    w.opt_dec("distance_pct", t.distance_pct).opt_str("user_hold_date", t.user_hold_date);
    w.opt_dec("immediate_cap_pct", t.immediate_cap_pct).opt_dec("immediate_anchor_price", t.immediate_anchor_price);
    w.opt_str("immediate_anchor_date", t.immediate_anchor_date);
    w.value("etf_legs", array_of(t.etf_legs, encode_basket_leg));
    w.opt_str("etf_basket_id", t.etf_basket_id).opt_str("etf_fired_date", t.etf_fired_date);
    w.opt_dec("etf_fired_nav", t.etf_fired_nav).en("status", t.status);
    return w.take();
}

TakeProfitTierState decode_tier(const Json& j, const std::string& ctx) {
    const Reader r(j, ctx);
    TakeProfitTierState t;
    t.tier = r.integer("tier");
    t.label = r.str("label");
    t.target_profit_pct = r.opt_dec<Ratio>("target_profit_pct");
    t.trailing_drop_pct = r.opt_dec<Ratio>("trailing_drop_pct");
    t.sell_ratio_pct = r.dec<Ratio>("sell_ratio_pct");
    t.planned_shares = r.shares("planned_shares", 0);
    t.target_price = r.opt_dec<Px>("target_price");
    t.filled_shares = r.shares("filled_shares", 0);
    t.fill_price = r.opt_dec<Px>("fill_price");
    t.filled_at = r.opt_str("filled_at");
    t.staged_order_id = r.opt_str("staged_order_id");
    t.staged_at = r.opt_str("staged_at");
    t.distance_pct = r.opt_dec<Ratio>("distance_pct");
    t.reprice_attempts = r.integer("reprice_attempts", 0);
    t.reprice_anchor_price = r.opt_dec<Px>("reprice_anchor_price");
    t.pending_reprice = r.boolean("pending_reprice", false);
    t.reprice_et_date = r.opt_str("reprice_et_date");
    t.reprice_cooldown_until = r.opt_str("reprice_cooldown_until");
    t.user_hold_date = r.opt_str("user_hold_date");
    t.exit_active = r.boolean("exit_active", false);
    t.etf_legs = list_of<EtfBasketLeg>(r, "etf_legs", decode_basket_leg);
    t.etf_basket_id = r.opt_str("etf_basket_id");
    t.etf_fired_date = r.opt_str("etf_fired_date");
    t.etf_fired_nav = r.opt_dec<Px>("etf_fired_nav");
    t.status = r.en<core::TierStatus>("status", core::TierStatus::Waiting);
    return t;
}

Json encode_tier(const TakeProfitTierState& t) {
    Writer w;
    w.integer("tier", t.tier).str("label", t.label).opt_dec("target_profit_pct", t.target_profit_pct);
    w.opt_dec("trailing_drop_pct", t.trailing_drop_pct).dec("sell_ratio_pct", t.sell_ratio_pct);
    w.shares("planned_shares", t.planned_shares).opt_dec("target_price", t.target_price);
    w.shares("filled_shares", t.filled_shares).opt_dec("fill_price", t.fill_price).opt_str("filled_at", t.filled_at);
    w.opt_str("staged_order_id", t.staged_order_id).opt_str("staged_at", t.staged_at);
    w.opt_dec("distance_pct", t.distance_pct).integer("reprice_attempts", t.reprice_attempts);
    w.opt_dec("reprice_anchor_price", t.reprice_anchor_price).boolean("pending_reprice", t.pending_reprice);
    w.opt_str("reprice_et_date", t.reprice_et_date).opt_str("reprice_cooldown_until", t.reprice_cooldown_until);
    w.opt_str("user_hold_date", t.user_hold_date).boolean("exit_active", t.exit_active);
    w.value("etf_legs", array_of(t.etf_legs, encode_basket_leg));
    w.opt_str("etf_basket_id", t.etf_basket_id).opt_str("etf_fired_date", t.etf_fired_date);
    w.opt_dec("etf_fired_nav", t.etf_fired_nav).en("status", t.status);
    return w.take();
}

ClassicGridLevel decode_classic_grid_level(const Json& j, const std::string& ctx) {
    const Reader r(j, ctx);
    ClassicGridLevel l;
    l.index = r.integer("index");
    l.buy_price = r.dec<Px>("buy_price");
    l.sell_price = r.dec<Px>("sell_price");
    l.holding_shares = r.shares("holding_shares", 0);
    l.entry_price = r.dec<Px>("entry_price", Px{});
    l.entry_fee_usd = r.dec<Money>("entry_fee_usd", Money{});
    l.active_buy_order_id = r.opt_str("active_buy_order_id");
    l.active_sell_order_id = r.opt_str("active_sell_order_id");
    l.completed_cycles = r.integer("completed_cycles", 0);
    if (l.index < 0) r.fail("index", "must be >= 0");
    if (!l.buy_price.is_positive()) r.fail("buy_price", "must be > 0");
    if (l.sell_price <= l.buy_price) r.fail("sell_price", "must be > buy_price");
    if (l.holding_shares.count() < 0) r.fail("holding_shares", "must be >= 0");
    if (l.entry_price.is_negative()) r.fail("entry_price", "must be >= 0");
    if (l.entry_fee_usd.is_negative()) r.fail("entry_fee_usd", "must be >= 0");
    if (l.completed_cycles < 0) r.fail("completed_cycles", "must be >= 0");
    return l;
}

Json encode_classic_grid_level(const ClassicGridLevel& l) {
    Writer w;
    w.integer("index", l.index).dec("buy_price", l.buy_price).dec("sell_price", l.sell_price);
    w.shares("holding_shares", l.holding_shares).dec("entry_price", l.entry_price).dec("entry_fee_usd", l.entry_fee_usd);
    w.opt_str("active_buy_order_id", l.active_buy_order_id).opt_str("active_sell_order_id", l.active_sell_order_id);
    w.integer("completed_cycles", l.completed_cycles);
    return w.take();
}

ClassicGridConfig decode_classic_grid(const Json& j, const std::string& ctx) {
    const Reader r(j, ctx);
    ClassicGridConfig g;
    g.lower_price = r.dec<Px>("lower_price");
    g.upper_price = r.dec<Px>("upper_price");
    g.grid_count = r.integer("grid_count");
    g.grid_mode = r.en<ClassicGridMode>("grid_mode", ClassicGridMode::Arithmetic);
    g.trigger_price = r.opt_dec<Px>("trigger_price");
    g.trigger_direction_down = r.boolean("trigger_direction_down", true);
    g.trigger_activated = r.boolean("trigger_activated", true);
    g.take_profit_price = r.opt_dec<Px>("take_profit_price");
    g.stop_loss_price = r.opt_dec<Px>("stop_loss_price");
    g.initial_buy_enabled = r.boolean("initial_buy_enabled", true);
    g.initial_buy_done = r.boolean("initial_buy_done", false);
    g.trailing_up_enabled = r.boolean("trailing_up_enabled", false);
    g.trailing_up_cap_price = r.opt_dec<Px>("trailing_up_cap_price");
    g.trailing_up_count = r.integer("trailing_up_count", 0);
    g.per_grid_shares = r.shares("per_grid_shares");
    if (r.raw("grid_prices") == nullptr) r.fail("grid_prices", "field required");
    g.grid_prices = r.dec_list<Px>("grid_prices", {});
    g.levels = list_of<ClassicGridLevel>(r, "levels", decode_classic_grid_level);
    g.realized_grid_profit_usd = r.dec<Money>("realized_grid_profit_usd", Money{});
    g.extracted_profit_usd = r.dec<Money>("extracted_profit_usd", Money{});
    g.completed_arbitrage_count = r.integer("completed_arbitrage_count", 0);
    g.exit_active = r.boolean("exit_active", false);
    g.exit_reason = r.str("exit_reason", "");
    if (!g.lower_price.is_positive()) r.fail("lower_price", "must be > 0");
    if (g.upper_price <= g.lower_price) r.fail("upper_price", "must be > lower_price");
    if (g.grid_count < 2 || g.grid_count > 60) r.fail("grid_count", "must be in [2, 60]");
    if (!g.per_grid_shares.is_positive()) r.fail("per_grid_shares", "must be > 0");
    if (g.grid_prices.size() != static_cast<std::size_t>(g.grid_count + 1)) {
        r.fail("grid_prices", "size must equal grid_count + 1");
    }
    for (std::size_t i = 0; i < g.grid_prices.size(); ++i) {
        if (!g.grid_prices[i].is_positive()) r.fail("grid_prices", "must be > 0");
        if (i > 0 && g.grid_prices[i] <= g.grid_prices[i - 1]) r.fail("grid_prices", "must be strictly increasing");
    }
    if (g.levels.size() != static_cast<std::size_t>(g.grid_count)) {
        r.fail("levels", "size must equal grid_count");
    }
    for (std::size_t i = 0; i < g.levels.size(); ++i) {
        if (g.levels[i].index != static_cast<std::int64_t>(i)) r.fail("levels", "level index must match position");
    }
    if (g.extracted_profit_usd.is_negative()) r.fail("extracted_profit_usd", "must be >= 0");
    if (g.completed_arbitrage_count < 0) r.fail("completed_arbitrage_count", "must be >= 0");
    if (g.trailing_up_count < 0) r.fail("trailing_up_count", "must be >= 0");
    return g;
}

Json encode_classic_grid(const ClassicGridConfig& g) {
    Writer w;
    w.dec("lower_price", g.lower_price).dec("upper_price", g.upper_price).integer("grid_count", g.grid_count);
    w.en("grid_mode", g.grid_mode).opt_dec("trigger_price", g.trigger_price);
    w.boolean("trigger_direction_down", g.trigger_direction_down).boolean("trigger_activated", g.trigger_activated);
    w.opt_dec("take_profit_price", g.take_profit_price).opt_dec("stop_loss_price", g.stop_loss_price);
    w.boolean("initial_buy_enabled", g.initial_buy_enabled).boolean("initial_buy_done", g.initial_buy_done);
    w.boolean("trailing_up_enabled", g.trailing_up_enabled)
        .opt_dec("trailing_up_cap_price", g.trailing_up_cap_price)
        .integer("trailing_up_count", g.trailing_up_count)
        .shares("per_grid_shares", g.per_grid_shares);
    w.dec_list("grid_prices", g.grid_prices).value("levels", array_of(g.levels, encode_classic_grid_level));
    w.dec("realized_grid_profit_usd", g.realized_grid_profit_usd).dec("extracted_profit_usd", g.extracted_profit_usd);
    const Money withdrawable = g.realized_grid_profit_usd > g.extracted_profit_usd
                                   ? g.realized_grid_profit_usd - g.extracted_profit_usd
                                   : Money{};
    w.dec("withdrawable_grid_profit_usd", withdrawable);
    w.integer("completed_arbitrage_count", g.completed_arbitrage_count);
    w.boolean("exit_active", g.exit_active);
    if (!g.exit_reason.empty()) w.str("exit_reason", g.exit_reason);
    return w.take();
}

BotConfig decode_bot(const Json& j) {
    const Reader r(j, "BotConfig");
    BotConfig b;
    b.id = r.str("id");
    b.name = r.str("name");
    b.symbol = r.str("symbol");
    b.strategy_type = r.en<StrategyType>("strategy_type", StrategyType::WideGrid);
    // _upgrade_legacy_execution_mode (mode="before"): pre-Phase-13 'semi_auto' rows load as 'full_auto'
    const Json* em = r.raw("execution_mode");
    if (em != nullptr && em->is_string() && em->get_ref<const std::string&>() == "semi_auto") {
        b.execution_mode = ExecutionMode::FullAuto;
    } else {
        b.execution_mode = r.en<ExecutionMode>("execution_mode", ExecutionMode::FullAuto);
    }
    b.anchor_mode = r.en<AnchorMode>("anchor_mode", AnchorMode::DeepDip);
    b.broker_mode = r.en<core::BrokerType>("broker_mode", core::BrokerType::Paper);
    b.status = r.en<core::BotStatus>("status", core::BotStatus::Monitoring);
    b.is_paused = r.boolean("is_paused", false);
    b.buy_paused = r.boolean("buy_paused", false);
    Bounds positive;
    positive.gt = 0.0;
    b.budget_usd = r.dec<Money>("budget_usd", positive);
    if (!b.budget_usd.is_positive()) r.fail("budget_usd", "rounds to 0 at 1e-4 precision (must stay > 0)");
    b.tranche_weights = r.dec_list<Ratio>("tranche_weights", b.tranche_weights);
    b.buy_drops_pct = r.dec_list<Ratio>("buy_drops_pct", b.buy_drops_pct);
    b.tp1_pct = r.dec<Ratio>("tp1_pct", b.tp1_pct);
    b.tp2_pct = r.dec<Ratio>("tp2_pct", b.tp2_pct);
    b.trailing_stop_pct = r.dec<Ratio>("trailing_stop_pct", b.trailing_stop_pct);
    b.skim_ratio_pct = r.dec<Ratio>("skim_ratio_pct", b.skim_ratio_pct);
    b.slippage_limit_pct = r.dec<Ratio>("slippage_limit_pct", b.slippage_limit_pct);
    b.auto_reset_cycle = r.boolean("auto_reset_cycle", true);
    b.reference_high = r.dec<Px>("reference_high", Px{});
    b.t1_anchor_price = r.opt_dec<Px>("t1_anchor_price");
    b.total_shares = r.shares("total_shares", 0);
    b.avg_cost = r.dec<Px>("avg_cost", Px{});
    b.total_cost_basis = r.dec<Money>("total_cost_basis", Money{});
    b.pure_cost = r.opt_dec<Money>("pure_cost");
    b.trailing_high_price = r.dec<Px>("trailing_high_price", Px{});
    b.trailing_armed = r.boolean("trailing_armed", false);
    b.cycle_count = r.integer("cycle_count", 1);
    b.realized_profit_usd = r.dec<Money>("realized_profit_usd", Money{});
    b.skimmed_profit_usd = r.dec<Money>("skimmed_profit_usd", Money{});
    b.fees_paid_usd = r.dec<Money>("fees_paid_usd", Money{});
    b.consecutive_rejects = r.integer("consecutive_rejects", 0);
    b.reject_backoff_until = r.opt_str("reject_backoff_until");
    b.last_reject_reason = r.str("last_reject_reason", "");
    b.last_reject_category = r.str("last_reject_category", "");
    b.sell_consecutive_rejects = r.integer("sell_consecutive_rejects", 0);
    b.sell_reject_backoff_until = r.opt_str("sell_reject_backoff_until");
    b.pause_reason = r.opt_str("pause_reason");
    b.auto_resume_at = r.opt_str("auto_resume_at");
    b.auto_recovery_attempts = r.integer("auto_recovery_attempts", 0);
    b.disposition_buy_hold = r.boolean("disposition_buy_hold", false);
    b.buy_pause_reason = r.opt_str("buy_pause_reason");
    b.corporate_action_note = r.str("corporate_action_note", "");
    b.tranches = list_of<TrancheState>(r, "tranches", decode_tranche);
    b.tp_tiers = list_of<TakeProfitTierState>(r, "tp_tiers", decode_tier);
    b.idempotency_key = r.opt_str("idempotency_key");
    b.custom_etf_id = r.opt_str("custom_etf_id");
    b.etf_constituents = list_of<EtfConstituent>(r, "etf_constituents", [](const Json& e, const std::string& c) {
        return decode_constituent(e, ConstituentKind::Bot, c);
    });
    if (const Json* cg = r.raw("classic_grid"); cg != nullptr && !cg->is_null()) {
        b.classic_grid = decode_classic_grid(*cg, "BotConfig.classic_grid");
    }
    if (b.strategy_type == StrategyType::ClassicGrid && !b.classic_grid) {
        r.fail("classic_grid", "ClassicGrid bot requires a valid classic_grid object");
    }
    b.created_at = r.str("created_at", "");
    b.updated_at = r.str("updated_at", "");
    // _unlock_legacy_approval_legs
    for (auto& tr : b.tranches) {
        if (tr.status == core::TrancheStatus::PendingApproval) tr.status = core::TrancheStatus::Waiting;
    }
    for (auto& tp : b.tp_tiers) {
        if (tp.status == core::TierStatus::PendingApproval) {
            tp.status = (tp.tier == 3 && b.trailing_armed) ? core::TierStatus::Armed : core::TierStatus::Waiting;
        }
    }
    // _sync_paused_flag
    if (b.status == core::BotStatus::Paused && !b.is_paused) {
        b.is_paused = true;
    } else if (b.is_paused && b.status != core::BotStatus::Paused) {
        b.status = core::BotStatus::Paused;
    }
    return b;
}

Json encode_bot(const BotConfig& b) {
    Writer w;
    w.str("id", b.id).str("name", b.name).str("symbol", b.symbol).en("strategy_type", b.strategy_type);
    w.en("execution_mode", b.execution_mode).en("anchor_mode", b.anchor_mode).en("broker_mode", b.broker_mode);
    w.en("status", b.status).boolean("is_paused", b.is_paused).boolean("buy_paused", b.buy_paused);
    w.dec("budget_usd", b.budget_usd).dec_list("tranche_weights", b.tranche_weights);
    w.dec_list("buy_drops_pct", b.buy_drops_pct).dec("tp1_pct", b.tp1_pct).dec("tp2_pct", b.tp2_pct);
    w.dec("trailing_stop_pct", b.trailing_stop_pct).dec("skim_ratio_pct", b.skim_ratio_pct);
    w.dec("slippage_limit_pct", b.slippage_limit_pct).boolean("auto_reset_cycle", b.auto_reset_cycle);
    w.dec("reference_high", b.reference_high).opt_dec("t1_anchor_price", b.t1_anchor_price);
    w.shares("total_shares", b.total_shares).dec("avg_cost", b.avg_cost).dec("total_cost_basis", b.total_cost_basis);
    w.dec("trailing_high_price", b.trailing_high_price).boolean("trailing_armed", b.trailing_armed);
    w.integer("cycle_count", b.cycle_count).dec("realized_profit_usd", b.realized_profit_usd);
    w.dec("skimmed_profit_usd", b.skimmed_profit_usd).dec("fees_paid_usd", b.fees_paid_usd);
    w.integer("consecutive_rejects", b.consecutive_rejects).opt_str("reject_backoff_until", b.reject_backoff_until);
    w.str("last_reject_reason", b.last_reject_reason).str("last_reject_category", b.last_reject_category);
    w.integer("sell_consecutive_rejects", b.sell_consecutive_rejects);
    w.opt_str("sell_reject_backoff_until", b.sell_reject_backoff_until).opt_str("pause_reason", b.pause_reason);
    w.opt_str("auto_resume_at", b.auto_resume_at).integer("auto_recovery_attempts", b.auto_recovery_attempts);
    w.boolean("disposition_buy_hold", b.disposition_buy_hold).opt_str("buy_pause_reason", b.buy_pause_reason);
    w.str("corporate_action_note", b.corporate_action_note);
    w.value("tranches", array_of(b.tranches, encode_tranche));
    w.value("tp_tiers", array_of(b.tp_tiers, encode_tier));
    w.opt_str("idempotency_key", b.idempotency_key).opt_str("custom_etf_id", b.custom_etf_id);
    w.value("etf_constituents", array_of(b.etf_constituents, encode_constituent));
    if (b.classic_grid) w.value("classic_grid", encode_classic_grid(*b.classic_grid));
    w.str("created_at", b.created_at).str("updated_at", b.updated_at);
    return w.take();
}

BotConfig bot_from_text(std::string_view text) { return decode_bot(parse_json(text)); }
std::string bot_to_text(const BotConfig& b) { return dump_json(owner_ledger_json(b)); }

}  // namespace gt::storage::codec
