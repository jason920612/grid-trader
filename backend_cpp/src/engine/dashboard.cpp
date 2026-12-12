// GridTrader route C - M4-B dashboard snapshot (see dashboard.hpp).
#include "engine/dashboard.hpp"

#include "engine/bot_rules.hpp"
#include "engine/reservations.hpp"

namespace gt::engine {
namespace {

std::optional<Px> cached_price(EngineContext& ctx, const std::string& sym) {
    std::optional<feeds::Quote> q;
    try {
        q = ctx.broker().get_cached_quote(sym);
    } catch (const std::exception&) {
        q.reset();
    }
    if (q && quote_usable_for_valuation(ctx, *q)) return q->price;
    return std::nullopt;
}

PositionView position(EngineContext& ctx, std::string kind, std::string id, std::string symbol, std::string name, Shares shares, Px avg,
                      std::string status) {
    PositionView p;
    p.kind = std::move(kind);
    p.id = std::move(id);
    p.symbol = std::move(symbol);
    p.name = std::move(name);
    p.shares = shares;
    p.avg_cost = avg;
    p.status = std::move(status);
    p.price = cached_price(ctx, p.symbol);
    p.quote_unavailable = !p.price;
    const Money cost = notional_2dp(avg, shares);
    p.market_value = p.price ? notional_2dp(*p.price, shares) : cost;
    p.unrealized = r2(p.market_value - cost);
    return p;
}

}  // namespace

DashboardView build_dashboard_view(EngineContext& ctx) {
    DashboardView v;
    const AccountProfile& prof = ctx.profile();
    const storage::AppSettings s = ctx.settings();
    v.account = ctx.account();
    v.market = ctx.market();
    v.currency = std::string(prof.currency());
    v.currency_zh = std::string(prof.ccy_zh());
    v.currency_symbol = std::string(prof.cur());
    v.market_zh = std::string(prof.market_zh());
    v.settlement = std::string(prof.settle_label());
    v.session_label = ctx.session(&s).label_zh;
    v.pools = ctx.pools();
    v.kill_switch = ctx.kill().latched() || ctx.kill().is_active(s.kill_switch);
    Money realized;
    try {
        realized = ctx.db().total_manual_realized_pnl();
    } catch (const std::exception&) {
        v.reservation_degraded = true;
        v.notices.push_back("⚠️ 已實現損益紀錄讀取異常，部分統計可能不完整");
    }
    for (const auto& b : ctx.db().list_bots_safe().valid) {
        if (bot_paused(b)) {
            ++v.paused_bots;
        } else {
            ++v.active_bots;
        }
        realized += b.realized_profit_usd;
        if (!b.total_shares.is_positive() || b.custom_etf_id) continue;
        v.holdings.push_back(position(ctx, "bot", b.id, b.symbol, b.name, b.total_shares, b.avg_cost, std::string(core::to_string(b.status))));
    }
    for (const auto& m : ctx.db().list_manual_positions_safe().valid) {
        if (!m.shares.is_positive()) continue;
        v.holdings.push_back(position(ctx, "manual", m.symbol, m.symbol, m.symbol, m.shares, m.avg_cost, "manual"));
    }
    for (const auto& h : v.holdings) {
        v.holdings_value += h.market_value;
        v.unrealized_pnl += h.unrealized;
        v.valuation_uses_cost_fallback = v.valuation_uses_cost_fallback || h.quote_unavailable;
    }
    v.positions = static_cast<std::int64_t>(v.holdings.size());
    v.holdings_value = r2(v.holdings_value);
    v.unrealized_pnl = r2(v.unrealized_pnl);
    v.realized_pnl = r2(realized);
    const auto& p = v.pools;
    v.net_worth = r2(p.broker_cash_usd + p.emergency_cash_usd + p.skimmed_cash_pool_usd + p.sgov_parked_usd + v.holdings_value);
    try {
        v.reserved_buy = buy_reservations(ctx, s, {}, true).all;
        v.free_cash = r2(max_money(p.broker_cash_usd - v.reserved_buy, Money{}));
    } catch (const std::exception&) {
        v.reserved_buy = Money{};
        v.free_cash = Money{};  // fail closed on corrupt reservation row
        v.reservation_degraded = true;
    }
    v.open_orders = static_cast<std::int64_t>(ctx.db().list_open_orders_safe().valid.size());
    v.needs_review = static_cast<std::int64_t>(ctx.db().list_needs_review_orders_safe().valid.size());
    v.queued_intents = static_cast<std::int64_t>(ctx.db().list_compensation_orders_safe(std::string("queued")).valid.size());
    const std::string cur = v.currency_symbol;
    v.notices.push_back(v.market_zh + "帳號（" + v.currency_zh + "計價，交割 " + v.settlement + "）：淨值 " + cur + fmt2(v.net_worth) + "，持倉市值 " + cur +
                        fmt2(v.holdings_value) + "，自由可用 " + cur + fmt2(v.free_cash));
    v.notices.push_back(prof.tw() ? std::string("台股機器人：08:30 起買點與停利以 ROD 限價直接掛於交易所（整股＋零股一次送齊），當日買進股數次一交易日才可賣出")
                                  : std::string("美股機器人：正規盤即時報價觸價下單（盤前盤後與夜盤報價不觸發），逼近買點自動預掛限價單"));
    if (v.valuation_uses_cost_fallback) v.notices.push_back("部分持倉暫無可用報價，以成本估值");
    if (v.reservation_degraded) v.notices.push_back("⚠️ 帳本存在損毀資料列，自由可用資金已暫鎖歸零（請立即檢查資料庫）");
    if (v.kill_switch) v.notices.push_back("帳號急停（Kill Switch）啟動中：禁止任何新委託");
    return v;
}

std::vector<std::string> dashboard_texts(const DashboardView& v) {
    std::vector<std::string> out = v.notices;
    out.push_back(v.session_label);
    out.push_back(v.currency_zh);
    out.push_back(v.market_zh);
    out.push_back(v.settlement);
    return out;
}

Json DashboardView::to_json() const {
    Json j = Json::object();
    j["account"] = std::string(core::to_string(account));
    j["market"] = std::string(core::to_string(market));
    j["currency"] = currency;
    j["currency_zh"] = currency_zh;
    j["currency_symbol"] = currency_symbol;
    j["market_zh"] = market_zh;
    j["settlement"] = settlement;
    j["session_label"] = session_label;
    j["pools"] = pools_json(pools);
    j["holdings_value"] = money_json(holdings_value);
    j["net_worth"] = money_json(net_worth);
    j["reserved_buy"] = money_json(reserved_buy);
    j["free_cash"] = money_json(free_cash);
    j["realized_pnl"] = money_json(realized_pnl);
    j["unrealized_pnl"] = money_json(unrealized_pnl);
    j["active_bots"] = active_bots;
    j["paused_bots"] = paused_bots;
    j["positions"] = positions;
    j["open_orders"] = open_orders;
    j["needs_review"] = needs_review;
    j["queued_intents"] = queued_intents;
    j["kill_switch"] = kill_switch;
    j["valuation_uses_cost_fallback"] = valuation_uses_cost_fallback;
    Json h = Json::array();
    for (const auto& p : holdings) {
        Json r = Json::object();
        r["kind"] = p.kind;
        r["id"] = p.id;
        r["symbol"] = p.symbol;
        r["name"] = p.name;
        r["shares"] = p.shares.count();
        r["avg_cost"] = px_json(p.avg_cost);
        r["price"] = p.price ? px_json(*p.price) : Json();
        r["market_value"] = money_json(p.market_value);
        r["unrealized_pnl"] = money_json(p.unrealized);
        r["quote_unavailable"] = p.quote_unavailable;
        r["status"] = p.status;
        h.push_back(std::move(r));
    }
    j["holdings"] = std::move(h);
    j["notices"] = notices;
    return j;
}

}  // namespace gt::engine
