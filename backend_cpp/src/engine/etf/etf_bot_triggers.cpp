// GridTrader route C - M4-C1 custom-ETF grid bots: NAV triggers (see etf_bot_triggers.hpp).
#include "engine/etf/etf_bot_triggers.hpp"

#include "core/text.hpp"
#include "engine/bot_legs.hpp"
#include "engine/bot_rules.hpp"
#include "engine/calculator.hpp"
#include "engine/cash_gate.hpp"
#include "engine/corp_action_check.hpp"
#include "engine/disposition.hpp"
#include "engine/etf/etf_bot_queue.hpp"
#include "engine/etf/fills_etf.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_guards.hpp"
#include "storage/codec_bot.hpp"
#include "storage/idempotency.hpp"

#include <algorithm>

namespace gt::engine::etf {
namespace {

using Qtys = std::vector<std::pair<std::string, Shares>>;

void append(std::vector<EngineEvent>& to, const std::vector<EngineEvent>& from) { to.insert(to.end(), from.begin(), from.end()); }

bool killed(EngineContext& ctx, const storage::AppSettings& s) { return ctx.kill().latched() || ctx.kill().is_active(s.kill_switch); }

bool offline(EngineContext& ctx) { return !ctx.profile().paper && !ctx.broker().is_healthy(); }

bool can_resume(const BasketRef& b, const market::MarketSessionInfo& session) {
    if (!b.fired_date()) return false;
    const BasketStatus st = b.status();
    if (st != BasketStatus::Waiting && st != BasketStatus::Armed) return false;
    // V-P1-2: only auto-resume temporary operational halts (kill / paused / buy_paused / selling);
    // never bypass permanent rejection halts on the next market tick!
    return std::any_of(b.legs().begin(), b.legs().end(), [&](const auto& l) {
        return is_resumable_halt(l.halt_reason) && l.filled_shares < l.planned_shares && !leg_held(l, session);
    });
}

std::string fired_date(EngineContext& ctx, const market::MarketSessionInfo& s) {
    const std::string d = market::target_trading_date_for_session(s, ctx.market());
    return d.empty() ? s.et_date_str : d;
}

std::vector<EngineEvent> send_fired_basket(EngineContext& ctx, OrderGateway& gw, const storage::BotConfig& bot, storage::LegType kind,
                                           std::int64_t index, const std::string& basket_id, core::Action action, const Qtys& qtys,
                                           const EtfMarket& m, const std::string& reason, const std::string& idem, const std::string& title) {
    std::vector<EngineEvent> events;
    const auto rows = send_etf_basket(ctx, gw, bot, kind, index, basket_id, action, qtys, m.prices, "自組ETF " + bot.symbol + "｜" + reason,
                                      idem, events);
    record_etf_send(ctx, bot.id, kind, index, rows);
    const bool any = std::any_of(rows.begin(), rows.end(), [](const LegRow& r) {
        return r.sent.is_positive() || r.outcome == "rejected" || r.outcome == "unknown";
    });
    if (!any && action != core::Action::Buy) return events;
    EngineEvent ev = etf_basket_event(ctx, ctx.db().get_bot(bot.id).value_or(bot), action, reason, rows, title, any, basket_id);
    if (!any) {
        if (!ev.payload.value("queued", false)) return events;
        ctx.emit(ev);
    }
    ctx.notify({ev});
    events.push_back(std::move(ev));
    return events;
}

std::vector<EngineEvent> stop_buys_for_exit(EngineContext& ctx, const std::string& bot_id) {
    const EtfInflight in = etf_inflight(ctx, bot_id);
    std::vector<storage::OrderRecord> buys;
    for (const auto& o : in.orders) {
        if (o.action == core::Action::Buy && (o.status == core::OrderStatus::Submitted || o.status == core::OrderStatus::PartiallyFilled)) buys.push_back(o);
    }
    const bool queued_buy = std::any_of(in.comps.begin(), in.comps.end(), [](const auto& c) { return c.action == core::Action::Buy; });
    if (buys.empty() && !queued_buy) return {};
    halt_baskets(ctx, bot_id, kHaltSelling, core::Action::Buy);
    ctx.db().cancel_compensation_orders_for_bot(bot_id, "停利觸發，取消尚未買進的排隊單（不反向買進）", ctx.now_iso(), core::Action::Buy);
    std::vector<EngineEvent> events;
    for (const auto& o : buys) append(events, request_cancel_order(ctx, o.id, "停利觸發，撤銷未成交買單（不反向買進）").events);
    refresh_etf_bot(ctx, bot_id);
    return events;
}

bool tier_blocked_only_by_halted(EngineContext& ctx, const storage::BotConfig& bot, const storage::TakeProfitTierState& t, const EtfMarket& m) {
    if (!t.etf_fired_date || t.etf_legs.empty()) return false;
    std::vector<std::string> blocked;
    for (const auto& l : t.etf_legs) {
        if (l.filled_shares >= l.planned_shares) continue;
        const auto it = m.quotes.find(l.symbol);
        if (!((it != m.quotes.end() && it->second.is_halted) || leg_held(l, m.session))) return false;
        blocked.push_back(l.symbol);
    }
    if (blocked.empty()) return false;
    for (const auto& o : etf_inflight(ctx, bot.id).orders) {
        if (o.etf_basket_id == t.etf_basket_id && std::find(blocked.begin(), blocked.end(), o.symbol) == blocked.end()) return false;
    }
    return true;
}

bool arm_trailing_past_halted(EngineContext& ctx, storage::BotConfig& bot, const EtfMarket& m, Px nav) {
    if (bot.trailing_armed || !bot.total_shares.is_positive() || bot.tp_tiers.size() < 3) return false;
    for (std::size_t i = 0; i < 2; ++i) {
        const auto& t = bot.tp_tiers[i];
        if (t.status != core::TierStatus::Filled && !tier_blocked_only_by_halted(ctx, bot, t, m)) return false;
    }
    bot.trailing_armed = true;
    bot.trailing_high_price = core::max_of(bot.trailing_high_price, r2(nav));
    auto& t3 = bot.tp_tiers[2];
    if (!t3.etf_fired_date) t3.status = core::TierStatus::Armed;
    t3.target_price = stop_line(bot);
    if (!bot.is_paused) bot.status = core::BotStatus::Trailing;
    bot = ctx.db().save_bot(bot, ctx.now_iso());
    ctx.touch();
    return true;
}

std::vector<EngineEvent> revert_trailing_exit(EngineContext& ctx, const storage::BotConfig& bot, const storage::TakeProfitTierState& t3, Px nav,
                                              Px line) {
    std::vector<EngineEvent> events;
    const EtfInflight in = etf_inflight(ctx, bot.id);
    bool all_gone = true;
    for (const auto& o : in.orders) {
        if (o.etf_basket_id != t3.etf_basket_id) continue;
        if (o.status == core::OrderStatus::Submitted || o.status == core::OrderStatus::PartiallyFilled || o.status == core::OrderStatus::CancelPending) {
            CancelResult c = request_cancel_order(ctx, o.id, "合成淨值站回移動停利線，撤銷出場單回到續抱");
            append(events, c.events);
            all_gone = all_gone && c.confirmed;
        } else if (o.status == core::OrderStatus::PendingSubmit || o.status == core::OrderStatus::Unknown || o.status == core::OrderStatus::NeedsReview) {
            all_gone = false;
        }
    }
    for (auto c : in.comps) {
        if (c.etf_basket_id == t3.etf_basket_id && c.status == core::CompStatus::Queued) {
            close_etf_comp(ctx, c, core::CompStatus::CancelledUser, "合成淨值站回移動停利線，取消出場補單回到續抱");
        }
    }
    if (!all_gone) return events;
    auto fresh = ctx.db().get_bot(bot.id);
    storage::TakeProfitTierState* ft3 = fresh ? find_tier(*fresh, 3) : nullptr;
    if (ft3 == nullptr || !fresh->total_shares.is_positive()) return events;
    unfire_basket({storage::LegType::TpTier, 3, nullptr, ft3});
    ft3->status = core::TierStatus::Armed;
    ctx.db().save_bot(*fresh, ctx.now_iso());
    ctx.touch();
    const std::string cur(ctx.profile().cur());
    Json p = Json::object();
    p["bot_id"] = bot.id;
    p["bot_name"] = bot.name;
    p["symbol"] = bot.symbol;
    p["reason"] = "合成淨值 " + cur + px2(nav) + " 站回移動停利線 " + cur + px2(line) + " 之上，已撤回出場單並回到「已武裝」續抱";
    events.push_back(make_event("trailing_exit_reverted", std::move(p)));
    ctx.emit_and_notify(events.back());
    return events;
}

std::vector<EngineEvent> reprice_stop_orders(EngineContext& ctx, const storage::BotConfig& bot, const storage::TakeProfitTierState& t3,
                                             const EtfMarket& m) {
    std::vector<EngineEvent> events;
    const std::string cur(ctx.profile().cur());
    for (const auto& o : etf_inflight(ctx, bot.id).orders) {
        const auto pit = m.prices.find(o.symbol);
        const Px px = pit == m.prices.end() ? Px{} : pit->second;
        if (o.etf_basket_id != t3.etf_basket_id || (o.status != core::OrderStatus::Submitted && o.status != core::OrderStatus::PartiallyFilled) ||
            !px.is_positive() || !(px < o.limit_price)) {
            continue;
        }
        const bool has_leg = std::any_of(t3.etf_legs.begin(), t3.etf_legs.end(), [&](const auto& l) { return l.symbol == o.symbol; });
        const auto born = core::parse_iso8601_utc_ms(o.created_at, core::NaiveTz::Utc);
        const std::int64_t age = born ? ctx.now_ms() - *born : 0;
        if (!has_leg || age < exit_reprice_cooldown_ms(ctx, o.symbol)) continue;  // A2: chase to the end, 45 s cadence
        if (auto fresh = ctx.db().get_bot(bot.id)) {
            if (auto* ft3 = find_tier(*fresh, 3)) {
                for (auto& l : ft3->etf_legs) {
                    if (l.symbol != o.symbol) continue;
                    // V-P1-1: healthy Tier 3 chase repricing does NOT consume rejection-cap attempts (A2: chase to the end)
                    l.last_error.clear();
                }
            }
            ctx.db().save_bot(*fresh, ctx.now_iso());
        }
        append(events, request_cancel_order(ctx, o.id, "移動停利限價 " + cur + px2(o.limit_price) + " 遭跌穿未成交，撤單重掛").events);
    }
    return events;
}

std::vector<EngineEvent> alert_blind(EngineContext& ctx, const storage::BotConfig& bot, const market::MarketSessionInfo& session,
                                     const std::string& why) {
    auto& rt = ctx.runtime();
    if (!session.is_rth || !bot.total_shares.is_positive()) {
        rt.untradable_since_mono.erase(bot.id);
        return {};
    }
    const std::int64_t now_m = ctx.mono_ms();
    const std::int64_t since = rt.untradable_since_mono.emplace(bot.id, now_m).first->second;
    const auto last = rt.untradable_last_alert_mono.find(bot.id);
    if (now_m - since < 300'000 || (last != rt.untradable_last_alert_mono.end() && now_m - last->second < 900'000)) return {};
    rt.untradable_last_alert_mono[bot.id] = now_m;
    const std::int64_t mins = std::max<std::int64_t>((now_m - since) / 60'000, 5);
    Json p = Json::object();
    p["bot_id"] = bot.id;
    p["bot_name"] = bot.name;
    p["symbol"] = bot.symbol;
    p["held_shares"] = bot.total_shares.count();
    p["untradable_minutes"] = mins;
    p["reason"] = "自組 ETF 機器人 " + bot.name + " 於" + (ctx.profile().tw() ? "盤中交易時段" : "美股正規盤") + "已連續 " + std::to_string(mins) +
                  " 分鐘無法取得有效合成淨值（" + why + "），期間自動買賣與移動停利暫停，請留意盤況！";
    EngineEvent ev = make_event("quote_untradable_alert", std::move(p));
    ctx.emit_and_notify(ev);
    return {ev};
}

bool deep_dip_unlocked(const storage::BotConfig& bot, std::int64_t index) {
    if (bot.anchor_mode != storage::AnchorMode::DeepDip || index <= 1) return true;
    const auto& first = bot.tranches.front();
    return first.index == 1 && first.status == core::TrancheStatus::Filled &&
           first.filled_shares.is_positive() && bot.t1_anchor_price && bot.t1_anchor_price->is_positive();
}

std::vector<EngineEvent> evaluate_buys(EngineContext& ctx, OrderGateway& gw, const storage::BotConfig& bot, const EtfMarket& m, Px nav) {
    if (bot.tranches.empty()) return {};
    if (ctx.market() == core::Market::TW) {
        for (const auto& c : m.etf.constituents) {
            if (corp_action_unverified_today(ctx, c.symbol)) return {};  // P1-2: hold TW ETF buys until ex-div verified
        }
    }
    storage::BotConfig copy = bot;
    for (auto& tr : copy.tranches) {
        if (!deep_dip_unlocked(bot, tr.index)) break;
        if (tr.status != core::TrancheStatus::Waiting || !tr.planned_shares.is_positive()) continue;
        const BasketRef b{storage::LegType::Tranche, tr.index, &tr, nullptr};
        if (tr.etf_fired_date && !can_resume(b, m.session)) continue;  // refills queued, or the user holds it today
        if (nav > tr.trigger_price) break;
        const std::string cur(ctx.profile().cur());
        return fire_etf_tranche(ctx, gw, bot, tr.index, m,
                                "觸及第 " + std::to_string(tr.index) + " 批倒金字塔買點 " + cur + px2(tr.trigger_price) + "（合成淨值 " + cur + px2(nav) + "）");
    }
    return {};
}

std::vector<EngineEvent> evaluate_exits(EngineContext& ctx, OrderGateway& gw, storage::BotConfig bot, const EtfMarket& m, Px nav) {
    if (ctx.kill().latched() || ctx.kill().is_active(ctx.settings().kill_switch)) return {};
    if (bot.tp_tiers.size() < 3) return {};
    const Money value = etf_bot_value(bot, m.prices);
    const Ratio profit = Ratio::from_raw(core::mul_div_or_throw((value - bot.total_cost_basis).raw(), 100 * Ratio::kScale,
                                                                bot.total_cost_basis.raw(), core::Round::Floor));
    const std::string cur(ctx.profile().cur());
    for (std::size_t i = 0; i < 2; ++i) {
        auto& tier = bot.tp_tiers[i];
        const Ratio pct = i == 0 ? bot.tp1_pct : bot.tp2_pct;
        if (tier.status == core::TierStatus::Filled || tier_blocked_only_by_halted(ctx, bot, tier, m)) continue;
        const BasketRef b{storage::LegType::TpTier, tier.tier, nullptr, &tier};
        if (tier.status != core::TierStatus::Waiting || (tier.etf_fired_date && !can_resume(b, m.session))) return {};
        if (profit < pct) return {};
        return fire_etf_tier(ctx, gw, bot, tier.tier, m,
                             "第 " + std::to_string(tier.tier) + " 階停利達標（整籃報酬 +" +
                                 core::format_scaled_fixed(profit.raw(), Ratio::kDecimals, 1, core::Round::HalfEven) + "% >= +" + fmt_g(pct) +
                                 "%），優先賣出超重成分股再平衡");
    }
    if (!bot.trailing_armed) {
        if (!m.nav_ok || !arm_trailing_past_halted(ctx, bot, m, nav)) return {};
    }
    const auto& t3 = bot.tp_tiers[2];
    const Px line = stop_line(bot);
    if (m.nav_ok && t3.etf_fired_date && t3.status != core::TierStatus::Filled && nav > line) {
        return revert_trailing_exit(ctx, bot, t3, nav, line);
    }
    if (t3.etf_fired_date && t3.status == core::TierStatus::Submitted) {
        if (m.session.is_closing_auction) return {};  // P0-7: no cancel / reprice churn in the closing call auction
        return reprice_stop_orders(ctx, bot, t3, m);
    }
    storage::TakeProfitTierState t3c = t3;
    const BasketRef b3{storage::LegType::TpTier, 3, nullptr, &t3c};
    const bool t3_resuming = t3.etf_fired_date.has_value() && can_resume(b3, m.session);
    if (t3.status != core::TierStatus::Armed || (!t3_resuming && (!m.nav_ok || nav > line)) ||
        (t3.etf_fired_date && !can_resume(b3, m.session))) {
        return {};
    }
    if (is_bot_corp_action_exit_frozen(ctx, bot)) return {};  // D03-P2 + V-P1-07: per-bot isolation
    const std::string t3_reason = t3_resuming && !m.nav_ok
        ? "移動停利續行出場（淨值暫未驗證，續送先前已觸發之停利出場單）"
        : "移動停利觸發（合成淨值自高點 " + cur + px2(bot.trailing_high_price) + " 回跌 -" + fmt_g(bot.trailing_stop_pct) + "% 至 " +
              cur + px2(line) + "），全數清倉";
    return fire_etf_tier(ctx, gw, bot, 3, m, t3_reason);
}

}  // namespace

std::vector<EngineEvent> fire_etf_tranche(EngineContext& ctx, OrderGateway& gw, const storage::BotConfig& bot_in, std::int64_t tranche_index,
                                          const EtfMarket& m, const std::string& reason, bool planned_offhours, const std::string& idempotency_key,
                                          bool raise_on_cash) {
    const storage::AppSettings s = ctx.settings();
    auto bot_opt = ctx.db().get_bot(bot_in.id);
    if (!bot_opt) return {};
    storage::BotConfig bot = std::move(*bot_opt);
    if (killed(ctx, s) || bot_paused(bot) || bot.buy_paused) return {};
    const bool must_queue = ctx.must_queue_for_rth(m.session, s);
    if (!market_blocker(ctx, m, planned_offhours && must_queue && !m.session.is_rth, false, true).empty()) return {};
    if (!must_queue && offline(ctx)) return {};
    storage::TrancheState* tr = find_tranche(bot, tranche_index);
    if (!tr || tr->status == core::TrancheStatus::Skipped || !deep_dip_unlocked(bot, tranche_index)) return {};
    const BasketRef b{storage::LegType::Tranche, tr->index, tr, nullptr};
    const EtfInflight in = etf_inflight(ctx, bot.id);
    Qtys qtys;
    std::optional<std::vector<storage::EtfBasketLeg>> new_legs;
    if (tr->etf_fired_date && (tr->filled_shares.is_positive() ||
        (tr->etf_basket_id && ctx.db().get_kv("etf_gap_cancelled:" + *tr->etf_basket_id)))) {
        for (const auto& l : tr->etf_legs) {
            if (is_resumable_halt(l.halt_reason) && !leg_held(l, m.session)) qtys.emplace_back(l.symbol, etf_missing(b, l, in));
        }
    } else {
        std::map<std::string, std::optional<std::string>> held;
        std::map<std::string, storage::EtfBasketLeg> perm_halted;
        for (const auto& l : tr->etf_legs) {
            if (leg_held(l, m.session)) held[l.symbol] = l.user_hold_date;
            if (!l.halt_reason.empty() && !is_resumable_halt(l.halt_reason)) perm_halted[l.symbol] = l;
        }
        new_legs = plan_basket_buy(tr->allocated_usd, leg_specs(ctx, m.etf.constituents, m.prices, bot.slippage_limit_pct),
                                   calc::effective_buy_fee_rate(ctx.market(), s), etf_min_fee(ctx, s), true);
        for (auto& l : *new_legs) {
            if (held.count(l.symbol) != 0) {
                l.user_hold_date = held[l.symbol];
            } else if (perm_halted.count(l.symbol) != 0) {
                // V-P1-2: preserve permanent rejection halt across zero-fill re-plans so tick storms never recur
                l.halt_reason = perm_halted[l.symbol].halt_reason;
                l.attempts = perm_halted[l.symbol].attempts;
                l.last_error = perm_halted[l.symbol].last_error;
            } else {
                qtys.emplace_back(l.symbol, l.planned_shares);
            }
        }
    }
    qtys.erase(std::remove_if(qtys.begin(), qtys.end(), [](const auto& q) { return !q.second.is_positive(); }), qtys.end());
    if (qtys.empty()) return {};
    Money need;
    for (const auto& [sym, q] : qtys) {
        const Px px = m.prices.count(sym) ? m.prices.at(sym) : Px{};
        const Px lim = round_market_price(ctx, px_scale_pct(px, bot.slippage_limit_pct, true), sym, core::Round::Ceil, true, core::Action::Buy);
        need = need + ctx.calc_fees(core::Action::Buy, q, lim, sym, {}, &s).net_settlement;
    }
    CashGateOptions go;
    go.symbol = bot.symbol;
    go.notify_on_block = true;
    const CashGateResult gate = evaluate_buy_cash_gate(ctx, r2(need), go);
    if (!gate.allowed) {
        if (raise_on_cash) throw EngineError(gate.reason);
        return {};
    }
    if (new_legs) {
        tr->etf_legs = std::move(*new_legs);
        tr->etf_basket_id = new_id("ebb-", 10);
        Shares planned;
        for (const auto& l : tr->etf_legs) planned = planned + l.planned_shares;
        tr->planned_shares = planned;
        tr->filled_shares = Shares{};
    }
    tr->etf_fired_date = fired_date(ctx, m.session);
    tr->etf_fired_nav = m.nav;
    for (auto& l : tr->etf_legs) {
        if (std::none_of(qtys.begin(), qtys.end(), [&](const auto& q) { return q.first == l.symbol; })) continue;
        l.halt_reason.clear();
        if (m.prices.count(l.symbol)) l.est_price = m.prices.at(l.symbol);
    }
    const auto basket_id = tr->etf_basket_id.value_or("");
    const auto save_fired = [&] {
        const auto now = ctx.now_iso();
        bot = ctx.db().save_bot(bot, now);
        if (idempotency_key.empty()) return;
        const Json trigger{{"bot_id", bot.id}, {"basket_id", basket_id}, {"tranche_index", tranche_index}};
        ctx.db().set_kv("etf_gap_key:" + basket_id, idempotency_key, now);
        ctx.db().set_kv("etf_manual_trigger:" + idempotency_key, trigger.dump(), now);
    };
    if (must_queue) {
        // P1-22: persist fired bot tranche AND queued opening basket comps in ONE atomic transaction
        EngineEvent ev;
        ctx.db().atomic([&] {
            save_fired();
            ev = queue_etf_basket(ctx, bot, storage::LegType::Tranche, tranche_index, core::Action::Buy, qtys, m, reason, &s);
        });
        ctx.touch();
        ctx.notify({ev});
        return {ev};
    }
    ctx.db().atomic(save_fired);
    ctx.touch();
    auto events = send_fired_basket(ctx, gw, bot, storage::LegType::Tranche, tranche_index, basket_id, core::Action::Buy, qtys, m,
                                    reason, idempotency_key, "第 " + std::to_string(tranche_index) + " 批買進");
    if (raise_on_cash && std::none_of(events.begin(), events.end(), [](const auto& ev) {
            return ev.payload.value("etf_basket", false) && (ev.payload.value("queued", false) ||
                ev.payload.value("unknown", false) || ev.payload.value("sent_quantity", std::int64_t{}) > 0);
        })) {
        ctx.db().atomic([&] {
            auto fresh = ctx.db().get_bot(bot.id);
            if (!fresh) return;
            auto* waiting = find_tranche(*fresh, tranche_index);
            if (!waiting || waiting->status == core::TrancheStatus::Skipped ||
                waiting->etf_basket_id != basket_id || waiting->filled_shares.is_positive()) return;
            const auto active = etf_inflight(ctx, bot.id);
            const auto mine = [&](const auto& row) { return row.etf_basket_id == basket_id; };
            if (std::any_of(active.orders.begin(), active.orders.end(), mine) ||
                std::any_of(active.comps.begin(), active.comps.end(), mine)) return;
            waiting->status = core::TrancheStatus::Waiting;
            waiting->etf_basket_id.reset();
            waiting->etf_fired_date.reset();
            waiting->etf_fired_nav.reset();
            waiting->staged_order_id.reset();
            waiting->staged_at.reset();
            ctx.db().delete_kv("etf_gap_key:" + basket_id);
            ctx.db().save_bot(*fresh, ctx.now_iso());
        });
        ctx.touch();
    }
    return events;
}

std::vector<EngineEvent> fire_etf_tier(EngineContext& ctx, OrderGateway& gw, const storage::BotConfig& bot_in, std::int64_t tier_no,
                                       const EtfMarket& m, const std::string& reason) {
    const storage::AppSettings s = ctx.settings();
    if (killed(ctx, s) || bot_paused(bot_in)) return {};
    const bool t3_fired = std::any_of(bot_in.tp_tiers.begin(), bot_in.tp_tiers.end(),
        [tier_no](const auto& t) { return t.tier == tier_no && t.etf_fired_date.has_value(); });
    const bool need_nav = tier_no == 3 && !t3_fired;
    if (!market_blocker(ctx, m, false, true, false, need_nav).empty()) return {};  // A8: halted/unverified-NAV never blocks exits
    const bool must_queue = ctx.must_queue_for_rth(m.session, s);
    if (!must_queue && offline(ctx)) return {};
    std::vector<EngineEvent> events = stop_buys_for_exit(ctx, bot_in.id);  // never buy into a basket being sold
    auto bot_opt = ctx.db().get_bot(bot_in.id);
    if (!bot_opt) return events;
    storage::BotConfig bot = std::move(*bot_opt);
    storage::TakeProfitTierState* tier = find_tier(bot, tier_no);
    if (tier == nullptr) return events;
    const BasketRef b{storage::LegType::TpTier, tier_no, nullptr, tier};
    const EtfInflight in = etf_inflight(ctx, bot.id);
    const bool resuming = tier->etf_fired_date && tier->filled_shares.is_positive() && tier_no != 3;
    Qtys qtys;
    if (resuming) {
        for (const auto& l : tier->etf_legs) {
            if (is_resumable_halt(l.halt_reason) && !leg_held(l, m.session)) qtys.emplace_back(l.symbol, etf_missing(b, l, in));
        }
    } else {
        std::map<std::string, std::optional<std::string>> held;
        std::map<std::string, storage::EtfBasketLeg> perm_halted;
        for (const auto& l : tier->etf_legs) {
            if (leg_held(l, m.session)) held[l.symbol] = l.user_hold_date;
            if (!l.halt_reason.empty() && !is_resumable_halt(l.halt_reason)) perm_halted[l.symbol] = l;
        }
        std::vector<SellHolding> rows;
        for (const auto& c : bot.etf_constituents) {
            if (!c.shares.is_positive()) continue;
            const Px px = (m.prices.count(c.symbol) && m.prices.at(c.symbol).is_positive()) ? m.prices.at(c.symbol) : c.avg_cost;
            rows.push_back({c.symbol, c.shares, free_etf_bot_shares(ctx, bot, c.symbol), px, c.target_weight_pct});
        }
        // 33.3 % of the ORIGINAL position per tier, like ordinary bots: TP2 sells half of what TP1 left
        Ratio rest;
        for (const auto& t : bot.tp_tiers) {
            if (t.tier >= tier_no) rest = rest + t.sell_ratio_pct;
        }
        if (!rest.is_positive()) rest = Ratio::from_units(100);
        const Ratio ratio = tier_no == 3 ? Ratio::from_units(100)
                                         : Ratio::from_raw(core::mul_div_or_throw(tier->sell_ratio_pct.raw(), Ratio::from_units(100).raw(), rest.raw(),
                                                                                  core::Round::HalfEven));
        const auto alloc = allocate_rebalancing_sell(rows, ratio);
        tier->etf_legs.clear();
        Shares sum;
        for (const auto& [sym, q] : alloc) {
            const storage::EtfConstituent* c = nullptr;
            for (const auto& x : bot.etf_constituents) {
                if (x.symbol == sym) c = &x;
            }
            storage::EtfBasketLeg l;
            l.symbol = sym;
            l.name_zh = c != nullptr ? c->name_zh : "";
            l.target_weight_pct = c != nullptr ? c->target_weight_pct : Ratio{};
            l.est_price = m.prices.count(sym) ? m.prices.at(sym) : (c != nullptr ? c->avg_cost : Px{});
            l.planned_shares = q;
            if (held.count(sym)) l.user_hold_date = held[sym];
            if (perm_halted.count(sym)) {
                l.halt_reason = perm_halted[sym].halt_reason;
                l.attempts = perm_halted[sym].attempts;
                l.last_error = perm_halted[sym].last_error;
            }
            tier->etf_legs.push_back(std::move(l));
            sum = sum + q;
            if (held.count(sym) == 0 && perm_halted.count(sym) == 0) qtys.emplace_back(sym, q);
        }
        tier->etf_basket_id = new_id("ebs-", 10);
        if (tier_no != 3) tier->filled_shares = Shares{};
        tier->planned_shares = tier->filled_shares + sum;
    }
    qtys.erase(std::remove_if(qtys.begin(), qtys.end(), [](const auto& q) { return !q.second.is_positive(); }), qtys.end());
    if (qtys.empty()) {
        if (!resuming && tier->etf_legs.empty() && tier_no != 3) {
            // position too small to carve a share out: this tier is done, the trailing stop covers the rest
            tier->etf_fired_date.reset();
            tier->status = core::TierStatus::Filled;
            tier->planned_shares = Shares{};
            maybe_arm_etf_trailing(bot, m.nav);
            ctx.db().save_bot(bot, ctx.now_iso());
            ctx.touch();
        }
        return events;
    }
    tier->etf_fired_date = fired_date(ctx, m.session);
    if (m.nav_ok) tier->etf_fired_nav = m.nav;
    else tier->etf_fired_nav.reset();
    for (auto& l : tier->etf_legs) {
        if (std::none_of(qtys.begin(), qtys.end(), [&](const auto& q) { return q.first == l.symbol; })) continue;
        l.halt_reason.clear();
        if (m.prices.count(l.symbol)) l.est_price = m.prices.at(l.symbol);
    }
    const std::string basket_id = tier->etf_basket_id.value_or("");
    const std::string label = tier->label;
    if (must_queue) {
        // P1-22: persist fired bot tier AND queued opening basket comps in ONE atomic transaction
        EngineEvent ev;
        ctx.db().atomic([&] {
            bot = ctx.db().save_bot(bot, ctx.now_iso());
            ev = queue_etf_basket(ctx, bot, storage::LegType::TpTier, tier_no, core::Action::Sell, qtys, m, reason, &s);
        });
        ctx.touch();
        ctx.notify({ev});
        events.push_back(std::move(ev));
        return events;
    }
    bot = ctx.db().save_bot(bot, ctx.now_iso());
    ctx.touch();
    // exits only need a live stream + today's contract (a locked limit-down leg still queues its sell)
    Qtys sendable;
    for (const auto& [sym, q] : qtys) {
        const auto it = m.quotes.find(sym);
        if (m.prices.count(sym) && it != m.quotes.end() && quote_exit_tradable(ctx, it->second, m.session) &&
            us_exit_trigger_grade(ctx, it->second, m.session)) {
            sendable.emplace_back(sym, q);
        }
    }
    append(events, send_fired_basket(ctx, gw, bot, storage::LegType::TpTier, tier_no, basket_id, core::Action::Sell, sendable, m, reason, {},
                                     label));
    return events;
}

std::vector<EngineEvent> evaluate_etf_bot(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id) {
    std::vector<EngineEvent> events;
    // V-P1-16: defense-in-depth — never evaluate ETF bots or queue gaps before startup recovery finishes.
    if (!ctx.recovery_complete()) return events;
    // P1-06: halt all ETF bot evaluation, gap queuing, revert/reprice cancel RPCs while Kill Switch is active.
    if (ctx.kill().latched() || ctx.kill().is_active(ctx.settings().kill_switch)) return events;
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot || !bot->custom_etf_id) return events;
    {
        auto bs = baskets(*bot);
        if (std::any_of(bs.begin(), bs.end(), [](const BasketRef& b) { return b.fired_date() && b.status() != BasketStatus::Filled; })) {
            append(events, queue_etf_gaps(ctx, bot_id));  // A8: an unfinished basket carries over until complete
            bot = ctx.db().get_bot(bot_id);
            if (!bot) return events;
        }
    }
    const storage::AppSettings s = ctx.settings();
    const market::MarketSessionInfo session = ctx.session(&s);
    const bool tw = ctx.market() == core::Market::TW;
    const bool rth_or_paper_free = session.is_rth || (ctx.profile().paper && !s.enforce_rth_in_paper);
    // V-P1-07: block TW 08:30-09:00 pre-open trial quotes and off-hours from mutating ETF HWM/exits or sending live baskets.
    if (tw && !rth_or_paper_free) return events;
    const bool etf_rth_ready = rth_or_paper_free && !ctx.must_queue_for_rth(session, s);
    bool exit_only = false;
    bool strict_hwm = false;
    std::optional<EtfMarket> mkt;
    std::string blocker;
    try {
        mkt = snapshot_market(ctx, load_bot_etf(ctx, bot->custom_etf_id.value_or("")), &*bot);
        blocker = market_blocker(ctx, *mkt);
        strict_hwm = blocker.empty();
        if (!blocker.empty() && !tw && session.is_rth && market_blocker(ctx, *mkt, false, false, true).empty()) {
            blocker.clear();  // AUD-P1-05: allow thin US RTH ETF buys (<=15m live broker stream), keep strict HWM gate
        }
        if (!blocker.empty() && bot->total_shares.is_positive() &&
            market_blocker(ctx, *mkt, false, true, false, /*require_nav=*/false).empty()) {
            blocker.clear();
            exit_only = true;  // Wave 1 (5) + D12-P1-01: stream alive -> exits keep working even if NAV unverified; buys/HWM wait
        }
    } catch (const EngineError& e) {
        append(events, alert_blind(ctx, *bot, session, e.what()));
        return events;
    }
    if (!blocker.empty()) {
        append(events, alert_blind(ctx, *bot, session, blocker));
        return events;
    }
    ctx.runtime().untradable_since_mono.erase(bot->id);
    const Px nav = mkt->nav;
    const std::string before = storage::codec::dump_json(storage::codec::encode_bot(*bot));
    if (etf_rth_ready) {
        if (strict_hwm && !exit_only && !bot->total_shares.is_positive() && bot->anchor_mode == storage::AnchorMode::SwingHigh &&
            nav > bot->reference_high + Px::from_raw(40)) {
            bot->reference_high = r2(nav);
            replan_unfired(ctx, *bot, mkt->etf, mkt->prices, nav);
        }
        if (bot->total_shares.is_positive()) {
            if (strict_hwm && !exit_only) {
                if (r2(nav) > bot->trailing_high_price) bot->trailing_high_price = r2(nav);
                align_etf_avg_cost(*bot, nav, etf_bot_value(*bot, mkt->prices));
                rebuild_etf_tiers(*bot);
                maybe_arm_etf_trailing(*bot, nav);
            }
            refresh_basket_status(ctx, *bot);
        }
    }
    if (storage::codec::dump_json(storage::codec::encode_bot(*bot)) != before) {
        bot = ctx.db().save_bot(*bot, ctx.now_iso());
        ctx.touch();
    }
    const bool exiting = !bot->tp_tiers.empty() && bot->tp_tiers.back().etf_fired_date.has_value();
    if ((!tw || etf_rth_ready) && !(bot->buy_paused || exiting || exit_only)) {
        append(events, evaluate_buys(ctx, gw, *bot, *mkt, nav));
        bot = ctx.db().get_bot(bot_id);
        if (!bot) return events;
    }
    if (!etf_rth_ready || bot->is_paused || bot->strategy_type != storage::StrategyType::WideGrid || !bot->total_shares.is_positive() ||
        !bot->total_cost_basis.is_positive()) {
        return events;
    }
    append(events, evaluate_exits(ctx, gw, *bot, *mkt, nav));
    return events;
}

