// GridTrader route C - M4-C1 curated custom-ETF theme catalogs (exact port of backend/engine/etf_themes.py).
//
//   US   BIPARTISAN_ETF_THEMES (7 themes) + ETF_CONSTITUENT_FALLBACK_QUOTES (offline paper fallback only)
//   TW   TW_ETF_THEMES (5 themes)         + TW_ETF_CONSTITUENT_FALLBACK_QUOTES
// Every number is fixed point (weights Ratio, budgets Money in the theme market's currency, prices Px); the text is
// byte-identical to the Python catalog.  A TW account only ever lists TW themes and a US account only US themes
// (Phase 20); find_theme() looks up BOTH catalogs (TW first) like create_custom_etf / get_bipartisan_theme_kbars.
#pragma once

#include "engine/engine_context.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gt::engine::etf {

struct ThemeConstituent {
    std::string symbol;
    std::string name_zh;
    std::string role;
    Ratio target_weight_pct;
};

struct EtfTheme {
    std::string id;
    std::string suggested_ticker;
    std::string name;
    std::string category_badge;
    std::string thesis;            // bipartisan_thesis
    Money recommended_min_budget;  // recommended_min_budget_usd (in the theme market's currency)
    core::Market market{core::Market::US};
    std::vector<ThemeConstituent> constituents;
};

struct FallbackQuote {
    std::string symbol;
    std::string name_zh;
    Px price;
    Px high_52w;
    Px low_52w;
};

const std::vector<EtfTheme>& us_themes();
const std::vector<EtfTheme>& tw_themes();
const std::vector<EtfTheme>& themes_for(core::Market market);
// TW_ETF_THEMES_BY_ID first, then BIPARTISAN_THEMES_BY_ID; nullptr when unknown.
const EtfTheme* find_theme(std::string_view id);

// ETF_CONSTITUENT_FALLBACK_QUOTES (the US table; create / update use it verbatim for the name fallback).
std::optional<FallbackQuote> us_fallback_quote(std::string_view symbol);
// _apply_custom_etf_fill: (TW table when the account is TW) or the US table.
std::optional<FallbackQuote> fallback_quote(core::Market market, std::string_view symbol);

Json theme_json(const EtfTheme& theme);
// get_bipartisan_etf_themes: the account market's catalog enriched with quotes (paper / unhealthy broker: the
// cached-or-fallback market-data quote, never a broker snapshot burst) and the weighted day change.
Json themes_json(EngineContext& ctx);

}  // namespace gt::engine::etf
