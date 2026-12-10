// GridTrader route C - M4-A manual (bot) orders + the shared TW leg submitter (see manual_orders.hpp).
#include "engine/manual_orders.hpp"

#include "engine/bot_legs.hpp"
#include "engine/order_guards.hpp"
#include "market/lot.hpp"

namespace gt::engine {
namespace {

using core::OrderStatus;

bool sent(OrderStatus s) {
    return s == OrderStatus::Filled || s == OrderStatus::Submitted || s == OrderStatus::PartiallyFilled ||
           s == OrderStatus::PendingSubmit || s == OrderStatus::CancelPending;
}

Json summarize(const std::vector<storage::OrderRecord>& legs, Shares requested) {
    Json orders = Json::array();
    bool any_s = false, any_u = false, all_f = !legs.empty();
    std::int64_t sent_q = 0, filled_q = 0;
    for (const auto& o : legs) {
        orders.push_back(order_json(o));
        any_s = any_s || o.status == OrderStatus::Submitted || o.status == OrderStatus::PartiallyFilled ||
                o.status == OrderStatus::PendingSubmit || o.status == OrderStatus::CancelPending;
        any_u = any_u || o.status == OrderStatus::Unknown || o.status == OrderStatus::NeedsReview;
        all_f = all_f && o.status == OrderStatus::Filled;
        if (sent(o.status)) sent_q += o.quantity.count();
        filled_q += o.filled_quantity.count();
    }
    const std::int64_t failed_q = std::max<std::int64_t>(requested.count() - sent_q, 0);
    const bool partial = failed_q > 0 && (sent_q > 0 || any_u);
    Json j = Json::object();
    j["queued"] = false;
    j["order"] = orders.empty() ? Json() : orders.front();
    j["split_orders"] = orders;
    j["split_legs_count"] = orders.size();
    j["requested_quantity"] = requested.count();
    j["sent_quantity"] = sent_q;
    j["filled_quantity"] = filled_q;
    j["failed_quantity"] = failed_q;
    j["partial_failure"] = partial;
    j["partially_sent"] = partial;
    j["filled"] = all_f && failed_q == 0 && !any_u;
    j["submitted"] = any_s && !any_u;
    j["unknown"] = any_u;
    return j;
}

}  // namespace

std::vector<LegPlan> plan_legs(EngineContext& ctx, core::Action action, Shares qty, const std::string& symbol, Px limit, Px quote_ref,
                               bool adjust_odd_lot) {
    std::vector<LegPlan> out;
    if (ctx.market() != core::Market::TW) {
        out.push_back({qty, limit});
        return out;
    }
    for (const auto& leg : market::split_tw_common_odd(qty)) {
        Px px = limit;
        if (adjust_odd_lot && leg.lot == core::OrderLot::IntradayOdd && limit.is_positive() && quote_ref.is_positive()) {
            px = tw_odd_lot_adjusted_limit(ctx, action, leg.quantity, symbol, limit, quote_ref);
        }
        out.push_back({leg.quantity, px});
    }
    return out;
}

std::optional<Json> replay_legs(EngineContext& ctx, const std::string& key, Shares requested, bool ignore_rejected) {
    if (key.empty()) return std::nullopt;
    std::vector<storage::OrderRecord> legs;
    if (auto one = ctx.db().find_order_by_idempotency_key(key)) {
        if (!ignore_rejected || one->status != OrderStatus::Rejected) legs.push_back(*one);
    }
    for (int i = 0; i < 64 && legs.empty(); ++i) {
        auto leg = ctx.db().find_order_by_idempotency_key(key + "|twleg|" + std::to_string(i));
        if (!leg) {
            if (i > 0) break;
            continue;
        }
        if (!ignore_rejected || leg->status != OrderStatus::Rejected) legs.push_back(*leg);
        for (int k = i + 1; k < 64; ++k) {
            auto more = ctx.db().find_order_by_idempotency_key(key + "|twleg|" + std::to_string(k));
            if (!more) break;
            if (!ignore_rejected || more->status != OrderStatus::Rejected) legs.push_back(*more);
        }
        break;
    }
    if (legs.empty()) return std::nullopt;
    Json j = summarize(legs, requested);
    j["idempotent_replay"] = true;
    return j;
}

Json submit_split_order(EngineContext& ctx, OrderGateway& gw, const storage::OrderRecord& base, const std::vector<LegPlan>& legs,
                        OrderOrigin origin, const std::string& key, const std::string& exclude_comp_id) {
    (void)ctx;  // the gateway carries the account context
    std::vector<storage::OrderRecord> rows;
    Json blocked = Json::array();
    Json events = Json::array();
    Json rejected = Json::array();
    Shares requested;
    for (const auto& l : legs) requested = requested + l.quantity;
    for (std::size_t i = 0; i < legs.size(); ++i) {
        SubmitIntent in;
        in.draft = base;
        in.draft.id.clear();
        in.draft.quantity = legs[i].quantity;
        if (base.order_type == storage::OrderKind::Lmt) in.draft.limit_price = legs[i].limit_price;
        if (!key.empty()) in.draft.idempotency_key = legs.size() > 1 ? key + "|twleg|" + std::to_string(i) : key;
        if (legs.size() > 1) {
            const bool odd = legs[i].quantity.count() < Shares::kTwLot;
            in.draft.note = (base.note.empty() ? "" : base.note + " | ") + "台股分筆送單 " + std::to_string(i + 1) + "/" +
                            std::to_string(legs.size()) + " (" + fmt_qty(legs[i].quantity) + "股·" + (odd ? "盤中零股" : "整股") + ")";
        }
        in.origin = origin;
        in.exclude_comp_id = exclude_comp_id;
        if (!exclude_comp_id.empty()) in.ex.comp_ids.insert(exclude_comp_id);
        in.lock_leg = false;
        SubmitOutcome out = gw.submit(std::move(in));
        for (const auto& e : out.events) events.push_back(e.payload);
        if (out.kind == SubmitKind::Blocked) {
            const BlockCode code = out.block_code.value_or(BlockCode::InvalidOrder);
            Json b = Json::object();
            b["quantity"] = out.order.quantity.count();
            b["block_code"] = std::string(to_string(code));
            b["reason"] = out.message;
            blocked.push_back(std::move(b));
            // V-P1-08: abort remaining split legs on first-leg block OR any account/broker-wide safety block.
            const bool global_block =
                code == BlockCode::KillSwitch || code == BlockCode::BrokerUnhealthy ||
                code == BlockCode::RecoveryPending || code == BlockCode::BalanceUnavailable ||
                code == BlockCode::CashMismatch;
            if (i == 0 || global_block) break;
            continue;
        }
        if (out.kind == SubmitKind::Rejected && out.reject_category) {
            rejected.push_back(std::string(core::to_string(*out.reject_category)));
        }
        rows.push_back(out.order);
        // V-P1-08: never send subsequent TW split legs after an Unknown timeout or broker Rejected leg.
        if (out.kind == SubmitKind::Unknown || out.kind == SubmitKind::Rejected) break;
    }
    Json j = summarize(rows, requested);
    j["blocked"] = blocked;
    j["events"] = events;
    j["rejected_categories"] = rejected;
    if (!blocked.empty()) j["message"] = blocked.front()["reason"];
    return j;
}

Json place_manual_bot_order(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id, const ManualOrderRequest& req) {
    if (auto replay = replay_legs(ctx, req.idempotency_key, req.quantity)) return *replay;
    const auto bot = ctx.db().get_bot(bot_id);
    if (!bot) throw EngineError("找不到機器人");
    if (bot->custom_etf_id) throw EngineError("自組 ETF 機器人請改用 ETF 籃子委託");
    if (ctx.kill().is_active(ctx.settings().kill_switch)) throw GateBlocked(BlockCode::KillSwitch, "全域急停（Kill Switch）已開啟，請先解除急停再下單");
    if (!req.quantity.is_positive()) throw EngineError("委託股數必須為大於 0 的整數");
    if (req.action == core::Action::Buy && bot->buy_paused) throw EngineError("機器人已停止加碼（僅允許賣出），請先恢復買進");
    if (req.action == core::Action::Buy && bot_exit_active(*bot)) throw EngineError("機器人第 3 階移動停利出場中，禁止買進");
    const storage::TifType tif = normalize_tif_for_market(ctx.market(), req.tif);
    if (req.order_type == storage::OrderKind::Lmt && (!req.limit_price || !req.limit_price->is_positive())) {
        throw EngineError("限價單（LMT）必須填入大於 0 的限價，不可留空送出");
    }
    Px quote_ref;
    try {
        quote_ref = ctx.broker().get_quote(bot->symbol).price;
    } catch (const std::exception&) {
        quote_ref = Px{};
    }
    Px limit;
    if (req.order_type == storage::OrderKind::Lmt) {
        limit = round_market_price(ctx, *req.limit_price, bot->symbol,
                                   req.action == core::Action::Buy ? core::Round::Floor : core::Round::Ceil, true, req.action);
    }
    storage::OrderRecord base;
    base.bot_id = bot->id;
    base.bot_name = bot->name;
    base.leg_type = storage::LegType::ManualBot;
    base.cycle_count = bot->cycle_count;
    base.symbol = bot->symbol;
    base.action = req.action;
    base.order_type = req.order_type;
    base.tif = tif;
    base.note = req.note.empty() ? "機器人手動" + std::string(req.action == core::Action::Buy ? "買進" : "賣出") : req.note;
    const auto legs = plan_legs(ctx, req.action, req.quantity, bot->symbol, limit, quote_ref);
    return submit_split_order(ctx, gw, base, legs, OrderOrigin::ManualBot, req.idempotency_key);
}

Json manual_order_status(EngineContext& ctx, const std::string& order_id) {
    auto o = ctx.db().get_order_by_id(order_id);
    if (!o) o = ctx.db().get_order_by_broker_id(order_id);
    if (!o) throw EngineError("找不到該筆委託單");
    Json j = Json::object();
    j["order"] = order_json(*o);
    j["status"] = std::string(core::to_string(o->status));
    j["fills"] = Json::array();
    for (const auto& f : ctx.db().list_order_fills(o->id)) {
        Json fj = Json::object();
        fj["delta_qty"] = f.delta_qty.count();
        fj["cum_filled_qty"] = f.cum_filled_qty.count();
        fj["fill_price"] = px_json(f.fill_price);
        fj["notional_usd"] = money_json(f.notional_usd);
        fj["fee_usd"] = money_json(f.fee_usd);
        fj["created_at"] = f.created_at;
        j["fills"].push_back(std::move(fj));
    }
    return j;
}

}  // namespace gt::engine
