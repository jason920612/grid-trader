// GridTrader route C - M4-C2 custom-ETF routes (backend/main.py 3512-3719, models.py 849-952):
//   GET    /api/custom-etfs/themes                       theme catalog of the account market
//   GET    /api/custom-etfs/themes/{theme_id}/kbars      synthetic theme K-bars (?days=15..10000, ?range=)
//   GET    /api/custom-etfs/{etf_id}/kbars               synthetic NAV K-bars
//   GET    /api/custom-etfs                              enriched rows
//   POST   /api/custom-etfs                              create (X-Idempotency-Key required, replayable)
//   PATCH  /api/custom-etfs/{etf_id}                     name / slippage / constituents
//   DELETE /api/custom-etfs/{etf_id}                     ?transfer_shares_to_manual=bool
//   POST   /api/custom-etfs/{etf_id}/preview             basket plan
//   POST   /api/custom-etfs/{etf_id}/trade               basket trade (X-Idempotency-Key required, replayable)
//   POST   /api/custom-etfs/{etf_id}/compensations/cancel
#include "api/routes_etf.hpp"

#include "api/dto.hpp"
#include "core/text.hpp"
#include "engine/etf/etf_comp.hpp"
#include "engine/etf/etf_crud.hpp"
#include "engine/etf/etf_kbars.hpp"
#include "engine/etf/etf_plan.hpp"
#include "engine/etf/etf_themes.hpp"
#include "engine/etf/etf_trade.hpp"

#include <set>

