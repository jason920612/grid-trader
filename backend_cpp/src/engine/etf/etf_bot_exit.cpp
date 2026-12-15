// GridTrader route C - M4-Fix-2 P1-23 custom-ETF bot user exits (see etf_bot_exit.hpp).
#include "engine/etf/etf_bot_exit.hpp"

#include "engine/bot_lifecycle.hpp"
#include "engine/bot_rules.hpp"
#include "engine/broker_health.hpp"
#include "engine/calculator.hpp"
#include "engine/cash_gate.hpp"
#include "engine/etf/etf_bot_triggers.hpp"
#include "engine/order_cancel.hpp"
#include "market/session_tw.hpp"
#include "storage/idempotency.hpp"

#include <algorithm>
#include <stdexcept>

namespace gt::engine::etf {
namespace {

using Qtys = std::vector<std::pair<std::string, Shares>>;

const Ratio kHundred = Ratio::from_units(100);

// strategy_engine._check_broker_healthy_for_order: nullopt = go ahead; otherwise the unhealthy / suppressed event dict.
std::optional<Json> broker_down_event(EngineContext& ctx) {
    if (ctx.profile().paper) return std::nullopt;
    broker::IBroker& b = ctx.broker();
    const bool healthy = b.is_healthy();
    const auto ev = report_broker_health_transition(ctx);
    if (healthy) return std::nullopt;
    Json r;
    if (ev) {
        r = ev->payload;
    } else {
        // report_broker_health_transition is silent here: Python returns broker_unhealthy_suppressed
        const auto st = b.get_status();
        r = Json::object();
        r["event"] = "broker_unhealthy_suppressed";
        r["broker_type"] = std::string(core::to_string(ctx.account()));
        r["message"] = (b.applies_sinopac_maintenance_silence() && market::is_sinopac_maintenance_window(ctx.now_ms()))
                           ? "永豐每日系統維護時段（06:00–08:00），靜默退避重連中：" + st.message
                           : "券商連線異常或降級（" + st.message + "），暫停自動送單與同步且不累進機器人拒單次數";
    }
    r["_notified"] = true;
    return r;
}

std::string offhours_refusal(EngineContext& ctx) {
    return ctx.profile().tw() ? "目前非台股交易時段（交易日 08:30–13:30），自組 ETF 機器人請於交易時段內執行手動一鍵下單"
                              : "目前非美股正規盤時段，自組 ETF 機器人請於開盤後執行手動一鍵下單";
}

// The last etf_basket event of a run.
const EngineEvent* last_basket(const std::vector<EngineEvent>& evs) {
    for (auto it = evs.rbegin(); it != evs.rend(); ++it) {
        if (it->payload.is_object() && it->payload.value("etf_basket", false)) return &*it;
    }
    return nullptr;
}

// _manual_etf_sell's sell-all preparation: sell-only first, so nothing re-buys while the exit is still working.
void go_sell_only(EngineContext& ctx, const std::string& bot_id) {
    (void)halt_bot_buys(ctx, bot_id, "手動全部賣出，停止加碼並撤銷在途買單");
    (void)ctx.db().cancel_compensation_orders_for_bot(bot_id, "手動全部賣出，先取消排隊單", ctx.now_iso());
    // V-P1-08: use whitelisted resumable kHaltSelling on sell baskets (never bare non-whitelisted strings that kill T3!)
    halt_baskets(ctx, bot_id, kHaltSelling, core::Action::Sell);
    for (const auto& o : ctx.db().list_open_orders_safe().valid) {
        if (o.bot_id.value_or("") == bot_id) (void)request_cancel_order(ctx, o.id, "手動全部賣出，先撤銷既有在途委託");
    }
}

// D04-P1-2: allocate_rebalancing_sell over FREE constituent shares, skipping halted / non-exit-tradable legs so one
// halted constituent never locks out manual sell / close_bot liquidation of the remaining liquid basket.
Qtys sell_quantities(EngineContext& ctx, const storage::BotConfig& bot, const EtfMarket& m, Ratio ratio,
                     std::vector<std::string>* skipped_halted = nullptr) {
    std::vector<SellHolding> rows;
    for (const auto& c : bot.etf_constituents) {
        if (!c.shares.is_positive()) continue;
        const auto it = m.prices.find(c.symbol);
        const Px price = (it != m.prices.end() && it->second.is_positive()) ? it->second : c.avg_cost;
        rows.push_back({c.symbol, c.shares, free_etf_bot_shares(ctx, bot, c.symbol), price, c.target_weight_pct});
    }
    Qtys out;
    for (auto& [sym, q] : allocate_rebalancing_sell(rows, ratio)) {
        const auto qit = m.quotes.find(sym);
        const bool exit_ok = m.prices.count(sym) != 0 && qit != m.quotes.end() && !qit->second.is_halted &&
                             quote_exit_tradable(ctx, qit->second, m.session) &&
                             (!m.session.is_rth || us_exit_trigger_grade(ctx, qit->second, m.session));
        if (exit_ok) {
            out.emplace_back(sym, q);
        } else if (skipped_halted != nullptr) {
            skipped_halted->push_back(sym);
        }
    }
    return out;
}

EngineEvent send_sell(EngineContext& ctx, OrderGateway& gw, const storage::BotConfig& bot, const EtfMarket& m, const Qtys& qtys,
                      const std::string& label, const std::string& key, std::vector<EngineEvent>& evs) {
    const auto rows = send_etf_basket(ctx, gw, bot, storage::LegType::ManualBot, 0, new_id("ebm-", 10), core::Action::Sell, qtys, m.prices,
                                      "自組ETF " + bot.symbol + "｜" + label, key, evs);
    ctx.touch();
    return etf_basket_event(ctx, ctx.db().get_bot(bot.id).value_or(bot), core::Action::Sell, label, rows, label);
}

std::vector<EngineEvent> manual_sell(EngineContext& ctx, OrderGateway& gw, storage::BotConfig bot, const EtfMarket& m,
                                     std::optional<std::int64_t> quantity, std::optional<Ratio> sell_ratio_pct, const std::string& key) {
    if (!bot.total_shares.is_positive()) throw EngineError("目前持倉為 0，無法賣出");
    if (quantity && *quantity > bot.total_shares.count()) {
        throw EngineError("欲賣出 " + std::to_string(*quantity) + " 股超過持有 " + std::to_string(bot.total_shares.count()) + " 股，禁止超賣");
    }
    Ratio ratio = kHundred;
    if (sell_ratio_pct) {
        ratio = *sell_ratio_pct;
    } else if (quantity) {
        ratio = Ratio::from_raw(core::mul_div_or_throw(*quantity, kHundred.raw(), bot.total_shares.count(), core::Round::HalfEven));
    }
    const bool all = ratio >= kHundred;
    if (all) {
        go_sell_only(ctx, bot.id);
        if (auto fresh = ctx.db().get_bot(bot.id)) bot = std::move(*fresh);
    }
    std::vector<std::string> skipped;
    const Qtys qtys = sell_quantities(ctx, bot, m, ratio, &skipped);
    if (qtys.empty()) {
        if (!skipped.empty()) {
            std::string sl;
            for (std::size_t i = 0; i < skipped.size(); ++i) sl += (i > 0 ? "、" : "") + skipped[i];
            throw EngineError("持倉成分股（" + sl + "）目前皆處於暫停交易或無可出場報價，暫時無法送出賣單");
        }
        throw EngineError("目前沒有可賣股數（可能皆有在途賣單，或部位太小無法按比例切分），請稍後再試");
    }
    std::string label = all ? std::string("手動全部賣出") : "手動賣出 " + fmt_g(ratio) + "%";
    if (!skipped.empty()) {
        std::string sl;
        for (std::size_t i = 0; i < skipped.size(); ++i) sl += (i > 0 ? "、" : "") + skipped[i];
        label += "（略過停牌／不可出場：" + sl + "）";
    }
    std::vector<EngineEvent> evs;
    EngineEvent ev = send_sell(ctx, gw, bot, m, qtys, label, key, evs);
    if (!skipped.empty()) ev.payload["skipped_halted_symbols"] = skipped;
    evs.push_back(std::move(ev));
    return evs;
}

std::vector<EngineEvent> manual_buy(EngineContext& ctx, OrderGateway& gw, const storage::BotConfig& bot, const EtfMarket& m,
                                    std::optional<std::int64_t> quantity, std::optional<Money> budget, const std::string& key) {
    if (bot.is_paused || bot.buy_paused) throw EngineError("機器人已暫停或停止加碼，請先恢復後再手動買進");
    if (quantity) throw EngineError("自組 ETF 機器人請以投入金額或「下一批」買進，不支援指定總股數");
    if (!budget) {
        for (const auto& t : bot.tranches) {
            if (t.status == core::TrancheStatus::Waiting && t.planned_shares.is_positive() && !t.etf_fired_date) {
                return fire_etf_tranche(ctx, gw, bot, t.index, m, "手動買進第 " + std::to_string(t.index) + " 批", false, key, true);
            }
        }
        throw EngineError("所有批次皆已買進或執行中；如需額外加碼請輸入金額");
    }
    const storage::AppSettings s = ctx.settings();
    const Ratio fee_rate = calc::effective_buy_fee_rate(ctx.market(), s);
    const Money min_fee = etf_min_fee(ctx, s);
    const auto specs = leg_specs(ctx, m.etf.constituents, m.prices, bot.slippage_limit_pct);
    const auto legs = plan_basket_buy(*budget, specs, fee_rate, min_fee);
    if (std::any_of(legs.begin(), legs.end(), [](const auto& l) { return l.planned_shares < Shares::of(1); })) {
        Money worst;
        for (const auto& sp : specs) {
            if (sp.w_num <= 0) continue;
            const Money one = buy_cost(Shares::of(1), sp.limit_price, fee_rate, min_fee);
            worst = core::max_of(worst, Money::from_raw(core::mul_div_or_throw(one.raw(), sp.w_den, sp.w_num, core::Round::HalfEven)));
        }
        throw EngineError("加碼金額不足，每檔成分股至少須買得到 1 股；建議最低 " + std::string(ctx.profile().cur()) +
                          fmt0(round_up_budget(worst, ctx.profile().tw())));
    }
    Money need;
    Qtys qtys;
    for (const auto& l : legs) {
        need = need + l.est_cost_usd;
        qtys.emplace_back(l.symbol, l.planned_shares);
    }
    CashGateOptions go;
    go.force_refresh_broker = true;
    go.respect_fail_cache = false;
    go.symbol = bot.symbol;
    go.notify_on_block = true;
    const CashGateResult gate = evaluate_buy_cash_gate(ctx, r2(need), go);
    if (!gate.allowed) throw EngineError(gate.reason);
    std::vector<EngineEvent> evs;
    const auto rows = send_etf_basket(ctx, gw, bot, storage::LegType::ManualBot, 0, new_id("ebm-", 10), core::Action::Buy, qtys, m.prices,
                                      "自組ETF " + bot.symbol + "｜手動加碼", key, evs);
    ctx.touch();
    evs.push_back(etf_basket_event(ctx, ctx.db().get_bot(bot.id).value_or(bot), core::Action::Buy, "手動加碼", rows, "手動加碼"));
    return evs;
}

}  // namespace

Json place_manual_etf_bot_order(EngineContext& ctx, OrderGateway& gw, const storage::BotConfig& bot, core::Action action,
                                std::optional<std::int64_t> quantity, std::optional<Ratio> sell_ratio_pct,
                                std::optional<Money> budget, const std::string& idempotency_key) {
    const std::string& key = idempotency_key;
    if (!key.empty()) {
        // V-P1-15: scope replay strictly to this bot, never treat all-rejected baskets as success, map
        // PendingSubmit/Unknown/NeedsReview to needs_review, and suppress duplicate etf_bot_basket_sent emission.
        std::vector<storage::OrderRecord> mine;
        for (const auto& o : ctx.db().find_orders_by_idempotency_prefix(key + "|")) {
            if (o.bot_id == std::optional<std::string>(bot.id)) mine.push_back(o);
        }
        if (!mine.empty()) {
            const bool any_non_rejected = std::any_of(mine.begin(), mine.end(), [](const storage::OrderRecord& o) {
                return o.status != core::OrderStatus::Rejected;
            });
            if (!any_non_rejected) {
                throw EngineError("先前此筆自組 ETF 手動委託所有成分股皆遭拒單，未有成功送出之委託，請更換參數或重新操作");
            }
            std::vector<LegRow> rows;
            for (const auto& o : mine) {
                LegRow r;
                r.symbol = o.symbol;
                r.action = o.action;
                r.quantity = o.quantity;
                r.limit_price = o.limit_price;
                r.fill_price = o.fill_price;
                r.sent = o.status == core::OrderStatus::Rejected ? Shares{} : o.quantity;
                r.filled = o.filled_quantity;
                const bool review = o.status == core::OrderStatus::PendingSubmit || o.status == core::OrderStatus::Unknown ||
                                    o.status == core::OrderStatus::NeedsReview;
                r.status = review ? std::string("needs_review") : std::string(core::to_string(o.status));
                r.outcome = o.status == core::OrderStatus::Rejected ? "rejected" : (review ? "unknown" : "ok");
                r.message = o.note;
                rows.push_back(std::move(r));
            }
            Json res = etf_basket_event(ctx, bot, action, "此請求先前已送出，未重複下單", rows, "手動下單", false).payload;
            res["idempotent_replay"] = true;
            return res;
        }
    }
    const EtfMarket m = snapshot_market(ctx, load_bot_etf(ctx, bot.custom_etf_id.value_or("")), &bot);
    // P1-16: manual Sell does NOT depend on synthetic m.nav or unheld constituents — check per-held-constituent exit
    // tradability instead of whole-basket market_blocker so one unquoted/halted stock never locks out emergency exit.
    if (action == core::Action::Buy) {
        const std::string blocker = market_blocker(ctx, m, false, false, true);
        if (!blocker.empty()) throw EngineError("自組 ETF " + bot.symbol + " 目前無法送單：" + blocker);
    } else {
        assert_etf_exit_sendable(ctx, bot);
    }
    if (auto down = broker_down_event(ctx)) return *down;
    const std::vector<EngineEvent> evs = action == core::Action::Buy ? manual_buy(ctx, gw, bot, m, quantity, budget, key)
                                                                     : manual_sell(ctx, gw, bot, m, quantity, sell_ratio_pct, key);
    const EngineEvent* res = last_basket(evs);
    if (res == nullptr) throw EngineError("目前沒有可送出的成分股委託（可能資金不足、券商離線或已有在途委託），請確認後再試");
    const Json& legs = res->payload["legs"];
    const bool any_live = std::any_of(legs.begin(), legs.end(), [](const Json& l) {
        const std::string st = l.value("status", std::string());
        return st == "filled" || st == "submitted" || st == "needs_review";
    });
    if (!any_live) {
        std::string why;
        for (const auto& l : legs) {
            const std::string msg = l.value("message", std::string());
            if (msg.empty()) continue;
            why += (why.empty() ? "" : "；") + l.value("symbol", std::string()) + "：" + msg;
        }
        throw EngineError("整籃委託均未送出。" + why);
    }
    if (!key.empty()) {
        Json cached = Json::object();
        cached["kind"] = "manual_bot";
        cached["result"] = res->payload;
        storage::save_idempotency_result(ctx.db(), key, cached, ctx.now_iso());
    }
    return res->payload;
}

void assert_etf_exit_sendable(EngineContext& ctx, const storage::BotConfig& bot) {
    const storage::AppSettings s = ctx.settings();
    if (ctx.must_queue_for_rth(ctx.session(&s), s)) throw EngineError(offhours_refusal(ctx));
    const EtfMarket m = snapshot_market(ctx, load_bot_etf(ctx, bot.custom_etf_id.value_or("")), &bot);
    // P1-16: emergency exit / close_bot / manual Sell NEVER requires m.nav_ok or quotes on unheld constituents!
    // Check per-held-constituent exit tradability so healthy 80-90% liquid holdings can always exit immediately.
    bool any_held = false;
    bool any_sendable = false;
    for (const auto& c : bot.etf_constituents) {
        if (!c.shares.is_positive()) continue;
        any_held = true;
        const auto qit = m.quotes.find(c.symbol);
        if (m.prices.count(c.symbol) != 0 && qit != m.quotes.end() && !qit->second.is_halted &&
            quote_exit_tradable(ctx, qit->second, m.session) &&
            (!m.session.is_rth || us_exit_trigger_grade(ctx, qit->second, m.session))) {
            any_sendable = true;
            break;
        }
    }
    if (any_held && !any_sendable) {
        throw EngineError("自組 ETF " + bot.symbol + " 所有持倉成分股皆暫停交易或無可出場報價，暫時無法清倉送單");
    }
}

std::optional<EngineEvent> sell_all_etf_bot(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id, const std::string& label,
                                            const std::string& idempotency_key) {
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot || !bot->custom_etf_id || !bot->total_shares.is_positive()) return std::nullopt;
    go_sell_only(ctx, bot_id);
    bot = ctx.db().get_bot(bot_id);
    if (!bot) return std::nullopt;
    const EtfMarket m = snapshot_market(ctx, load_bot_etf(ctx, bot->custom_etf_id.value_or("")), &*bot);
    std::vector<std::string> skipped;
    const Qtys qtys = sell_quantities(ctx, *bot, m, kHundred, &skipped);
    if (qtys.empty()) return std::nullopt;
    std::string full_label = label;
    if (!skipped.empty()) {
        std::string sl;
        for (std::size_t i = 0; i < skipped.size(); ++i) sl += (i > 0 ? "、" : "") + skipped[i];
        full_label += "（略過停牌／不可出場：" + sl + "）";
    }
    std::vector<EngineEvent> evs;
    EngineEvent ev = send_sell(ctx, gw, *bot, m, qtys, full_label, idempotency_key, evs);
    if (!skipped.empty()) ev.payload["skipped_halted_symbols"] = skipped;
    return ev;
}

