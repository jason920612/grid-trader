// GridTrader route C - M4-C1 custom-ETF grid bots: market view + planning (see etf_bot_plan.hpp).
#include "engine/etf/etf_bot_plan.hpp"

#include "core/text.hpp"
#include "engine/bot_rules.hpp"
#include "engine/calculator.hpp"
#include "engine/etf/etf_bot_basket.hpp"
#include "engine/etf/etf_bot_queue.hpp"
#include "engine/etf/etf_kbars.hpp"
#include "engine/order_cancel.hpp"

#include <algorithm>
#include <set>

namespace gt::engine::etf {
namespace {

std::string join_sorted(std::vector<std::string> v, const char* sep) {
    std::sort(v.begin(), v.end());
    v.erase(std::unique(v.begin(), v.end()), v.end());
    std::string out;
    for (std::size_t i = 0; i < v.size(); ++i) out += (i > 0 ? sep : "") + v[i];
    return out;
}

}  // namespace

storage::CustomEtf load_bot_etf(EngineContext& ctx, const std::string& custom_etf_id) {
    std::optional<storage::CustomEtf> etf;
    try {
        etf = get_etf(ctx, custom_etf_id);
    } catch (const std::exception&) {
        throw EngineError("自組 ETF " + custom_etf_id + " 帳本資料損毀，無法用於機器人");
    }
    if (!etf) throw EngineError("此帳號找不到指定的自組 ETF（自組 ETF 不可跨帳號使用），請先在目前帳號建立");
    if (etf->broker_mode != ctx.broker().broker_type()) throw EngineError("自組 ETF " + etf->ticker + " 屬於其他帳號，不可跨帳號建立機器人");
    return std::move(*etf);
}

std::vector<std::string> etf_bot_symbols(const storage::BotConfig& bot, const storage::CustomEtf* etf) {
    std::set<std::string> syms;
    for (const auto& c : bot.etf_constituents) {
        if (c.shares.is_positive()) syms.insert(c.symbol);
    }
    if (etf != nullptr) {
        for (const auto& c : etf->constituents) syms.insert(c.symbol);
    } else if (syms.empty()) {
        for (const auto& c : bot.etf_constituents) syms.insert(c.symbol);
    }
    return {syms.begin(), syms.end()};
}

EtfMarket snapshot_market(EngineContext& ctx, const storage::CustomEtf& etf, const storage::BotConfig* bot, const QuoteMap* quotes) {
    EtfMarket m;
    m.etf = etf;
    m.session = ctx.session();
    std::set<std::string> syms;
    for (const auto& c : etf.constituents) syms.insert(c.symbol);
    if (bot != nullptr) {
        for (const auto& c : bot->etf_constituents) {
            if (c.shares.is_positive()) syms.insert(c.symbol);
        }
    }
    std::vector<std::string> need;
    for (const auto& s : syms) {
        if (quotes == nullptr || quotes->count(s) == 0) need.push_back(s);
    }
    QuoteMap raw = fetch_quotes(ctx, need);
    if (quotes != nullptr) {
        for (const auto& s : syms) {
            if (quotes->count(s) != 0) raw[s] = quotes->at(s);
        }
    }
    for (auto& [s, q] : raw) {
        // same rule as ordinary bots: outside regular hours the extended print is the live price
        if (!q.is_override && !m.session.is_rth && q.extended_price && q.extended_price->is_positive()) q.price = *q.extended_price;
        if (quote_usable_for_valuation(ctx, q)) m.prices[s] = q.price;
    }
    m.quotes = std::move(raw);
    const NavEval nav = evaluate_virtual_nav(ctx, etf, m.quotes);
    if (feeds::MarketDataProvider* md = ctx.market_data(); md != nullptr && !nav.unverified.empty()) {
        md->sync_splits(nav.unverified, effective_base_date(ctx), false, true);  // throttled self-recovery (next tick)
    }
    if (!nav.unverified.empty()) {
        m.nav_reason = "成分股 " + join_sorted(nav.unverified, "、") + " 尚未完成拆合股驗證";
    } else if (!nav.missing.empty()) {
        m.nav_reason = "成分股 " + join_sorted(nav.missing, "、") + " 缺乏有效報價或基準價";
    } else if (nav.held) {
        m.nav_reason = "合成淨值尚未通過驗證";
    }
    m.nav = nav.nav;
    m.nav_ok = !nav.held && nav.nav.is_positive();
    return m;
}

std::string market_blocker(EngineContext& ctx, const EtfMarket& m, bool planning, bool for_exit, bool allow_thin_buy,
                           bool require_nav) {
    for (const auto& c : m.etf.constituents) {
        const auto it = m.quotes.find(c.symbol);
        if (it == m.quotes.end()) return "成分股 " + c.symbol + " 無有效行情 (source=snapshot)";
        const feeds::Quote& q = it->second;
        bool ok = false;
        if (planning) {
            ok = quote_usable_for_offhours(ctx, q);
        } else if (for_exit) {
            // Wave 2 (A8) + P1-02 + CRO-P1-03: one halted leg never freezes exits; thin live US uses us_exit_trigger_grade.
            ok = q.is_halted || (quote_exit_tradable(ctx, q, m.session) && (!m.session.is_rth || us_exit_trigger_grade(ctx, q, m.session)));
        } else {
            ok = (quote_tradable(ctx, q, m.session.is_rth) && (!m.session.is_rth || us_trigger_grade(ctx, q, m.session))) ||
                 (allow_thin_buy && m.session.is_rth && us_thin_rth_tradable(ctx, q, m.session));
        }
        if (ok) continue;
        if (q.is_halted) return "成分股 " + c.symbol + " 暫停交易 (halted/suspended)";
        if (m.session.is_rth && !q.rth_session_ready) {
            return "成分股 " + c.symbol + " 尚未收到今日" + (ctx.profile().tw() ? "盤中" : "正規盤") + "有效開盤報價";
        }
        if (q.is_stale) return "成分股 " + c.symbol + " 即時報價逾時過期 (stale)";
        return "成分股 " + c.symbol + " 無有效行情 (source=" + std::string(feeds::to_string(q.source)) + ")";
    }
    if (!require_nav) return std::string();
    return m.nav_ok ? std::string() : (m.nav_reason.empty() ? "合成淨值尚未通過驗證" : m.nav_reason);
}

std::optional<CachedMarket> cached_market(EngineContext& ctx, const storage::BotConfig& bot, const storage::AppSettings* settings) {
    try {
        auto etf = get_etf(ctx, bot.custom_etf_id.value_or(""));
        if (!etf) return std::nullopt;
        QuoteMap quotes;
        for (const auto& sym : etf_bot_symbols(bot, &*etf)) {
            const auto cached = ctx.broker().get_cached_quote_with_age(sym).first;
            if (!cached || !quote_usable_for_valuation(ctx, *cached)) return std::nullopt;
            quotes[sym] = *cached;
        }
        const NavEval nav = evaluate_virtual_nav(ctx, *etf, quotes, {}, settings);
        if (nav.held || !nav.nav.is_positive()) return std::nullopt;
        CachedMarket out{std::move(*etf), {}, nav.nav};
        for (const auto& [s, q] : quotes) out.prices[s] = q.price;
        return out;
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Warn, "etf_cached_nav_unavailable", {{"bot_id", bot.id}, {"error", std::string(e.what())}});
        return std::nullopt;
    }
}

