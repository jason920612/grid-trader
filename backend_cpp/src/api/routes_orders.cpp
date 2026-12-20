// GridTrader route C - M4-C2 spot / order / compensation routes (backend/main.py 3437-3507, 3725-3786, 3819-3903):
//   POST /api/spot/preview                          manual spot preview (read on the strand)
//   POST /api/spot/order                            manual spot order (X-Idempotency-Key required, replayable)
//   GET  /api/orders                                recent orders plus all unresolved records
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
#include "engine/disposition.hpp"
#include "engine/engine_types.hpp"
#include "engine/order_cancel.hpp"
#include "engine/previews.hpp"
#include "engine/manual_orders.hpp"
#include "engine/reverse_fill.hpp"
#include "engine/review_resolution.hpp"
#include "engine/spot_orders.hpp"
#include "engine/spot_receipt.hpp"
#include "storage/codec_comp.hpp"
#include "storage/codec_order.hpp"

#include <algorithm>
#include <set>

namespace gt::api {

Json order_history_json(storage::LedgerDb& ledger) {
    Json out = Json::array();
    std::set<std::string> closed;
    for (const auto& kv : ledger.list_kv_prefix("review_closed:")) closed.insert(kv.first);
    for (const auto& o : ledger.list_recent_and_unresolved_orders()) {
        Json row = engine::order_json(o);
        if (o.status == core::OrderStatus::NeedsReview) {
            if (const auto lock = ledger.get_kv("price_conflict:" + o.id))
                row["review_kind"] = *lock == "cancel_evidence" ? "cancel_unverified" : "price_conflict";
            else if (ledger.get_kv("unverified_cancel:" + o.id)) row["review_kind"] = "cancel_unverified";
        }
        if (!row.contains("review_revision") && closed.contains("review_closed:" + o.id)) {
            row["review_revision"] = engine::review_revision(o);
            row["fee_manually_verified"] = o.fee_manually_verified;
        }
        out.push_back(std::move(row));
    }
    return out;
}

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
    {  // Python validates optional split fields on both BUY and SELL requests.
        const NumBounds nonnegative{"", "0", "", ""};
        const auto merge = [&](const char* name, const char* alias, const auto& value, const auto& legacy) {
            if (v.ok() && m.raw(name) && m.raw(alias) && value != legacy)
                throw HttpError(400, "拆單確認欄位與舊版欄位不一致，請重新整理後再送出。");
            return m.raw(name) ? value : legacy;
        };
        const auto counts = [&](const char* name, const char* alias) -> std::optional<core::Shares> {
            const auto n = merge(name, alias, m.opt_strict_int(name, nonnegative), m.opt_strict_int(alias, nonnegative));
            if (!n) return {};
            return core::Shares::of(*n);
        };
        r.expected_immediate_shares = counts("expected_immediate_shares", "expected_immediate_quantity");
        r.expected_deferred_shares = counts("expected_deferred_shares", "expected_t1_deferred_quantity");
        r.expected_deferred_trade_date = merge("expected_deferred_trade_date", "expected_target_et_date",
            m.opt_str("expected_deferred_trade_date"), m.opt_str("expected_target_et_date"));
    }
    const auto key = m.opt_str("idempotency_key", 128);
    if (m.present("symbol") && v.ok()) {
        if (const auto s = codec::normalize_symbol(sym)) r.symbol = *s;
        else m.field_error("symbol", "標的代號格式無效（僅允許 1~12 碼英數、點或連字號）");
    }
    v.check();
    engine::validate_confirmed_split(r);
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
    return ok_json(ctx.read(a, [r](engine::EngineContext& e, engine::OrderGateway&) {
        return engine::preview_spot_order(e, r);
    }));
}

