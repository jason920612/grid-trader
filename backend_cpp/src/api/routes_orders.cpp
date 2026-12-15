// GridTrader route C - M4-C2 spot / order / compensation routes (backend/main.py 3437-3507, 3725-3786, 3819-3903):
//   POST /api/spot/preview                          manual spot preview (read on the strand)
//   POST /api/spot/order                            manual spot order (X-Idempotency-Key required, replayable)
//   GET  /api/orders                                the last 200 orders
//   POST /api/orders/{order_id}/cancel              broker-confirmed cancel
//   POST /api/orders/{order_id}/resolve-review      mark_cancelled / mark_filled (key required for mark_filled)
//   POST /api/orders/{order_id}/reverse-manual-fill reverse an operator fill
//   GET  /api/compensation[?status=]                the off-hours queue
//   POST /api/compensation/{comp_id}/cancel         cancel a queued intent
//   POST /api/compensation/flush[?simulate_open=]   run the queue now (paper may simulate the open)
#include "api/routes_orders.hpp"

#include "api/dto.hpp"
#include "core/text.hpp"
#include "engine/comp_exec.hpp"
#include "engine/engine_types.hpp"
#include "engine/order_cancel.hpp"
#include "engine/previews.hpp"
#include "engine/reverse_fill.hpp"
#include "engine/review_resolution.hpp"
#include "engine/spot_orders.hpp"
#include "storage/codec_comp.hpp"
#include "storage/codec_order.hpp"

