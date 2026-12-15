// GridTrader route C - M4-C2 grid-bot routes (backend/main.py 3265-3431, models.py CreateBotRequest /
// UpdateBotRequest / PreviewBotRequest / ManualOrderRequest):
//   POST   /api/bots/preview               plan preview (read on the strand)
//   POST   /api/bots                       create (X-Idempotency-Key required, replayable)
//   PATCH  /api/bots/{bot_id}              update
//   POST   /api/bots/{bot_id}/toggle       pause / resume ({"paused": bool} or no body = flip)
//   DELETE /api/bots/{bot_id}              ?transfer_shares_to_manual=bool
//   POST   /api/bots/{bot_id}/manual-order one-tap BUY / SELL (X-Idempotency-Key required, replayable)
#include "api/routes_bots.hpp"

#include "api/dto.hpp"
#include "core/text.hpp"
#include "engine/bot_lifecycle.hpp"
#include "engine/bot_eval_buy.hpp"
#include "engine/bot_eval_sell.hpp"
#include "engine/bot_rules.hpp"
#include "engine/classic_grid.hpp"
#include "engine/intents.hpp"
#include "engine/etf/etf_bot_exit.hpp"
#include "engine/etf/etf_bot_triggers.hpp"
#include "engine/manual_orders.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_guards.hpp"
#include "engine/previews.hpp"
#include "engine/reservations.hpp"
#include "notify/format.hpp"
#include "core/civil_time.hpp"
#include "market/session_info.hpp"
#include "storage/codec_comp.hpp"
#include "storage/idempotency.hpp"