// main.py / strategy_engine.place_spot_order result shapes (single leg): the fill / submit dict with the fee breakdown,
// and _build_spot_idempotent_replay (live order status) for a replayed key.  Queued and TW multi-leg answers are
// the engine's own (already Python-shaped) dicts.
Json shape_spot(engine::EngineContext& e, const Json& raw, const engine::ManualOrderRequest& r, bool replayed) {
    if (!raw.is_object() || raw.value("queued", false) || !raw.contains("order") || !raw["order"].is_object()) return raw;
    // A split can stop at its first rejection. Preserve the same replay error and attach all committed children.
    if (raw.contains("execution_summary") && (replayed || raw.value("idempotent_replay", false)) &&
        !raw.value("unknown", false) && raw.value("sent_quantity", std::int64_t{0}) == 0 &&
        raw.contains("split_orders") && !raw.at("split_orders").empty() &&
        std::all_of(raw.at("split_orders").begin(), raw.at("split_orders").end(), [](const auto& leg) {
            return leg.value("status", std::string()) == "rejected";
        })) {
        const auto note = raw.at("order").value("note", std::string());
        Json refused = raw;
        refused["detail"] = "先前同識別碼委託已遭券商拒單：" + (note.empty() ? std::string("請調整條件後重新下單") : note);
        return refused;
    }
    if (raw.contains("t1_deferred_quantity") || raw.value("split_legs_count", std::int64_t{1}) > 1) return raw;
    if (raw.contains("execution_summary") || (raw.value("partial_failure", false) && !raw.at("unknown").get<bool>())) {
        Json out = raw;
        try { out["broker_cash_usd"] = engine::money_json(e.pools().broker_cash_usd); }
        catch (const std::exception&) { /* Retain the committed split even if the balance read fails. */ }
        return out;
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
    if (px.is_positive()) {
        out["fees"] = engine::fee_breakdown_json(e, r.action, qty, px, r.symbol, fa, e.settings());
    } else {
        const auto leg = codec::decode_order(order);
        if (!core::is_terminal(leg.status) && engine::remaining(leg).is_positive())
            out["execution_summary"] = engine::execution_receipt(&e, {leg}, qty, Json::array(), true).at("execution_summary");
    }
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
            if (g.code() != engine::BlockCode::BrokerUnhealthy && g.code() != engine::BlockCode::RecoveryPending)
                throw HttpError(400, std::string(g.what()));
            const auto blocked = Json::array({Json{{"quantity", r.quantity.count()}, {"reason", g.what()},
                                                   {"block_code", std::string(engine::to_string(g.code()))}}});
            res = engine::execution_receipt(nullptr, {}, r.quantity, blocked, true);
            res["blocked"] = blocked;
        } catch (const engine::SplitPlanChanged& ex) {
            throw HttpError(409, Json{{"detail", ex.what()}, {"code", "split_plan_changed"}}, {});
        } catch (const HttpError& ex) {
            if (ex.status() != 504 && ex.status() != 409) throw;
            // The strand can still be inside place_order. Snapshot only durable rows, never submit or wait on it.
            auto& ldb = ctx.store.ledger(a);
            auto lk = ldb.try_lock_for_guard(1'000);
            if (!lk.owns_lock()) throw;
            auto saved = engine::saved_spot_receipt(ldb, key, r.quantity);
            if (!saved || !saved->contains("execution_summary")) throw;
            saved->erase("idempotent_replay");
            (*saved)["detail"] = ex.detail();
            (*saved)["unknown"] = true;
            auto response = HttpResponse::json(ex.status(), *saved);
            response.headers = ex.response().headers;
            response.set("X-Order-Outcome", "unknown");
            return response;
        }
        if (res.is_object() && res.contains("event")) ctx.notify_json(a, res);
        ctx.refresh(a);
        if (res.is_object() && res.value("unknown", false)) {
            std::string msg = res.value("message", std::string());
            if (msg.empty() && res.contains("order") && res["order"].is_object()) msg = res["order"].value("note", std::string());
            if (msg.empty()) msg = "手動委託回應狀態不明，已鎖定待對帳確認，請至歷史委託檢查";
            if (msg.find("不明") == std::string::npos) msg = "手動委託回應狀態不明：" + msg;
            if (res.contains("execution_summary")) {
                res["detail"] = msg;
                auto response = HttpResponse::json(400, res);
                response.headers.push_back(Header{"X-Order-Outcome", "unknown"});
                return response;
            }
            throw HttpError(400, msg, {Header{"X-Order-Outcome", "unknown"}});
        }
        // P1-01: if OrderGateway blocked every leg (sent_quantity == 0, no order created), NEVER return 200 or cache
        // the idempotency key in with_replay! Return explicit 503/400 with the real block reason.
        if (res.contains("detail") && res.contains("execution_summary")) return HttpResponse::json(400, res);
        const bool blocked = res.contains("execution_summary") && res.at("execution_summary").value("blocked_shares", 0LL) > 0;
        if (res.is_object() && (blocked || !res.value("queued", false)) && res.value("sent_quantity", std::int64_t{0}) == 0 &&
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
            if (res.contains("execution_summary")) {
                if (blocked && !res.value("submitted", false) && !res.value("unknown", false))
                    res["definitely_unsent"] = true;
                if (res.contains("compensation")) msg += "。本日委託未送出，次一交易日預約已保存，請勿重複預約。";
                res["detail"] = msg;
                return HttpResponse::json(status, res);
            }
            throw HttpError(status, msg);
        }
        return ok_json(res);
    });
}

