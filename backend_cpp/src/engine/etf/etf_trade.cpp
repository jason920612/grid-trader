// GridTrader route C - M4-C1 custom-ETF basket trade execution (see etf_trade.hpp).
#include "engine/etf/etf_trade.hpp"

#include "core/text.hpp"
#include "engine/cash_gate.hpp"
#include "engine/etf/etf_rebase.hpp"
#include "engine/etf/etf_replay.hpp"
#include "engine/order_guards.hpp"
#include "storage/codec_comp.hpp"
#include "storage/idempotency.hpp"

#include <algorithm>
#include <cstdio>

namespace gt::engine::etf {
namespace {

struct ExecLeg {
    const PlanLeg* plan{nullptr};
    Shares qty;
    std::optional<std::int64_t> sub;
};

std::string act_zh(storage::EtfTradeAction a) {
    switch (a) {
        case storage::EtfTradeAction::Buy: return "買進";
        case storage::EtfTradeAction::Sell: return "賣出";
        case storage::EtfTradeAction::Rebalance: return "再平衡";
    }
    return "";
}

// One trade_custom_etf leg result.  Python adds "sub_leg_idx" only on its pre-submit skips (leg cash gate / live
// free-share re-check); every other row is {symbol, action, quantity, limit_price, fill_price, status, order, message}.
Json leg_result(const ExecLeg& l, bool with_sub, Json fill_price, const std::string& status, Json order, const std::string& msg) {
    Json j = Json::object();
    j["symbol"] = l.plan->symbol;
    j["action"] = l.plan->action;
    if (with_sub) j["sub_leg_idx"] = l.sub.value_or(0);
    j["quantity"] = l.qty.count();
    j["limit_price"] = px_json(l.plan->limit_price);
    j["fill_price"] = std::move(fill_price);
    j["status"] = status;
    j["order"] = std::move(order);
    j["message"] = msg;
    return j;
}

Json skipped_leg(const ExecLeg& l, const std::string& status, const std::string& msg, bool with_sub = false) {
    return leg_result(l, with_sub, nullptr, status, nullptr, msg);
}

// Python note_full: "{prefix} | 手續費 {cur}x.xx[ + 證交稅 ..][ + TAF ..][ + SEC ..] | 實扣/實拿 {cur}x,xxx.xx[ | note]" with
// the fees of the fill (submitted: limit) price, the order itself excluded from the monthly volume.
std::string fill_note(EngineContext& ctx, const storage::OrderRecord& o, Px price, const std::string& prefix, const std::string& user_note,
                      FeeQuote* out) {
    FeeArgs fa;
    fa.exclude_order_id = o.id;
    fa.order_type = core::OrderType::Lmt;
    fa.tif = to_core_tif(o.tif);
    if (ctx.profile().tw()) fa.actual_lot = tw_lot_for(o.quantity);
    const FeeQuote f = ctx.calc_fees(o.action, o.quantity, price, o.symbol, fa);
    if (out != nullptr) *out = f;
    const std::string cur(ctx.profile().cur());
    const Money tax = ctx.profile().tw() ? f.tax : Money{};  // US FeeBreakdown.tax_usd is 0 (TAF / SEC listed apart)
    std::string n = prefix + " | 手續費 " + cur + money2(f.commission);
    if (tax.is_positive()) n += " + 證交稅 " + cur + money2(tax);
    if (f.taf.is_positive()) n += " + TAF " + cur + money2(f.taf);
    if (f.sec.is_positive()) n += " + SEC " + cur + money2(f.sec);
    n += std::string(" | ") + (o.action == core::Action::Buy ? "實扣" : "實拿") + " " + cur + fmt2(f.net_settlement);
    if (!user_note.empty()) n += " | " + user_note;
    return n;
}

Json queue_basket(EngineContext& ctx, const storage::CustomEtf& etf, const TradeRequest& req, const TradePlan& plan,
                  const std::vector<const PlanLeg*>& legs, const std::string& idem, const QuoteMap& quotes) {
    const storage::AppSettings s = ctx.settings();
    const market::MarketSessionInfo session = ctx.session(&s);
    const std::string basket_id = new_id("etfbask-", 8);
    const std::string zh = act_zh(req.action);
    std::vector<storage::QueuedCompensationOrder> comps;
    Json leg_results = Json::array();
    const std::int64_t base_ms = ctx.now_ms();
    for (std::size_t i = 0; i < legs.size(); ++i) {
        const PlanLeg& lg = *legs[i];
        const bool buy = lg.action == "BUY";
        char seq[8];
        std::snprintf(seq, sizeof seq, "%02d", static_cast<int>(i + 1));
        storage::QueuedCompensationOrder c;
        c.id = "comp-" + basket_id + "-" + seq;
        c.source = storage::CompSource::CustomEtf;
        c.bot_id = etf.id;
        c.bot_name = owner_name(etf);
        c.symbol = lg.symbol;
        c.action = buy ? core::Action::Buy : core::Action::Sell;
        c.leg_type = storage::LegType::CustomEtf;
        c.leg_index = lg.leg_index;
        c.etf_basket_id = basket_id;
        c.etf_trade_action = req.action;
        c.quantity = lg.planned_shares;
        c.budget_cap_usd = buy ? r2(lg.net) : Money{};
        c.original_trigger_price = r2(lg.current_price);
        c.max_chase_pct = s.max_buy_gap_chase_pct;
        c.max_drop_pct = s.max_sell_gap_drop_pct;
        c.slippage_limit_pct = plan.slippage_pct;
        c.tif = req.tif;
        c.reason = "自組ETF " + etf.ticker + " " + zh + "預約開盤補償（" + session.next_rth_exec_tw + "）" +
                   (buy ? "｜送單時價格高於原價 +" + fmt_g(s.max_buy_gap_chase_pct) + "% 則以上限價掛限價單等回落（不追高、不取消，未成交每個交易日續掛）"
                        : "｜送單時價格低於原價 -" + fmt_g(s.max_sell_gap_drop_pct) + "% 則以底價掛限價單等反彈（不殺低、不取消，未成交每個交易日續掛）");
        c.note = std::string(core::text::py_strip(req.note));
        c.queued_session = std::string(core::to_string(session.session));
        c.scheduled_open_tw = session.next_rth_exec_tw;
        const std::string target = market::target_trading_date_for_session(session, ctx.market());
        if (!target.empty()) c.target_et_date = target;
        c.created_at = core::format_iso_utc(base_ms + static_cast<std::int64_t>(i));  // strictly FIFO: SELL legs before BUY legs
        Json r = Json::object();
        r["symbol"] = lg.symbol;
        r["action"] = lg.action;
        r["quantity"] = lg.planned_shares.count();
        r["limit_price"] = px_json(lg.limit_price);
        r["fill_price"] = nullptr;
        r["status"] = "queued";
        r["order"] = nullptr;
        r["compensation_id"] = c.id;
        r["message"] = c.reason;
        leg_results.push_back(std::move(r));
        comps.push_back(std::move(c));
    }
    Json p = Json::object();
    ctx.db().atomic([&] {
        Json dumps = Json::array();
        for (auto& c : comps) dumps.push_back(storage::codec::encode_comp(ctx.db().save_compensation_order(c, ctx.now_iso())));
        p["event"] = "custom_etf_queued";
        p["etf_id"] = etf.id;
        p["ticker"] = etf.ticker;
        p["action"] = std::string(storage::enum_name(req.action));
        p["queued"] = true;
        p["queued_count"] = static_cast<std::int64_t>(comps.size());
        p["etf_basket_id"] = basket_id;
        p["scheduled_open_tw"] = session.next_rth_exec_tw;
        p["compensations"] = std::move(dumps);
        p["legs"] = leg_results;
        p["planned_count"] = static_cast<std::int64_t>(comps.size());
        for (const char* k : {"filled_count", "submitted_count", "unknown_count", "rejected_count", "cancelled_count", "partial_cancelled_count",
                              "skipped_count"}) {
            p[k] = 0;
        }
        p["unknown"] = false;
        p["message"] = ctx.profile().tw()
                           ? "已將自組 ETF " + etf.ticker + " " + zh + "（共 " + std::to_string(comps.size()) + " 檔成分股）排入台股預約佇列，預計於 " +
                                 session.next_rth_exec_tw + " 起依今日參考價重定限價，以 ROD 限價單掛出參與盤前集合競價（未成交每個交易日續掛）。"
                           : "已將自組 ETF " + etf.ticker + " " + zh + "（共 " + std::to_string(comps.size()) + " 檔成分股）排入開盤補償佇列，預計於 " +
                                 session.next_rth_exec_tw + " 美股正規盤開盤（含防插針緩衝）後依實際開盤價自動重定限價執行。";
        p["aborted_reason"] = "";
        p["broker_cash_usd"] = money_json(ctx.pools().broker_cash_usd);
        // V-P1-08: persist idempotency record INSIDE the SAME LedgerDb::atomic() transaction as the queued comps!
        // (etf_replay.cpp build_queued_replay() recomputes p["etf"] fresh on replay, keeping enrich_custom_etf outside lock.)
        if (!idem.empty()) {
            Json cached = Json::object();
            cached["kind"] = "custom_etf_trade";
            cached["etf_id"] = etf.id;
            cached["action"] = std::string(storage::enum_name(req.action));
            cached["result"] = p;
            storage::save_idempotency_result(ctx.db(), idem, cached, ctx.now_iso());
        }
    });
    // P2-19: enrich_custom_etf (which calls quotes/settings/splits) strictly OUTSIDE LedgerDb::atomic() write lock!
    p["etf"] = enrich_custom_etf(ctx, get_etf(ctx, etf.id).value_or(etf), &quotes);
    ctx.touch();
    EngineEvent ev = make_event("custom_etf_queued", p);
    ctx.emit_and_notify(ev);
    return tag_pushed_event(ctx, std::move(ev.payload));
}

}  // namespace

Json trade_custom_etf(EngineContext& ctx, OrderGateway& gw, const std::string& etf_id, const TradeRequest& req) {
    validate_trade_request(req);
    const std::string idem(core::text::py_strip(req.idempotency_key));
    if (idem.find('|') != std::string::npos) throw EngineError("無效的 X-Idempotency-Key 格式（不可包含 '|' 字元）");
    std::optional<storage::CustomEtf> pre;
    try {
        pre = get_etf(ctx, etf_id);
    } catch (const std::exception&) {
        throw EngineError("自組 ETF " + etf_id + " 帳本資料損毀，禁止交易，請先人工檢查資料庫");
    }
    if (!pre) throw EngineError("找不到該自組 ETF");
    QuoteMap quotes = fetch_quotes(ctx, constituent_symbols(*pre));  // P2-9: quotes BEFORE the mutation
    flush_unsent_rollbacks(ctx);
    storage::CustomEtf etf = require_etf(ctx, etf_id);
    const std::string action(storage::enum_name(req.action));
    // 1) multi-leg idempotent replay (live orders + saved plan are the authority)
    if (!idem.empty()) {
        const auto existing = ctx.db().find_orders_by_idempotency_prefix(idem + "|etf|");
        const auto cached = storage::get_idempotency_result(ctx.db(), idem);
        const std::string kind = cached ? cached->value("kind", "") : "";
        if (!existing.empty()) {
            for (const auto& o : existing) {
                if (o.leg_type != storage::LegType::CustomEtf || o.bot_id.value_or("") != etf.id) {
                    throw EngineError("此 X-Idempotency-Key 已被其他自組 ETF 或委託使用，請重新產生新的交易識別碼");
                }
            }
            std::string cached_action = action, abort;
            Json plan = nullptr, legs = nullptr;
            bool completed = false;
            if (kind == "custom_etf_trade" || kind == "custom_etf_trade_plan") {
                if (cached->value("etf_id", etf.id) != etf.id) throw EngineError("此 X-Idempotency-Key 已被其他自組 ETF 使用，請重新產生交易識別碼");
                completed = kind == "custom_etf_trade";
                const Json res = cached->contains("result") && (*cached)["result"].is_object() ? (*cached)["result"] : Json::object();
                cached_action = res.value("action", cached->value("action", action));
                abort = res.value("aborted_reason", "");
                if (res.contains("legs") && res["legs"].is_array()) legs = res["legs"];
                if (cached->contains("planned_legs") && (*cached)["planned_legs"].is_array()) plan = (*cached)["planned_legs"];
            }
            return build_trade_replay(ctx, etf, existing, cached_action, abort, plan, legs, completed, &quotes);
        }
        if (cached) {
            if (kind == "custom_etf_trade_plan") {
                if (cached->value("etf_id", "") != etf.id) throw EngineError("此 X-Idempotency-Key 已被其他自組 ETF 使用，請勿重複沿用");
            } else if (kind != "custom_etf_trade" || !cached->contains("result") || !(*cached)["result"].is_object() ||
                       (*cached)["result"].value("etf_id", "") != etf.id) {
                throw EngineError("此 X-Idempotency-Key 已被其他操作或自組 ETF 使用，請勿重複沿用");
            } else {
                const Json res = (*cached)["result"];
                if (res.value("queued", false) || (res.contains("etf_basket_id") && res["etf_basket_id"].is_string())) {
                    return build_queued_replay(ctx, etf, res, &quotes);
                }
                Json out = res;
                out["idempotent_replay"] = true;
                return out;
            }
        }
    }
    // 2) pre-flight safety gates
    const storage::AppSettings s = ctx.settings();
    if (ctx.kill().latched() || ctx.kill().is_active(s.kill_switch)) {
        throw GateBlocked(BlockCode::KillSwitch, "全域急停（Kill Switch）已開啟，請先解除急停再交易自組 ETF");
    }
    TradeRequest eff_req = req;
    eff_req.tif = normalize_tif_for_market(ctx.market(), req.tif);
    const market::MarketSessionInfo session = ctx.session(&s);
    const bool will_queue = req.queue_for_open || ctx.must_queue_for_rth(session, s);
    if (!will_queue && !ctx.profile().paper && !ctx.broker().is_healthy()) {
        throw EngineError("券商連線異常或降級（" + ctx.broker().get_status().message + "），暫時禁止交易自組 ETF");
    }
    const auto open = reserved_orders(ctx, etf.id);
    const auto comps = active_comps(ctx, etf.id);
    const auto unclear = [](const storage::OrderRecord& o) {
        return o.status == core::OrderStatus::PendingSubmit || o.status == core::OrderStatus::Unknown || o.status == core::OrderStatus::NeedsReview;
    };
    switch (req.action) {
        case storage::EtfTradeAction::Rebalance:
            if (!open.empty() || !comps.empty()) {
                throw EngineError("自組 ETF " + etf.ticker + " 尚有 " + std::to_string(open.size()) + " 筆在途委託或 " + std::to_string(comps.size()) +
                                  " 筆預約開盤補償單，請先取消或待結案後再執行再平衡");
            }
            break;
        case storage::EtfTradeAction::Sell:
            if (!open.empty() || std::any_of(comps.begin(), comps.end(), [](const auto& c) {
                    return c.action == core::Action::Buy || c.status == core::CompStatus::Processing;
                })) {
                throw EngineError("自組 ETF " + etf.ticker + " 尚有在途委託、預約買進或送單處理中的補償單，請先取消或待結案後再執行賣出");
            }
            break;
        case storage::EtfTradeAction::Buy:
            if (std::any_of(open.begin(), open.end(), unclear) ||
                std::any_of(comps.begin(), comps.end(), [](const auto& c) { return c.status == core::CompStatus::Processing; })) {
                throw EngineError("自組 ETF " + etf.ticker + " 尚有狀態不明、待核對委託或處理中補償單，請先結案後再加碼");
            }
            break;
    }
    // 3) plan + live anti-default buying power
    const TradePlan plan = plan_custom_etf_legs(ctx, etf, eff_req, &quotes, req.action != storage::EtfTradeAction::Sell, false);
    const auto exec = plan.executable();
    if (exec.empty()) {
        switch (req.action) {
            case storage::EtfTradeAction::Buy: throw EngineError("投入金額不足以買進任何 1 股成分股，請提高投入金額");
            case storage::EtfTradeAction::Sell:
                throw EngineError(ctx.profile().tw() ? "目前沒有可賣出的成分股持股（今日買進股數須待次一交易日 08:30 起可賣）" : "目前沒有可賣出的成分股持股");
            case storage::EtfTradeAction::Rebalance: throw EngineError("目前各成分股權重偏差均未達 1 股，無需再平衡");
        }
    }
    if (!ctx.profile().paper) {
        std::vector<std::string> bad;
        for (const auto& l : plan.legs) {
            // CRO-P1-03: never block a whole basket Buy because an unallocated 0-share constituent is momentarily stale;
            // Sell/Rebalance still verify held or planned legs so basket valuation & exit safety stay intact.
            const bool counts = req.action == storage::EtfTradeAction::Buy
                                    ? l.planned_shares.is_positive()
                                    : (l.held_shares.is_positive() || l.planned_shares.is_positive());
            if (counts && !l.tradable) bad.push_back(l.symbol);
        }
        if (!bad.empty()) {
            std::string b;
            for (std::size_t i = 0; i < bad.size(); ++i) b += (i > 0 ? ", " : "") + bad[i];
            const std::string strict(ctx.profile().strict_acct_zh());
            throw EngineError(will_queue ? "成分股 " + b + " 無法取得有效真實報價或標的暫停交易，" + strict + "禁止預約下單"
                                         : "成分股 " + b + " 即時報價無法取得或已過期，" + strict + "禁止送單");
        }
    }
    if (!plan.sufficient_funds) {
        std::string msg = plan.block_reason;
        if (msg.empty()) msg = plan.warnings.empty() ? "交割戶自由可用" + std::string(ctx.profile().ccy_zh()) + "不足，無法執行此自組 ETF 交易" : plan.warnings.back();
        if (!plan.block_code.empty() && !plan.blocked_only_by_bot_reserve) {
            const BlockCode bc = plan.block_code == "balance_unavailable" ? BlockCode::BalanceUnavailable
                               : plan.block_code == "cash_mismatch"       ? BlockCode::CashMismatch
                                                                          : BlockCode::InsufficientCash;
            emit_buy_cash_blocked_throttled(ctx, etf.ticker, msg, bc, plan.total_buy_net);
        }
        throw EngineError(msg);
    }
    // P2-5 / R2-3: a constituent without a base price -> one full chain-linked rebase so the NAV never jumps
    if (std::any_of(etf.constituents.begin(), etf.constituents.end(), [&](const auto& c) { return etf.base_prices.count(c.symbol) == 0; })) {
        if (rebase_nav(ctx, etf, quotes, nullptr, false)) etf = save_etf(ctx, etf);
    }
    // 3b) off-hours: one compensation row per leg (SELL before BUY), atomically with the idempotency result
    if (will_queue) {
        if (ctx.kill().latched() || ctx.kill().is_active()) throw GateBlocked(BlockCode::KillSwitch, "全域急停（Kill Switch）已開啟，已中止預約開盤補償");
        return queue_basket(ctx, etf, eff_req, plan, exec, idem, quotes);
    }
    // TW: minimum-cost whole / odd-lot decomposition (every exchange order atomic and lowest fee)
    std::vector<ExecLeg> legs;
    for (const PlanLeg* lg : exec) {
        const core::Action a = lg->action == "BUY" ? core::Action::Buy : core::Action::Sell;
        const auto parts = optimize_tw_legs(ctx, a, lg->planned_shares, lg->limit_price, lg->symbol, eff_req.tif);
        if (parts.size() <= 1) {
            legs.push_back({lg, lg->planned_shares, std::nullopt});
        } else {
            for (std::size_t i = 0; i < parts.size(); ++i) legs.push_back({lg, parts[i], static_cast<std::int64_t>(i)});
        }
    }
    Json planned_meta = Json::array();
    for (const auto& l : legs) {
        Json m = Json::object();
        m["symbol"] = l.plan->symbol;
        m["action"] = l.plan->action;
        m["sub_leg_idx"] = l.sub.value_or(0);
        m["quantity"] = l.qty.count();
        m["limit_price"] = px_json(l.plan->limit_price);
        planned_meta.push_back(std::move(m));
    }
    // 4) sequential execution (SELL before BUY on REBALANCE)
    Json results = Json::array();
    std::int64_t filled = 0, submitted = 0, unknown = 0, rejected = 0, skipped = 0;
    std::string aborted;
    bool plan_persisted = false;
    const auto skip_rest = [&](std::size_t from, const std::string& status, const std::string& msg) {
        for (std::size_t k = from; k < legs.size(); ++k) {
            ++skipped;
            results.push_back(skipped_leg(legs[k], status, msg));
        }
    };
    const std::string note_prefix_base = owner_name(etf);
    const std::string user_note(core::text::py_strip(req.note));
    for (std::size_t i = 0; i < legs.size(); ++i) {
        const ExecLeg& lg = legs[i];
        const bool buy = lg.plan->action == "BUY";
        if (ctx.kill().latched() || ctx.kill().is_active()) {
            aborted = "kill_switch";
            skip_rest(i, "skipped_kill_switch", "急停啟動，已中止剩餘成分股下單");
            break;
        }
        if (!ctx.profile().paper && !ctx.broker().is_healthy()) {
            aborted = "broker_unhealthy";
            skip_rest(i, "skipped_broker_unhealthy", "券商連線異常，已中止剩餘成分股下單");
            break;
        }
        if (!buy) {
            const Shares free = free_sell_shares(ctx, require_etf(ctx, etf.id), lg.plan->symbol);
            if (free < lg.qty) {
                ++skipped;
                results.push_back(skipped_leg(lg, "skipped_insufficient_shares",
                                              "可賣股數不足（欲賣 " + std::to_string(lg.qty.count()) + " 股，可賣 " + std::to_string(free.count()) + " 股）",
                                              true));
                continue;
            }
        }
        const std::string note_prefix =
            note_prefix_base + " " + (buy ? "買進" : "賣出") + (req.action == storage::EtfTradeAction::Rebalance ? "(再平衡)" : "");
        SubmitIntent in;
        auto& o = in.draft;
        o.bot_id = etf.id;
        o.bot_name = owner_name(etf);
        o.leg_type = storage::LegType::CustomEtf;
        o.leg_index = lg.plan->leg_index;
        if (!idem.empty()) {
            o.idempotency_key = idem + "|etf|" + lg.plan->symbol + "|" + lg.plan->action + (lg.sub ? "|" + std::to_string(*lg.sub) : "");
        }
        o.symbol = lg.plan->symbol;
        o.action = buy ? core::Action::Buy : core::Action::Sell;
        o.order_type = storage::OrderKind::Lmt;
        o.tif = eff_req.tif;
        o.quantity = lg.qty;
        o.limit_price = lg.plan->limit_price;
        o.note = user_note.empty() ? note_prefix : note_prefix + " | " + user_note;
        in.origin = OrderOrigin::Spot;
        in.lock_leg = false;
        if (!idem.empty() && !plan_persisted) {
            Json cached = Json::object();
            cached["kind"] = "custom_etf_trade_plan";
            cached["etf_id"] = etf.id;
            cached["action"] = action;
            cached["planned_legs"] = planned_meta;
            storage::save_idempotency_result(ctx.db(), idem, cached, ctx.now_iso());
            plan_persisted = true;
        }
        SubmitOutcome out = gw.submit(std::move(in));
        // Python rewrites the ETF order note after the broker answer (the gateway's generic note carries the raw
        // broker text): unknown / rejected "{prefix} | {broker message}", submitted / filled the fee receipt.
        const auto renote = [&](std::string note) {
            out.order.note = std::move(note);
            ctx.db().save_order(out.order);
        };
        bool stop = false;
        switch (out.kind) {
            case SubmitKind::Blocked: {
                const BlockCode code = out.block_code.value_or(BlockCode::InvalidOrder);
                if (code == BlockCode::KillSwitch) {
                    aborted = "kill_switch";
                    skip_rest(i, "skipped_kill_switch", "送單前急停閘門攔截，已中止剩餘成分股下單");
                    stop = true;
                } else if (code == BlockCode::BalanceUnavailable || code == BlockCode::CashMismatch) {
                    aborted = std::string(to_string(code));
                    skip_rest(i, "skipped_insufficient_cash", out.message);
                    stop = true;
                } else if (code == BlockCode::BrokerUnhealthy || code == BlockCode::RecoveryPending) {
                    aborted = "broker_unhealthy";
                    skip_rest(i, "skipped_broker_unhealthy", out.message);
                    stop = true;
                } else {
                    // InsufficientCash = Python's per-leg cash gate (runs before the pre-write, carries sub_leg_idx)
                    ++skipped;
                    const std::string st = code == BlockCode::InsufficientCash     ? "skipped_insufficient_cash"
                                           : code == BlockCode::InsufficientShares ? "skipped_insufficient_shares"
                                                                                   : "skipped_blocked";
                    results.push_back(skipped_leg(lg, st, out.message, code == BlockCode::InsufficientCash));
                }
                break;
            }
            case SubmitKind::Unknown: {
                ++unknown;
                aborted = "unknown_order";
                const bool generic = out.message.empty() || out.message == "下單結果不明，已鎖定批次待券商對帳確認";
                renote(note_prefix + " | " + (generic ? std::string("回應狀態不明") : out.message));
                results.push_back(leg_result(lg, false, nullptr, "unknown", order_json(out.order), out.order.note));
                skip_rest(i + 1, "skipped_unknown_order", "前一成分股狀態不明，已中止剩餘下單");
                stop = true;
                break;
            }
            case SubmitKind::Rejected:
                ++rejected;
                renote(note_prefix + " | " + (out.message.empty() ? std::string("券商拒單") : out.message));
                results.push_back(
                    leg_result(lg, false, nullptr, "rejected", order_json(out.order), out.message.empty() ? std::string("券商拒絕委託") : out.message));
                break;
            case SubmitKind::Submitted: {
                ++submitted;
                FeeQuote f;
                const std::string note = fill_note(ctx, out.order, lg.plan->limit_price, note_prefix, user_note, &f);
                out.order.notional_usd = f.gross;
                out.order.fee_usd = f.total_fees;
                renote(note);
                results.push_back(leg_result(lg, false, nullptr, "submitted", order_json(out.order), note));
                break;
            }
            case SubmitKind::Filled: {
                ++filled;
                const Px fill_p = out.order.fill_price.value_or(lg.plan->limit_price);
                const std::string note = fill_note(ctx, out.order, fill_p, note_prefix, user_note, nullptr);
                renote(note);
                results.push_back(leg_result(lg, false, px_json(fill_p), "filled", order_json(out.order), note));
                break;
            }
        }
        if (stop) break;
    }
    // 5) finalize
    if (filled == 0 && submitted == 0 && unknown == 0) {
        if (aborted == "kill_switch") throw GateBlocked(BlockCode::KillSwitch, "緊急急停已啟動，已中止自組 ETF 籃子送單");
        if (rejected > 0) {
            std::string msgs;
            for (const auto& r : results) {
                if (r.value("status", "") != "rejected") continue;
                msgs += (msgs.empty() ? "" : "；") + r.value("symbol", "") + ":" + r.value("message", "");
            }
            throw EngineError("所有成分股委託皆遭券商拒單（" + msgs + "）");
        }
        for (const auto& r : results) {
            if (r.value("status", "") == "skipped_insufficient_cash" && !r.value("message", "").empty()) throw EngineError(r.value("message", ""));
        }
        throw EngineError("未能送出任何成分股委託，請檢查可用資金、可賣股數與券商連線狀態");
    }
    const auto planned = static_cast<std::int64_t>(legs.size());
    Json p = Json::object();
    p["event"] = "custom_etf_traded";
    p["etf_id"] = etf.id;
    p["ticker"] = etf.ticker;
    p["action"] = action;
    p["legs"] = results;
    p["planned_count"] = planned;
    p["filled_count"] = filled;
    p["submitted_count"] = submitted;
    p["unknown_count"] = unknown;
    p["rejected_count"] = rejected;
    p["cancelled_count"] = 0;
    p["partial_cancelled_count"] = 0;
    p["skipped_count"] = skipped;
    p["unknown"] = unknown > 0;
    p["message"] = format_basket_message(ctx, etf.ticker, planned, unknown, skipped, aborted);
    p["aborted_reason"] = aborted;
    p["broker_cash_usd"] = money_json(ctx.pools().broker_cash_usd);
    p["etf"] = enrich_custom_etf(ctx, require_etf(ctx, etf.id), &quotes);
    if (!idem.empty()) {
        Json cached = Json::object();
        cached["kind"] = "custom_etf_trade";
        cached["etf_id"] = etf.id;
        cached["action"] = action;
        cached["planned_legs"] = planned_meta;
        cached["result"] = p;
        storage::save_idempotency_result(ctx.db(), idem, cached, ctx.now_iso());
    }
    EngineEvent ev = make_event("custom_etf_traded", p);
    ctx.emit_and_notify(ev);
    return tag_pushed_event(ctx, std::move(ev.payload));
}

}  // namespace gt::engine::etf
