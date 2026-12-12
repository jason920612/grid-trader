// GridTrader route C - Manual position TP/SL HTTP routes (see routes_protections.hpp).
#include "api/routes_protections.hpp"

#include "api/dashboard_live.hpp"
#include "core/text.hpp"
#include "engine/position_protections.hpp"

namespace gt::api {
namespace {

using core::BrokerType;

bool truthy_query(const HttpRequest& req, std::string_view key) {
    const auto v = req.query_param(key);
    if (!v) return false;
    const std::string low = core::text::ascii_lower(core::text::py_strip(*v));
    return low == "1" || low == "true" || low == "yes";
}

HttpResponse list_protections(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    const auto attach_alerts = [](HttpResponse& r, bool degraded, const std::string& syms) {
        if (degraded) r.set("X-GridTrader-Snapshot-Degraded", "1");
        if (!syms.empty()) r.set("X-GridTrader-Corrupt-Protections", syms);
    };
    if (const auto snap = ctx.actor(a).snapshot(); snap != nullptr && snap->version > 0) {
        Json arr = Json::array();
        for (const auto& plan : snap->position_protections) {
            arr.push_back(engine::encode_protection_plan(plan));
        }
        std::string syms;
        for (const auto& c : snap->corrupt_protection_plans) {
            const std::string s = c.label.empty() ? c.id : c.label;
            if (!s.empty()) syms += (syms.empty() ? "" : ",") + s;
        }
        HttpResponse r = ok_json(arr);
        attach_alerts(r, snap->snapshot_degraded, syms);
        return r;
    }
    const Json res = ctx.read(a, [](engine::EngineContext& e, engine::OrderGateway&) -> Json {
        Json arr = Json::array();
        for (const auto& plan : engine::list_position_protections(e)) {
            arr.push_back(engine::encode_protection_plan(plan));
        }
        std::string syms;
        for (const auto& c : engine::list_corrupt_position_protections(e)) {
            const std::string s = c.label.empty() ? c.id : c.label;
            if (!s.empty()) syms += (syms.empty() ? "" : ",") + s;
        }
        return Json{{"items", std::move(arr)}, {"corrupt", std::move(syms)}};
    });
    HttpResponse r = ok_json(res["items"]);
    const std::string syms = res.value("corrupt", std::string());
    attach_alerts(r, !syms.empty(), syms);
    return r;
}

HttpResponse put_protection(AppContext& ctx, const HttpRequest& req, const RouteParams& params) {
    const BrokerType a = ctx.account_of(req);
    const std::string sym = params.at("symbol");
    const Json body = require_object_body(req);
    MutationOptions o;
    o.unknown_outcome_on_timeout = false;
    o.on_late = [&ctx, a](const Json&) { ctx.refresh(a); };
    Json out;
    try {
        out = ctx.mutate(a, o, [sym, body](engine::EngineContext& e, engine::OrderGateway&) -> Json {
            const auto plan = engine::save_position_protection_plan(e, sym, body);
            return engine::encode_protection_plan(plan);
        });
    } catch (const engine::ConflictError& e) {
        throw HttpError(409, std::string(e.what()));
    } catch (const engine::EngineError& e) {
        throw HttpError(400, std::string(e.what()));
    } catch (const std::logic_error& e) {
        throw HttpError(400, std::string(e.what()));
    }
    if (ctx.dashboards != nullptr) ctx.dashboards->invalidate(a);
    ctx.refresh(a);
    return ok_json(out);
}

HttpResponse delete_protection(AppContext& ctx, const HttpRequest& req, const RouteParams& params) {
    const BrokerType a = ctx.account_of(req);
    const std::string sym = params.at("symbol");
    const bool clear_history = truthy_query(req, "clear_history");
    MutationOptions o;
    o.unknown_outcome_on_timeout = false;
    o.on_late = [&ctx, a](const Json&) { ctx.refresh(a); };
    Json out;
    try {
        out = ctx.mutate(a, o, [sym, clear_history](engine::EngineContext& e, engine::OrderGateway&) -> Json {
            return engine::delete_position_protection_plan(e, sym, clear_history);
        });
    } catch (const engine::ConflictError& e) {
        throw HttpError(409, std::string(e.what()));
    } catch (const engine::EngineError& e) {
        throw HttpError(400, std::string(e.what()));
    } catch (const std::logic_error& e) {
        throw HttpError(400, std::string(e.what()));
    }
    if (ctx.dashboards != nullptr) ctx.dashboards->invalidate(a);
    ctx.refresh(a);
    return ok_json(out);
}

}  // namespace

void register_protections_routes(RouteTable& table) {
    table.add("GET", "/api/position-protections", list_protections);
    table.add("PUT", "/api/position-protections/{symbol}", put_protection);
    table.add("DELETE", "/api/position-protections/{symbol}", delete_protection);
}

}  // namespace gt::api