std::string etf_held_text(const storage::BotConfig& bot) {
    std::string out;
    for (const auto& c : bot.etf_constituents) {
        if (!c.shares.is_positive()) continue;
        out += (out.empty() ? "" : "、") + c.symbol + " " + std::to_string(c.shares.count()) + " 股";
    }
    return out;
}

void transfer_etf_bot_shares_to_manual(EngineContext& ctx, const storage::BotConfig& bot) {
    if (!ctx.db().db().in_transaction()) throw std::logic_error("transfer_etf_bot_shares_to_manual must run inside LedgerDb::atomic()");
    for (const auto& c : bot.etf_constituents) {
        if (!c.shares.is_positive()) continue;
        const auto pos = ctx.db().get_manual_position(c.symbol);
        const Shares prev_sh = pos ? pos->shares : Shares{};
        const Px prev_avg = pos ? pos->avg_cost : Px{};
        storage::ManualPosition np;
        np.symbol = c.symbol;
        np.shares = prev_sh + c.shares;
        np.avg_cost = per_share_2dp(core::notional(prev_avg, prev_sh) + core::notional(c.avg_cost, c.shares), np.shares.count());
        np.total_cost_basis = r2((pos ? pos->total_cost_basis : Money{}) + c.total_cost_basis);
        np.realized_pnl_usd = pos ? pos->realized_pnl_usd : Money{};
        ctx.db().save_manual_position(np, ctx.now_iso());
        if (ctx.market() == core::Market::TW) {
            // V-P1-01: carry today's TW T+0 buy lock on ETF-bot constituent shares transferred into manual_positions
            const Shares moved_t0 = min_shares(c.shares, t0_locked(ctx, T0Owner{bot.id, false, std::nullopt, c.symbol}));
            record_manual_t0_transfer_lock(ctx, c.symbol, moved_t0);
        }
    }
}

}  // namespace gt::engine::etf