CreateBotResult create_etf_bot(EngineContext& ctx, OrderGateway& gw, const CreateBotRequest& req) {
    CreateBotResult out;
    const std::string key(core::text::py_strip(req.idempotency_key));
    if (!req.budget_usd.is_positive()) throw EngineError("總預算必須大於 0");
    if (req.tranche_weights.empty() || req.tranche_weights.size() != req.buy_drops_pct.size()) throw EngineError("分批權重與跌幅設定數量必須一致");
    if (req.strategy_type == storage::StrategyType::WideGrid && req.tp2_pct <= req.tp1_pct) {
        throw EngineError("第 2 階停利 (" + fmt_g(req.tp2_pct) + "%) 必須大於第 1 階停利 (" + fmt_g(req.tp1_pct) + "%)");
    }
    storage::CustomEtf etf = load_bot_etf(ctx, req.custom_etf_id.value_or(""));
    EtfMarket m = snapshot_market(ctx, etf);
    std::optional<std::string> ref_error;
    Px ref_high = m.nav;
    try {
        ref_high = etf_reference_high(ctx, etf, m, req.reference_high);
    } catch (const EngineError& e) {
        ref_error = e.what();
    }
    if (!key.empty()) {
        if (auto cached = storage::get_idempotency_result(ctx.db(), key)) {
            if (cached->value("kind", "") == "bot" && cached->contains("bot_id")) {
                if (auto existing = ctx.db().get_bot((*cached)["bot_id"].get<std::string>())) {
                    out.bot = *existing;
                    out.idempotent_replay = true;
                    return out;
                }
            }
        }
    }
    // P2-3: refuse creating a new ETF bot while Kill Switch is engaged (idempotent replays above still succeed).
    if (ctx.kill().latched() || ctx.kill().is_active(ctx.settings().kill_switch)) {
        throw EngineError("緊急停止（Kill Switch）啟動中，禁止建立新機器人");
    }
    etf = load_bot_etf(ctx, etf.id);  // weights may have been edited while quotes were loading
    if (constituent_symbols(etf) != constituent_symbols(m.etf)) throw EngineError("自組 ETF " + etf.ticker + " 成分股剛剛被修改，請重新試算後再建立機器人");
    m.etf = etf;
    // off-hours accepts genuine closing prices; regular hours accept live & healthy US thin-RTH quotes (D12-P2-01)
    const std::string blocker = market_blocker(ctx, m, !m.session.is_rth, false, true);
    if (!blocker.empty()) throw EngineError("自組 ETF " + etf.ticker + " 目前無法建立機器人：" + blocker);
    if (ref_error && req.anchor_mode == storage::AnchorMode::SwingHigh) throw EngineError(*ref_error);
    TranchePlanArgs a;
    a.budget = req.budget_usd;
    a.weights = req.tranche_weights;
    a.drops = req.buy_drops_pct;
    a.anchor_mode = req.anchor_mode;
    a.reference_high = ref_high;
    a.slippage_pct = req.slippage_limit_pct;
    auto plan = plan_etf_tranches(ctx, etf.constituents, m.prices, m.nav, a);
    if (!plan.shortfalls.empty()) throw EngineError(budget_error(ctx, etf.ticker, plan.shortfalls, plan.min_budget));
    const bool any = std::any_of(plan.tranches.begin(), plan.tranches.end(), [](const auto& t) { return t.planned_shares.is_positive(); });
    if (!any || (req.anchor_mode == storage::AnchorMode::DeepDip && !plan.tranches.front().planned_shares.is_positive())) {
        throw EngineError("第 1 批資金權重不可為 0，深跌階梯須先成交第 1 批才會啟動後續批次");
    }
    const std::string label = req.strategy_type == storage::StrategyType::WideGrid ? "寬網格" : "核心分批";
    storage::BotConfig bot;
    bot.id = new_id("bot-" + core::text::ascii_lower(etf.ticker) + "-", 6);
    bot.name = std::string(core::text::py_strip(req.name));
    if (bot.name.empty()) bot.name = etf.ticker + " " + label + " #" + std::to_string(ctx.db().list_bots_safe().valid.size() + 1);
    bot.symbol = etf.ticker;
    bot.custom_etf_id = etf.id;
    for (const auto& c : etf.constituents) bot.etf_constituents.push_back(blank_row(c));
    bot.strategy_type = req.strategy_type;
    bot.anchor_mode = req.anchor_mode;
    bot.broker_mode = ctx.broker().broker_type();
    bot.budget_usd = r2(req.budget_usd);
    bot.tranche_weights = req.tranche_weights;
    bot.buy_drops_pct = req.buy_drops_pct;
    bot.tp1_pct = req.tp1_pct;
    bot.tp2_pct = req.tp2_pct;
    bot.trailing_stop_pct = req.trailing_stop_pct;
    bot.skim_ratio_pct = req.skim_ratio_pct;
    bot.slippage_limit_pct = req.slippage_limit_pct;
    bot.reference_high = r2(ref_high);
    bot.tranches = std::move(plan.tranches);
    if (!key.empty()) bot.idempotency_key = key;
    rebuild_etf_tiers(bot, true);
    ctx.db().atomic([&] {
        bot = ctx.db().save_bot(bot, ctx.now_iso());
        if (!key.empty()) {
            Json payload = Json::object();
            payload["kind"] = "bot";
            payload["bot_id"] = bot.id;
            storage::save_idempotency_result(ctx.db(), key, payload, ctx.now_iso());
        }
    });
    ctx.touch();
    ctx.emit(make_event("bot_created", bot_json(bot)));
    if (req.immediate_first_tranche && !bot.tranches.empty() && bot.tranches.front().planned_shares.is_positive()) {
        out.first_tranche.events = fire_etf_tranche(ctx, gw, bot, bot.tranches.front().index, m, "開單立即觸發第 1 批建倉", true);
        out.first_tranche.event = out.first_tranche.events.empty() ? "" : out.first_tranche.events.back().type;
    }
    out.bot = ctx.db().get_bot(bot.id).value_or(bot);
    return out;
}

}  // namespace gt::engine::etf