namespace gt::api {
namespace {

using core::BrokerType;
using core::Ratio;
namespace codec = storage::codec;
const std::string kEtfNotFound = "找不到該自組 ETF";

void range_or_throw(const HttpRequest& req) {
    const auto raw = req.query_param("range");
    if (!raw || core::text::py_strip(*raw).empty()) return;
    std::string rk = core::text::ascii_lower(core::text::py_strip(*raw));
    if (rk == "all") rk = "max";
    for (const char* k : {"1m", "3m", "6m", "1y", "3y", "5y", "10y", "max"}) {
        if (rk == k) return;
    }
    throw HttpError(400, "無效的 K 線區間：" + *raw);
}

std::size_t cp_len(const std::string& s) {
    std::size_t n = 0;
    for (const char c : s) n += (static_cast<unsigned char>(c) & 0xC0U) != 0x80U ? 1 : 0;
    return n;
}

// name: str = Field(min_length=1, max_length=60) + check_name (strip, non-empty).
std::optional<std::string> etf_name(BodyModel& m, bool required) {
    const Json* r = m.raw("name");
    if (r == nullptr || (!required && r->is_null())) {
        if (required) m.validation().add("missing", Json::array({"body", "name"}), "Field required", Json());
        return std::nullopt;
    }
    if (!r->is_string()) {
        m.validation().add("string_type", Json::array({"body", "name"}), "Input should be a valid string", *r);
        return std::nullopt;
    }
    const std::string s = r->get<std::string>();
    if (s.empty()) {
        m.validation().add("string_too_short", Json::array({"body", "name"}), "String should have at least 1 character", *r);
        return std::nullopt;
    }
    if (cp_len(s) > 60) {
        m.validation().add("string_too_long", Json::array({"body", "name"}), "String should have at most 60 characters", *r);
        return std::nullopt;
    }
    const std::string clean(core::text::py_strip(s));
    if (clean.empty()) {
        m.field_error("name", "自組 ETF 名稱不可為空");
        return std::nullopt;
    }
    return clean;
}

// list[CustomETFConstituentInput] (+ _validate_etf_constituent_list as a model validator).
std::optional<std::vector<engine::etf::ConstituentInput>> constituents(BodyModel& m, bool required) {
    const Json* r = m.raw("constituents");
    Validation& v = m.validation();
    if (r == nullptr || (!required && r->is_null())) {
        if (required) v.add("missing", Json::array({"body", "constituents"}), "Field required", Json());
        return std::nullopt;
    }
    if (!r->is_array()) {
        v.add("list_type", Json::array({"body", "constituents"}), "Input should be a valid list", *r);
        return std::nullopt;
    }
    std::vector<engine::etf::ConstituentInput> out;
    const std::size_t before = v.errors().size();
    for (std::size_t i = 0; i < r->size(); ++i) {
        const Json& e = (*r)[i];
        const Json loc = Json::array({"body", "constituents", i});
        if (!e.is_object()) {
            v.add("model_attributes_type", loc, "Input should be a valid dictionary or object to extract fields from", e);
            continue;
        }
        Validation inner;
        BodyModel cm(e, inner);
        engine::etf::ConstituentInput c;
        const std::string sym = cm.str("symbol");
        const auto w = cm.dec<Ratio>("target_weight_pct", std::nullopt, NumBounds{"", "0.01", "", "100"});
        c.name_zh = cm.str("name_zh", std::string(), 60);
        c.role = cm.str("role", std::string(), 60);
        if (inner.ok()) {
            if (const auto s = codec::normalize_symbol(sym)) c.symbol = *s;
            else cm.field_error("symbol", "標的代號格式無效（僅允許 1~12 碼英數、點或連字號）");
            c.target_weight_pct = Ratio::from_raw(codec::round_like_python(e["target_weight_pct"], 2, Ratio::kDecimals, "w"));
            if (c.target_weight_pct < Ratio::from_raw(1'000'000) || c.target_weight_pct > Ratio::from_units(100)) {
                cm.field_error("target_weight_pct", "成分股目標權重須介於 0.01% 至 100% 之間");
            }
            (void)w;
        }
        for (auto err : inner.errors()) {
            Json l = loc;
            for (std::size_t k = 1; k < err["loc"].size(); ++k) l.push_back(err["loc"][k]);
            v.add(err["type"].get<std::string>(), l, err["msg"].get<std::string>(), Json());
        }
        out.push_back(std::move(c));
    }
    if (v.errors().size() != before) return std::nullopt;
    return out;
}

void check_list(BodyModel& m, const std::vector<engine::etf::ConstituentInput>& items) {
    if (items.size() < 2 || items.size() > 12) {
        m.model_error("自組 ETF 成分股數量須介於 2 至 12 檔之間");
        return;
    }
    std::set<std::string> seen;
    Ratio total;
    for (const auto& c : items) {
        if (!seen.insert(c.symbol).second) {
            m.model_error("成分股 " + c.symbol + " 重複，每檔標的僅能出現一次");
            return;
        }
        total += c.target_weight_pct;
    }
    const Ratio diff = total - Ratio::from_units(100);
    if ((diff.is_negative() ? -diff : diff) > Ratio::from_raw(10'000'000)) {
        m.model_error("成分股目標權重總和必須為 100%（目前為 " + core::format_scaled(core::round_to(total, 2, core::Round::HalfEven).raw() / 1'000'000, 2) + "%）");
    }
}

HttpResponse themes(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    return ok_json(ctx.read(a, [](engine::EngineContext& e, engine::OrderGateway&) { return engine::etf::themes_json(e); }));
}

std::int64_t kbar_timeout(const HttpRequest& req, std::int64_t days) {
    const auto rk = core::text::ascii_lower(core::text::py_strip(req.query_param("range").value_or("")));
    return (rk == "3y" || rk == "5y" || rk == "10y" || rk == "max" || rk == "all" || days > 450) ? 30'000 : kReadTimeoutMs;
}

HttpResponse theme_kbars(AppContext& ctx, const HttpRequest& req, const RouteParams& p) {
    const std::int64_t days = query_int(req, "days", 120, NumBounds{"", "15", "", "10000"});
    const BrokerType a = ctx.account_of(req);
    range_or_throw(req);
    const std::string id = p.at("theme_id");
    Json res = ctx.read(
        a, [id, days](engine::EngineContext& e, engine::OrderGateway&) { return engine::etf::get_theme_kbars(e, id, static_cast<int>(days)).value_or(Json()); },
        kbar_timeout(req, days));
    if (res.is_null()) throw HttpError(404, "找不到該主題 ETF 範本");
    return ok_json(res);
}

HttpResponse etf_kbars(AppContext& ctx, const HttpRequest& req, const RouteParams& p) {
    const std::int64_t days = query_int(req, "days", 120, NumBounds{"", "15", "", "10000"});
    const BrokerType a = ctx.account_of(req);
    range_or_throw(req);
    const std::string id = p.at("etf_id");
    Json res = ctx.read(
        a, [id, days](engine::EngineContext& e, engine::OrderGateway&) { return engine::etf::get_custom_etf_kbars(e, id, static_cast<int>(days)).value_or(Json()); },
        kbar_timeout(req, days));
    if (res.is_null()) throw HttpError(404, kEtfNotFound);
    return ok_json(res);
}

HttpResponse list_etfs(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    return ok_json(ctx.read(a, [](engine::EngineContext& e, engine::OrderGateway&) { return engine::etf::list_custom_etfs(e); }));
}

HttpResponse create_etf(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    const Json body = require_object_body(req);
    Validation v;
    BodyModel m(body, v);
    engine::etf::CreateEtfRequest c;
    const std::string ticker = m.str("ticker");
    const auto name = etf_name(m, true);
    c.theme_id = m.str("theme_id", std::string("custom"), 60);
    c.theme_label = m.str("theme_label", std::string(), 60);
    c.thesis = m.str("bipartisan_thesis", std::string(), 400);
    c.slippage_limit_pct = m.dec<Ratio>("slippage_limit_pct", Ratio::from_raw(35'000'000), NumBounds{"", "0", "", "5"});
    const auto items = constituents(m, true);
    const auto body_key = m.opt_str("idempotency_key", 128);
    if (m.present("ticker") && m.raw("ticker")->is_string()) {
        if (const auto t = codec::normalize_symbol(ticker)) c.ticker = *t;
        else m.field_error("ticker", "標的代號格式無效（僅允許 1~12 碼英數、點或連字號）");
    }
    if (v.ok() && items) check_list(m, *items);
    v.check();
    c.name = *name;
    c.constituents = *items;
    const std::string key = require_idempotency_key(req, body_key);
    c.idempotency_key = key;
    return with_replay(ctx, a, key, req, [&](bool /*replayed*/) {
        MutationOptions o;
        o.idempotency_key = key;
        o.on_late = [&ctx, a](const Json&) { ctx.refresh(a); };
        Json res = ctx.mutate(a, o, [c](engine::EngineContext& e, engine::OrderGateway&) { return engine::etf::create_custom_etf(e, c); });
        ctx.refresh(a);
        return ok_json(res);
    });
}

HttpResponse update_etf(AppContext& ctx, const HttpRequest& req, const RouteParams& p) {
    const BrokerType a = ctx.account_of(req);
    const Json body = require_object_body(req);
    Validation v;
    BodyModel m(body, v);
    engine::etf::UpdateEtfRequest u;
    u.name = etf_name(m, false);
    u.slippage_limit_pct = m.opt_dec<Ratio>("slippage_limit_pct", NumBounds{"", "0", "", "5"});
    u.constituents = constituents(m, false);
    (void)m.boolean("allow_unverified_removal", false);
    if (v.ok() && u.constituents) check_list(m, *u.constituents);
    v.check();
    const std::string id = p.at("etf_id");
    MutationOptions o;
    o.unknown_outcome_on_timeout = false;
    Json res = ctx.mutate(a, o, [id, u](engine::EngineContext& e, engine::OrderGateway&) {
        return engine::etf::update_custom_etf(e, id, u).value_or(Json());
    });
    if (res.is_null()) throw HttpError(404, kEtfNotFound);
    ctx.refresh(a);
    return ok_json(res);
}

HttpResponse delete_etf(AppContext& ctx, const HttpRequest& req, const RouteParams& p) {
    const bool transfer = query_bool(req, "transfer_shares_to_manual", false);
    const BrokerType a = ctx.account_of(req);
    const std::string id = p.at("etf_id");
    MutationOptions o;
    o.unknown_outcome_on_timeout = false;
    const Json res = ctx.mutate(a, o, [id, transfer](engine::EngineContext& e, engine::OrderGateway&) -> Json {
        return engine::etf::delete_custom_etf(e, id, transfer);
    });
    if (!res.is_boolean() || !res.get<bool>()) throw HttpError(404, kEtfNotFound);
    ctx.refresh(a);
    Json out = Json::object();
    out["deleted"] = true;
    return ok_json(out);
}

std::pair<engine::etf::TradeRequest, std::optional<std::string>> read_trade(const HttpRequest& req) {
    const Json body = require_object_body(req);
    Validation v;
    BodyModel m(body, v);
    engine::etf::TradeRequest t;
    const std::string action = m.literal("action", {"BUY", "SELL", "REBALANCE"});
    t.budget = m.opt_dec<core::Money>("budget_usd", NumBounds{"0", "", "", "100000000"});
    t.sell_ratio_pct = m.opt_dec<Ratio>("sell_ratio_pct", NumBounds{"0", "", "", "100"});
    const std::string tif = m.literal("tif", {"DAY", "ATC", "ROD", "IOC", "FOK"}, "DAY");
    t.slippage_limit_pct = m.opt_dec<Ratio>("slippage_limit_pct", NumBounds{"", "0", "", "5"});
    t.note = m.str("note", std::string(), 200);
    t.queue_for_open = m.boolean("queue_for_open", false);
    const auto key = m.opt_str("idempotency_key", 128);
    if (v.ok()) {
        if (action == "BUY" && (!t.budget || !t.budget->is_positive())) m.model_error("買進自組 ETF 必須填入大於 0 的投入金額");
        else if (action == "SELL" && (!t.sell_ratio_pct || !t.sell_ratio_pct->is_positive())) {
            m.model_error("賣出自組 ETF 必須填入 1%~100% 的賣出比例 (sell_ratio_pct)");
        }
    }
    v.check();
    t.action = codec::parse_any_enum<storage::EtfTradeAction>(action).value_or(storage::EtfTradeAction::Buy);
    t.tif = codec::parse_any_enum<storage::TifType>(tif).value_or(storage::TifType::Day);
    return {t, key};
}

HttpResponse preview_trade(AppContext& ctx, const HttpRequest& req, const RouteParams& p) {
    const BrokerType a = ctx.account_of(req);
    auto [t, key] = read_trade(req);
    (void)key;
    const std::string id = p.at("etf_id");
    return ok_json(ctx.read(a, [id, t](engine::EngineContext& e, engine::OrderGateway&) { return engine::etf::preview_custom_etf_trade(e, id, t); }));
}

HttpResponse trade(AppContext& ctx, const HttpRequest& req, const RouteParams& p) {
    const BrokerType a = ctx.account_of(req);
    auto [t, body_key] = read_trade(req);
    const std::string key = require_idempotency_key(req, body_key);
    t.idempotency_key = key;
    const std::string id = p.at("etf_id");
    return with_replay(ctx, a, key, req, [&](bool /*replayed*/) {
        MutationOptions o;
        o.idempotency_key = key;
        o.on_late = [&ctx, a](const Json& r) {
            if (r.is_object() && r.contains("event") && !r.value("idempotent_replay", false)) ctx.notify_json(a, r);
            ctx.refresh(a);
        };
        Json res;
        try {
            res = ctx.mutate(a, o, [id, t](engine::EngineContext& e, engine::OrderGateway& gw) { return engine::etf::trade_custom_etf(e, gw, id, t); });
        } catch (const engine::GateBlocked& g) {
            ctx.refresh(a);
            throw HttpError(400, std::string(g.what()));
        }
        if (res.is_object() && res.contains("event") && !res.value("idempotent_replay", false)) ctx.notify_json(a, res);
        ctx.refresh(a);
        if (res.is_object() && res.value("unknown", false)) {
            std::string msg = res.value("message", std::string());
            if (msg.empty()) {
                msg = "自組 ETF 籃子交易含狀態不明委託，請先至歷史委託" + std::string(dto::is_live_account(a) ? "與永豐大戶投 App " : "") +
                      "核對，切勿重複送單";
            }
            if (msg.find("不明") == std::string::npos) msg = "自組 ETF 委託狀態不明：" + msg;
            res["detail"] = msg;
            auto response = HttpResponse::json(400, res);
            response.headers.push_back(Header{"X-Order-Outcome", "unknown"});
            return response;
        }
        return ok_json(res);
    });
}

HttpResponse cancel_comps(AppContext& ctx, const HttpRequest& req, const RouteParams& p) {
    const BrokerType a = ctx.account_of(req);
    const std::string id = p.at("etf_id");
    MutationOptions o;
    Json res = ctx.mutate(a, o, [id](engine::EngineContext& e, engine::OrderGateway&) { return engine::etf::cancel_custom_etf_compensations(e, id); });
    ctx.refresh(a);
    return ok_json(res);
}

}  // namespace

void register_etf_routes(RouteTable& t) {
    t.add("GET", "/api/custom-etfs/themes", themes);
    t.add("GET", "/api/custom-etfs/themes/{theme_id}/kbars", theme_kbars);
    t.add("GET", "/api/custom-etfs/{etf_id}/kbars", etf_kbars);
    t.add("GET", "/api/custom-etfs", list_etfs);
    t.add("POST", "/api/custom-etfs", create_etf);
    t.add("PATCH", "/api/custom-etfs/{etf_id}", update_etf);
    t.add("DELETE", "/api/custom-etfs/{etf_id}", delete_etf);
    t.add("POST", "/api/custom-etfs/{etf_id}/preview", preview_trade);
    t.add("POST", "/api/custom-etfs/{etf_id}/trade", trade);
    t.add("POST", "/api/custom-etfs/{etf_id}/compensations/cancel", cancel_comps);
}

}  // namespace gt::api
