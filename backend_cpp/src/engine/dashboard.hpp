// GridTrader route C - M4-B dashboard snapshot (strategy_engine.py get_dashboard_snapshot, fixed point end to end).
//
// Built on the account strand after every mutation and published inside the immutable AccountSnapshot, so
// src/api/dto_dashboard.cpp renders it without touching the strand, SQLite or the broker.  Valuation uses CACHED
// quotes only (never a network call from the snapshot builder); a missing / unusable quote values the position at
// cost and flags valuation_uses_cost_fallback.  Every human string follows the account market (Phase 20): a TW
// account never reads 美股 / 美元 / $ / T+1 / 美東 / NYSE, a US account never reads 台股 / 台幣 / NT$ / T+2 / 零股 /
// 漲跌停 / 處置股.
#pragma once

#include "engine/engine_context.hpp"

#include <optional>
#include <string>
#include <vector>

namespace gt::engine {

struct PositionView {
    std::string kind;  // "bot" | "manual"
    std::string id;
    std::string symbol;
    std::string name;
    Shares shares;
    Px avg_cost;
    std::optional<Px> price;
    Money market_value;
    Money unrealized;
    bool quote_unavailable{true};
    std::string status;
};

struct DashboardView {
    core::BrokerType account{core::BrokerType::Paper};
    core::Market market{core::Market::US};
    std::string currency;          // TWD / USD
    std::string currency_zh;       // 台幣 / 美元
    std::string currency_symbol;   // NT$ / $
    std::string market_zh;         // 台股 / 美股
    std::string settlement;        // T+2 / T+1
    std::string session_label;
    storage::AccountPools pools;
    Money holdings_value;
    Money net_worth;
    Money reserved_buy;
    Money free_cash;
    Money realized_pnl;
    Money unrealized_pnl;
    std::int64_t active_bots{0};
    std::int64_t paused_bots{0};
    std::int64_t positions{0};
    std::int64_t open_orders{0};
    std::int64_t needs_review{0};
    std::int64_t queued_intents{0};
    bool kill_switch{false};
    bool valuation_uses_cost_fallback{false};
    bool reservation_degraded{false};
    std::vector<PositionView> holdings;
    std::vector<std::string> notices;  // market-semantic summary lines (Phase 20)
    [[nodiscard]] Json to_json() const;
};

DashboardView build_dashboard_view(EngineContext& ctx);
// Every human-readable line of a dashboard view (used by the Phase 20 wording checks).
std::vector<std::string> dashboard_texts(const DashboardView& v);

}  // namespace gt::engine
