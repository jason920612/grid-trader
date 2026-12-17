// GridTrader route C - M4-A manual (bot) orders + the shared TW leg submitter (see manual_orders.hpp).
#include "engine/manual_orders.hpp"
#include "engine/tw_schedule.hpp"
#include "engine/us_fee_timeline.hpp"
#include "engine/spot_receipt.hpp"

#include "engine/bot_legs.hpp"
#include "engine/cash_gate.hpp"
#include "engine/intents.hpp"
#include "engine/order_guards.hpp"
#include "engine/reservations.hpp"
#include "engine/typhoon.hpp"
#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "market/lot.hpp"
#include "storage/ledger_db_engine.hpp"

namespace gt::engine {
void settle_manual_sale(EngineContext& ctx, const storage::OrderRecord& order, bool kill_switch, bool session_expired) {
    if (!ctx.profile().tw() || order.leg_type != storage::LegType::ManualBot || !order.bot_id ||
        order.action != core::Action::Sell) return;
    const auto marker = "deferred_t1_plan:" + order.id;
    const auto raw = ctx.db().get_kv(marker);
    if (!raw) return;
    const auto plan = storage::codec::parse_json(*raw);
    const auto anchor = plan.value("last_accepted_order_id", order.id);
    std::optional<storage::OrderRecord> accepted;
    if (anchor != order.id && plan.value("t1_rem_qty", std::int64_t{}) == 0 &&
        plan.value("today_rem_qty", std::int64_t{}) == 0) {
        // The odd-lot wake-up is a single direct reference, never another plan to follow.
        accepted = ctx.db().get_order_by_id(anchor);
        ctx.db().delete_kv(marker);
        if (!accepted || accepted->bot_id != order.bot_id || accepted->cycle_count != order.cycle_count ||
            accepted->symbol != order.symbol || accepted->action != order.action ||
            accepted->idempotency_key != plan.at("key").get<std::string>() + "|twleg|0") return;
    }
    const auto owner = ctx.db().get_bot(*order.bot_id);
    const bool allowed = owner && !ctx.kill().latched() && !ctx.kill().is_active(kill_switch);
    const Shares available = allowed ? free_bot_sell_shares(ctx, *owner, {}, {}, false) : Shares{};
    const bool eff_expired = session_expired || (accepted && accepted->status == core::OrderStatus::Expired &&
        !accepted->user_cancel_requested && !accepted->cancel_attempts && !accepted->reject_category);
    storage::resolve_t1_sale(ctx.db(), accepted ? *accepted : order, available, ctx.now_iso(), eff_expired);
}

std::optional<EngineEvent> settle_session_expiry(EngineContext& ctx, storage::OrderRecord& order, bool kill_switch) {
    auto roll = on_order_session_expired(ctx, order, false);
    settle_manual_sale(ctx, order, kill_switch, true);
    return roll;
}

void emit_rolled_event(EngineContext& ctx, const std::optional<EngineEvent>& ev) {
    if (!ev) return;
    if (ev->type == "manual_intent_expired") ctx.emit_and_notify(*ev);
    else ctx.emit(*ev);
}

void recover_deferred_t1_plans(EngineContext& ctx) {
    if (!ctx.profile().tw() || !ctx.broker().is_healthy()) return;
    const std::string prefix = "deferred_t1_plan:";
    const auto plans = ctx.db().list_kv_prefix(prefix);
    if (plans.empty()) return;
    const bool killed = ctx.settings().kill_switch;
    for (const auto& entry : plans) {
        const auto id = entry.first.substr(prefix.size());
        try {
            std::optional<EngineEvent> rolled;
            const bool resolved = ctx.db().atomic([&] {
                auto order = ctx.db().get_order_by_id(id);
                if (!order || order->status == core::OrderStatus::Unknown ||
                    order->status == core::OrderStatus::NeedsReview || order->status == core::OrderStatus::PendingSubmit) return false;
                if (order->status == core::OrderStatus::Expired && !order->user_cancel_requested &&
                    !order->cancel_attempts && !order->reject_category) {
                    if (!ctx.kill().latched() && !ctx.kill().is_active(killed)) rolled = settle_session_expiry(ctx, *order, killed);
                    else ctx.db().delete_kv(entry.first);
                } else {
                    settle_manual_sale(ctx, *order, killed, false);
                }
                return true;
            });
            if (resolved) {
                ctx.touch();
                emit_rolled_event(ctx, rolled);
            }
        } catch (const storage::codec::CodecError& ex) {
            log_event(core::LogLevel::Error, "deferred_sale_invalid", {{"order_id", id}, {"error", std::string(ex.what())}});
        } catch (const Json::exception& ex) {
            log_event(core::LogLevel::Error, "deferred_sale_invalid", {{"order_id", id}, {"error", std::string(ex.what())}});
        }
    }
}

SpotSellPlan plan_spot_sell(EngineContext& ctx, const ManualOrderRequest& req, const std::string& symbol,
                            bool will_queue, storage::TifType tif) {
    SpotSellPlan p;
    const auto pos = ctx.db().get_manual_position(symbol);
    const auto reserved = reserved_manual_sell_split(ctx, symbol);
    p.held = pos ? pos->shares : Shares{};
    p.reserved = reserved.total;
    const bool tw = ctx.profile().tw();
    if (tw) p.locked = t0_locked(ctx, T0Owner{std::nullopt, true, std::nullopt, symbol});
    const auto available = max_shares(p.held - reserved.today - max_shares(reserved.future, p.locked), Shares{});
    p.free = tw ? t1_cap(ctx, available, symbol) : available;
    if (req.action != core::Action::Sell) return p;
    if (tw && will_queue && immediate_tif(tif)) {
        p.reason = "IOC／FOK 不可排隊，請改用 ROD。";
    } else if (req.quantity <= p.free) {
        if (!will_queue) p.immediate = req.quantity;
    } else if (tw && p.locked.is_positive() && (will_queue || tif != storage::TifType::Rod)) {
        p.reason = immediate_tif(tif) ? "今日買進股數不可排入 IOC／FOK，請改用 ROD。"
                                     : "預約單不可再拆排今日買進股數，請於可交易時段使用 ROD。";
    } else {
        // A future reservation already uses today's purchases first. A lower
        // broker sell cap must never be transformed into additional T+1 stock.
        const Shares capacity = max_shares(min_shares(p.locked - reserved.future, p.held - p.reserved - p.free), Shares{});
        if (tw && !will_queue && tif == storage::TifType::Rod && req.quantity - p.free <= capacity) {
            p.immediate = p.free;
            p.deferred = req.quantity - p.free;
            p.target_date = core::to_iso(next_tw_trading_date(ctx, core::to_taipei(ctx.now_ms()).local.date));
        } else {
            p.reason = "手動可賣股數不足（欲賣 " + fmt_qty(req.quantity) + " 股，扣除在途委託後僅可賣 " +
                       fmt_qty(p.free) + " 股）";
        }
    }
    return p;
}

void validate_confirmed_split(const ManualOrderRequest& req) {
    if (req.expected_immediate_shares.has_value() != req.expected_deferred_shares.has_value() ||
        (req.expected_deferred_trade_date && !req.expected_deferred_shares) ||
        (req.expected_deferred_shares && req.expected_deferred_shares->is_positive() &&
         (!req.expected_deferred_trade_date || core::text::py_strip(*req.expected_deferred_trade_date).empty())))
        throw EngineError("拆單確認資料不完整，請重新整理並確認本日、次一交易日股數與預約交易日。");
}

void check_confirmed_split(const ManualOrderRequest& req, const SpotSellPlan& plan) {
    validate_confirmed_split(req);
    if (!req.expected_immediate_shares && !req.expected_deferred_shares && !req.expected_deferred_trade_date) return;
    if (!plan.sufficient() || req.expected_immediate_shares != plan.immediate ||
        req.expected_deferred_shares != plan.deferred ||
        (plan.deferred.is_positive() && req.expected_deferred_trade_date != plan.target_date)) {
        throw SplitPlanChanged("可賣股數或預約交易日已變更，尚未建立委託。請重新整理並確認最新的本日賣出與次一交易日預約股數。");
    }
}

bool before_deferred_exit(EngineContext& ctx, const storage::QueuedCompensationOrder& item) {
    if (item.source != storage::CompSource::Spot || item.wait_code != "t1_locked" || !item.target_et_date) return false;
    const auto now = core::to_taipei(ctx.now_ms()).local;
    const auto open = tw_comp_open_time(item) == "08:30"
                          ? core::CivilTime{8, 30, 0, 0} : core::CivilTime{9, 0, 0, 0};
    return core::to_iso(now.date) < *item.target_et_date || now.time < open;
}
Money estimated_remaining_settlement(EngineContext& ctx, const storage::OrderRecord& o) {
    const auto rem = remaining(o);
    if (!rem.is_positive()) return {};
    const auto price = o.limit_price.is_positive() ? o.limit_price : o.fill_price.value_or(Px{});
    if (!price.is_positive()) throw EngineError("尚無可用成交價或限價，無法估算交割款。");
    if (ctx.profile().tw() && o.action == core::Action::Buy) return tw_remaining_buy_reserve(ctx, o, price, ctx.settings());
    const auto pending = notional_2dp(price, rem);
    const Money fee = next_fill_fee(ctx, o, rem, price, pending, ctx.settings());
    return o.action == core::Action::Buy ? pending + fee : pending - fee;
}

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

Json submit_split_order(EngineContext& ctx, OrderGateway& gw, const storage::OrderRecord& base, const std::vector<LegPlan>& legs,
                        OrderOrigin origin, const std::string& key, const std::string& exclude_comp_id, bool force_summary) {
    std::vector<storage::OrderRecord> rows;
    Json blocked = Json::array();
    bool interrupted = false;
    bool ambiguous = false;
    Json events = Json::array();
    Json rejected = Json::array();
    Shares requested;
    for (const auto& l : legs) requested = requested + l.quantity;
    for (std::size_t i = 0; i < legs.size(); ++i) {
        SubmitIntent in;
        in.draft = base;
        in.draft.id = new_order_id();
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
        const auto id = in.draft.id;
        SubmitOutcome out;
        try {
            out = gw.submit(std::move(in));
        } catch (const std::exception&) {
            if (origin != OrderOrigin::Spot) throw;
            // The gateway persists PendingSubmit before dispatch. Never turn that row into an unsent leg.
            if (const auto saved = ctx.db().get_order_by_id(id)) rows.push_back(*saved);
            if (rows.empty() && !force_summary) throw;
            interrupted = force_summary = true;
            break;
        }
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
        if (out.kind == SubmitKind::Rejected || (out.kind == SubmitKind::Cancelled && out.order.reject_category)) {
            const auto cat = out.reject_category.value_or(out.order.reject_category.value_or(core::RejectCategory::Other));
            rejected.push_back(std::string(core::to_string(cat)));
        }
        if (out.kind == SubmitKind::Unknown) ambiguous = true;
        rows.push_back(out.order);
        // V-P1-08: never send subsequent TW split legs after an Unknown timeout or broker Rejected leg.
        if (out.kind == SubmitKind::Unknown || out.kind == SubmitKind::Rejected || out.kind == SubmitKind::Cancelled) break;
    }
    Json j = execution_receipt(&ctx, rows, requested, blocked, force_summary);
    if (rows.empty() && !blocked.empty()) j["definitely_unsent"] = true;
    j["blocked"] = blocked;
    j["events"] = events;
    j["rejected_categories"] = rejected;
    if (ambiguous) j["unknown"] = true;
    if (interrupted) j["message"] = "拆單處理中斷，已保存的委託請見明細。請先核對，切勿重複送單。";
    else if (!blocked.empty()) j["message"] = blocked.front()["reason"];
    return j;
}

void check_tw_immediate_tif(EngineContext& ctx, const ManualOrderRequest& req, const market::MarketSessionInfo& sess) {
    if (!ctx.profile().tw() || (req.tif != storage::TifType::Ioc && req.tif != storage::TifType::Fok)) return;
    if (req.quantity.count() % Shares::kTwLot != 0 || sess.is_closing_auction)
        throw EngineError("台股零股、整零混合委託及收盤集合競價不支援 IOC／FOK，請改選 ROD，或於盤中以整股委託 LMT／MKT。");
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
    check_tw_immediate_tif(ctx, req, ctx.session());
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