Money etf_bot_value(const storage::BotConfig& bot, const std::map<std::string, Px>& prices) {
    Money total;
    for (const auto& c : bot.etf_constituents) {
        if (!c.shares.is_positive()) continue;
        const auto it = prices.find(c.symbol);
        total = total + ((it != prices.end() && it->second.is_positive()) ? core::notional(it->second, c.shares) : c.total_cost_basis);
    }
    return r2(total);
}

TranchePlanResult plan_etf_tranches(EngineContext& ctx, const std::vector<storage::EtfConstituent>& constituents,
                                    const std::map<std::string, Px>& prices, Px nav, const TranchePlanArgs& a,
                                    const storage::AppSettings* s_in) {
    const storage::AppSettings s = s_in != nullptr ? *s_in : ctx.settings();
    const Ratio fee_rate = calc::effective_buy_fee_rate(ctx.market(), s);
    const Money min_fee = etf_min_fee(ctx, s);
    calc::TranchePlanInput in;
    in.budget = a.budget;
    in.tranche_weights = a.weights;
    in.buy_drops_pct = a.drops;
    in.anchor_mode = a.anchor_mode;
    in.reference_high = a.reference_high;
    in.current_price = nav;
    in.t1_anchor_price = a.t1_anchor;
    in.fee_rate = fee_rate;
    in.market = core::Market::US;  // NAV prices: calculator.py defaults (round 2 dp, no tick ladder)
    TranchePlanResult out;
    out.tranches = calc::compute_tranche_plan(in);
    Money min_budget;
    for (auto& tr : out.tranches) {
        if (a.skip_indexes.count(tr.index) != 0) continue;
        if (!tr.weight_pct.is_positive()) {
            tr.planned_shares = Shares{};  // a batch the user switched off
            continue;
        }
        // A batch whose line is already above the market is bought at today's prices
        const bool scale = nav.is_positive() && tr.trigger_price < nav;
        const auto specs = leg_specs(ctx, constituents, prices, a.slippage_pct, scale ? tr.trigger_price.raw() : 1,
                                     scale ? nav.raw() : 1);
        tr.etf_legs = plan_basket_buy(tr.allocated_usd, specs, fee_rate, min_fee);
        Shares planned;
        for (const auto& l : tr.etf_legs) planned = planned + l.planned_shares;
        tr.planned_shares = planned;
        for (std::size_t i = 0; i < specs.size() && i < tr.etf_legs.size(); ++i) {
            const auto& sp = specs[i];
            const Money one = buy_cost(Shares::of(1), sp.limit_price, fee_rate, min_fee);
            if (sp.w_num > 0) {
                // one / (weight x tranche pct / 100), rounded up (a minimum)
                const Money per_weight = Money::from_raw(core::mul_div_or_throw(one.raw(), sp.w_den, sp.w_num, core::Round::Ceil));
                const Money need = Money::from_raw(core::mul_div_or_throw(per_weight.raw(), Ratio::from_units(100).raw(),
                                                                          tr.weight_pct.raw(), core::Round::Ceil));
                min_budget = core::max_of(min_budget, need);
            }
            if (!tr.etf_legs[i].planned_shares.is_positive()) {
                out.shortfalls.push_back({tr.index, sp.symbol, sp.name_zh, r2(leg_budget(tr.allocated_usd, sp)), r2(sp.price), one});
            }
        }
    }
    out.min_budget = min_budget.is_positive() ? round_up_budget(min_budget, ctx.profile().tw()) : Money{};
    return out;
}