namespace gt::api {
namespace {

using core::BrokerType;
using core::Money;
using core::Px;
using core::Ratio;
namespace codec = storage::codec;

const std::string kBotNotFound = "找不到該機器人";

// The grid fields shared by CreateBotRequest and PreviewBotRequest (models.py 317-410).
struct GridFields {
    std::optional<std::string> custom_etf_id;
    std::string symbol;
    storage::StrategyType strategy{storage::StrategyType::WideGrid};
    storage::AnchorMode anchor{storage::AnchorMode::DeepDip};
    Money budget;
    std::vector<Ratio> weights;
    std::vector<Ratio> drops;
    Ratio tp1, tp2, trailing, slippage;
    std::optional<Px> reference_high;
};

GridFields read_grid(BodyModel& m, const char* budget_gt) {
    GridFields g;
    g.custom_etf_id = m.opt_str("custom_etf_id", 80);
    g.symbol = m.str("symbol", std::string());
    const std::string st = m.literal("strategy_type", {"wide_grid", "core_dca"}, "wide_grid");
    g.strategy = codec::parse_any_enum<storage::StrategyType>(st).value_or(storage::StrategyType::WideGrid);
    const std::string an = m.literal("anchor_mode", {"deep_dip", "swing_high"}, "deep_dip");
    g.anchor = codec::parse_any_enum<storage::AnchorMode>(an).value_or(storage::AnchorMode::DeepDip);
    g.budget = m.dec<Money>("budget_usd", std::nullopt, NumBounds{budget_gt, "", "", ""});
    g.weights = *m.dec_list<Ratio>("tranche_weights", std::vector<Ratio>{Ratio::from_units(25), Ratio::from_units(31), Ratio::from_units(44)});
    g.drops = *m.dec_list<Ratio>("buy_drops_pct", std::vector<Ratio>{Ratio::from_units(0), Ratio::from_units(10), Ratio::from_units(20)});
    g.tp1 = m.dec<Ratio>("tp1_pct", Ratio::from_units(18), NumBounds{"0", "", "500", ""});
    g.tp2 = m.dec<Ratio>("tp2_pct", Ratio::from_units(30), NumBounds{"0", "", "1000", ""});
    g.trailing = m.dec<Ratio>("trailing_stop_pct", Ratio::from_units(9), NumBounds{"0", "", "95", ""});
    g.reference_high = m.opt_dec<Px>("reference_high");
    g.slippage = m.dec<Ratio>("slippage_limit_pct", Ratio::from_raw(30'000'000), NumBounds{"", "0", "", "10"});
    return g;
}

// _validate_bot_symbol + the shared tranche checks of check_grid_params / check_preview_params.
void check_grid(BodyModel& m, GridFields& g, bool drops_range) {
    if (!m.validation().ok()) return;  // Pydantic runs model validators only on valid fields
    if (g.custom_etf_id && core::text::py_strip(g.symbol).empty()) {
        g.symbol.clear();
    } else if (const auto s = codec::normalize_symbol(g.symbol)) {
        g.symbol = *s;
    } else {
        m.model_error("標的代號格式無效（僅允許 1~12 碼英數、點或連字號）");
        return;
    }
    if (g.weights.empty() || g.weights.size() != g.drops.size()) {
        m.model_error("分批權重與下跌觸發百分比數量必須一致且至少 1 批");
        return;
    }
    Ratio sum;
    bool neg = false;
    for (const auto w : g.weights) {
        neg = neg || w.is_negative();
        sum += w;
    }
    if (neg || !sum.is_positive()) {
        m.model_error("分批資金權重不可為負數，且總和必須大於 0");
        return;
    }
    if (drops_range) {
        for (const auto d : g.drops) {
            if (d.is_negative() || d >= Ratio::from_units(95)) {
                m.model_error("下跌觸發百分比必須介於 0% 到 95% 之間");
                return;
            }
        }
    }
}

void reject_semi_auto(BodyModel& m, const char* msg) {
    const Json* r = m.raw("execution_mode");
    if (r == nullptr || r->is_null()) return;
    if (r->is_string() && r->get<std::string>() == "semi_auto") {
        m.field_error("execution_mode", msg);
        return;
    }
    (void)m.literal("execution_mode", {"full_auto"}, "full_auto");
}

HttpResponse preview(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    const Json body = require_object_body(req);
    Validation v;
    BodyModel m(body, v);
    GridFields g = read_grid(m, "0");
    const auto current = m.opt_dec<Px>("current_price");
    check_grid(m, g, false);
    v.check();
    engine::PreviewBotRequest p;
    p.custom_etf_id = g.custom_etf_id;
    p.symbol = g.symbol;
    p.strategy_type = g.strategy;
    p.anchor_mode = g.anchor;
    p.budget_usd = g.budget;
    p.tranche_weights = g.weights;
    p.buy_drops_pct = g.drops;
    p.tp1_pct = g.tp1;
    p.tp2_pct = g.tp2;
    p.trailing_stop_pct = g.trailing;
    p.reference_high = g.reference_high;
    p.current_price = current;
    p.slippage_limit_pct = g.slippage;
    return ok_json(ctx.read(a, [p](engine::EngineContext& e, engine::OrderGateway&) { return engine::preview_bot(e, p); }));
}

HttpResponse create(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    const Json body = require_object_body(req);
    Validation v;
    BodyModel m(body, v);
    const auto name = m.opt_str("name");
    reject_semi_auto(m, "已移除半自動人工放行模式，所有機器人皆由系統全自動送單；請重新整理頁面後再建立");
    GridFields g = read_grid(m, "100");
    const Ratio skim = m.dec<Ratio>("skim_ratio_pct", Ratio::from_units(70), NumBounds{"", "0", "", "100"});
    const bool immediate = m.boolean("immediate_first_tranche", false);
    const auto body_key = m.opt_str("idempotency_key", 128);
    check_grid(m, g, true);
    if (v.ok() && g.strategy == storage::StrategyType::WideGrid && g.tp2 <= g.tp1) m.model_error("第 2 階停利百分比必須大於第 1 階停利");
    v.check();
    const std::string key = require_idempotency_key(req, body_key);
    engine::CreateBotRequest c;
    c.symbol = g.symbol;
    c.name = name.value_or("");
    c.strategy_type = g.strategy;
    c.anchor_mode = g.anchor;
    c.budget_usd = g.budget;
    c.tranche_weights = g.weights;
    c.buy_drops_pct = g.drops;
    c.tp1_pct = g.tp1;
    c.tp2_pct = g.tp2;
    c.trailing_stop_pct = g.trailing;
    c.skim_ratio_pct = skim;
    c.slippage_limit_pct = g.slippage;
    c.reference_high = g.reference_high;
    c.immediate_first_tranche = immediate;
    c.idempotency_key = key;
    c.custom_etf_id = g.custom_etf_id;
    return with_replay(ctx, a, key, req, [&](bool /*replayed*/) {
        MutationOptions o;
        o.idempotency_key = key;
        o.unknown_outcome_on_timeout = true;
        o.on_late = [&ctx, a](const Json&) { ctx.refresh(a); };
        Json bot = ctx.mutate(a, o, [c](engine::EngineContext& e, engine::OrderGateway& gw) -> Json {
            const auto r = c.custom_etf_id ? engine::etf::create_etf_bot(e, gw, c) : engine::create_bot(e, gw, c);
            return engine::bot_json(r.bot);
        });
        ctx.refresh(a);
        return ok_json(bot);
    });
}

HttpResponse update(AppContext& ctx, const HttpRequest& req, const RouteParams& p) {
    const BrokerType a = ctx.account_of(req);
    const Json body = require_object_body(req);
    Validation v;
    BodyModel m(body, v);
    engine::UpdateBotRequest u;
    u.name = m.opt_str("name");
    reject_semi_auto(m, "已移除半自動人工放行模式，所有機器人皆由系統全自動送單");
    if (const auto an = m.opt_literal("anchor_mode", {"deep_dip", "swing_high"})) u.anchor_mode = codec::parse_any_enum<storage::AnchorMode>(*an);
    const auto status = m.opt_literal("status", {"monitoring", "holding", "trailing", "paused"});
    u.budget_usd = m.opt_dec<Money>("budget_usd", NumBounds{"0", "", "", ""});
    u.buy_drops_pct = m.dec_list<Ratio>("buy_drops_pct", std::nullopt, true);
    u.tp1_pct = m.opt_dec<Ratio>("tp1_pct", NumBounds{"0", "", "500", ""});
    u.tp2_pct = m.opt_dec<Ratio>("tp2_pct", NumBounds{"0", "", "1000", ""});
    u.trailing_stop_pct = m.opt_dec<Ratio>("trailing_stop_pct", NumBounds{"0", "", "95", ""});
    u.skim_ratio_pct = m.opt_dec<Ratio>("skim_ratio_pct", NumBounds{"", "0", "", "100"});
    u.slippage_limit_pct = m.opt_dec<Ratio>("slippage_limit_pct", NumBounds{"", "0", "", "10"});
    u.reference_high = m.opt_dec<Px>("reference_high", NumBounds{"0", "", "", ""});
    u.buy_paused = m.opt_bool("buy_paused");
    if (v.ok()) {
        if (u.buy_drops_pct) {
            for (const auto d : *u.buy_drops_pct) {
                if (d.is_negative() || d >= Ratio::from_units(95)) {
                    m.model_error("下跌觸發百分比必須介於 0% 到 95% 之間");
                    break;
                }
            }
        }
        if (v.ok() && u.tp1_pct && u.tp2_pct && *u.tp2_pct <= *u.tp1_pct) m.model_error("第 2 階停利百分比必須大於第 1 階停利");
    }
    v.check();
    if (status && *status == "paused") u.paused = true;
    const std::string id = p.at("bot_id");
    MutationOptions o;
    Json res = ctx.mutate(a, o, [id, u](engine::EngineContext& e, engine::OrderGateway&) -> Json {
        const auto b = engine::update_bot(e, id, u);
        return b ? engine::bot_json(*b) : Json();
    });
    if (res.is_null()) throw HttpError(404, kBotNotFound);
    ctx.refresh(a);
    return ok_json(res);
}

HttpResponse toggle(AppContext& ctx, const HttpRequest& req, const RouteParams& p) {
    const BrokerType a = ctx.account_of(req);
    std::optional<bool> paused;
    if (const auto body = parse_json_body(req); body && !body->is_null()) {
        Validation v;
        if (!body->is_object()) {
            v.add("model_attributes_type", Json::array({"body"}), "Input should be a valid dictionary or object to extract fields from", *body);
            v.check();
        }
        BodyModel m(*body, v);
        paused = m.opt_bool("paused");
        v.check();
    }
    const std::string id = p.at("bot_id");
    MutationOptions o;
    o.unknown_outcome_on_timeout = false;
    Json res = ctx.mutate(a, o, [id, paused](engine::EngineContext& e, engine::OrderGateway&) -> Json {
        const auto b = engine::set_bot_paused(e, id, paused);
        return b ? engine::bot_json(*b) : Json();
    });
    if (res.is_null()) throw HttpError(404, kBotNotFound);
    ctx.refresh(a);
    return ok_json(res);
}

HttpResponse delete_bot_route(AppContext& ctx, const HttpRequest& req, const RouteParams& p) {
    const bool transfer = query_bool(req, "transfer_shares_to_manual", false);
    const BrokerType a = ctx.account_of(req);
    const std::string id = p.at("bot_id");
    MutationOptions o;
    const Json res = ctx.mutate(a, o, [id, transfer](engine::EngineContext& e, engine::OrderGateway&) -> Json {
        return engine::delete_bot(e, id, transfer);
    });
    if (!res.is_boolean() || !res.get<bool>()) throw HttpError(404, kBotNotFound);
    ctx.refresh(a);
    Json out = Json::object();
    out["deleted"] = true;
    return ok_json(out);
}

// strategy_engine._build_manual_idempotent_replay: the live status of the order the key created.
Json manual_replay(engine::EngineContext& e, const storage::OrderRecord& o) {
    std::string ev = "order_submitted";
    std::string msg;
    const std::string st(core::to_string(o.status));
    if (st == "filled") {
        ev = "order_filled";
    } else if (st == "unknown" || st == "pending_submit" || st == "needs_review") {
        ev = "order_unknown";
        msg = "委託結果不明（目前狀態：" + core::text::order_status_zh(st) + "，可能已送至券商但狀態未確認），請先檢查" +
              std::string(e.profile().broker_check_hint()) + "，切勿重複送單";
    } else if (st == "rejected") {
        ev = "order_rejected";
        msg = o.note.empty() ? std::string("先前同識別碼委託已遭券商拒單，請調整後以新單重試") : o.note;
    } else if (st == "cancelled") {
        ev = "order_cancelled";
        msg = o.note.empty() ? std::string("先前同識別碼委託已撤銷") : o.note;
    }
    Json p = Json::object();
    p["event"] = ev;
    p["order"] = engine::order_json(o);
    p["idempotent_replay"] = true;
    if (!msg.empty()) p["message"] = msg;
    return p;
}

// strategy_engine._queue_manual_bot_order: an off-hours one-tap order (or the T+0-locked part of a TW sell) becomes a
// manual intent queued for the next open (re-placed every real trading day, at most 30 days).
Json queue_manual_bot_order(engine::EngineContext& e, storage::BotConfig bot, core::Action act, std::optional<std::int64_t> quantity,
                            const std::string& key, bool t1_locked) {
    const storage::AppSettings s = e.settings();
    const auto session = e.session(&s);
    feeds::Quote q;
    try {
        q = e.broker().get_quote(bot.symbol);
    } catch (const std::exception&) {
        q = feeds::Quote{};
    }
    Px ref = (!session.is_rth && q.extended_price && !q.is_override) ? *q.extended_price : Px{};
    if (!ref.is_positive()) ref = q.price.is_positive() ? q.price : q.prev_close;
    core::Shares qty;
    if (act == core::Action::Buy) {
        if (bot.buy_paused) throw engine::EngineError("機器人已停止加碼（只賣不買），請先恢復加碼再買進");
        core::Shares def = core::Shares::of(1);
        for (const auto& t : bot.tranches) {
            if (t.status == core::TrancheStatus::Waiting) {
                def = engine::max_shares(engine::remaining_tranche_shares(e, bot, t), core::Shares::of(1));
                break;
            }
        }
        qty = quantity ? core::Shares::of(*quantity) : def;
        if (!qty.is_positive()) throw engine::EngineError("買進股數必須大於 0");
    } else {
        if (!bot.total_shares.is_positive()) throw engine::EngineError("目前持倉為 0，無法賣出");
        if (!quantity) {
            bot = engine::halt_bot_buys(e, bot.id, "手動全部賣出（預約開盤），停止加碼並撤銷在途買單");
            (void)e.db().cancel_compensation_orders_for_bot(bot.id, "手動全部賣出（預約開盤），取消排隊買進補償", e.now_iso(), core::Action::Buy);
            qty = engine::free_bot_sell_shares(e, bot, {}, {}, false);
        } else {
            qty = core::Shares::of(*quantity);
        }
        if (!qty.is_positive()) throw engine::EngineError("目前所有持股皆有在途賣單（或撤單尚待券商確認），無可預約賣出股數");
    }
    std::string tgt;
    std::string sched;
    if (t1_locked) {
        const auto today = core::parse_iso_date(session.et_date_str).value_or(core::CivilDate{});
        tgt = core::to_iso(engine::next_real_trading_date(e, today));
        sched = tgt.substr(5, 2) + "/" + tgt.substr(8, 2) + " 08:30";
    } else {
        tgt = market::target_trading_date_for_session(session, e.market());
        if (tgt.empty()) tgt = session.et_date_str;
        sched = session.next_rth_exec_tw;
    }
    storage::QueuedCompensationOrder c;
    c.id = engine::new_id("comp-", 8);
    c.source = storage::CompSource::Bot;
    c.bot_id = bot.id;
    c.bot_name = bot.name;
    c.symbol = bot.symbol;
    c.action = act;
    c.order_type = act == core::Action::Buy ? storage::OrderKind::Mkt : storage::OrderKind::Lmt;
    c.leg_type = storage::LegType::ManualBot;
    c.leg_index = 0;
    c.cycle_count = bot.cycle_count;
    c.quantity = qty;
    c.original_trigger_price = ref.is_positive() ? engine::r2(ref) : Px::from_raw(100);
    c.max_chase_pct = s.max_buy_gap_chase_pct;
    c.cap_mode = act == core::Action::Buy ? storage::CapMode::RefPlusPct : storage::CapMode::Fixed;
    c.slippage_limit_pct = bot.slippage_limit_pct;
    c.tif = engine::default_tif(e);
    const bool buy = act == core::Action::Buy;
    c.reason = std::string("手動一鍵") + (buy ? "加碼" : "賣出") + "（" +
               (t1_locked ? std::string("今日買進股數次一交易日 08:30 起可賣，屆時自動出場") : session.label_zh + "，排入開盤補償佇列") + "）";
    c.queued_session = std::string(core::to_string(session.session));
    c.scheduled_open_tw = sched;
    c.target_et_date = tgt;
    c.intent_id = c.id;
    c.intent_days_used = 0;
    c.intent_max_days = engine::kManualIntentMaxDays;
    c.intent_origin_date = tgt;
    c.wait_code = t1_locked ? "t1_locked" : "market_closed";
    c.created_at = e.now_iso();
    Json res = Json::object();
    res["event"] = "compensation_queued";
    res["queued"] = true;
    Json comp = codec::encode_comp(c);
    res["compensation"] = comp;
    res["message"] = "已排入開盤補償佇列：" + bot.symbol + " " + (buy ? "買進" : "賣出") + " " + engine::fmt_qty(qty) + " 股（" + sched +
                     "，最長 " + std::to_string(engine::kManualIntentMaxDays) + " 個交易日有效）";
    e.db().atomic([&] {
        (void)e.db().save_compensation_order(c, e.now_iso());
        if (!key.empty()) {
            Json cached = Json::object();
            cached["kind"] = "manual_bot";
            cached["result"] = res;
            storage::save_idempotency_result(e.db(), key, cached, e.now_iso());
        }
    });
    e.emit(engine::make_event("compensation_queued", comp));
    e.touch();
    return res;
}

// strategy_engine.place_manual_bot_order (stock bots): default quantity (next waiting tranche / every free share),
// a marketable limit at quote x (1 +/- slippage) snapped to the tick ladder, then the engine's split submitter.
// M4-Fix-1 P0-2 (strategy_engine.py:9345-9347): the engine-level idempotency record of `k`.  A "manual_bot" result is
// replayed (a live order of it is re-read); any other kind under the same key is a 409, never a second order.
Json replay_tw_split_orders(engine::EngineContext& e, const std::vector<storage::OrderRecord>& legs, std::int64_t req_qty) {
    bool any_u = false;
    std::int64_t sent_q = 0, total_leg_q = 0;
    Json split_orders = Json::array();
    for (const auto& o : legs) {
        total_leg_q += o.quantity.count();
        if (o.status == core::OrderStatus::Unknown || o.status == core::OrderStatus::NeedsReview) any_u = true;
        if (o.status == core::OrderStatus::Filled || o.status == core::OrderStatus::Submitted ||
            o.status == core::OrderStatus::PartiallyFilled || o.status == core::OrderStatus::PendingSubmit ||
            o.status == core::OrderStatus::CancelPending) {
            sent_q += o.quantity.count();
        }
        split_orders.push_back(engine::order_json(o));
    }
    const std::int64_t eff_req = req_qty > 0 ? req_qty : total_leg_q;
    const std::int64_t failed_q = std::max<std::int64_t>(eff_req - sent_q, 0);
    const bool partial = failed_q > 0 && sent_q > 0;
    Json rep = manual_replay(e, legs[0]);
    if (any_u) {
        rep["event"] = "order_unknown";
        rep["message"] = "台股拆單中途狀態不明（預計 " + engine::fmt_qty(core::Shares::of(eff_req)) + " 股，已送 " +
                         engine::fmt_qty(core::Shares::of(sent_q)) + " 股），已中止剩餘子單，請核對大戶投 App";
    } else if (partial) {
        rep["message"] = "⚠️ 台股拆單部分送出（已送 " + engine::fmt_qty(core::Shares::of(sent_q)) + "/" +
                         engine::fmt_qty(core::Shares::of(eff_req)) + " 股，尚有 " + engine::fmt_qty(core::Shares::of(failed_q)) +
                         " 股未送出）";
    }
    rep["requested_quantity"] = eff_req;
    rep["sent_quantity"] = sent_q;
    rep["failed_quantity"] = failed_q;
    rep["partial_failure"] = partial;
    rep["unknown"] = any_u;
    rep["split_orders"] = std::move(split_orders);
    rep["split_legs_count"] = static_cast<std::int64_t>(legs.size());
    return rep;
}

std::optional<Json> replay_manual_bot_record(engine::EngineContext& e, const std::string& k) {
    const auto cached = storage::get_idempotency_result(e.db(), k);
    if (!cached) return std::nullopt;
    if (!cached->is_object() || cached->value("kind", std::string()) != "manual_bot" || !cached->contains("result") ||
        !(*cached)["result"].is_object()) {
        throw HttpError(409, "此 X-Idempotency-Key 已被其他操作使用，請勿重複沿用（請重新整理頁面後再送出）");
    }
    const Json& res = (*cached)["result"];
    const auto attach_t1 = [&](Json& out) {
        if (res.contains("t1_queued_quantity")) out["t1_queued_quantity"] = res["t1_queued_quantity"];
        if (res.contains("t1_compensation")) out["t1_compensation"] = res["t1_compensation"];
    };
    if (res.contains("split_legs_count") || res.contains("split_results") || res.contains("split_orders")) {
        const auto live_legs = e.db().find_orders_by_idempotency_prefix(k + "|twleg|");
        if (!live_legs.empty()) {
            Json out = replay_tw_split_orders(e, live_legs, res.value("requested_quantity", std::int64_t{0}));
            attach_t1(out);
            return out;
        }
        Json r = res; r["idempotent_replay"] = true; return r;
    }
    if (res.contains("order") && res["order"].is_object()) {
        if (const auto live = e.db().get_order_by_id(res["order"].value("id", std::string()))) {
            Json out = manual_replay(e, *live); attach_t1(out); return out;
        }
    }
    Json r = res; r["idempotent_replay"] = true; return r;
}

Json manual_order_on_strand(engine::EngineContext& e, engine::OrderGateway& gw, const std::string& bot_id, core::Action action,
                            std::optional<std::int64_t> quantity, std::optional<Ratio> sell_ratio_pct, std::optional<Money> budget,
                            const std::string& key) {
    if (!key.empty()) {
        if (auto r = replay_manual_bot_record(e, key)) return *r;
    }
    if (auto prev = e.db().find_order_by_idempotency_key(key)) return manual_replay(e, *prev);
    if (!key.empty()) {
        const auto live_legs = e.db().find_orders_by_idempotency_prefix(key + "|twleg|");
        if (!live_legs.empty()) return replay_tw_split_orders(e, live_legs, quantity.value_or(0));
        // the T+0-locked remainder of a TW sell was queued under `key|t1` with nothing sent now
        if (auto r = replay_manual_bot_record(e, key + "|t1")) return *r;
    }
    if (e.kill().is_active(e.settings().kill_switch)) throw engine::EngineError("全域急停（Kill Switch）已開啟，請先解除急停");
    auto bot = e.db().get_bot(bot_id);
    if (!bot) throw engine::EngineError("機器人不存在");
    const storage::AppSettings s = e.settings();
    const auto sess = e.session(&s);
    if (bot->custom_etf_id) {
        if (e.must_queue_for_rth(sess, s)) {
            throw engine::EngineError(e.profile().tw() ? "目前非台股交易時段（交易日 08:30–13:30），自組 ETF 機器人請於交易時段內執行手動一鍵下單"
                                                       : "目前非美股正規盤時段，自組 ETF 機器人請於開盤後執行手動一鍵下單");
        }
        // M4-Fix-2 P1-23 (etf_bot.py _place_manual_etf_bot_order): the basket buy / sell (incl. sell-all exit)
        return engine::etf::place_manual_etf_bot_order(e, gw, *bot, action, quantity, sell_ratio_pct, budget, key);
    }
    if (sell_ratio_pct || budget) throw engine::EngineError("按比例賣出與按金額買進僅適用自組 ETF 機器人，普通股票請指定股數");
    if (bot->strategy_type == storage::StrategyType::ClassicGrid) {
        if (action == core::Action::Buy) {
            throw engine::EngineError("普通網格（Classic Grid）由網格區間自動掛單買進，不支援手動一鍵加碼");
        }
        if (quantity.has_value()) {
            throw engine::EngineError("普通網格不支援部分手動賣出（避免破壞格位對應與在途賣單），如需清倉請使用全部賣出");
        }
        return engine::arm_classic_grid_manual_exit(e, gw, bot->id, key);
    }
    if (e.must_queue_for_rth(sess, s)) return queue_manual_bot_order(e, *bot, action, quantity, key, false);
    const feeds::Quote q = e.broker().get_quote(bot->symbol);
    const bool q_ok = action == core::Action::Sell
                          ? (engine::quote_exit_tradable(e, q, sess) && engine::us_exit_trigger_grade(e, q, sess))
                          : ((engine::quote_tradable(e, q, true) && engine::us_trigger_grade(e, q, sess)) ||
                             (sess.is_rth && engine::us_thin_rth_tradable(e, q, sess)));
    if (!q_ok) {
        throw engine::EngineError("即時報價暫時無法取得、尚未開盤成交或標的暫停交易，" + std::string(e.profile().strict_acct_zh()) + "禁止送單");
    }
    core::Shares qty, t1_rem;
    Px limit;
    const Ratio slip = bot->slippage_limit_pct;
    if (action == core::Action::Buy) {
        core::Shares def = core::Shares::of(1);
        for (const auto& t : bot->tranches) {
            if (t.status == core::TrancheStatus::Waiting) {
                def = engine::max_shares(engine::remaining_tranche_shares(e, *bot, t), core::Shares::of(1));
                break;
            }
        }
        qty = quantity ? core::Shares::of(*quantity) : def;
        if (!qty.is_positive()) throw engine::EngineError("買進股數必須大於 0");
        const Px raw = Px::from_raw(core::mul_div_or_throw(q.price.raw(), Ratio::from_units(100).raw() + slip.raw(),
                                                           Ratio::from_units(100).raw(), core::Round::HalfEven));
        limit = engine::round_market_price(e, raw, bot->symbol, core::Round::Ceil, true, core::Action::Buy);
    } else {
        if (!bot->total_shares.is_positive()) throw engine::EngineError("目前持倉為 0，無法賣出");
        if (!quantity) {
            // P1-12: selling everything goes sell-only first: withdraw staged legs, cancel queued rows + open orders
            (void)engine::halt_bot_buys(e, bot->id, "手動全部賣出，停止加碼並撤銷在途買單");
            (void)engine::withdraw_bot_staged_orders(e, bot->id, "手動全部停利，先撤銷所有預掛買賣單");
            (void)e.db().cancel_compensation_orders_for_bot(bot->id, "手動全部停利，先取消排隊買賣補償單", e.now_iso());
            for (const auto& o : e.db().list_open_orders()) {
                if (o.bot_id && *o.bot_id == bot->id) (void)engine::request_cancel_order(e, o.id, "手動全部停利，先撤銷既有在途委託");
            }
            if (auto fresh = e.db().get_bot(bot->id)) bot = fresh;
        }
        const core::Shares free_incl_t0 = engine::free_bot_sell_shares(e, *bot, {}, {}, false);
        const core::Shares want = quantity ? core::Shares::of(*quantity) : free_incl_t0;
        if (!want.is_positive()) throw engine::EngineError("賣出股數必須大於 0");
        if (quantity && want > free_incl_t0) {
            throw engine::EngineError("欲賣出 " + std::to_string(*quantity) + " 股超過可賣股數 " + std::to_string(free_incl_t0.count()) +
                                      " 股（已扣除在途賣單），禁止超賣");
        }
        const core::Shares free_sell = engine::free_bot_sell_shares(e, *bot);
        engine::T0Owner owner; owner.bot_id = bot->id;
        const core::Shares t0_lock = e.profile().tw() ? engine::t0_locked(e, owner) : core::Shares{};
        if (e.profile().tw() && t0_lock.is_positive() && want > free_sell) {
            // Wave 2 (A3) + CRO-P1-02: if 0 sellable today, queue T+0 remainder now under primary key;
            // if free_sell > 0, send today's sell FIRST and queue t1_rem only after today's leg succeeds.
            t1_rem = want - free_sell;
            if (!free_sell.is_positive()) return queue_manual_bot_order(e, *bot, core::Action::Sell, t1_rem.count(), key, true);
        }
        if (!free_sell.is_positive()) {
            throw engine::EngineError("目前所有持股皆有在途賣單（或撤單尚待券商確認），請待既有賣單撤銷確認後再操作，避免超賣！");
        }
        qty = engine::min_shares(want, free_sell);
        const Px raw = Px::from_raw(core::mul_div_or_throw(q.price.raw(), Ratio::from_units(100).raw() - slip.raw(),
                                                           Ratio::from_units(100).raw(), core::Round::HalfEven));
        limit = engine::round_market_price(e, raw, bot->symbol, core::Round::Floor, true, core::Action::Sell);
    }
    const auto raw_leg_event = [&](const engine::LegRun& lr) -> Json {
        for (const auto& ev : lr.events) {
            if (ev.payload.is_object() && ev.payload.contains("order")) {
                Json r = ev.payload;
                if (!r.contains("event")) r["event"] = ev.type;
                return r;
            }
        }
        return lr.to_json();
    };
    const auto tag_leg_event = [&](const engine::LegRun& lr) -> Json {
        const std::string lbl = std::string(core::text::py_strip(s.account_label)).empty()
                                    ? std::string(notify::default_account_label(e.account()))
                                    : std::string(core::text::py_strip(s.account_label));
        Json r = raw_leg_event(lr);
        r["account_id"] = std::string(core::to_string(e.account()));
        r["account_label"] = lbl;
        if (r.contains("order")) r["_notified"] = true;
        return r;
    };
    const auto queue_t1_remainder = [&](Json& out, bool save_primary) {
        if (!t1_rem.is_positive()) return;
        if (auto fb = e.db().get_bot(bot_id)) {
            Json t1_ev = queue_manual_bot_order(e, *fb, core::Action::Sell, t1_rem.count(), key.empty() ? key : key + "|t1", true);
            out["t1_queued_quantity"] = t1_rem.count(); out["t1_compensation"] = t1_ev["compensation"];
            if (out.contains("message") && out["message"].is_string() && !out["message"].get<std::string>().empty()) {
                out["message"] = out["message"].get<std::string>() + "；另將今日買進 " + engine::fmt_qty(t1_rem) + " 股排入次一交易日 08:30 自動賣出";
            }
        }
        if (save_primary && !key.empty()) {
            storage::save_idempotency_result(e.db(), key, Json{{"kind", "manual_bot"}, {"result", out}}, e.now_iso());
        }
    };
    const auto tw_split = e.profile().tw() ? engine::tw_legs(e, qty, true) : std::vector<core::Shares>{qty};
    if (e.profile().tw() && tw_split.size() > 1) {
        std::optional<std::int64_t> waiting_tranche;
        if (action == core::Action::Buy) {
            for (const auto& t : bot->tranches) {
                if (t.status == core::TrancheStatus::Waiting) {
                    waiting_tranche = t.index;
                    break;
                }
            }
        }
        Json leg_results = Json::array();
        std::int64_t sent_qty = 0;
        bool any_unk = false;
        const char* base_lbl = action == core::Action::Buy ? "手動一鍵加碼" : "手動一鍵賣出";
        for (std::size_t li = 0; li < tw_split.size(); ++li) {
            const core::Shares lq = tw_split[li];
            const bool is_common = lq.count() >= 1000 && (lq.count() % 1000 == 0);
            const std::string sub_idem = key.empty() ? std::string() : (key + "|twleg|" + std::to_string(li));
            const std::string sub_note = std::string(base_lbl) + "（台股分筆送單 " + std::to_string(li + 1) + "/" +
                                         std::to_string(tw_split.size()) + " · " + (is_common ? "整股" : "零股") + " " +
                                         std::to_string(lq.count()) + " 股）";
            engine::LegRun sub_run;
            if (action == core::Action::Buy) {
                engine::BuyExec x; x.tranche_index = waiting_tranche; x.quantity = lq; x.limit = limit; x.note = sub_note; x.idempotency_key = sub_idem;
                sub_run = engine::execute_buy_all_legs(e, gw, bot_id, x);
            } else {
                engine::SellExec x; x.quantity = lq; x.limit = limit; x.note = sub_note; x.idempotency_key = sub_idem; x.quote_ref = q.price;
                sub_run = engine::execute_sell_all_legs(e, gw, bot_id, x);
            }
            Json sub_res = raw_leg_event(sub_run);
            const std::string ev_name = sub_res.value("event", std::string());
            leg_results.push_back(sub_res);
            if (sub_run.unknown || ev_name == "order_unknown") any_unk = true;
            if (sub_run.accepted()) {
                if (sub_res.contains("order") && sub_res["order"].is_object()) {
                    sent_qty += sub_res["order"].value("quantity", std::int64_t{0});
                } else {
                    sent_qty += sub_run.sent.count();
                }
            } else {
                if (li == 0 && !any_unk) {
                    const std::string msg = sub_run.message.empty()
                                                ? std::string("防違約安全閘門攔截") + (action == core::Action::Buy ? "買進" : "賣出")
                                                : sub_run.message;
                    if (sub_run.block_code == engine::BlockCode::BrokerUnhealthy || ev_name == "broker_unhealthy_alert" ||
                        ev_name == "broker_unhealthy_suppressed") {
                        return Json{{"event", "broker_unhealthy_alert"}, {"message", msg}};
                    }
                    if (ev_name != "order_rejected") throw engine::EngineError(msg);
                }
                break;
            }
        }
        e.touch();
        const std::int64_t failed_qty = std::max<std::int64_t>(qty.count() - sent_qty, 0);
        const bool partial = failed_qty > 0 && sent_qty > 0;
        Json res = !leg_results.empty() && leg_results[0].is_object() ? leg_results[0] : Json::object();
        const std::string first_ev = res.value("event", std::string("order_rejected"));
        res["event"] = any_unk ? std::string("order_unknown") : first_ev;
        res["requested_quantity"] = qty.count(); res["sent_quantity"] = sent_qty; res["failed_quantity"] = failed_qty;
        res["partial_failure"] = partial; res["unknown"] = any_unk;
        res["split_legs_count"] = static_cast<std::int64_t>(leg_results.size()); res["split_results"] = leg_results;
        if (any_unk) {
            res["message"] = "台股拆單中途狀態不明（預計 " + engine::fmt_qty(qty) + " 股，已送 " +
                             engine::fmt_qty(core::Shares::of(sent_qty)) + " 股），已中止剩餘子單，請核對大戶投 App";
        } else if (partial) {
            res["message"] = "⚠️ 台股拆單部分送出（已送 " + engine::fmt_qty(core::Shares::of(sent_qty)) + "/" + engine::fmt_qty(qty) +
                             " 股，尚有 " + engine::fmt_qty(core::Shares::of(failed_qty)) + " 股未送出）";
        } else {
            res["message"] = res.value("message", std::string());
        }
        if (sent_qty > 0 && !any_unk) queue_t1_remainder(res, false);
        if (!key.empty() && (sent_qty > 0 || any_unk)) {
            storage::save_idempotency_result(e.db(), key, Json{{"kind", "manual_bot"}, {"result", res}}, e.now_iso());
        }
        return res;
    }
    engine::LegRun run;
    if (action == core::Action::Buy) {
        engine::BuyExec x;
        for (std::size_t i = 0; i < bot->tranches.size(); ++i) {
            if (bot->tranches[i].status == core::TrancheStatus::Waiting) {
                x.tranche_index = bot->tranches[i].index;
                break;
            }
        }
        x.quantity = qty;
        x.limit = limit;
        x.note = "手動一鍵加碼";
        x.idempotency_key = key;
        run = engine::execute_buy_all_legs(e, gw, bot_id, x);
    } else {
        engine::SellExec x;
        x.quantity = qty;
        x.limit = limit;
        x.note = "手動一鍵賣出";
        x.idempotency_key = key;
        x.quote_ref = q.price;
        run = engine::execute_sell_all_legs(e, gw, bot_id, x);
    }
    e.touch();
    // _execute_buy / _execute_sell return the (tagged, already pushed) order event of the first leg.
    for (const auto& ev : run.events) {
        if (ev.payload.is_object() && ev.payload.contains("order")) {
            Json out = tag_leg_event(run);
            if (run.accepted() && !run.unknown) queue_t1_remainder(out, true);
            return out;
        }
    }
    if (run.empty() || !run.accepted()) {
        throw engine::EngineError(run.message.empty() ? std::string("防違約安全閘門攔截") + (action == core::Action::Buy ? "買進" : "賣出")
                                                      : run.message);
    }
    return run.to_json();
}

HttpResponse manual_order(AppContext& ctx, const HttpRequest& req, const RouteParams& p) {
    const BrokerType a = ctx.account_of(req);
    const Json body = require_object_body(req);
    Validation v;
    BodyModel m(body, v);
    const std::string action = core::text::ascii_upper(m.literal("action", {"BUY", "SELL", "buy", "sell"}));
    const auto qty = m.opt_int("quantity", NumBounds{"0", "", "", ""});
    const auto ratio = m.opt_dec<Ratio>("sell_ratio_pct", NumBounds{"0", "", "", "100"});
    const auto budget = m.opt_dec<Money>("budget_usd", NumBounds{"0", "", "", "100000000"});
    const auto body_key = m.opt_str("idempotency_key", 128);
    v.check();
    const std::string key = require_idempotency_key(req, body_key);
    const std::string id = p.at("bot_id");
    const core::Action act = action == "BUY" ? core::Action::Buy : core::Action::Sell;
    return with_replay(ctx, a, key, req, [&](bool /*replayed*/) {
        MutationOptions o;
        o.idempotency_key = key;
        o.on_late = [&ctx, a](const Json& r) {
            if (r.is_object() && r.contains("event")) ctx.notify_json(a, r);
            ctx.refresh(a);
        };
        Json res;
        try {
            res = ctx.mutate(a, o, [id, act, qty, ratio, budget, key](engine::EngineContext& e, engine::OrderGateway& gw) {
                return manual_order_on_strand(e, gw, id, act, qty, ratio, budget, key);
            });
        } catch (const engine::GateBlocked& g) {
            ctx.refresh(a);
            throw HttpError(400, std::string(g.what()));
        }
        if (res.is_object() && res.contains("event")) {
            const std::string ev = res.value("event", std::string());
            // D11-P3-5: manual HTTP click blocked by BrokerUnhealthy returns HTTP 503 directly to the UI;
            // let monitor's broker_health.cpp own throttled Telegram broker_unhealthy_alert pushes.
            if (ev != "broker_unhealthy_alert" && ev != "broker_unhealthy_suppressed") {
                // main.py enqueue_telegram_events tags the returned event dict in place
                if (!res.contains("account_id")) res["account_id"] = std::string(core::to_string(a));
                if (!res.contains("account_label")) res["account_label"] = ctx.label(a);
                if (!res.value("idempotent_replay", false)) res["_notified"] = true;
                ctx.notify_json(a, res);
            }
        }
        ctx.refresh(a);
        if (res.is_object()) {
            const std::string ev = res.value("event", std::string());
            if (ev == "broker_unhealthy_alert" || ev == "broker_unhealthy_suppressed") {
                throw HttpError(503, res.value("message", std::string("券商連線異常或降級中，未送出委託")));
            }
            if (ev == "order_rejected" || ev == "order_unknown" || ev == "order_blocked" || ev == "blocked_kill_switch" ||
                ev == "buy_blocked_insufficient_cash") {
                std::string msg = res.value("message", std::string());
                if (msg.empty()) msg = res.value("reason", std::string());
                if (msg.empty() && res.contains("order") && res["order"].is_object()) msg = res["order"].value("note", std::string());
                if (msg.empty()) {
                    msg = ev == "order_unknown"
                              ? "委託結果不明，請先檢查歷史委託" + std::string(dto::is_live_account(a) ? "與永豐大戶投 App" : "") + "，切勿重複送單"
                              : "委託未成功送出，請檢查歷史委託";
                }
                if (ev == "order_unknown" && msg.find("不明") == std::string::npos) msg = "委託結果不明：" + msg;
                std::vector<Header> h;
                if (ev == "order_unknown") h.push_back({"X-Order-Outcome", "unknown"});
                throw HttpError(400, msg, h);
            }
            if (res.value("etf_basket", false) && res.value("unknown", false)) {
                throw HttpError(400, "自組 ETF 委託狀態不明：" + res.value("message", std::string()),
                                std::vector<Header>{{"X-Order-Outcome", "unknown"}});
            }
        }
        return ok_json(res);
    });
}

}  // namespace

void register_bots_routes(RouteTable& t) {
    t.add("POST", "/api/bots/preview", preview);
    t.add("POST", "/api/bots", create);
    t.add("PATCH", "/api/bots/{bot_id}", update);
    t.add("POST", "/api/bots/{bot_id}/toggle", toggle);
    t.add("DELETE", "/api/bots/{bot_id}", delete_bot_route);
    t.add("POST", "/api/bots/{bot_id}/manual-order", manual_order);
}

}  // namespace gt::api
