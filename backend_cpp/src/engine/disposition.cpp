// GridTrader route C - M4-B Taiwan disposition stocks (see disposition.hpp).
#include "engine/disposition.hpp"

#include "core/text.hpp"
#include "engine/bot_rules.hpp"
#include "engine/order_cancel.hpp"
#include "engine/reservations.hpp"
#include "engine/t1_lock.hpp"

namespace gt::engine {
namespace {

Shares next_buy_need(const storage::BotConfig& bot) {
    if (bot.strategy_type == storage::StrategyType::ClassicGrid && bot.classic_grid) {
        return (!bot.buy_paused && !bot.classic_grid->exit_active) ? bot.classic_grid->per_grid_shares : Shares{};
    }
    Shares need;
    for (const auto& tr : bot.tranches) {
        if (tr.status == core::TrancheStatus::Waiting || tr.status == core::TrancheStatus::Submitted) need = max_shares(need, tr.planned_shares);
    }
    return need;
}

}  // namespace

std::optional<broker::DispositionInfo> disposition_info(EngineContext& ctx, const std::string& symbol) {
    if (ctx.market() != core::Market::TW) return std::nullopt;
    std::optional<broker::DispositionInfo> info;
    try {
        info = ctx.broker().get_disposition_info(symbol);
    } catch (const std::exception&) {
        return std::nullopt;
    }
    if (info && info->active()) return info;
    return std::nullopt;
}

bool disposition_blocks_buy(EngineContext& ctx, const std::string& symbol, Shares quantity) {
    const auto info = disposition_info(ctx, symbol);
    return info && info->level > 0 && info->needs_prepay(max_shares(quantity, Shares::of(1)));
}

std::int64_t exit_reprice_cooldown_ms(EngineContext& ctx, const std::string& symbol) {
    const auto info = disposition_info(ctx, symbol);
    if (info && info->match_interval_min > 0) return core::checked_mul(info->match_interval_min, 60'000);
    return kExitRepriceCooldownMs;
}

std::map<std::string, Shares> load_disp_reserved(EngineContext& ctx) {
    std::map<std::string, Shares> out;
    std::optional<std::string> raw;
    try {
        raw = ctx.db().get_kv(kDispReservedKv);
    } catch (const std::exception&) {
        return out;
    }
    if (!raw) return out;
    const Json j = Json::parse(*raw, nullptr, false);
    if (j.is_discarded() || !j.is_object() || j.value("date", std::string()) != tw_today(ctx)) return out;
    const auto it = j.find("symbols");
    if (it == j.end() || !it->is_object()) return out;
    for (auto e = it->begin(); e != it->end(); ++e) {
        if (e.value().is_number_integer() || e.value().is_number_unsigned()) out[e.key()] = Shares::of(e.value().get<std::int64_t>());
    }
    return out;
}

void save_disp_reserved(EngineContext& ctx, const std::map<std::string, Shares>& m) {
    Json j = Json::object();
    j["date"] = tw_today(ctx);
    Json syms = Json::object();
    for (const auto& [k, v] : m) syms[k] = v.count();
    j["symbols"] = std::move(syms);
    try {
        ctx.db().set_kv(kDispReservedKv, j.dump(), ctx.now_iso());
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Error, "disposition_reserve_persist_failed", {{"error", std::string(e.what())}});
    }
}

ReserveResult ensure_disposition_sell_reserve(EngineContext& ctx, const std::string& symbol, Shares quantity) {
    ReserveResult r;
    // P1-06: never issue broker reserve_stock() RPCs while Kill Switch is active.
    if (ctx.kill().latched() || ctx.kill().is_active(ctx.settings().kill_switch)) {
        r.ok = false;
        r.message = "全域急停（Kill Switch）已啟動，禁止執行處置股圈券";
        return r;
    }
    const auto info = disposition_info(ctx, symbol);
    if (!info || !info->needs_prepay(quantity)) return r;
    const std::string sym = core::text::ascii_upper(symbol);
    auto reserved = load_disp_reserved(ctx);
    const Shares have = reserved.count(sym) != 0 ? reserved[sym] : Shares{};
    const Shares need = committed_sells_today(ctx, sym) + quantity - have;
    if (!need.is_positive()) return r;
    std::pair<bool, std::string> res;
    try {
        res = ctx.broker().reserve_stock(sym, need);
    } catch (const std::exception& e) {
        res = {false, e.what()};
    }
    if (!res.first) {
        r.ok = false;
        r.message = res.second.empty() ? "處置股預收券失敗" : res.second;
        return r;
    }
    reserved[sym] = have + need;
    save_disp_reserved(ctx, reserved);
    r.reserved_now = need;
    r.message = res.second.empty() ? "處置股已預收券 " + fmt_qty(need) + " 股" : res.second;
    return r;
}

std::optional<EngineEvent> sync_bot_disposition_hold(EngineContext& ctx, storage::BotConfig& bot, bool blocked) {
    if (blocked == bot.disposition_buy_hold) return std::nullopt;
    bot.disposition_buy_hold = blocked;
    ctx.db().save_bot(bot, ctx.now_iso());
    ctx.touch();
    const auto info = disposition_info(ctx, bot.symbol);
    const std::string lvl = info ? "（第 " + std::to_string(info->level) + " 級處置，撮合間隔 " + std::to_string(info->match_interval_min) + " 分）" : "";
    Json p = Json::object();
    p["bot_id"] = bot.id;
    p["bot_name"] = bot.name;
    p["symbol"] = bot.symbol;
    p["reason"] = blocked ? bot.symbol + " 進入處置" + lvl + "需預收款，已暫停買進（買進意圖完整保留、停利與移動停利照常），解除處置後自動恢復"
                          : bot.symbol + " 已解除處置／不需預收款，自動恢復買進";
    EngineEvent ev = make_event(blocked ? "disposition_buy_hold" : "disposition_buy_resumed", std::move(p));
    ctx.emit_and_notify(ev);
    return ev;
}

std::vector<EngineEvent> sync_disposition_holds(EngineContext& ctx) {
    std::vector<EngineEvent> evs;
    if (ctx.market() != core::Market::TW) return evs;
    // P1-06: never pull orders or mutate disposition holds while Kill Switch is active.
    if (ctx.kill().latched() || ctx.kill().is_active(ctx.settings().kill_switch)) return evs;
    for (auto bot : ctx.db().list_bots_safe().valid) {
        if (bot.custom_etf_id) continue;
        const Shares need = next_buy_need(bot);
        const bool blocked = need.is_positive() && disposition_blocks_buy(ctx, bot.symbol, need);
        if (blocked == bot.disposition_buy_hold) continue;
        if (blocked) {
            // exit-only: pull every working BUY of the bot first (the tranches re-rest once the disposition ends)
            for (const auto& o : ctx.db().list_open_orders_safe().valid) {
                if (o.bot_id.value_or("") != bot.id || o.action != core::Action::Buy || o.broker_order_id.empty()) continue;
                if (o.status != core::OrderStatus::Submitted && o.status != core::OrderStatus::PartiallyFilled) continue;
                auto c = request_cancel_order(ctx, o.id, bot.symbol + " 列為需預收款處置股：撤銷尚未成交的機器人買單（只賣不買，意圖保留）");
                evs.insert(evs.end(), c.events.begin(), c.events.end());
            }
            if (auto fresh = ctx.db().get_bot(bot.id)) bot = *fresh;
        }
        if (auto ev = sync_bot_disposition_hold(ctx, bot, blocked)) evs.push_back(*ev);
    }
    return evs;
}

}  // namespace gt::engine