std::string budget_error(EngineContext& ctx, const std::string& ticker, const std::vector<Shortfall>& shortfalls, Money min_budget) {
    const std::string cur(ctx.profile().cur());
    std::string listed;
    for (std::size_t i = 0; i < shortfalls.size() && i < 4; ++i) {
        const auto& s = shortfalls[i];
        if (i > 0) listed += "；";
        listed += "第 " + std::to_string(s.tranche_index) + " 批 " + s.symbol + " 分配 " + cur + fmt2(s.leg_budget) + "，買 1 股約需 " + cur +
                  fmt2(s.one_share_cost);
    }
    const std::string more = shortfalls.size() > 4 ? "；另有 " + std::to_string(shortfalls.size() - 4) + " 項" : "";
    return "預算不足：自組 ETF " + ticker + " 每一批的每檔成分股都必須至少買得到 1 股（" + listed + more + "）。建議最低總預算 " + cur +
           fmt0(min_budget);
}

Json shortfall_json(const Shortfall& s) {
    Json j = Json::object();
    j["tranche_index"] = s.tranche_index;
    j["symbol"] = s.symbol;
    j["name_zh"] = s.name_zh;
    j["leg_budget_usd"] = money_json(s.leg_budget);
    j["est_price"] = px_json(s.est_price);
    j["one_share_cost_usd"] = money_json(s.one_share_cost);
    return j;
}

Px etf_reference_high(EngineContext& ctx, const storage::CustomEtf& etf, const EtfMarket& m, std::optional<Px> requested) {
    if (requested && requested->is_positive()) return core::max_of(*requested, m.nav);
    const auto [high, live] = synthetic_52w_high(ctx, etf);
    if (!ctx.profile().paper && !live) {
        throw EngineError("無法取得自組 ETF " + etf.ticker + " 完整的真實合成 52 週高點，" + std::string(ctx.profile().strict_acct_zh()) +
                          "禁止使用靜態備援高點");
    }
    return core::max_of(high, m.nav);
}