namespace gt::api {
namespace {

using core::BrokerType;
namespace codec = storage::codec;

// models.SpotOrderRequest -> engine::ManualOrderRequest (+ the body idempotency key).
std::pair<engine::ManualOrderRequest, std::optional<std::string>> read_spot(const HttpRequest& req) {
    const Json body = require_object_body(req);
    Validation v;
    BodyModel m(body, v);
    engine::ManualOrderRequest r;
    const std::string sym = m.str("symbol");
    const std::string action = m.literal("action", {"BUY", "SELL"});
    const std::string type = m.literal("order_type", {"LMT", "MKT"}, "LMT");
    const std::string tif = m.literal("tif", {"DAY", "ATC", "ROD", "IOC", "FOK"}, "DAY");
    const std::int64_t qty = m.integer("quantity", std::nullopt, NumBounds{"", "0", "", ""});
    r.limit_price = m.opt_dec<core::Px>("limit_price");
    r.note = m.str("note", std::string());
    r.queue_for_open = m.boolean("queue_for_open", false);
    const auto key = m.opt_str("idempotency_key", 128);
    if (m.present("symbol") && v.ok()) {
        if (const auto s = codec::normalize_symbol(sym)) r.symbol = *s;
        else m.field_error("symbol", "標的代號格式無效（僅允許 1~12 碼英數、點或連字號）");
    }
    v.check();
    r.action = action == "BUY" ? core::Action::Buy : core::Action::Sell;
    r.order_type = codec::parse_any_enum<storage::OrderKind>(type).value_or(storage::OrderKind::Lmt);
    r.tif = codec::parse_any_enum<storage::TifType>(tif).value_or(storage::TifType::Day);
    r.quantity = core::Shares::of(qty);
    return {r, key};
}

HttpResponse spot_preview(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    auto [r, key] = read_spot(req);
    (void)key;
    return ok_json(ctx.read(a, [r](engine::EngineContext& e, engine::OrderGateway&) { return engine::preview_spot_order(e, r); }));
}

// main.py / strategy_engine.place_spot_order result shapes (single leg): the fill / submit dict with the fee breakdown,
// and _build_spot_idempotent_replay (live order status) for a replayed key.  Queued and TW multi-leg answers are
// the engine's own (already Python-shaped) dicts.
Json shape_spot(engine::EngineContext& e, const Json& raw, const engine::ManualOrderRequest& r, bool replayed) {
    if (!raw.is_object() || raw.value("queued", false) || !raw.contains("order") || !raw["order"].is_object()) return raw;
    if (raw.value("split_legs_count", std::int64_t{1}) > 1) {
        // V-P1-08: match single-leg replay refusal when all split legs of this idempotency key were rejected.
        if ((replayed || raw.value("idempotent_replay", false)) && raw.value("sent_quantity", std::int64_t{0}) == 0 &&
            !raw.value("unknown", false) && raw.contains("split_orders") && raw["split_orders"].is_array() &&
            !raw["split_orders"].empty()) {
            bool all_rejected = true;
            for (const auto& lo : raw["split_orders"]) {
                if (lo.value("status", std::string()) != "rejected") {
                    all_rejected = false;
                    break;
                }
            }
            if (all_rejected) {
                const std::string note = raw["order"].value("note", std::string());
                throw engine::EngineError("先前同識別碼委託已遭券商拒單：" + (note.empty() ? std::string("請調整條件後重新下單") : note));
            }
        }
        return raw;
    }
    const Json order = raw["order"];
    const std::string st = order.value("status", std::string());
    Json out = Json::object();
    out["queued"] = false;
    const auto cash = codec::raw_to_json(e.pools().broker_cash_usd.raw(), core::Money::kDecimals);
    if (replayed || raw.value("idempotent_replay", false)) {
        if (st == "rejected") {
            const std::string note = order.value("note", std::string());
            throw engine::EngineError("先前同識別碼委託已遭券商拒單：" + (note.empty() ? std::string("請調整條件後重新下單") : note));
        }
        const bool unk = st == "pending_submit" || st == "unknown" || st == "needs_review";
        out["submitted"] = unk || !(st == "filled" || st == "cancelled");
        out["unknown"] = unk;
        out["filled"] = st == "filled";
        if (st == "cancelled") out["cancelled"] = true;
        if (unk) {
            out["message"] = "委託結果不明（目前狀態：" + core::text::order_status_zh(st) +
                             "，可能已送至券商但本機寫入未完成），已鎖定待對帳確認，請先檢查" +
                             std::string(e.profile().broker_check_hint()) + "，切勿重複送單";
        }
        out["order"] = order;
        out["broker_cash_usd"] = cash;
        out["idempotent_replay"] = true;
        return out;
    }
    const bool unk = raw.value("unknown", false);
    out["submitted"] = !unk && (st == "submitted" || st == "partially_filled" || st == "cancel_pending");
    out["unknown"] = unk;
    out["filled"] = st == "filled";
    if (unk && raw.contains("message")) out["message"] = raw["message"];
    out["order"] = order;
    engine::FeeArgs fa;
    fa.exclude_order_id = order.value("id", std::string());
    fa.order_type = engine::to_core_order_type(r.order_type, r.tif);
    fa.tif = engine::to_core_tif(r.tif);
    if (e.profile().tw()) fa.actual_lot = engine::tw_lot_for(core::Shares::of(order.value("quantity", std::int64_t{0})));
    const auto px_of = [&order](const char* k) {
        return order.contains(k) && order[k].is_number() ? core::Px::from_raw(codec::number_to_raw(order[k], core::Px::kDecimals, {}, k))
                                                         : core::Px{};
    };
    const core::Px fill = px_of("fill_price");
    const core::Px px = fill.is_positive() ? fill : px_of("limit_price");
    const core::Shares qty = core::Shares::of(order.value("quantity", std::int64_t{0}));
    out["fees"] = engine::fee_breakdown_json(e, r.action, qty, px, r.symbol, fa, e.settings());
    out["broker_cash_usd"] = cash;
    return out;
}

HttpResponse spot_order(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    auto [r, body_key] = read_spot(req);
    const std::string key = require_idempotency_key(req, body_key);
    r.idempotency_key = key;
    return with_replay(ctx, a, key, req, [&](bool replayed) {
        MutationOptions o;
        o.idempotency_key = key;
        o.on_late = [&ctx, a](const Json& res) {
            if (res.is_object()) {
                if (res.contains("event")) {
                    ctx.notify_json(a, res);
                } else if (res.contains("order") && res["order"].is_object()) {
                    const std::string st = res["order"].value("status", std::string());
                    Json ev = Json::object();
                    ev["event"] = st == "filled" ? "order_filled" : st == "submitted" ? "order_submitted" : st == "unknown" ? "order_unknown" : "";
                    ev["order"] = res["order"];
                    if (!ev["event"].get<std::string>().empty()) ctx.notify_json(a, ev);
                }
            }
            ctx.refresh(a);
        };
        Json res;
        try {
            res = ctx.mutate(a, o, [r, replayed](engine::EngineContext& e, engine::OrderGateway& gw) {
                return shape_spot(e, engine::place_spot_order(e, gw, r), r, replayed);
            });
        } catch (const engine::GateBlocked& g) {
            ctx.refresh(a);
            throw HttpError(400, std::string(g.what()));
        }
        if (res.is_object() && res.contains("event")) ctx.notify_json(a, res);
        ctx.refresh(a);
        if (res.is_object() && res.value("unknown", false)) {
            std::string msg = res.value("message", std::string());
            if (msg.empty() && res.contains("order") && res["order"].is_object()) msg = res["order"].value("note", std::string());
            if (msg.empty()) msg = "手動委託回應狀態不明，已鎖定待對帳確認，請至歷史委託檢查";
            if (msg.find("不明") == std::string::npos) msg = "手動委託回應狀態不明：" + msg;
            throw HttpError(400, msg, {Header{"X-Order-Outcome", "unknown"}});
        }
        // P1-01: if OrderGateway blocked every leg (sent_quantity == 0, no order created), NEVER return 200 or cache
        // the idempotency key in with_replay! Return explicit 503/400 with the real block reason.
        if (res.is_object() && !res.value("queued", false) && res.value("sent_quantity", std::int64_t{0}) == 0 &&
            (!res.contains("order") || !res["order"].is_object())) {
            std::string code;
            std::string msg = res.value("message", std::string());
            if (res.contains("blocked") && res["blocked"].is_array() && !res["blocked"].empty() &&
                res["blocked"][0].is_object()) {
                code = res["blocked"][0].value("block_code", std::string());
                if (msg.empty()) msg = res["blocked"][0].value("reason", std::string());
            }
            if (msg.empty()) msg = "手動委託遭風控閘門攔截，未能送出（請檢查系統與券商連線狀態）";
            const int status = (code == "broker_unhealthy" || code == "recovery_pending") ? 503 : 400;
            throw HttpError(status, msg);
        }
        return ok_json(res);
    });
}

HttpResponse list_orders(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    Json out = Json::array();
    for (const auto& o : ctx.store.ledger(a).list_orders(200)) out.push_back(codec::encode_order(o));
    return ok_json(out);
}

HttpResponse cancel_order(AppContext& ctx, const HttpRequest& req, const RouteParams& p) {
    const BrokerType a = ctx.account_of(req);
    const std::string id = p.at("order_id");
    MutationOptions o;
    Json res = ctx.mutate(a, o, [id](engine::EngineContext& e, engine::OrderGateway&) { return engine::cancel_order_by_id(e, id); });
    ctx.refresh(a);
    return ok_json(res);
}

HttpResponse resolve_review(AppContext& ctx, const HttpRequest& req, const RouteParams& p) {
    const BrokerType a = ctx.account_of(req);
    const Json body = require_object_body(req);
    Validation v;
    BodyModel m(body, v);
    engine::ReviewRequest r;
    const std::string action = m.literal("action", {"mark_cancelled", "mark_filled"}, "mark_cancelled");
    r.fill_price = m.opt_dec<core::Px>("fill_price", NumBounds{"0", "", "", ""});
    if (const auto q = m.opt_int("filled_quantity", NumBounds{"0", "", "", ""})) r.filled_quantity = core::Shares::of(*q);
    r.fee = m.opt_dec<core::Money>("fee_usd", NumBounds{"", "0", "", ""});
    r.broker_order_id = m.opt_str("broker_order_id", 64).value_or("");
    r.note = m.str("note", std::string(), 200);
    const auto body_key = m.opt_str("idempotency_key", 128);
    v.check();
    r.order_id = p.at("order_id");
    r.action = action == "mark_filled" ? engine::ReviewAction::MarkFilled : engine::ReviewAction::MarkCancelled;
    std::optional<std::string> key;
    if (r.action == engine::ReviewAction::MarkFilled) key = require_idempotency_key(req, body_key);
    else key = optional_idempotency_key(req, body_key);
    r.idempotency_key = key.value_or("");
    const auto run = [&]() {
        MutationOptions o;
        o.idempotency_key = key;
        o.unknown_outcome_on_timeout = r.action == engine::ReviewAction::MarkFilled;
        Json res = ctx.mutate(a, o, [r](engine::EngineContext& e, engine::OrderGateway&) { return engine::resolve_review_order(e, r); });
        ctx.refresh(a);
        return ok_json(res);
    };
    if (key && r.action == engine::ReviewAction::MarkFilled) return with_replay(ctx, a, *key, req, [&](bool) { return run(); });
    return run();
}

HttpResponse reverse_fill(AppContext& ctx, const HttpRequest& req, const RouteParams& p) {
    const BrokerType a = ctx.account_of(req);
    const Json body = require_object_body(req);
    Validation v;
    BodyModel m(body, v);
    const std::string note = m.str("note", std::string(), 200);
    v.check();
    const std::string id = p.at("order_id");
    MutationOptions o;
    Json res = ctx.mutate(a, o, [id, note](engine::EngineContext& e, engine::OrderGateway&) { return engine::reverse_manual_fill(e, id, note); });
    ctx.refresh(a);
    return ok_json(res);
}

HttpResponse list_comp(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    const auto status = req.query_param("status");
    Json out = Json::array();
    for (const auto& c : ctx.store.ledger(a).list_compensation_orders_safe(status).valid) out.push_back(codec::encode_comp(c));
    return ok_json(out);
}

HttpResponse cancel_comp(AppContext& ctx, const HttpRequest& req, const RouteParams& p) {
    const BrokerType a = ctx.account_of(req);
    const std::string id = p.at("comp_id");
    MutationOptions o;
    Json res = ctx.mutate(a, o, [id](engine::EngineContext& e, engine::OrderGateway&) {
        return codec::encode_comp(engine::cancel_compensation_order(e, id));
    });
    ctx.refresh(a);
    return ok_json(res);
}

HttpResponse flush_comp(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const bool simulate_open = query_bool(req, "simulate_open", false);
    const BrokerType a = ctx.account_of(req);
    const bool force = simulate_open && core::is_paper(a);
    MutationOptions o;
    o.on_late = [&ctx, a](const Json& r) {
        if (r.is_array() && !r.empty()) {
            ctx.notify_json(a, r);
            ctx.refresh(a, r);
        } else {
            ctx.refresh(a);
        }
    };
    Json results = ctx.mutate(a, o, [force](engine::EngineContext& e, engine::OrderGateway& gw) {
        return events_to_json(engine::process_compensation_queue(e, gw, force));
    });
    if (!results.empty()) ctx.notify_json(a, results);
    ctx.refresh(a, results);
    Json out = Json::object();
    out["processed"] = results.size();
    out["results"] = std::move(results);
    return ok_json(out);
}

}  // namespace

void register_orders_routes(RouteTable& t) {
    t.add("POST", "/api/spot/preview", spot_preview);
    t.add("POST", "/api/spot/order", spot_order);
    t.add("GET", "/api/orders", list_orders);
    t.add("POST", "/api/orders/{order_id}/cancel", cancel_order);
    t.add("POST", "/api/orders/{order_id}/resolve-review", resolve_review);
    t.add("POST", "/api/orders/{order_id}/reverse-manual-fill", reverse_fill);
    t.add("GET", "/api/compensation", list_comp);
    t.add("POST", "/api/compensation/{comp_id}/cancel", cancel_comp);
    t.add("POST", "/api/compensation/flush", flush_comp);
}

}  // namespace gt::api
