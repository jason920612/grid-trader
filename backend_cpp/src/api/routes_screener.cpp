// GridTrader route C - Phase 2 stock universe & financial screener HTTP routes (see routes_screener.hpp).
//   GET  /api/screener/stocks    filterable/sortable stock & ETF universe + sector counts + watchlist flags
//   GET  /api/screener/presets   one-click strategy filter presets for the active market
//   POST /api/screener/refresh   trigger background daily cache refresh (rate-limited, non-blocking)
#include "api/routes_screener.hpp"

#include "api/dto.hpp"
#include "api/screener_service.hpp"
#include "core/fixed.hpp"
#include "core/text.hpp"
#include "engine/watchlist.hpp"
#include "storage/codec_common.hpp"

#include <set>

namespace gt::api {
namespace {

using core::BrokerType;
namespace codec = storage::codec;

std::optional<std::int64_t> query_bp2(const HttpRequest& req, std::string_view key) {
    const auto raw = req.query_param(key);
    if (!raw) return std::nullopt;
    const std::string s = std::string(core::text::py_strip(*raw));
    if (s.empty()) return std::nullopt;
    const auto dec = core::parse_ratio(s);
    if (!dec) throw HttpError(400, std::string("篩選參數 ") + std::string(key) + " 數值格式無效");
    return core::mul_div_or_throw(dec->raw(), 1, 1'000'000, core::Round::HalfEven);
}

std::optional<std::int64_t> query_opt_i64(const HttpRequest& req, std::string_view key) {
    const auto raw = req.query_param(key);
    if (!raw) return std::nullopt;
    const std::string s = std::string(core::text::py_strip(*raw));
    if (s.empty()) return std::nullopt;
    const auto dec = core::parse_ratio(s);
    if (!dec) throw HttpError(400, std::string("篩選參數 ") + std::string(key) + " 數值格式無效");
    return core::mul_div_or_throw(dec->raw(), 1, core::Ratio::kScale, core::Round::HalfEven);
}

bool truthy_q(const HttpRequest& req, std::string_view key) {
    const auto raw = req.query_param(key);
    if (!raw) return false;
    const std::string low = core::text::ascii_lower(core::text::py_strip(*raw));
    return low == "1" || low == "true" || low == "yes";
}

core::Market resolve_market(const HttpRequest& req, BrokerType acct) {
    if (const auto m = req.query_param("market")) {
        const std::string up = core::text::ascii_upper(core::text::py_strip(*m));
        if (up == "TW") return core::Market::TW;
        if (up == "US") return core::Market::US;
    }
    return core::market_of(acct);
}

Json opt_bp2_json(const std::optional<std::int64_t>& v) {
    return v ? codec::raw_to_json(*v, 2) : Json(nullptr);
}

Json opt_px4_json(const std::optional<std::int64_t>& v) {
    return v ? codec::raw_to_json(*v, 4) : Json(nullptr);
}

Json opt_i64_json(const std::optional<std::int64_t>& v) {
    return v ? Json(*v) : Json(nullptr);
}

Json encode_meta(const ScreenerMetaView& m) {
    Json j = Json::object();
    j["last_refresh"] = m.last_refresh;
    j["last_error"] = m.last_error;
    j["count"] = m.count;
    j["refreshing"] = m.refreshing;
    return j;
}

Json encode_stock(const storage::ScreenerStock& r, const std::set<std::string>& wl_set) {
    Json j = Json::object();
    j["market"] = r.market == core::Market::TW ? "TW" : "US";
    j["symbol"] = r.symbol;
    j["name"] = r.name.empty() ? r.symbol : r.name;
    j["name_en"] = r.name_en;
    j["sector"] = r.sector.empty() ? (r.asset_type == "etf" ? "ETF" : "其他") : r.sector;
    j["asset_type"] = r.asset_type;
    j["exchange"] = r.exchange;
    j["price"] = opt_px4_json(r.price_raw);
    j["change_pct"] = opt_bp2_json(r.change_pct_bp);
    j["high_52w"] = opt_px4_json(r.high_52w_raw);
    j["drawdown_52w_pct"] = opt_bp2_json(r.drawdown_52w_bp);
    j["pe"] = opt_bp2_json(r.pe_bp);
    j["pb"] = opt_bp2_json(r.pb_bp);
    j["dividend_yield_pct"] = opt_bp2_json(r.dividend_yield_bp);
    j["revenue_yoy_pct"] = opt_bp2_json(r.revenue_yoy_bp);
    j["gross_margin_pct"] = opt_bp2_json(r.gross_margin_bp);
    j["roe_pct"] = opt_bp2_json(r.roe_bp);
    j["market_cap_m"] = opt_i64_json(r.market_cap_m);
    j["volume"] = opt_i64_json(r.volume);
    j["in_watchlist"] = wl_set.count(r.symbol) != 0;
    j["updated_at"] = r.updated_at;
    return j;
}

Json build_presets(core::Market m) {
    const bool tw = m == core::Market::TW;
    Json arr = Json::array();
    arr.push_back(Json{{"id", "high_yield"},
                       {"label", "高殖利率價值股"},
                       {"description", tw ? "殖利率 ≥ 4.5% · 本益比 ≤ 20" : "殖利率 ≥ 2.8% · 本益比 ≤ 24"}});
    arr.push_back(Json{{"id", "high_growth_tech"},
                       {"label", "高成長獲利股"},
                       {"description", tw ? "營收年增 ≥ 15% · 毛利率 ≥ 25%" : "營收年增 ≥ 15% · 毛利率 ≥ 40%"}});
    arr.push_back(Json{{"id", "deep_dip_quality"},
                       {"label", "績優股深跌區"},
                       {"description", "ROE ≥ 12% · 距 52 週高點回檔 ≥ 12%"}});
    arr.push_back(Json{{"id", "quality_moat"},
                       {"label", "高 ROE 護城河"},
                       {"description", tw ? "ROE ≥ 18% · 毛利率 ≥ 30%" : "ROE ≥ 18% · 毛利率 ≥ 40%"}});
    arr.push_back(Json{{"id", "popular_core"},
                       {"label", "大型權值股"},
                       {"description", tw ? "市值 ≥ 500 億新台幣" : "市值 ≥ 500 億美元"}});
    return arr;
}

// Resolve the current market's shared watchlist symbols without blocking trading strands.
std::vector<std::string> market_watchlist_symbols(AppContext& ctx, core::Market m) {
    const BrokerType rep = m == core::Market::TW ? BrokerType::PaperTw : BrokerType::Paper;
    const Json wl = dto::watchlist(ctx.store, rep);
    std::vector<std::string> syms;
    for (const auto& item : wl) {
        if (item.value("is_custom_etf", false)) continue;
        const std::string s = item.value("symbol", std::string());
        if (!s.empty()) syms.push_back(s);
    }
    return syms;
}

HttpResponse list_screener_stocks(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType acct = ctx.account_of(req);
    if (ctx.screener == nullptr) throw HttpError(503, "選股快取服務尚未就緒");
    const core::Market m = resolve_market(req, acct);

    storage::ScreenerQuery q;
    q.market = m;
    q.q = req.query_param("q").value_or("");
    q.sector = req.query_param("sector").value_or("");
    q.asset_type = req.query_param("asset_type").value_or("");
    q.preset = req.query_param("preset").value_or("");
    q.only_watchlist = truthy_q(req, "only_watchlist");
    q.pe_min_bp = query_bp2(req, "pe_min");
    q.pe_max_bp = query_bp2(req, "pe_max");
    q.pb_min_bp = query_bp2(req, "pb_min");
    q.pb_max_bp = query_bp2(req, "pb_max");
    q.yield_min_bp = query_bp2(req, "yield_min");
    q.yield_max_bp = query_bp2(req, "yield_max");
    q.rev_yoy_min_bp = query_bp2(req, "rev_yoy_min");
    q.gross_margin_min_bp = query_bp2(req, "gross_margin_min");
    q.roe_min_bp = query_bp2(req, "roe_min");
    q.market_cap_min_m = query_opt_i64(req, "market_cap_min_m");
    q.drawdown_max_bp = query_bp2(req, "drawdown_max");
    q.change_min_bp = query_bp2(req, "change_min");
    q.change_max_bp = query_bp2(req, "change_max");
    if (const auto sb = req.query_param("sort_by"); sb && !core::text::py_strip(*sb).empty()) {
        q.sort_by = std::string(core::text::py_strip(*sb));
    }
    if (const auto sd = req.query_param("sort_dir"); sd && !core::text::py_strip(*sd).empty()) {
        q.sort_dir = std::string(core::text::py_strip(*sd));
    }
    q.limit = static_cast<int>(query_int(req, "limit", 60, NumBounds{"", "1", "", "200"}));
    q.offset = static_cast<int>(query_int(req, "offset", 0, NumBounds{"", "0", "", "100000"}));

    const std::vector<std::string> wl_syms = market_watchlist_symbols(ctx, m);
    q.watchlist_symbols = wl_syms;
    const std::set<std::string> wl_set(wl_syms.begin(), wl_syms.end());

    const auto page = ctx.screener->query(q);
    const auto sectors = ctx.screener->list_sectors(m);
    const auto meta = ctx.screener->meta(m);

    Json items = Json::array();
    for (const auto& r : page.items) items.push_back(encode_stock(r, wl_set));

    Json sec_arr = Json::array();
    for (const auto& s : sectors) sec_arr.push_back(Json{{"sector", s.sector}, {"count", s.count}});

    Json out = Json::object();
    out["market"] = m == core::Market::TW ? "TW" : "US";
    out["total"] = page.total;
    out["limit"] = q.limit;
    out["offset"] = q.offset;
    out["items"] = std::move(items);
    out["sectors"] = std::move(sec_arr);
    out["presets"] = build_presets(m);
    out["watchlist_symbols"] = wl_syms;
    out["meta"] = encode_meta(meta);
    return ok_json(out);
}

HttpResponse list_screener_presets(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType acct = ctx.account_of(req);
    const core::Market m = resolve_market(req, acct);
    return ok_json(Json{{"market", m == core::Market::TW ? "TW" : "US"}, {"presets", build_presets(m)}});
}

HttpResponse refresh_screener(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType acct = ctx.account_of(req);
    if (ctx.screener == nullptr) throw HttpError(503, "選股快取服務尚未就緒");
    const core::Market m = resolve_market(req, acct);
    const auto res = ctx.screener->trigger_refresh(m);
    Json out = Json::object();
    out["ok"] = true;
    out["started"] = res.started;
    out["message"] = res.message;
    out["meta"] = encode_meta(res.meta);
    return ok_json(out);
}

}  // namespace

void register_screener_routes(RouteTable& table) {
    table.add("GET", "/api/screener/stocks", list_screener_stocks);
    table.add("GET", "/api/screener/presets", list_screener_presets);
    table.add("POST", "/api/screener/refresh", refresh_screener);
}

}  // namespace gt::api