void label_etf_tiers(std::vector<storage::TakeProfitTierState>& tiers) {
    for (auto& t : tiers) {
        if (t.tier == 1 || t.tier == 2) {
            t.label = "第 " + std::to_string(t.tier) + " 階停利再平衡 (+" + fmt_g(t.target_profit_pct.value_or(Ratio{})) + "%)";
        }
    }
}

void rebuild_etf_tiers(storage::BotConfig& bot, bool reset) {
    if (bot.strategy_type != storage::StrategyType::WideGrid) return;
    const std::vector<storage::TakeProfitTierState> old = reset ? std::vector<storage::TakeProfitTierState>{} : bot.tp_tiers;
    calc::TpTierInput in{bot.total_shares, bot.avg_cost,       bot.tp1_pct,           bot.tp2_pct, bot.trailing_stop_pct,
                         bot.trailing_high_price, bot.trailing_armed, old.empty() ? nullptr : &old, core::Market::US, ""};
    auto tiers = calc::compute_tp_tiers(in);
    for (auto& t : tiers) {
        for (const auto& p : old) {
            if (p.tier != t.tier) continue;
            t.etf_legs = p.etf_legs;
            t.etf_basket_id = p.etf_basket_id;
            t.etf_fired_date = p.etf_fired_date;
            t.etf_fired_nav = p.etf_fired_nav;
        }
    }
    label_etf_tiers(tiers);
    bot.tp_tiers = std::move(tiers);
}

storage::EtfConstituent blank_row(const storage::EtfConstituent& c) {
    storage::EtfConstituent r;
    r.symbol = c.symbol;
    r.name_zh = c.name_zh;
    r.role = c.role;
    r.target_weight_pct = c.target_weight_pct;
    return r;
}

void apply_etf_replan(storage::BotConfig& bot, const std::vector<storage::TrancheState>& planned, bool allocations) {
    for (std::size_t i = 0; i < bot.tranches.size() && i < planned.size(); ++i) {
        auto& old = bot.tranches[i];
        const auto& nw = planned[i];
        if (old.status != core::TrancheStatus::Waiting || old.etf_fired_date) continue;
        old.trigger_price = nw.trigger_price;
        old.drop_pct = nw.drop_pct;
        if (allocations) old.allocated_usd = nw.allocated_usd;
        if (!nw.etf_legs.empty() || !nw.weight_pct.is_positive()) {
            old.planned_shares = nw.planned_shares;
            old.etf_legs = nw.etf_legs;
        }
    }
}

TranchePlanArgs bot_plan_args(const storage::BotConfig& bot) {
    TranchePlanArgs a;
    a.budget = bot.budget_usd;
    a.weights = bot.tranche_weights;
    a.drops = bot.buy_drops_pct;
    a.anchor_mode = bot.anchor_mode;
    a.reference_high = bot.reference_high;
    a.slippage_pct = bot.slippage_limit_pct;
    a.t1_anchor = bot.t1_anchor_price;
    return a;
}

void replan_unfired(EngineContext& ctx, storage::BotConfig& bot, const storage::CustomEtf& etf, const std::map<std::string, Px>& prices,
                    Px nav, const storage::AppSettings* s) {
    const auto planned = plan_etf_tranches(ctx, etf.constituents, prices, nav, bot_plan_args(bot), s);
    apply_etf_replan(bot, planned.tranches, false);
}

std::vector<storage::BotConfig> bots_of_etf(EngineContext& ctx, const std::string& etf_id) {
    std::vector<storage::BotConfig> out;
    for (auto& b : ctx.db().list_bots_safe().valid) {
        if (b.custom_etf_id.value_or("") == etf_id) out.push_back(std::move(b));
    }
    return out;
}

