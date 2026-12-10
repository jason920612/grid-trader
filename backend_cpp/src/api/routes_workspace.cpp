// GridTrader Stage 2 - Chart drawings, terminal layouts, and Classic Spot Grid routes (see routes_workspace.hpp).
#include "api/routes_workspace.hpp"

#include "api/dashboard_live.hpp"
#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "engine/classic_grid.hpp"
#include "engine/classic_grid_ai.hpp"
#include "engine/classic_grid_edit.hpp"
#include "engine/order_guards.hpp"
#include "market/feeds/market_data_provider.hpp"
#include "storage/kbar_store.hpp"

#include <cctype>

namespace gt::api {
namespace {

using core::BrokerType;
using core::Money;
using core::Px;
using core::Ratio;
namespace codec = storage::codec;

constexpr std::size_t kMaxWorkspacePayloadBytes = 256 * 1024;  // 256 KB cap for drawings / layouts JSON
constexpr const char* kDrawingsKvPrefix = "chart_drawings:";
constexpr const char* kTerminalLayoutsKv = "terminal_layouts_v1";

std::string validate_drawing_key(const HttpRequest& req) {
    const auto raw = req.query_param("key");
    if (!raw || raw->empty() || raw->size() > 64) {
        throw HttpError(400, "缺少或無效的圖表畫線識別鍵 key（需 1~64 字元）");
    }
    for (const char ch : *raw) {
        const unsigned char u = static_cast<unsigned char>(ch);
        const bool ok = std::isalnum(u) != 0 || ch == ':' || ch == '.' || ch == '_' || ch == '-';
        if (!ok) throw HttpError(400, "圖表畫線識別鍵包含不允許的字元");
    }
    return *raw;
}

HttpResponse get_chart_drawings(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const std::string key = validate_drawing_key(req);
    const auto raw = ctx.store.config().get_kv(std::string(kDrawingsKvPrefix) + key);
    Json items = Json::array();
    if (raw && !raw->empty()) {
        const Json parsed = Json::parse(*raw, nullptr, false);
        if (parsed.is_array()) {
            items = parsed;
        } else if (parsed.is_object() && parsed.contains("items") && parsed["items"].is_array()) {
            items = parsed["items"];
        }
    }
    Json out = Json::object();
    out["key"] = key;
    out["items"] = std::move(items);
    return ok_json(out);
}

HttpResponse put_chart_drawings(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    if (ctx.store.config().read_only()) throw HttpError(403, "唯讀模式不允許儲存畫線資料");
    if (req.body.size() > kMaxWorkspacePayloadBytes) throw HttpError(413, "畫線資料超過上限（256 KB）");
    const std::string key = validate_drawing_key(req);
    const Json body = require_object_body(req);
    if (!body.contains("items") || !body["items"].is_array()) {
        throw HttpError(400, "請提供 items 陣列欄位");
    }
    if (body["items"].size() > 500) throw HttpError(400, "單一標的畫線數量上限為 500 筆");
    const std::string serialized = body["items"].dump();
    if (serialized.size() > kMaxWorkspacePayloadBytes) throw HttpError(413, "畫線資料超過上限（256 KB）");
    const std::string now = core::format_iso_utc(ctx.clock.now_utc_ms());
    ctx.store.config().set_kv(std::string(kDrawingsKvPrefix) + key, serialized, now);
    Json out = Json::object();
    out["key"] = key;
    out["count"] = body["items"].size();
    out["saved_at"] = now;
    return ok_json(out);
}

HttpResponse get_terminal_layouts(AppContext& ctx, const HttpRequest&, const RouteParams&) {
    const auto raw = ctx.store.config().get_kv(kTerminalLayoutsKv);
    Json layout = Json::object();
    if (raw && !raw->empty()) {
        const Json parsed = Json::parse(*raw, nullptr, false);
        if (parsed.is_object()) layout = parsed;
    }
    return ok_json(layout);
}

HttpResponse put_terminal_layouts(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    if (ctx.store.config().read_only()) throw HttpError(403, "唯讀模式不允許儲存排版設定");
    if (req.body.size() > kMaxWorkspacePayloadBytes) throw HttpError(413, "排版設定超過上限（256 KB）");
    const Json body = require_object_body(req);
    const std::string serialized = body.dump();
    if (serialized.size() > kMaxWorkspacePayloadBytes) throw HttpError(413, "排版設定超過上限（256 KB）");
    const std::string now = core::format_iso_utc(ctx.clock.now_utc_ms());
    ctx.store.config().set_kv(kTerminalLayoutsKv, serialized, now);
    Json out = Json::object();
    out["status"] = "ok";
    out["saved_at"] = now;
    return ok_json(out);
}

engine::ClassicGridParams parse_classic_grid_body(const Json& body, bool is_create) {
    Validation v;
    BodyModel m(body, v);
    engine::ClassicGridParams p;
    const std::string raw_sym = m.str("symbol", std::string());
    if (const auto s = codec::normalize_symbol(raw_sym)) {
        p.symbol = *s;
    } else {
        m.field_error("symbol", "標的代號格式無效");
    }
    if (const auto nm = m.opt_str("name", 80)) p.name = *nm;
    p.lower_price = m.dec<Px>("lower_price", std::nullopt, NumBounds{"0", "", "", ""});
    p.upper_price = m.dec<Px>("upper_price", std::nullopt, NumBounds{"0", "", "", ""});
    p.grid_count = m.integer("grid_count", 10, NumBounds{"", "2", "", "60"});
    const std::string gm = m.literal("grid_mode", {"arithmetic", "geometric"}, "arithmetic");
    p.grid_mode = storage::enum_from<storage::ClassicGridMode>(gm).value_or(storage::ClassicGridMode::Arithmetic);
    p.budget_usd = m.dec<Money>("budget_usd", std::nullopt, NumBounds{is_create ? "10" : "0", "", "", ""});
    p.slippage_limit_pct = m.dec<Ratio>("slippage_limit_pct", Ratio::from_raw(30'000'000), NumBounds{"", "0", "", "10"});
    p.trigger_price = m.opt_dec<Px>("trigger_price");
    p.take_profit_price = m.opt_dec<Px>("take_profit_price");
    p.stop_loss_price = m.opt_dec<Px>("stop_loss_price");
    p.initial_buy_enabled = m.boolean("initial_buy_enabled", true);
    p.trailing_up_enabled = m.boolean("trailing_up_enabled", false);
    p.trailing_up_cap_price = m.opt_dec<Px>("trailing_up_cap_price");
    p.current_price = m.opt_dec<Px>("current_price");
    v.check();
    return p;
}

HttpResponse recommend_classic_grid_route(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    const core::Market m = core::market_of(a);
    const Json body = require_object_body(req);
    Validation v;
    BodyModel bm(body, v);
    engine::ClassicGridAiParams params;
    const std::string raw_sym = bm.str("symbol", std::string());
    if (const auto s = codec::normalize_symbol(raw_sym)) {
        params.symbol = *s;
    } else {
        bm.field_error("symbol", "標的代號格式無效");
    }
    params.horizon_days = bm.integer("horizon_days", 60, NumBounds{"", "30", "", "120"});
    if (params.horizon_days != 30 && params.horizon_days != 60 && params.horizon_days != 120) {
        bm.field_error("horizon_days", "智能參數天數僅支援 30、60 或 120 日");
    }
    const Money default_budget = (m == core::Market::TW) ? Money::from_units(100'000) : Money::from_units(2'000);
    params.budget_usd = bm.dec<Money>("budget_usd", default_budget, NumBounds{"0", "", "", ""});
    params.initial_buy_enabled = bm.boolean("initial_buy_enabled", true);
    params.slippage_limit_pct = bm.dec<Ratio>("slippage_limit_pct", Ratio::from_raw(30'000'000), NumBounds{"", "0", "", "10"});
    params.current_price = bm.opt_dec<Px>("current_price");
    if (params.current_price && !params.current_price->is_positive()) {
        bm.field_error("current_price", "參考市價必須大於 0");
    }
    v.check();

    try {
        params.symbol = engine::validate_symbol_for_market(m, params.symbol);
    } catch (const engine::EngineError& e) {
        throw HttpError(400, std::string(e.what()));
    } catch (const std::logic_error& e) {
        throw HttpError(400, std::string(e.what()));
    }

    // Fetch historical daily K-bars OFF-STRAND so external HTTP cache misses never stall live trading execution.
    const int fetch_days = static_cast<int>(params.horizon_days + 25);
    std::vector<storage::KBar> fetched_bars;
    std::string data_source = "unavailable";
    feeds::MarketDataProvider* md = ctx.market_data ? ctx.market_data(a) : nullptr;
    if (md != nullptr) {
        try {
            const std::string check_date = md->effective_market_date();
            auto r = md->get_kbars_with_source(params.symbol, fetch_days, core::is_paper(a), false, check_date);
            fetched_bars = std::move(r.bars);
            data_source = std::string(feeds::to_string(r.source));
        } catch (const std::exception&) {
            data_source = "unavailable";
        }
    }
    if (fetched_bars.empty() && ctx.kbar_store != nullptr) {
        if (auto series = ctx.kbar_store->load(std::string(core::to_string(m)), params.symbol);
            series && !series->bars.empty()) {
            fetched_bars = std::move(series->bars);
            if (fetched_bars.size() > static_cast<std::size_t>(fetch_days)) {
                fetched_bars.erase(fetched_bars.begin(), fetched_bars.end() - fetch_days);
            }
            data_source = "cache";
        }
    }

    try {
        return ok_json(ctx.read(a, [params, bars = std::move(fetched_bars), data_source = std::move(data_source)](
                                       engine::EngineContext& e, engine::OrderGateway&) -> Json {
            return engine::recommend_classic_grid(e, params, bars, data_source);
        }));
    } catch (const engine::EngineError& e) {
        throw HttpError(400, std::string(e.what()));
    }
}

HttpResponse preview_classic_grid_route(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    const Json body = require_object_body(req);
    const engine::ClassicGridParams params = parse_classic_grid_body(body, false);
    try {
        return ok_json(ctx.read(a, [params](engine::EngineContext& e, engine::OrderGateway&) {
            return engine::preview_classic_grid(e, params);
        }));
    } catch (const engine::EngineError& e) {
        throw HttpError(400, std::string(e.what()));
    }
}

HttpResponse create_classic_grid_route(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    const Json body = require_object_body(req);
    engine::ClassicGridParams params = parse_classic_grid_body(body, true);
    std::optional<std::string> body_key;
    if (body.contains("idempotency_key") && body["idempotency_key"].is_string()) {
        body_key = body["idempotency_key"].get<std::string>();
    }
    params.idempotency_key = require_idempotency_key(req, body_key);
    return with_replay(ctx, a, params.idempotency_key, req, [&](bool /*replayed*/) {
        MutationOptions o;
        o.idempotency_key = params.idempotency_key;
        o.unknown_outcome_on_timeout = true;
        o.on_late = [&ctx, a](const Json&) { ctx.refresh(a); };
        Json out;
        try {
            out = ctx.mutate(a, o, [params](engine::EngineContext& e, engine::OrderGateway& gw) {
                return engine::create_classic_grid_bot(e, gw, params);
            });
        } catch (const engine::GateBlocked& g) {
            ctx.refresh(a);
            throw HttpError(400, std::string(g.what()));
        } catch (const engine::EngineError& e) {
            throw HttpError(400, std::string(e.what()));
        }
        if (ctx.dashboards != nullptr) ctx.dashboards->invalidate(a);
        ctx.refresh(a);
        return ok_json(out);
    });
}

HttpResponse extract_profit_route(AppContext& ctx, const HttpRequest& req, const RouteParams& params) {
    const BrokerType a = ctx.account_of(req);
    const std::string bot_id = params.at("bot_id");
    const Json body = req.body.empty() ? Json::object() : require_object_body(req);
    Validation v;
    BodyModel m(body, v);
    const auto amount = m.opt_dec<Money>("amount_usd");
    const auto body_key = m.opt_str("idempotency_key", 128);
    v.check();
    const std::string key = require_idempotency_key(req, body_key);
    return with_replay(ctx, a, key, req, [&](bool /*replayed*/) {
        MutationOptions o;
        o.idempotency_key = key;
        o.unknown_outcome_on_timeout = true;
        o.on_late = [&ctx, a](const Json&) { ctx.refresh(a); };
        Json out;
        try {
            out = ctx.mutate(a, o, [bot_id, amount, key](engine::EngineContext& e, engine::OrderGateway&) {
                return engine::extract_classic_grid_profit(e, bot_id, amount, key);
            });
        } catch (const engine::EngineError& e) {
            throw HttpError(400, std::string(e.what()));
        }
        if (ctx.dashboards != nullptr) ctx.dashboards->invalidate(a);
        ctx.refresh(a);
        return ok_json(out);
    });
}

engine::ClassicGridEditParams parse_classic_grid_edit_body(const Json& body) {
    Validation v;
    BodyModel m(body, v);
    engine::ClassicGridEditParams p;
    if (body.contains("name") && !body["name"].is_null()) {
        p.name = m.opt_str("name", 80);
    }
    if (body.contains("lower_price") && !body["lower_price"].is_null()) {
        p.lower_price = m.dec<Px>("lower_price", std::nullopt, NumBounds{"0", "", "", ""});
    }
    if (body.contains("upper_price") && !body["upper_price"].is_null()) {
        p.upper_price = m.dec<Px>("upper_price", std::nullopt, NumBounds{"0", "", "", ""});
    }
    if (body.contains("grid_count") && !body["grid_count"].is_null()) {
        p.grid_count = m.integer("grid_count", 10, NumBounds{"", "2", "", "60"});
    }
    if (body.contains("grid_mode") && !body["grid_mode"].is_null()) {
        const std::string gm = m.literal("grid_mode", {"arithmetic", "geometric"}, "arithmetic");
        p.grid_mode = storage::enum_from<storage::ClassicGridMode>(gm).value_or(storage::ClassicGridMode::Arithmetic);
    }
    if (body.contains("budget_usd") && !body["budget_usd"].is_null()) {
        p.budget_usd = m.dec<Money>("budget_usd", std::nullopt, NumBounds{"0", "", "", ""});
    }
    p.top_up_initial_buy = m.boolean("top_up_initial_buy", false);
    if (body.contains("trigger_price")) {
        p.has_trigger_price = true;
        p.trigger_price = m.opt_dec<Px>("trigger_price");
    }
    if (body.contains("take_profit_price")) {
        p.has_take_profit_price = true;
        p.take_profit_price = m.opt_dec<Px>("take_profit_price");
    }
    if (body.contains("stop_loss_price")) {
        p.has_stop_loss_price = true;
        p.stop_loss_price = m.opt_dec<Px>("stop_loss_price");
    }
    if (body.contains("slippage_limit_pct") && !body["slippage_limit_pct"].is_null()) {
        p.slippage_limit_pct = m.dec<Ratio>("slippage_limit_pct", Ratio::from_raw(30'000'000), NumBounds{"", "0", "", "10"});
    }
    if (body.contains("trailing_up_enabled") && !body["trailing_up_enabled"].is_null()) {
        p.trailing_up_enabled = m.boolean("trailing_up_enabled", false);
    }
    if (body.contains("trailing_up_cap_price")) {
        p.has_trailing_up_cap_price = true;
        p.trailing_up_cap_price = m.opt_dec<Px>("trailing_up_cap_price");
    }
    p.current_price = m.opt_dec<Px>("current_price");
    v.check();
    return p;
}

HttpResponse preview_edit_classic_grid_route(AppContext& ctx, const HttpRequest& req, const RouteParams& params) {
    const BrokerType a = ctx.account_of(req);
    const std::string bot_id = params.at("bot_id");
    const Json body = require_object_body(req);
    const engine::ClassicGridEditParams ep = parse_classic_grid_edit_body(body);
    try {
        return ok_json(ctx.read(a, [bot_id, ep](engine::EngineContext& e, engine::OrderGateway&) {
            return engine::preview_edit_classic_grid_bot(e, bot_id, ep);
        }));
    } catch (const engine::EngineError& e) {
        throw HttpError(400, std::string(e.what()));
    }
}

HttpResponse edit_classic_grid_route(AppContext& ctx, const HttpRequest& req, const RouteParams& params) {
    const BrokerType a = ctx.account_of(req);
    const std::string bot_id = params.at("bot_id");
    const Json body = require_object_body(req);
    engine::ClassicGridEditParams ep = parse_classic_grid_edit_body(body);
    std::optional<std::string> body_key;
    if (body.contains("idempotency_key") && body["idempotency_key"].is_string()) {
        body_key = body["idempotency_key"].get<std::string>();
    }
    ep.idempotency_key = require_idempotency_key(req, body_key);
    return with_replay(ctx, a, ep.idempotency_key, req, [&](bool /*replayed*/) {
        MutationOptions o;
        o.idempotency_key = ep.idempotency_key;
        o.unknown_outcome_on_timeout = true;
        o.on_late = [&ctx, a](const Json&) { ctx.refresh(a); };
        Json out;
        try {
            out = ctx.mutate(a, o, [bot_id, ep](engine::EngineContext& e, engine::OrderGateway& gw) {
                return engine::edit_classic_grid_bot(e, gw, bot_id, ep);
            });
        } catch (const engine::GateBlocked& g) {
            ctx.refresh(a);
            throw HttpError(400, std::string(g.what()));
        } catch (const engine::EngineError& e) {
            throw HttpError(400, std::string(e.what()));
        }
        if (ctx.dashboards != nullptr) ctx.dashboards->invalidate(a);
        ctx.refresh(a);
        return ok_json(out);
    });
}

}  // namespace

void register_workspace_routes(RouteTable& table) {
    table.add("GET", "/api/chart-drawings", get_chart_drawings);
    table.add("PUT", "/api/chart-drawings", put_chart_drawings);
    table.add("GET", "/api/terminal-layouts", get_terminal_layouts);
    table.add("PUT", "/api/terminal-layouts", put_terminal_layouts);
    table.add("POST", "/api/bots/classic-grid/ai-recommend", recommend_classic_grid_route);
    table.add("POST", "/api/bots/classic-grid/preview", preview_classic_grid_route);
    table.add("POST", "/api/bots/classic-grid", create_classic_grid_route);
    table.add("POST", "/api/bots/{bot_id}/classic-grid/preview-edit", preview_edit_classic_grid_route);
    table.add("PUT", "/api/bots/{bot_id}/classic-grid", edit_classic_grid_route);
    table.add("POST", "/api/bots/{bot_id}/extract-profit", extract_profit_route);
}

}  // namespace gt::api
