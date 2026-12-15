// GridTrader route C - M4-B US software touch triggers + proximity staging (see us_proximity.hpp).
#include "engine/us_proximity.hpp"

#include "core/text.hpp"
#include "engine/bot_eval_sell.hpp"
#include "engine/bot_legs.hpp"
#include "engine/bot_rules.hpp"
#include "engine/cash_gate.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_guards.hpp"
#include "engine/order_sync.hpp"
#include "engine/reservations.hpp"

namespace gt::engine {
namespace {

using core::TierStatus;
using core::TrancheStatus;

void append(std::vector<EngineEvent>& to, const std::vector<EngineEvent>& from) { to.insert(to.end(), from.begin(), from.end()); }

// num / den x 100 with `places` decimals (HalfEven), as text ("1.25").
std::string pct_text(Px num, Px den, int places) {
    if (!den.is_positive()) return "0";
    const std::int64_t scale = core::pow10(places);
    const std::int64_t v = core::mul_div_or_throw(num.raw(), core::checked_mul(100, scale), den.raw(), core::Round::HalfEven);
    return core::format_scaled_fixed(v, places, places, core::Round::HalfEven);
}

// (a - b) / den x 100 rounded to 2 dp as a Ratio (exact compare against the bands).
Ratio pct_2dp(Px a_minus_b, Px den) {
    if (!den.is_positive()) return Ratio::from_units(999);
    const std::int64_t hundredths = core::mul_div_or_throw(a_minus_b.raw(), 10'000, den.raw(), core::Round::HalfEven);
    return Ratio::from_raw(core::checked_mul(hundredths, 1'000'000));
}

std::string fmt_r2(Ratio r) { return core::format_scaled_fixed(r.raw(), Ratio::kDecimals, 2, core::Round::HalfEven); }

EngineEvent leg_event(const char* type, const storage::BotConfig& bot, const char* action, const std::string& leg, Px price,
                      const std::string& reason) {
    Json p = Json::object();
    p["bot_id"] = bot.id;
    p["bot_name"] = bot.name;
    p["symbol"] = bot.symbol;
    p["action"] = action;
    p["leg"] = leg;
    p["price"] = px_json(price);
    p["reason"] = reason;
    return make_event(type, std::move(p));
}

std::string software_stage_id() { return "STG-" + core::text::ascii_upper(new_id("", 8)); }

// M4-Fix-2 P1-13: the US regular session is open and executable right now (no quote involved).
bool us_session_open(EngineContext& ctx, const market::MarketSessionInfo& s, const storage::AppSettings& st) {
    return !ctx.must_queue_for_rth(s, st) && s.is_rth && s.can_execute_rth_now;
}

// M5-Fix P2-2: a print at / through a resting live proximity stage forces a broker order sync at most once per 2 s per
// account (event mode delivers every tick at that level).  A throttled print returns exactly as after the sync: the
// resting order fills at the exchange and the next sync (this one 2 s later, or the periodic cycle) settles it.
constexpr std::int64_t kProximitySyncThrottleMs = 2'000;

bool proximity_sync_due(EngineContext& ctx) {
    auto& rt = ctx.runtime();
    const std::int64_t now_m = ctx.mono_ms();
    if (rt.last_proximity_sync_mono && now_m - *rt.last_proximity_sync_mono < kProximitySyncThrottleMs) return false;
    rt.last_proximity_sync_mono = now_m;
    return true;
}

}  // namespace

ProximityBands proximity_bands(const storage::AppSettings& s) {
    ProximityBands b;
    b.stage_pct = core::max_of(s.proximity_stage_pct, Ratio{});
    b.withdraw_pct = core::max_of(s.proximity_withdraw_pct, b.stage_pct + Ratio::from_raw(50'000'000));
    return b;
}

std::vector<storage::OrderRecord> live_stage_orders(EngineContext& ctx, const storage::BotConfig& bot, storage::LegType leg,
                                                    std::int64_t index) {
    std::vector<storage::OrderRecord> out;
    const auto all = leg == storage::LegType::Tranche ? open_buy_orders_for_tranche(ctx, bot.id, index, bot.cycle_count)
                                                      : open_tier_sell_orders(ctx, bot, index);
    for (const auto& o : all) {
        if (o.note.rfind(std::string(kStageNotePrefix), 0) == 0) out.push_back(o);
    }
    return out;
}

std::vector<EngineEvent> evaluate_us_buys(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id, const feeds::Quote& quote,
                                          const market::MarketSessionInfo& session, Px eval_price, bool block_buy) {
    std::vector<EngineEvent> events;
    if (ctx.market() != core::Market::US || block_buy) return events;
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot || bot->tranches.empty()) return events;
    const storage::AppSettings s = ctx.settings();
    const ProximityBands bands = proximity_bands(s);
    const bool rth_ready = us_buy_trigger_ok(ctx, quote, session);
    const bool grade = us_buy_trigger_grade(ctx, quote, session);  // AUD-P1-05: live/sim allows thin US RTH <=15m stream; paper true
    const bool kill = ctx.kill().latched() || ctx.kill().is_active(s.kill_switch);
    const bool session_open = us_session_open(ctx, session, s);
    const std::string cur(ctx.profile().cur());
    const auto& first = bot->tranches.front();
    const bool t1_locked = first.status == TrancheStatus::Filled || (first.filled_shares.is_positive() && bot->t1_anchor_price);
    for (std::size_t idx = 0; idx < bot->tranches.size(); ++idx) {
        storage::TrancheState& tr = bot->tranches[idx];
        const auto live = tr.status == TrancheStatus::Submitted ? live_stage_orders(ctx, *bot, storage::LegType::Tranche, tr.index)
                                                                : std::vector<storage::OrderRecord>{};
        const bool staged = tr.status == TrancheStatus::Staged || !live.empty();
        if ((!staged && tr.status != TrancheStatus::Waiting) || !tr.planned_shares.is_positive()) continue;
        if (bot->anchor_mode == storage::AnchorMode::DeepDip && idx > 0 && !t1_locked) break;
        const Ratio dist = tr.trigger_price.is_positive() ? pct_2dp(eval_price - tr.trigger_price, tr.trigger_price) : Ratio::from_units(999);
        const std::string leg = "B" + std::to_string(tr.index);
        if (staged) {
            // M4-Fix-2 P1-13: an untrusted print (live / sim US, not trigger-grade) never moves a staged leg by PRICE;
            // only a closed session or the kill switch withdraws it
            if (!grade && !kill && session_open) break;
            if (grade && eval_price <= tr.trigger_price) {
                if (!live.empty()) {
                    // the resting order fills at the exchange (M5-Fix P2-2: forced sync at most once per 2 s per account)
                    if (proximity_sync_due(ctx)) append(events, sync_broker_orders(ctx));
                    break;
                }
                set_tranche_status(tr, TrancheStatus::Waiting);
                tr.staged_order_id.reset();
                tr.staged_at.reset();
                ctx.db().save_bot(*bot, ctx.now_iso());
                if (rth_ready) {
                    append(events, handle_buy_trigger(ctx, gw, bot_id, tr.index, quote,
                                                      "預掛第 " + std::to_string(tr.index) + " 批買點 " + cur + fmt2(tr.trigger_price) + " 觸價成交（現價 " +
                                                          cur + fmt2(eval_price) + "）")
                                       .events);
                }
                break;
            }
            if (!grade || dist > bands.withdraw_pct || kill || !rth_ready) {
                if (!live.empty()) {
                    bool all_gone = true;
                    for (const auto& o : live) {
                        CancelResult c = request_cancel_order(ctx, o.id, "股價拉遠自動撤銷預掛單");
                        append(events, c.events);
                        all_gone = all_gone && c.confirmed;
                    }
                    if (!all_gone) break;  // the broker has not confirmed: the reservation stays locked
                } else {
                    const bool done = tr.planned_shares.is_positive() && tr.filled_shares >= tr.planned_shares;
                    set_tranche_status(tr, done ? TrancheStatus::Filled : TrancheStatus::Waiting);
                    tr.staged_order_id.reset();
                    tr.staged_at.reset();
                    ctx.db().save_bot(*bot, ctx.now_iso());
                }
                ctx.touch();
                const std::string why = grade && dist > bands.withdraw_pct
                                            ? "股價反彈拉遠 +" + fmt_r2(dist) + "%（逾 +" + fmt_g(bands.withdraw_pct) + "%），已自動撤銷第 " +
                                                  std::to_string(tr.index) + " 批預掛買單並釋放圈存資金"
                                            : "非正規盤或急停啟動，自動撤銷第 " + std::to_string(tr.index) + " 批預掛買單並釋放圈存資金";
                events.push_back(leg_event("order_withdrawn", *bot, "BUY", leg, tr.trigger_price, why));
                ctx.emit(events.back());
            }
            break;
        }
        if (in_buy_backoff(ctx, *bot) || on_user_hold(tr.user_hold_date, session)) break;
        // M5-Fix P1-A: the cash gate refused this tranche < 10 s ago: no immediate-cap / touch / stage attempt now
        if (cash_block_backoff_active(ctx, bot->id, tr.index)) break;
        if (tr.immediate_cap_pct && tr.immediate_cap_pct->is_positive()) {
            // Wave 2 (A1): the immediate first tranche re-places itself every trading day at its daily cap
            if (rth_ready && remaining_tranche_shares(ctx, *bot, tr).is_positive()) {
                append(events, handle_buy_trigger(ctx, gw, bot_id, tr.index, quote,
                                                  "立即進場第 " + std::to_string(tr.index) + " 批（當日上限＝參考價 +" + fmt_g(*tr.immediate_cap_pct) + "%）")
                                   .events);
            }
            break;
        }
        if (eval_price <= tr.trigger_price) {
            if (rth_ready) {
                append(events, handle_buy_trigger(ctx, gw, bot_id, tr.index, quote,
                                                  "觸及第 " + std::to_string(tr.index) + " 批倒金字塔買點 " + cur + fmt2(tr.trigger_price) + "（現價 " + cur +
                                                      fmt2(eval_price) + "）")
                                   .events);
            }
            break;
        }
        if (bands.stage_pct.is_positive() && dist.is_positive() && dist <= bands.stage_pct && !kill && rth_ready &&
            !has_queued_comp_for_leg(ctx, bot->id, core::Action::Buy, storage::LegType::Tranche, tr.index)) {
            const Px stage_px = round_market_price(ctx, tr.trigger_price, bot->symbol, core::Round::Floor, false, std::nullopt);
            const Shares qty = first_leg_qty(ctx, remaining_tranche_shares(ctx, *bot, tr));
            if (!qty.is_positive() || !stage_px.is_positive()) break;
            ReservationExclusions ex;
            ex.staged_bot_leg = std::make_pair(bot->id, tr.index);
            FeeArgs fa;
            fa.extra_monthly_volume = buy_reservations(ctx, s, ex).open_buy_gross;
            const FeeQuote fees = ctx.calc_fees(core::Action::Buy, qty, stage_px, bot->symbol, fa, &s);
            bool staged_now = false;
            if (ctx.profile().paper) {
                CashGateOptions go;
                go.ex = ex;
                go.symbol = bot->symbol;
                go.notify_on_block = true;
                const CashGateResult gate = evaluate_buy_cash_gate(ctx, fees.net_settlement, go);
                if (!gate.allowed) {
                    // M5-Fix P1-A: the paper software stage is cash-gated here (no gateway): back the tranche off as well
                    if (gate.block_code && is_cash_block(*gate.block_code)) note_cash_block_backoff(ctx, bot->id, tr.index);
                    break;
                }
                if (set_tranche_status(tr, TrancheStatus::Staged)) {
                    tr.staged_order_id = software_stage_id();
                    tr.staged_at = ctx.now_iso();
                    ctx.db().save_bot(*bot, ctx.now_iso());
                    ctx.touch();
                    staged_now = true;
                }
            } else {
                BuyExec args;
                args.tranche_index = tr.index;
                args.quantity = qty;
                args.limit = stage_px;
                args.note = std::string(kStageNotePrefix) + "第 " + std::to_string(tr.index) + " 批買單";
                args.resting = true;
                args.cash_backoff = true;  // M5-Fix P1-A
                LegRun res = execute_buy_all_legs(ctx, gw, bot_id, args);
                append(events, res.events);
                staged_now = res.accepted();
            }
            if (staged_now) {
                Json p = leg_event("order_staged", *bot, "BUY", leg, tr.trigger_price, "").payload;
                p["quantity"] = qty.count();
                p["distance_pct"] = storage::codec::raw_to_json(dist.raw(), Ratio::kDecimals);
                p["reserved_usd"] = money_json(fees.net_settlement);
                p["reason"] = "現價 " + cur + fmt2(eval_price) + " 逼近第 " + std::to_string(tr.index) + " 批買點 " + cur + fmt2(tr.trigger_price) +
                              "（距 +" + fmt_r2(dist) + "% <= " + fmt_g(bands.stage_pct) + "%），已自動預掛限價買單";
                events.push_back(make_event("order_staged", std::move(p)));
                ctx.emit(events.back());
            }
            break;
        }
    }
    return events;
}

namespace {

std::vector<EngineEvent> eval_tp_tier(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id, std::int64_t tier_no,
                                      Ratio pct_label, const std::string& desc, const feeds::Quote& quote,
                                      const market::MarketSessionInfo& session, Px eval_price) {
    std::vector<EngineEvent> events;
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot) return events;
    storage::TakeProfitTierState* tier = find_tier(*bot, tier_no);
    if (tier == nullptr) return events;
    const storage::AppSettings s = ctx.settings();
    const ProximityBands bands = proximity_bands(s);
    const bool rth_ready = us_exit_trigger_ok(ctx, quote, session);
    const bool grade = us_exit_trigger_grade(ctx, quote, session);  // AUD-P1-05: TP1/TP2 exits stay live on thin US RTH streams
    const bool kill = ctx.kill().latched() || ctx.kill().is_active(s.kill_switch);
    const bool session_open = us_session_open(ctx, session, s);
    const std::string cur(ctx.profile().cur());
    const auto live = tier->status == TierStatus::Submitted ? live_stage_orders(ctx, *bot, storage::LegType::TpTier, tier_no)
                                                            : std::vector<storage::OrderRecord>{};
    const bool staged = tier->status == TierStatus::Staged || !live.empty();
    if ((!staged && tier->status != TierStatus::Waiting) || !tier->planned_shares.is_positive() || !tier->target_price ||
        !tier->target_price->is_positive()) {
        return events;
    }
    if (!staged && has_queued_comp_for_leg(ctx, bot->id, core::Action::Sell, storage::LegType::TpTier, tier_no)) return events;
    const Px target = *tier->target_price;
    const Ratio dist = pct_2dp(target - eval_price, target);
    const std::string profit = pct_text(eval_price - bot->avg_cost, bot->avg_cost, 1);
    const std::string leg = "TP" + std::to_string(tier_no);
    if (staged) {
        // M4-Fix-2 P1-13: an untrusted print never moves a staged take-profit by PRICE (session / kill withdrawal only)
        if (!grade && !kill && session_open) return events;
        if (grade && eval_price >= target) {
            if (!live.empty()) return proximity_sync_due(ctx) ? sync_broker_orders(ctx) : events;  // M5-Fix P2-2
            set_tier_status(*tier, TierStatus::Waiting);
            tier->staged_order_id.reset();
            tier->staged_at.reset();
            ctx.db().save_bot(*bot, ctx.now_iso());
            if (rth_ready) {
                append(events, handle_sell_trigger(ctx, gw, bot_id, tier_no, quote,
                                                   "預掛" + desc + "達標（+" + profit + "% >= +" + fmt_g(pct_label) + "%），觸價成交抽水")
                                   .events);
            }
            return events;
        }
        if (!grade || dist > bands.withdraw_pct || kill || !rth_ready) {
            if (!live.empty()) {
                bool all_gone = true;
                for (const auto& o : live) {
                    CancelResult c = request_cancel_order(ctx, o.id, "股價回落自動撤銷預掛停利單");
                    append(events, c.events);
                    all_gone = all_gone && c.confirmed;
                }
                if (!all_gone) return events;
                bot = ctx.db().get_bot(bot_id);
                if (!bot) return events;
            } else {
                const bool done = tier->planned_shares.is_positive() && tier->filled_shares >= tier->planned_shares;
                set_tier_status(*tier, done ? TierStatus::Filled : TierStatus::Waiting);
                tier->staged_order_id.reset();
                tier->staged_at.reset();
                if (bot->strategy_type == storage::StrategyType::WideGrid && bot->total_shares.is_positive()) refresh_tp_tiers(ctx, *bot);
                ctx.db().save_bot(*bot, ctx.now_iso());
            }
            ctx.touch();
            const std::string why = grade && dist > bands.withdraw_pct
                                        ? "股價回落拉遠 -" + fmt_r2(dist) + "%（逾 -" + fmt_g(bands.withdraw_pct) + "%），已自動撤銷預掛停利單並釋放持倉股數"
                                        : "非正規盤或急停啟動，自動撤銷預掛停利單並釋放持倉股數";
            events.push_back(leg_event("order_withdrawn", *bot, "SELL", leg, target, why));
            ctx.emit(events.back());
        }
        return events;
    }
    if (in_sell_backoff(ctx, *bot) || on_user_hold(tier->user_hold_date, session)) return events;
    if (eval_price >= target) {
        if (rth_ready) {
            return handle_sell_trigger(ctx, gw, bot_id, tier_no, quote,
                                       desc + "達標（+" + profit + "% >= +" + fmt_g(pct_label) + "%），落袋 1/3 利潤抽水")
                .events;
        }
        return events;
    }
    if (bands.stage_pct.is_positive() && dist.is_positive() && dist <= bands.stage_pct && !kill && rth_ready) {
        const Px stage_px = round_market_price(ctx, target, bot->symbol, core::Round::Ceil, false, std::nullopt);
        const Shares qty = first_leg_qty(ctx, min_shares(max_shares(tier->planned_shares - tier->filled_shares, Shares{}),
                                                         free_bot_sell_shares(ctx, *bot)));
        if (!qty.is_positive()) return events;
        bool staged_now = false;
        if (ctx.profile().paper) {
            if (set_tier_status(*tier, TierStatus::Staged)) {
                tier->staged_order_id = software_stage_id();
                tier->staged_at = ctx.now_iso();
                ctx.db().save_bot(*bot, ctx.now_iso());
                ctx.touch();
                staged_now = true;
            }
        } else {
            SellExec args;
            args.tier_index = tier_no;
            args.quantity = qty;
            args.limit = stage_px;
            args.note = std::string(kStageNotePrefix) + desc;
            args.resting = true;
            LegRun res = execute_sell_all_legs(ctx, gw, bot_id, args);
            append(events, res.events);
            staged_now = res.accepted();
        }
        if (staged_now) {
            Json p = leg_event("order_staged", *bot, "SELL", leg, target, "").payload;
            p["quantity"] = qty.count();
            p["distance_pct"] = storage::codec::raw_to_json(dist.raw(), Ratio::kDecimals);
            p["reason"] = "現價 " + cur + fmt2(eval_price) + " 逼近" + desc + " " + cur + fmt2(target) + "（距 -" + fmt_r2(dist) + "% <= " +
                          fmt_g(bands.stage_pct) + "%），已自動預掛限價停利單";
            events.push_back(make_event("order_staged", std::move(p)));
            ctx.emit(events.back());
        }
    }
    return events;
}

bool tier_open_for_eval(EngineContext& ctx, const storage::BotConfig& bot, const storage::TakeProfitTierState& t) {
    if (!t.planned_shares.is_positive()) return false;
    if (t.status == TierStatus::Waiting || t.status == TierStatus::Staged) return true;
    return t.status == TierStatus::Submitted && !live_stage_orders(ctx, bot, storage::LegType::TpTier, t.tier).empty();
}

}  // namespace

std::vector<EngineEvent> evaluate_us_take_profits(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id,
                                                  const feeds::Quote& quote, const market::MarketSessionInfo& session, Px eval_price) {
    std::vector<EngineEvent> events;
    if (ctx.market() != core::Market::US) return events;
    const auto bot = ctx.db().get_bot(bot_id);
    if (!bot || bot->strategy_type != storage::StrategyType::WideGrid || !bot->total_shares.is_positive() || !bot->avg_cost.is_positive() ||
        bot->tp_tiers.size() < 3) {
        return events;
    }
    const auto& t1 = bot->tp_tiers[0];
    const auto& t2 = bot->tp_tiers[1];
    if (tier_open_for_eval(ctx, *bot, t1)) {
        events = eval_tp_tier(ctx, gw, bot_id, 1, bot->tp1_pct, "第 1 階停利", quote, session, eval_price);
        if (!events.empty()) return events;
    }
    const bool t1_done = t1.status == TierStatus::Filled || !t1.planned_shares.is_positive();
    if (t1_done && tier_open_for_eval(ctx, *bot, t2)) events = eval_tp_tier(ctx, gw, bot_id, 2, bot->tp2_pct, "第 2 階停利", quote, session, eval_price);
    return events;
}

}  // namespace gt::engine