void assert_etf_deletable(EngineContext& ctx, const storage::CustomEtf& etf) {
    std::vector<std::string> blocking;
    const auto all = ctx.db().list_bots_safe();
    for (const auto& b : all.valid) {
        if (b.custom_etf_id.value_or("") != etf.id) continue;
        std::vector<std::string> why;
        if (!bot_paused(b)) why.emplace_back("運行中");
        if (b.total_shares.is_positive()) why.push_back("持有 " + std::to_string(b.total_shares.count()) + " 股成分股");
        const auto inflight = etf_inflight(ctx, b.id);
        const std::size_t n = inflight.orders.size() + inflight.comps.size();
        if (n > 0) why.push_back(std::to_string(n) + " 筆未決委託或排隊單");
        if (!why.empty()) {
            std::string w;
            for (std::size_t i = 0; i < why.size(); ++i) w += (i > 0 ? "、" : "") + why[i];
            blocking.push_back(b.name + "（" + w + "）");
        }
    }
    for (const auto& r : all.corrupt) {
        if (upper_strip(r.label) == upper_strip(etf.ticker)) {
            blocking.emplace_back("一個帳本資料異常的機器人");
            break;
        }
    }
    if (blocking.empty()) return;
    std::string b;
    for (std::size_t i = 0; i < blocking.size(); ++i) b += (i > 0 ? "；" : "") + blocking[i];
    throw EngineError("自組 ETF " + etf.ticker + " 仍被機器人使用，禁止刪除：" + b + "。請先賣出持倉並暫停或刪除對應機器人");
}

void validate_etf_weights_for_bots(EngineContext& ctx, const storage::CustomEtf& etf, const std::vector<storage::EtfConstituent>& new_rows,
                                   const QuoteMap& quotes) {
    const auto bots = bots_of_etf(ctx, etf.id);
    if (bots.empty()) return;
    std::map<std::string, Px> prices;
    for (const auto& [s, q] : quotes) {
        if (quote_usable_for_valuation(ctx, q)) prices[s] = q.price;
    }
    std::vector<std::string> missing;
    for (const auto& c : new_rows) {
        if (prices.count(c.symbol) == 0 || !prices[c.symbol].is_positive()) missing.push_back(c.symbol);
    }
    if (!missing.empty()) {
        std::string m;
        for (std::size_t i = 0; i < missing.size(); ++i) m += (i > 0 ? "、" : "") + missing[i];
        throw EngineError("成分股 " + m + " 缺乏有效報價，無法確認機器人每批是否買得到 1 股，請稍後再修改");
    }
    const Px nav = evaluate_virtual_nav(ctx, etf, quotes).nav;
    for (const auto& b : bots) {
        TranchePlanArgs a = bot_plan_args(b);
        for (const auto& t : b.tranches) {
            if (t.status != core::TrancheStatus::Waiting || t.etf_fired_date) a.skip_indexes.insert(t.index);
        }
        const auto plan = plan_etf_tranches(ctx, new_rows, prices, nav, a);
        if (!plan.shortfalls.empty()) {
            throw EngineError("新權重會使機器人「" + b.name + "」尚未買進的批次無效，請先提高該機器人預算或調整權重。" +
                              budget_error(ctx, etf.ticker, plan.shortfalls, plan.min_budget));
        }
    }
}

void sync_etf_rows(EngineContext& ctx, storage::BotConfig& bot, const storage::CustomEtf& etf) {
    std::set<std::string> busy;
    for (const auto& o : etf_inflight(ctx, bot.id).orders) busy.insert(o.symbol);
    std::vector<storage::EtfConstituent> rows;
    std::vector<bool> used(bot.etf_constituents.size(), false);
    for (const auto& c : etf.constituents) {
        storage::EtfConstituent row = blank_row(c);
        for (std::size_t i = 0; i < bot.etf_constituents.size(); ++i) {
            if (!used[i] && bot.etf_constituents[i].symbol == c.symbol) {
                row = bot.etf_constituents[i];
                used[i] = true;
                break;
            }
        }
        row.target_weight_pct = c.target_weight_pct;
        if (!c.name_zh.empty()) row.name_zh = c.name_zh;
        if (!c.role.empty()) row.role = c.role;
        rows.push_back(std::move(row));
    }
    for (std::size_t i = 0; i < bot.etf_constituents.size(); ++i) {
        if (used[i]) continue;
        auto row = bot.etf_constituents[i];
        if (row.shares.is_positive() || busy.count(row.symbol) != 0) {
            row.target_weight_pct = Ratio{};  // dropped constituents stay at 0 % until sold
            rows.push_back(std::move(row));
        }
    }
    bot.etf_constituents = std::move(rows);
}