HttpResponse last_reconciliation(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    return ok_json(ctx.read(ctx.account_of(req), [](engine::EngineContext& e, engine::OrderGateway&) {
        auto report = e.runtime().last_reconciliation;
        if (!report.is_object() || !report.contains("status"))
            report = Json{{"status", e.profile().paper ? "paper_simulated" : "unavailable"},
                          {"message", e.profile().paper ? "模擬盤本機撮合，免外部券商對帳" : "尚未取得庫存，請重新同步。"}};
        if (!report.contains("positions_verified")) report["positions_verified"] = false;
        return report;
    }));
}

HttpResponse list_orders(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    auto& ldb = ctx.store.ledger(a);
    auto lk = ldb.try_lock_for_guard(2'000);
    if (!lk.owns_lock()) throw HttpError(503, "帳號帳本暫忙，請稍後重新整理");
    return ok_json(order_history_json(ldb));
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
    if (body.contains("expected_revision")) r.expected_revision = body.at("expected_revision");
    r.fee_only = m.boolean("fee_only", false);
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
        o.local_review = true;
        Json res;
        try {
            res = ctx.mutate(a, o, [r](engine::EngineContext& e, engine::OrderGateway&) { return engine::resolve_review_order(e, r); });
        } catch (const engine::EngineError&) {
            // A newer broker fill can commit before the stale manual request is refused.
            ctx.refresh(a);
            throw;
        }
        ctx.refresh(a);
        return ok_json(res);
    };
    if (key) return with_replay(ctx, a, *key, req, [&](bool) { return run(); }, engine::review_request_digest(r));
    return run();
}

HttpResponse reverse_fill(AppContext& ctx, const HttpRequest& req, const RouteParams& p) {
    const BrokerType a = ctx.account_of(req);
    const Json body = require_object_body(req);
    Validation v;
    BodyModel m(body, v);
    const std::string note = m.str("note", std::string(), 200);
    const auto body_key = m.opt_str("idempotency_key", 128);
    v.check();
    const std::string id = p.at("order_id");
    MutationOptions o;
    o.idempotency_key = optional_idempotency_key(req, body_key);
    o.local_review = true;
    const Json revision = body.contains("expected_revision") ? body.at("expected_revision") : Json(nullptr);
    Json res = ctx.mutate(a, o, [id, note, revision](engine::EngineContext& e, engine::OrderGateway&) {
        return engine::reverse_manual_fill(e, id, note, revision);
    });
    ctx.refresh(a);
    return ok_json(res);
}

HttpResponse list_comp(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    const auto status = req.query_param("status");
    auto& ldb = ctx.store.ledger(a);
    auto lk = ldb.try_lock_for_guard(2'000);
    if (!lk.owns_lock()) throw HttpError(503, "帳號帳本暫忙，請稍後重新整理");
    Json out = Json::array();
    for (const auto& c : ldb.list_compensation_orders_safe(status).valid) out.push_back(codec::encode_comp(c));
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

HttpResponse reconcile_disposition_reserve(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    const Json body = require_object_body(req);
    Validation v;
    BodyModel m(body, v);
    const std::string raw_sym = m.str("symbol");
    const bool confirm = m.boolean("confirm_not_reserved", false);
    v.check();
    const auto sym = codec::normalize_symbol(raw_sym);
    if (!sym) throw HttpError(400, "無效的標的代號格式");
    MutationOptions o;
    o.unknown_outcome_on_timeout = false;
    Json out = ctx.mutate(a, o, [s = *sym, confirm](engine::EngineContext& e, engine::OrderGateway&) {
        const auto res = engine::reconcile_disposition_pending_reserve(e, s, confirm);
        return Json{{"ok", res.resolved},
                    {"had_pending", res.had_pending},
                    {"broker_reserved", res.broker_reserved.count()},
                    {"status", res.status},
                    {"message", res.message}};
    });
    ctx.refresh(a);
    return ok_json(out);
}

}  // namespace

void register_orders_routes(RouteTable& t) {
    t.add("POST", "/api/spot/preview", spot_preview);
    t.add("POST", "/api/spot/order", spot_order);
    t.add("GET", "/api/orders", list_orders);
    t.add("GET", "/api/reconciliation", last_reconciliation);
    t.add("POST", "/api/orders/{order_id}/cancel", cancel_order);
    t.add("POST", "/api/orders/{order_id}/resolve-review", resolve_review);
    t.add("POST", "/api/orders/{order_id}/reverse", reverse_fill);
    t.add("POST", "/api/orders/{order_id}/reverse-manual-fill", reverse_fill);
    t.add("GET", "/api/compensation", list_comp);
    t.add("POST", "/api/compensation/{comp_id}/cancel", cancel_comp);
    t.add("POST", "/api/compensation/flush", flush_comp);
    t.add("POST", "/api/disposition/reconcile-reserve", reconcile_disposition_reserve);
}

}  // namespace gt::api
