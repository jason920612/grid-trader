// GridTrader route C - order / ledger / position / signal codecs (see codec_order.hpp).
#include "storage/codec_order.hpp"

namespace gt::storage::codec {

OrderRecord decode_order(const Json& j) {
    const Reader r(j, "OrderRecord");
    OrderRecord o;
    o.id = r.str("id");
    o.broker_order_id = r.str("broker_order_id");
    o.broker_type = r.en<core::BrokerType>("broker_type");
    o.bot_id = r.opt_str("bot_id");
    o.bot_name = r.opt_str("bot_name");
    o.leg_type = r.opt_en<LegType>("leg_type");
    o.leg_index = r.integer("leg_index", 0);
    o.cycle_count = r.opt_int("cycle_count");
    o.comp_id = r.opt_str("comp_id");
    o.etf_basket_id = r.opt_str("etf_basket_id");
    o.custom_etf_id = r.opt_str("custom_etf_id");
    o.idempotency_key = r.opt_str("idempotency_key");
    o.symbol = r.str("symbol");
    o.action = r.en<core::Action>("action");
    o.order_type = r.en<OrderKind>("order_type", OrderKind::Lmt);
    o.tif = r.en<TifType>("tif", TifType::Day);
    o.quantity = r.shares("quantity");
    o.filled_quantity = r.shares("filled_quantity", 0);
    o.cum_filled_value_usd = r.dec<Money>("cum_filled_value_usd", Money{});
    o.booked_fee_usd = r.dec<Money>("booked_fee_usd", Money{});
    o.booked_realized_profit_usd = r.dec<Money>("booked_realized_profit_usd", Money{});
    o.booked_skimmed_profit_usd = r.dec<Money>("booked_skimmed_profit_usd", Money{});
    o.limit_price = r.dec<Px>("limit_price");
    o.fill_price = r.opt_dec<Px>("fill_price");
    o.tentative_fill_price = r.boolean("tentative_fill_price", false);
    o.pricing_requires_deals = r.boolean("pricing_requires_deals", false);
    o.review_kind = r.str("review_kind", "");
    o.reject_category = r.opt_en<core::RejectCategory>("reject_category");
    o.fee_manually_verified = r.boolean("fee_manually_verified", false);
    o.legacy_without_fills = r.boolean("legacy_without_fills", false);
    o.manually_filled = r.boolean("manually_filled", false);
    o.manual_fill_reversed = r.boolean("manual_fill_reversed", false);
    o.manual_fill_snapshot_json = r.opt_str("manual_fill_snapshot_json");
    o.notional_usd = r.dec<Money>("notional_usd");
    o.fee_usd = r.dec<Money>("fee_usd");
    o.status = r.en<core::OrderStatus>("status");
    o.submitted_et_date = r.opt_str("submitted_et_date");
    o.effective_et_date = r.opt_str("effective_et_date");
    o.reprice_attempts = r.integer("reprice_attempts", 0);
    o.last_reprice_at = r.opt_str("last_reprice_at");
    o.mkt_reprice_requested = r.boolean("mkt_reprice_requested", false);
    o.mkt_reprice_done = r.boolean("mkt_reprice_done", false);
    o.mkt_reprice_anchor_price = r.opt_dec<Px>("mkt_reprice_anchor_price");
    o.cancel_attempts = r.integer("cancel_attempts", 0);
    o.last_cancel_error = r.opt_str("last_cancel_error");
    o.next_cancel_retry_at = r.opt_str("next_cancel_retry_at");
    o.last_cancel_alert_at = r.opt_str("last_cancel_alert_at");
    o.last_fractional_qty = r.opt_dec<Ratio>("last_fractional_qty");
    o.acknowledged_fractional_qty = r.opt_dec<Ratio>("acknowledged_fractional_qty");
    o.user_cancel_requested = r.boolean("user_cancel_requested", false);
    o.closure_cancel_date = r.opt_str("closure_cancel_date");
    o.intent_closure_rolled = r.opt_str("intent_closure_rolled");
    o.note = r.str("note", "");
    o.created_at = r.str("created_at");
    o.updated_at = r.opt_str("updated_at");
    return o;
}

Json encode_order(const OrderRecord& o) {
    Writer w;
    w.str("id", o.id).str("broker_order_id", o.broker_order_id).en("broker_type", o.broker_type);
    w.opt_str("bot_id", o.bot_id).opt_str("bot_name", o.bot_name).opt_en("leg_type", o.leg_type);
    w.integer("leg_index", o.leg_index).opt_int("cycle_count", o.cycle_count).opt_str("comp_id", o.comp_id);
    w.opt_str("etf_basket_id", o.etf_basket_id).opt_str("custom_etf_id", o.custom_etf_id);
    w.opt_str("idempotency_key", o.idempotency_key).str("symbol", o.symbol).en("action", o.action);
    w.en("order_type", o.order_type).en("tif", o.tif).shares("quantity", o.quantity);
    w.shares("filled_quantity", o.filled_quantity).dec("cum_filled_value_usd", o.cum_filled_value_usd);
    w.dec("booked_fee_usd", o.booked_fee_usd).dec("booked_realized_profit_usd", o.booked_realized_profit_usd);
    w.dec("booked_skimmed_profit_usd", o.booked_skimmed_profit_usd).dec("limit_price", o.limit_price);
    w.opt_dec("fill_price", o.fill_price).boolean("tentative_fill_price", o.tentative_fill_price);
    if (o.pricing_requires_deals) w.boolean("pricing_requires_deals", true);
    if (!o.review_kind.empty() && o.status == core::OrderStatus::NeedsReview) w.str("review_kind", o.review_kind);
    if (o.reject_category) w.en("reject_category", *o.reject_category);
    if (o.fee_manually_verified) w.boolean("fee_manually_verified", true);
    if (o.legacy_without_fills) w.boolean("legacy_without_fills", true);
    w.boolean("manually_filled", o.manually_filled).boolean("manual_fill_reversed", o.manual_fill_reversed);
    w.opt_str("manual_fill_snapshot_json", o.manual_fill_snapshot_json).dec("notional_usd", o.notional_usd);
    w.dec("fee_usd", o.fee_usd).en("status", o.status).opt_str("submitted_et_date", o.submitted_et_date);
    w.opt_str("effective_et_date", o.effective_et_date).integer("reprice_attempts", o.reprice_attempts);
    w.opt_str("last_reprice_at", o.last_reprice_at).boolean("mkt_reprice_requested", o.mkt_reprice_requested);
    w.boolean("mkt_reprice_done", o.mkt_reprice_done).opt_dec("mkt_reprice_anchor_price", o.mkt_reprice_anchor_price);
    w.integer("cancel_attempts", o.cancel_attempts);
    w.opt_str("last_cancel_error", o.last_cancel_error).opt_str("next_cancel_retry_at", o.next_cancel_retry_at);
    w.opt_str("last_cancel_alert_at", o.last_cancel_alert_at).opt_dec("last_fractional_qty", o.last_fractional_qty);
    w.opt_dec("acknowledged_fractional_qty", o.acknowledged_fractional_qty);
    w.boolean("user_cancel_requested", o.user_cancel_requested).opt_str("closure_cancel_date", o.closure_cancel_date);
    w.opt_str("intent_closure_rolled", o.intent_closure_rolled).str("note", o.note);
    w.str("created_at", o.created_at).opt_str("updated_at", o.updated_at);
    return w.take();
}

OrderRecord order_from_text(std::string_view text) { return decode_order(parse_json(text)); }
std::string order_to_text(const OrderRecord& o) { return dump_json(encode_order(o)); }

CashflowEntry decode_cashflow(const Json& j) {
    const Reader r(j, "CashflowEntry");
    CashflowEntry e;
    e.id = r.str("id");
    e.bot_id = r.str("bot_id");
    e.bot_name = r.str("bot_name");
    e.symbol = r.str("symbol");
    e.cycle_count = r.integer("cycle_count");
    e.tier_label = r.str("tier_label");
    e.shares_sold = r.shares("shares_sold");
    e.avg_cost = r.dec<Px>("avg_cost");
    e.sell_price = r.dec<Px>("sell_price");
    e.gross_proceeds_usd = r.dec<Money>("gross_proceeds_usd");
    e.fee_usd = r.dec<Money>("fee_usd");
    e.realized_profit_usd = r.dec<Money>("realized_profit_usd");
    e.principal_returned_usd = r.dec<Money>("principal_returned_usd");
    e.profit_skimmed_usd = r.dec<Money>("profit_skimmed_usd");
    e.profit_compounded_usd = r.dec<Money>("profit_compounded_usd");
    e.created_at = r.str("created_at");
    return e;
}

Json encode_cashflow(const CashflowEntry& e) {
    Writer w;
    w.str("id", e.id).str("bot_id", e.bot_id).str("bot_name", e.bot_name).str("symbol", e.symbol);
    w.integer("cycle_count", e.cycle_count).str("tier_label", e.tier_label).shares("shares_sold", e.shares_sold);
    w.dec("avg_cost", e.avg_cost).dec("sell_price", e.sell_price).dec("gross_proceeds_usd", e.gross_proceeds_usd);
    w.dec("fee_usd", e.fee_usd).dec("realized_profit_usd", e.realized_profit_usd);
    w.dec("principal_returned_usd", e.principal_returned_usd).dec("profit_skimmed_usd", e.profit_skimmed_usd);
    w.dec("profit_compounded_usd", e.profit_compounded_usd).str("created_at", e.created_at);
    return w.take();
}

ManualPosition decode_manual_position(const Json& j) {
    const Reader r(j, "ManualPosition");
    ManualPosition p;
    p.symbol = r.str("symbol");
    p.shares = r.shares("shares");
    p.avg_cost = r.dec<Px>("avg_cost");
    p.total_cost_basis = r.dec<Money>("total_cost_basis");
    p.pure_cost = r.opt_dec<Money>("pure_cost");
    p.realized_pnl_usd = r.dec<Money>("realized_pnl_usd", Money{});
    p.updated_at = r.str("updated_at", "");
    return p;
}

Json encode_manual_position(const ManualPosition& p) {
    Writer w;
    w.str("symbol", p.symbol).shares("shares", p.shares).dec("avg_cost", p.avg_cost);
    w.dec("total_cost_basis", p.total_cost_basis).dec("realized_pnl_usd", p.realized_pnl_usd);
    w.str("updated_at", p.updated_at);
    return w.take();
}

ManualRealizedPnl decode_manual_pnl(const Json& j) {
    const Reader r(j, "ManualRealizedPnLEntry");
    ManualRealizedPnl e;
    e.id = r.str("id");
    e.order_id = r.str("order_id");
    e.symbol = r.str("symbol");
    e.shares_sold = r.shares("shares_sold");
    e.avg_cost = r.dec<Px>("avg_cost");
    e.sell_price = r.dec<Px>("sell_price");
    e.gross_proceeds_usd = r.dec<Money>("gross_proceeds_usd");
    e.fee_usd = r.dec<Money>("fee_usd");
    e.realized_pnl_usd = r.dec<Money>("realized_pnl_usd");
    e.created_at = r.str("created_at");
    return e;
}

Json encode_manual_pnl(const ManualRealizedPnl& e) {
    Writer w;
    w.str("id", e.id).str("order_id", e.order_id).str("symbol", e.symbol).shares("shares_sold", e.shares_sold);
    w.dec("avg_cost", e.avg_cost).dec("sell_price", e.sell_price).dec("gross_proceeds_usd", e.gross_proceeds_usd);
    w.dec("fee_usd", e.fee_usd).dec("realized_pnl_usd", e.realized_pnl_usd).str("created_at", e.created_at);
    return w.take();
}

PendingSignal decode_signal(const Json& j) {
    const Reader r(j, "PendingSignal");
    PendingSignal s;
    s.id = r.str("id");
    s.bot_id = r.str("bot_id");
    s.bot_name = r.str("bot_name");
    s.symbol = r.str("symbol");
    s.action = r.en<core::Action>("action");
    s.leg_type = r.en<SignalLegType>("leg_type");
    s.leg_index = r.integer("leg_index");
    s.cycle_count = r.opt_int("cycle_count");
    s.reason = r.str("reason");
    s.quantity = r.shares("quantity");
    s.trigger_price = r.dec<Px>("trigger_price");
    s.limit_price = r.dec<Px>("limit_price");
    s.estimated_notional = r.dec<Money>("estimated_notional");
    s.estimated_fee = r.dec<Money>("estimated_fee");
    s.taf_fee_usd = r.dec<Money>("taf_fee_usd", Money{});
    s.sec_fee_usd = r.dec<Money>("sec_fee_usd", Money{});
    s.tax_usd = r.dec<Money>("tax_usd", Money{});
    s.total_fees_usd = r.dec<Money>("total_fees_usd", Money{});
    s.net_settlement_usd = r.dec<Money>("net_settlement_usd", Money{});
    s.currency = r.en<Currency>("currency", Currency::Usd);
    s.monthly_quota_warning = r.opt_str("monthly_quota_warning");
    s.status = r.en<SignalStatus>("status", SignalStatus::Pending);
    s.created_at = r.str("created_at");
    s.expires_at = r.opt_str("expires_at");
    s.resolved_at = r.opt_str("resolved_at");
    return s;
}

Json encode_signal(const PendingSignal& s) {
    Writer w;
    w.str("id", s.id).str("bot_id", s.bot_id).str("bot_name", s.bot_name).str("symbol", s.symbol);
    w.en("action", s.action).en("leg_type", s.leg_type).integer("leg_index", s.leg_index);
    w.opt_int("cycle_count", s.cycle_count).str("reason", s.reason).shares("quantity", s.quantity);
    w.dec("trigger_price", s.trigger_price).dec("limit_price", s.limit_price);
    w.dec("estimated_notional", s.estimated_notional).dec("estimated_fee", s.estimated_fee);
    w.dec("taf_fee_usd", s.taf_fee_usd).dec("sec_fee_usd", s.sec_fee_usd).dec("tax_usd", s.tax_usd);
    w.dec("total_fees_usd", s.total_fees_usd).dec("net_settlement_usd", s.net_settlement_usd);
    w.en("currency", s.currency).opt_str("monthly_quota_warning", s.monthly_quota_warning);
    w.en("status", s.status).str("created_at", s.created_at).opt_str("expires_at", s.expires_at);
    w.opt_str("resolved_at", s.resolved_at);
    return w.take();
}

}  // namespace gt::storage::codec
