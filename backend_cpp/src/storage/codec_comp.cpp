// GridTrader route C - compensation queue codec (see codec_comp.hpp).
#include "storage/codec_comp.hpp"

namespace gt::storage::codec {

QueuedCompensationOrder decode_comp(const Json& j) {
    const Reader r(j, "QueuedCompensationOrder");
    QueuedCompensationOrder c;
    c.id = r.str("id");
    c.source = r.en<CompSource>("source");
    c.bot_id = r.opt_str("bot_id");
    c.bot_name = r.opt_str("bot_name");
    c.symbol = r.str("symbol");
    c.action = r.en<core::Action>("action");
    c.order_type = r.en<OrderKind>("order_type", OrderKind::Lmt);
    c.leg_type = r.en<LegType>("leg_type");
    c.leg_index = r.integer("leg_index", 0);
    c.cycle_count = r.opt_int("cycle_count");
    c.etf_basket_id = r.opt_str("etf_basket_id");
    c.intent_id = r.opt_str("intent_id");
    c.intent_days_used = r.integer("intent_days_used", 0);
    c.intent_max_days = r.integer("intent_max_days", 0);
    c.intent_origin_date = r.opt_str("intent_origin_date");
    c.cap_mode = r.en<CapMode>("cap_mode", CapMode::Fixed);
    c.wait_code = r.str("wait_code", "");
    c.etf_trade_action = r.opt_en<EtfTradeAction>("etf_trade_action");
    c.custom_etf_id = r.opt_str("custom_etf_id");
    c.rolled_order_ids = r.str_list("rolled_order_ids");
    c.is_gap_fill = r.boolean("is_gap_fill", false);
    c.retry_count = r.integer("retry_count", 0);
    c.next_retry_at = r.opt_str("next_retry_at");
    c.is_trailing_stop = r.boolean("is_trailing_stop", false);
    c.quantity = r.shares("quantity");
    c.planned_exec_qty = r.opt_shares("planned_exec_qty");
    c.budget_cap_usd = r.dec<Money>("budget_cap_usd", Money{});
    c.basket_budget_usd = r.opt_dec<Money>("basket_budget_usd");
    c.original_trigger_price = r.dec<Px>("original_trigger_price");
    c.max_chase_pct = r.dec<Ratio>("max_chase_pct", c.max_chase_pct);
    c.max_drop_pct = r.dec<Ratio>("max_drop_pct", c.max_drop_pct);
    c.max_buy_limit_price = r.opt_dec<Px>("max_buy_limit_price");
    c.min_sell_floor_price = r.opt_dec<Px>("min_sell_floor_price");
    c.resting_limit_price = r.opt_dec<Px>("resting_limit_price");
    c.rested_during_real_rth = r.boolean("rested_during_real_rth", false);
    c.rested_et_date = r.opt_str("rested_et_date");
    c.cash_deferred = r.boolean("cash_deferred", false);
    c.slippage_limit_pct = r.dec<Ratio>("slippage_limit_pct", c.slippage_limit_pct);
    c.tif = r.en<TifType>("tif", TifType::Day);
    const Json* em = r.raw("execution_mode");
    if (em != nullptr && em->is_string() && em->get_ref<const std::string&>() == "semi_auto") {
        c.execution_mode = ExecutionMode::FullAuto;  // _upgrade_legacy_comp_execution_mode
    } else {
        c.execution_mode = r.en<ExecutionMode>("execution_mode", ExecutionMode::FullAuto);
    }
    c.reason = r.str("reason");
    c.note = r.str("note", "");
    c.queued_session = r.str("queued_session", c.queued_session);
    c.scheduled_open_tw = r.str("scheduled_open_tw", "");
    c.target_et_date = r.opt_str("target_et_date");
    c.status = r.en<core::CompStatus>("status", core::CompStatus::Queued);
    c.resolution_note = r.str("resolution_note", "");
    c.created_at = r.str("created_at", "");
    c.resolved_at = r.opt_str("resolved_at");
    return c;
}

Json encode_comp(const QueuedCompensationOrder& c) {
    Writer w;
    w.str("id", c.id).en("source", c.source).opt_str("bot_id", c.bot_id).opt_str("bot_name", c.bot_name);
    w.str("symbol", c.symbol).en("action", c.action).en("order_type", c.order_type).en("leg_type", c.leg_type);
    w.integer("leg_index", c.leg_index).opt_int("cycle_count", c.cycle_count).opt_str("etf_basket_id", c.etf_basket_id);
    w.opt_str("intent_id", c.intent_id).integer("intent_days_used", c.intent_days_used);
    w.integer("intent_max_days", c.intent_max_days).opt_str("intent_origin_date", c.intent_origin_date);
    w.en("cap_mode", c.cap_mode).str("wait_code", c.wait_code).opt_en("etf_trade_action", c.etf_trade_action);
    w.opt_str("custom_etf_id", c.custom_etf_id).str_list("rolled_order_ids", c.rolled_order_ids);
    w.boolean("is_gap_fill", c.is_gap_fill).integer("retry_count", c.retry_count);
    w.opt_str("next_retry_at", c.next_retry_at).boolean("is_trailing_stop", c.is_trailing_stop);
    w.shares("quantity", c.quantity).opt_shares("planned_exec_qty", c.planned_exec_qty);
    if (c.basket_budget_usd) w.dec("basket_budget_usd", *c.basket_budget_usd);
    w.dec("budget_cap_usd", c.budget_cap_usd).dec("original_trigger_price", c.original_trigger_price);
    w.dec("max_chase_pct", c.max_chase_pct).dec("max_drop_pct", c.max_drop_pct);
    w.opt_dec("max_buy_limit_price", c.max_buy_limit_price).opt_dec("min_sell_floor_price", c.min_sell_floor_price);
    w.opt_dec("resting_limit_price", c.resting_limit_price).boolean("rested_during_real_rth", c.rested_during_real_rth);
    w.opt_str("rested_et_date", c.rested_et_date).boolean("cash_deferred", c.cash_deferred);
    w.dec("slippage_limit_pct", c.slippage_limit_pct).en("tif", c.tif).en("execution_mode", c.execution_mode);
    w.str("reason", c.reason).str("note", c.note).str("queued_session", c.queued_session);
    w.str("scheduled_open_tw", c.scheduled_open_tw).opt_str("target_et_date", c.target_et_date);
    w.en("status", c.status).str("resolution_note", c.resolution_note).str("created_at", c.created_at);
    w.opt_str("resolved_at", c.resolved_at);
    return w.take();
}

QueuedCompensationOrder comp_from_text(std::string_view text) { return decode_comp(parse_json(text)); }
std::string comp_to_text(const QueuedCompensationOrder& c) { return dump_json(encode_comp(c)); }

}  // namespace gt::storage::codec