std::int64_t sync_etf_definition_to_bots(EngineContext& ctx, const storage::CustomEtf& etf, const QuoteMap& quotes) {
    const storage::AppSettings settings = ctx.settings();  // D06-P1-1: never read DataStore/settings inside LedgerDb::atomic()
    std::set<std::string> current;
    for (const auto& c : etf.constituents) current.insert(c.symbol);
    const auto bots = bots_of_etf(ctx, etf.id);
    for (const auto& b : bots) {
        for (const auto& o : etf_inflight(ctx, b.id).orders) {
            if (o.action == core::Action::Buy && current.count(o.symbol) == 0 &&
                (o.status == core::OrderStatus::Submitted || o.status == core::OrderStatus::PartiallyFilled)) {
                request_cancel_order(ctx, o.id, "成分股 " + o.symbol + " 已移出自組 ETF " + etf.ticker + "，撤銷未成交買單");
            }
        }
        std::optional<storage::BotConfig> saved;
        ctx.db().atomic([&] {
            auto bot = ctx.db().get_bot(b.id);
            if (!bot) return;
            sync_etf_rows(ctx, *bot, etf);
            std::set<std::string> dropped;
            for (const auto& t : bot->tranches) {
                for (const auto& l : t.etf_legs) {
                    if (current.count(l.symbol) == 0) dropped.insert(l.symbol);
                }
            }
            for (auto& c : etf_inflight(ctx, bot->id).comps) {
                if (c.action == core::Action::Buy && dropped.count(c.symbol) != 0) {
                    close_etf_comp(ctx, c, core::CompStatus::CancelledUser, "成分股 " + c.symbol + " 已移出自組 ETF，取消買進排隊");
                }
            }
            for (auto& t : bot->tranches) {
                if (!t.etf_fired_date) continue;
                for (auto& l : t.etf_legs) {
                    if (dropped.count(l.symbol) != 0) l.planned_shares = l.filled_shares;
                }
            }
            std::map<std::string, Px> prices;
            for (const auto& [s, q] : quotes) {
                if (quote_usable_for_valuation(ctx, q)) prices[s] = q.price;
            }
            const bool all_priced = std::all_of(current.begin(), current.end(), [&](const std::string& s) { return prices.count(s) != 0; });
            if (all_priced) {
                const NavEval nav = evaluate_virtual_nav(ctx, etf, quotes, {}, &settings);
                if (!nav.held) replan_unfired(ctx, *bot, etf, prices, nav.nav, &settings);
            }
            refresh_basket_status(ctx, *bot);
            saved = ctx.db().save_bot(*bot, ctx.now_iso());
        });
        ctx.touch();
        if (saved) ctx.emit(make_event("bot_updated", bot_json(*saved)));
    }
    return static_cast<std::int64_t>(bots.size());
}

bool etf_preopen_refs_ready(EngineContext& ctx, const EtfMarket& m) {
    if (ctx.profile().paper) return true;
    for (const auto& c : m.etf.constituents) {
        if (const auto it = m.quotes.find(c.symbol); it != m.quotes.end() && it->second.is_halted) continue;
        try {
            const auto ref = ctx.broker().get_reference_price(c.symbol);
            if (!ref || !ref->is_positive()) return false;
        } catch (const std::exception&) { return false; }
    }
    return true;
}

bool etf_reference_nav_above_line(EngineContext& ctx, const storage::BotConfig& bot, const EtfMarket* m) {
    std::optional<storage::CustomEtf> etf;
    if (m != nullptr) etf = m->etf;
    else { try { etf = load_bot_etf(ctx, bot.custom_etf_id.value_or("")); } catch (const std::exception&) { return false; } }
    if (!bot.trailing_high_price.is_positive()) return false;
    QuoteMap quotes;
    for (const auto& c : etf->constituents) {
        feeds::Quote q;
        if (m != nullptr && m->quotes.count(c.symbol)) q = m->quotes.at(c.symbol);
        else if (auto sq = safe_quote(ctx, c.symbol)) q = *sq;
        std::optional<Px> ref;
        try { ref = ctx.broker().get_reference_price(c.symbol); } catch (const std::exception&) { ref.reset(); }
        if (!ref || !ref->is_positive()) return false;
        q.price = *ref;
        quotes[c.symbol] = q;
    }
    const NavEval nav = evaluate_virtual_nav(ctx, *etf, quotes);
    return !nav.held && nav.nav.is_positive() && nav.nav > stop_line(bot);
}

}  // namespace gt::engine::etf
