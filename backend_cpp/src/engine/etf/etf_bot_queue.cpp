// GridTrader route C - M4-C1 custom-ETF grid bots: queue (see etf_bot_queue.hpp).
#include "engine/etf/etf_bot_queue.hpp"

#include "core/civil_time.hpp"
#include "engine/bot_rules.hpp"
#include "engine/calculator.hpp"
#include "engine/cash_gate.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/order_guards.hpp"
#include "market/reject_classifier.hpp"
#include "storage/codec_comp.hpp"

#include <algorithm>
#include <map>

namespace gt::engine::etf {
namespace {

std::optional<std::string> retry_at(EngineContext& ctx, const storage::EtfBasketLeg& leg, bool t3) {
    if (leg.last_error.empty()) return std::nullopt;  // cancelled outside GridTrader: back on the next tick
    const std::int64_t base = t3 ? 30 : 60;
    const std::int64_t cap = t3 ? 120 : 600;
    const std::int64_t exp = std::min<std::int64_t>(std::max<std::int64_t>(leg.attempts - 1, 0), 6);
    const std::int64_t delay = std::min<std::int64_t>(base * (std::int64_t{1} << exp), cap);
    return core::format_iso_utc(ctx.now_ms() + delay * core::kMsPerSecond);
}

std::int64_t backoff_seconds(std::int64_t retry_count, bool trailing) {
    const std::int64_t base = trailing ? 30 : 60;
    const std::int64_t cap = trailing ? 120 : 600;
    const std::int64_t exp = std::min<std::int64_t>(std::max<std::int64_t>(retry_count - 1, 0), 6);
    return std::min<std::int64_t>(base * (std::int64_t{1} << exp), cap);
}

void defer(EngineContext& ctx, storage::QueuedCompensationOrder& item, const std::string& note, std::int64_t seconds) {
    item.status = core::CompStatus::Queued;
    item.resolution_note = note;
    item.next_retry_at = core::format_iso_utc(ctx.now_ms() + seconds * core::kMsPerSecond);
    item = ctx.db().save_compensation_order(item, ctx.now_iso());
    ctx.touch();
}

bool unclear_status(core::OrderStatus s) {
    return s == core::OrderStatus::PendingSubmit || s == core::OrderStatus::Unknown || s == core::OrderStatus::NeedsReview;
}

constexpr std::int64_t kMaxEtfLegAttempts = 5;

std::int64_t leg_attempts_of(EngineContext& ctx, const std::string& bot_id, storage::LegType kind, std::int64_t index,
                             const std::string& symbol) {
    auto fresh = ctx.db().get_bot(bot_id);
    const auto fb = fresh ? find_basket(*fresh, kind, index) : std::nullopt;
    if (!fb) return 0;
    for (const auto& l : fb->legs()) {
        if (l.symbol == symbol) return l.attempts;
    }
    return 0;
}

void halt_etf_leg(EngineContext& ctx, const std::string& bot_id, storage::LegType kind, std::int64_t index,
                  const std::string& symbol, const std::string& reason) {
    auto fresh = ctx.db().get_bot(bot_id);
    const auto fb = fresh ? find_basket(*fresh, kind, index) : std::nullopt;
    if (!fb) return;
    for (auto& l : fb->legs()) {
        if (l.symbol == symbol) l.halt_reason = reason;
    }
    refresh_basket_status(ctx, *fresh);
    ctx.db().save_bot(*fresh, ctx.now_iso());
    ctx.touch();
}

Json comp_item_json(const storage::QueuedCompensationOrder& c) { return storage::codec::encode_comp(c); }

// _check_etf_open_basket: judge an off-hours basket once, as one instrument, at the open (nullopt = not now).
std::optional<EtfMarket> check_open_basket(EngineContext& ctx, const storage::BotConfig& bot, const BasketRef& b,
                                           const storage::QueuedCompensationOrder& item, const std::set<std::string>& later,
                                           std::vector<EngineEvent>& events) {
    std::optional<EtfMarket> mkt;
    try {
        mkt = snapshot_market(ctx, load_bot_etf(ctx, bot.custom_etf_id.value_or("")), &bot);
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Warn, "etf_open_basket_skipped", {{"bot_id", bot.id}, {"error", std::string(e.what())}});
        return std::nullopt;
    }
    const bool sell = item.action == core::Action::Sell;
    if (sell && ctx.profile().tw() && mkt->session.is_preopen_auction) {
        // P1-13: 08:30 exit baskets are judged on today's reference prices (no print exists yet)
        if (!etf_preopen_refs_ready(ctx, *mkt)) return std::nullopt;
        if (item.is_trailing_stop && etf_reference_nav_above_line(ctx, bot, &*mkt)) return std::nullopt;
        return mkt;
    }
    // V-P1-14: NEVER evaluate or submit TW ETF buy baskets during 08:30-09:00 pre-open trial auction (wait for 09:00 RTH).
    if (!sell && ctx.profile().tw() && mkt->session.is_preopen_auction) return std::nullopt;
    if (!market_blocker(ctx, *mkt, false, sell, !sell).empty()) return std::nullopt;
    const EtfInflight pre_in = etf_inflight(ctx, bot.id);
    if (std::any_of(pre_in.orders.begin(), pre_in.orders.end(), [&](const auto& o) {
            return o.etf_basket_id == b.basket_id() && unclear_status(o.status);
        })) return std::nullopt;  // P2-2: never re-plan or mutate basket while a sibling leg is Unknown/NeedsReview
    const std::string cur(ctx.profile().cur());
    std::vector<storage::QueuedCompensationOrder> mine;
    for (auto& c : pre_in.comps) {
        if (c.etf_basket_id == b.basket_id() && c.status == core::CompStatus::Queued) mine.push_back(c);
    }
    if (!sell) {
        auto fresh = ctx.db().get_bot(bot.id);
        if (!fresh) return std::nullopt;
        const auto fb = find_basket(*fresh, item.leg_type, item.leg_index);
        if (!fb || fb->tr == nullptr) return std::nullopt;
        const storage::AppSettings s = ctx.settings();
        const Ratio fee_rate = calc::effective_buy_fee_rate(ctx.market(), s);
        std::map<std::string, Shares> sized;
        for (const auto& l : plan_basket_buy(fb->tr->allocated_usd, leg_specs(ctx, mkt->etf.constituents, mkt->prices, bot.slippage_limit_pct),
                                             fee_rate, etf_min_fee(ctx, s), true)) {
            sized[l.symbol] = l.planned_shares;
        }
        const EtfInflight in = etf_inflight(ctx, bot.id);
        std::map<std::string, Shares> live_by_sym;
        Money need;
        for (auto& l : fb->tr->etf_legs) {
            auto c = std::find_if(mine.begin(), mine.end(), [&](const auto& x) { return x.symbol == l.symbol; });
            if (c == mine.end() || c->is_gap_fill) continue;  // P1-12: a partly-sent leg is already sized
            Shares live;
            for (const auto& o : in.orders) {
                if (o.etf_basket_id == fb->basket_id() && o.symbol == l.symbol) live = live + remaining(o);
            }
            live_by_sym[l.symbol] = live;
            // Wave 0 P0-4: never inflate planned_shares by adding live/filled on top of c->quantity (prevents 2x re-buy)
            const Shares sized_q = sized.count(l.symbol) ? sized[l.symbol] : Shares{};
            const Shares target = l.planned_shares.is_positive() ? min_shares(l.planned_shares, sized_q) : sized_q;
            const Shares missing = max_shares(target - l.filled_shares - live, Shares{});
            const Shares want = min_shares(c->quantity, missing);
            l.planned_shares = max_shares(target, l.filled_shares + live);
            if (mkt->prices.count(l.symbol)) l.est_price = mkt->prices[l.symbol];
            c->quantity = want;
            if (want.is_positive()) {
                // V-P1-06: align open-basket cash estimate with execute_etf_bot_leg() tick rounding (Ceil)
                const Px est_lim = round_market_price(ctx, px_scale_pct(l.est_price, bot.slippage_limit_pct, true), l.symbol,
                                                      core::Round::Ceil, true, core::Action::Buy);
                need = need + buy_cash_reserve_net(ctx, want, est_lim, l.symbol, {}, s);
            }
        }
        CashGateOptions go;
        for (const auto& c : mine) go.ex.comp_ids.insert(c.id);
        go.ex.comp_ids.insert(later.begin(), later.end());
        go.symbol = bot.symbol;
        go.notify_on_block = true;
        go.respect_fail_cache = true;
        const CashGateResult gate = evaluate_buy_cash_gate(ctx, r2(need), go);
        if (!gate.allowed) {
            // V-P1-12: commit all deferred basket rows in ONE atomic tx with retry backoff + cash_epoch wake-up
            // so Event-mode / 10s monitor ticks never hammer broker balance RPC or SQLite fsync.
            const std::int64_t delay_ms = gate.block_code == BlockCode::InsufficientCash ? 60'000 : 30'000;
            const std::string retry_iso = core::format_iso_utc(ctx.now_ms() + delay_ms);
            const std::string now = ctx.now_iso();
            ctx.db().atomic([&] {
                for (const auto& c : mine) {
                    auto db_c = ctx.db().get_compensation_order(c.id).value_or(c);
                    db_c.cash_deferred = gate.block_code == BlockCode::InsufficientCash;
                    db_c.wait_code = "cash_wait";
                    db_c.next_retry_at = retry_iso;
                    db_c.rested_during_real_rth = mkt->session.can_execute_rth_now;
                    db_c.rested_et_date = mkt->session.et_date_str;
                    db_c.resolution_note = gate.reason;
                    ctx.db().save_compensation_order(db_c, now);
                }
            });
            for (const auto& c : mine) ctx.balance().comp_cash_defer_epoch[c.id] = ctx.balance().cash_epoch;
            return std::nullopt;
        }
        // P1-22: persist recalculated comp rows AND updated bot tranche leg planned_shares in ONE atomic transaction
        ctx.db().atomic([&] {
            fb->fired_nav() = mkt->nav;
            for (auto& c : mine) {
                if (c.is_gap_fill) continue;
                if (c.quantity.is_positive()) {
                    ctx.db().save_compensation_order(c, ctx.now_iso());
                } else {
                    const bool covered = std::any_of(fb->tr->etf_legs.begin(), fb->tr->etf_legs.end(), [&](const auto& l) {
                        return l.symbol == c.symbol && l.planned_shares.is_positive() &&
                               (l.filled_shares.is_positive() || live_by_sym[l.symbol].is_positive());
                    });
                    close_etf_comp(ctx, c, covered ? core::CompStatus::Executed : core::CompStatus::Failed,
                                   covered ? "既有在途或已成交股數已達目標，無須重複送單" : "開盤重算後預算不足 1 股");
                }
            }
            refresh_basket_status(ctx, *fresh);
            ctx.db().save_bot(*fresh, ctx.now_iso());
        });
        ctx.touch();
        return mkt;
    }
    if (item.is_trailing_stop) {
        // V-07: if ANY order or fill already exists for this basket, NEVER unfire_basket (would orphan live broker orders!)
        bool any_started = std::any_of(b.legs().begin(), b.legs().end(),
                                       [](const auto& l) { return l.filled_shares.is_positive(); });
        if (!any_started && b.basket_id() && !b.basket_id()->empty()) {
            for (const auto& o : ctx.db().list_orders_by_etf_basket(*b.basket_id())) {
                if (!core::is_terminal(o.status) || o.filled_quantity.is_positive()) {
                    any_started = true;
                    break;
                }
            }
        }
        if (any_started) {
            ctx.db().atomic([&] {
                for (auto& c : mine) {
                    if (!c.is_gap_fill) {
                        c.is_gap_fill = true;
                        ctx.db().save_compensation_order(c, ctx.now_iso());
                    }
                }
            });
            return mkt;
        }
        const Px line = stop_line(bot);
        if (mkt->nav > line) {
            const std::string note = "開盤淨值 " + cur + px2(mkt->nav) + " 已站回移動停利線 " + cur + px2(line) + " 之上，" +
                                     (ctx.profile().tw() ? "非交易時段" : "非正規盤") + "觸發失效，續抱追蹤";
            // P1-22: expire queued trailing-stop comps AND unfire the bot tier in ONE atomic transaction so a crash
            // in between can NEVER leave etf_fired_date set with zero comps (which would trigger gap liquidation!).
            ctx.db().atomic([&] {
                for (auto& c : mine) close_etf_comp(ctx, c, core::CompStatus::ExpiredUnfilled, note);
                if (auto fresh = ctx.db().get_bot(bot.id)) {
                    if (const auto fb = find_basket(*fresh, item.leg_type, item.leg_index)) {
                        unfire_basket(*fb);
                        fb->set_status(fresh->trailing_armed ? BasketStatus::Armed : BasketStatus::Waiting);
                        ctx.db().save_bot(*fresh, ctx.now_iso());
                    }
                }
            });
            ctx.touch();
            Json it = comp_item_json(item);
            it["symbol"] = bot.symbol;
            it["resolution_note"] = note;
            Json p = Json::object();
            p["item"] = std::move(it);
            events.push_back(make_event("trailing_stop_comp_released", std::move(p)));
            ctx.emit_and_notify(events.back());
            return std::nullopt;
        }
    }
    return mkt;  // take-profit basket: never cancelled by a gap-down; each leg rests at its floor (A8)
}

std::optional<EngineEvent> run_etf_comp(EngineContext& ctx, OrderGateway& gw, storage::QueuedCompensationOrder item,
                                        const std::set<std::string>& later, std::vector<EngineEvent>& events,
                                        bool* out_abort_basket = nullptr) {
    // Wave 0 P0-4: if an order was already created for this comp row before a crash/restart, finalize without re-sending
    if (auto existing = find_existing_comp_order(ctx, item.id)) {
        finalize_with_existing_order(ctx, item, *existing);
        return std::nullopt;
    }
    auto bot = ctx.db().get_bot(item.bot_id.value_or(""));
    const auto b = bot ? find_basket(*bot, item.leg_type, item.leg_index) : std::nullopt;
    const storage::EtfBasketLeg* leg = nullptr;
    if (b) {
        for (const auto& l : b->legs()) {
            if (l.symbol == item.symbol) leg = &l;
        }
    }
    if (!bot || !b || leg == nullptr) {
        close_etf_comp(ctx, item, core::CompStatus::CancelledUser, "對應的機器人批次已結束，取消排隊單");
        return std::nullopt;
    }
    const EtfInflight in = etf_inflight(ctx, bot->id);
    for (const auto& o : in.orders) {
        // P1-8: basket-wide unclear check pauses auto-refill until API reconciliation resolves Unknown/NeedsReview.
        if (o.etf_basket_id == b->basket_id() && unclear_status(o.status)) {
            if (out_abort_basket) *out_abort_basket = true;
            item.wait_code = "basket_reconcile";
            defer(ctx, item, item.symbol + " 同籃子委託對帳中，待券商 API 確認後自動續辦", 15);
            return std::nullopt;
        }
    }
    const Shares qty = min_shares(item.quantity, etf_missing(*b, *leg, in, item.id));
    if (!qty.is_positive()) {
        close_etf_comp(ctx, item, core::CompStatus::Executed, "缺口已補齊");
        return std::nullopt;
    }
    const auto quote = safe_quote(ctx, item.symbol);
    if (!quote) return std::nullopt;
    const market::MarketSessionInfo session = ctx.session();
    const bool sell = item.action == core::Action::Sell;
    Px px;
    if (ctx.profile().tw() && session.is_preopen_auction && sell) {
        if (quote->is_halted) return std::nullopt;
        Px ref_today;
        try {
            ref_today = ctx.broker().get_reference_price(item.symbol).value_or(Px{});
        } catch (const std::exception&) {
            ref_today = Px{};
        }
        if (!ref_today.is_positive() && !ctx.profile().paper) return std::nullopt;
        px = ref_today.is_positive() ? ref_today : (quote->prev_close.is_positive() ? quote->prev_close : quote->price);
        if (!px.is_positive()) return std::nullopt;
        if (item.is_trailing_stop) {
            if (etf_reference_nav_above_line(ctx, *bot, nullptr)) return std::nullopt;
            const auto [ld, lu] = tw_price_limits(ctx, item.symbol);
            (void)lu;
            if (ld && ld->is_positive()) px = *ld;
        }
    } else {
        const bool tradable = sell ? (quote_exit_tradable(ctx, *quote, session) && us_exit_trigger_grade(ctx, *quote, session))
                                   : ((quote_tradable(ctx, *quote, true) && us_trigger_grade(ctx, *quote, session)) ||
                                      (session.is_rth && us_thin_rth_tradable(ctx, *quote, session)));
        if (!tradable) return std::nullopt;
        px = quote->price;
    }
    const Px ref = item.original_trigger_price;
    std::optional<Px> bound;
    if (ref.is_positive() && !sell) bound = px_scale_pct(ref, item.max_chase_pct, true);
    if (ref.is_positive() && sell && !item.is_trailing_stop) bound = px_scale_pct(ref, item.max_drop_pct, false);
    if (!ctx.db().claim_compensation_order(item.id, core::CompStatus::Queued)) return std::nullopt;
    item.status = core::CompStatus::Processing;
    item.cash_deferred = false;  // V-P1-02: mirror DB claim clear in memory
    item.wait_code.clear();      // V-P1-07: clear stale wait_code & old cash defer epoch on claim
    ctx.balance().comp_cash_defer_epoch.erase(item.id);
    const std::string label = item.is_gap_fill ? "缺口補單第 " + std::to_string(item.retry_count + 1) + " 次" : "開盤補償";
    LegArgs a;
    a.kind = item.leg_type;
    a.index = item.leg_index;
    a.basket_id = item.etf_basket_id.value_or("");
    a.symbol = item.symbol;
    a.action = item.action;
    a.quantity = qty;
    a.ref_price = px;
    a.note = "自組ETF " + bot->symbol + "｜" + label;
    a.comp_id = item.id;
    a.idempotency_key = "comp:" + item.id;
    a.exclude_comp_ids = later;
    a.price_bound = bound;
    LegRow row;
    try {
        row = execute_etf_bot_leg(ctx, gw, *bot, a, events);
    } catch (const std::exception& e) {
        // V-P1-05: if an order was already created before throwing (e.g. TW split leg 0), finalize via
        // finalize_with_existing_order so deterministic `{id}-rem` is created instead of mutating item.quantity.
        if (auto existing = find_existing_comp_order(ctx, item.id)) {
            finalize_with_existing_order(ctx, item, *existing);
            refresh_etf_bot(ctx, bot->id);
            return std::nullopt;
        }
        // P1-12: from now on this row only refills what is STILL missing (never re-planned / re-bought)
        if (auto fresh = ctx.db().get_bot(bot->id)) {
            if (const auto fb = find_basket(*fresh, item.leg_type, item.leg_index)) {
                for (const auto& l : fb->legs()) {
                    if (l.symbol != item.symbol) continue;
                    const Shares still = etf_missing(*fb, l, etf_inflight(ctx, bot->id), item.id);
                    if (!still.is_positive()) {
                        close_etf_comp(ctx, item, core::CompStatus::Executed, "缺口已補齊");
                        return std::nullopt;
                    }
                    item.quantity = min_shares(item.quantity, still);
                }
            }
        }
        item.is_gap_fill = true;
        defer(ctx, item, std::string("執行異常，稍後重試：") + e.what(), 60);
        return std::nullopt;
    }
    const Shares rest = qty - row.sent;
    // V-07 + P1-8: ONLY mark sibling queued comps is_gap_fill=true when shares were actually sent (NEVER on Unknown!)
    if (row.sent.is_positive() && item.etf_basket_id && !item.etf_basket_id->empty()) {
        ctx.db().atomic([&] {
            for (auto sib : ctx.db().list_compensation_orders_safe(std::string("queued")).valid) {
                if (sib.id != item.id && sib.etf_basket_id == item.etf_basket_id && !sib.is_gap_fill) {
                    sib.is_gap_fill = true;
                    ctx.db().save_compensation_order(sib, ctx.now_iso());
                }
            }
        });
    }
    const std::string cur(ctx.profile().cur());
    if (row.outcome == "ok" && !rest.is_positive()) {
        item.cash_deferred = false;
        close_etf_comp(ctx, item, core::CompStatus::Executed, label + "已送出 " + fmt_qty(qty) + " 股（限價 " + cur + px2(row.limit_price) + "）");
    } else if (row.outcome == "unknown") {
        if (out_abort_basket) *out_abort_basket = true;
        item.wait_code = "unknown_reconcile";
        close_etf_comp(ctx, item, core::CompStatus::Failed, "委託狀態不明，已鎖定待券商 API 自動對帳，並暫停同籃子其餘補單");
        if (item.etf_basket_id && !item.etf_basket_id->empty()) {
            const std::string r_iso = core::format_iso_utc(ctx.now_ms() + 15'000);
            for (auto sib : ctx.db().list_compensation_orders_safe(std::string("queued")).valid) {
                if (sib.id == item.id || sib.etf_basket_id != item.etf_basket_id) continue;
                sib.wait_code = "basket_reconcile";
                sib.next_retry_at = r_iso;
                sib.resolution_note = "同籃子前序委託對帳中，待券商 API 確認後自動續送";
                ctx.db().update_compensation_order_if_status(sib, core::CompStatus::Queued);
            }
        }
    } else if (row.sent.is_positive() && rest.is_positive()) {
        // V-P1-05: partial TW split MUST close the original comp row and create deterministic `{id}-rem` rather than
        // mutating item.quantity on a row that already has linked orders under `item.id`.
        std::string desc = label + "部分送出 " + fmt_qty(row.sent) + "/" + fmt_qty(qty) + " 股";
        if (!row.message.empty()) desc += "（剩餘受阻：" + row.message + "）";
        if (auto sev = finalize_executed_with_shortfall(ctx, item, qty, row.sent, desc, false, "自組ETF", true)) {
            events.push_back(std::move(*sev));
        }
        if (auto rem_opt = ctx.db().get_compensation_order(item.id + "-rem"); rem_opt && rem_opt->status == core::CompStatus::Queued) {
            auto rem_item = *rem_opt;
            rem_item.is_gap_fill = true;
            if (row.outcome == "kill") {
                close_etf_comp(ctx, rem_item, core::CompStatus::CancelledUser, "帳號急停中，取消剩餘拆單排隊");
                halt_baskets(ctx, bot->id, kHaltKill);
            } else if (row.outcome == "cash" || row.outcome == "disposition") {
                rem_item.wait_code = row.outcome == "cash" ? "cash_wait" : "disposition_buy_hold";
                rem_item.cash_deferred = (row.block_code == BlockCode::InsufficientCash);
                if (row.outcome == "cash") {
                    ctx.balance().comp_cash_defer_epoch[rem_item.id] = ctx.balance().cash_epoch;
                } else {
                    ctx.balance().comp_cash_defer_epoch.erase(rem_item.id);
                }
                defer(ctx, rem_item, row.message + "（保留剩餘意圖，自動續等）", 300);
            } else if (row.outcome == "band_wait" || row.outcome == "t1_locked") {
                rem_item.wait_code = row.outcome;
                rem_item.cash_deferred = false;
                defer(ctx, rem_item, row.message + "（保留剩餘意圖，自動續等）", 180);
            } else if (row.outcome == "rejected") {
                storage::OrderRecord o;
                o.bot_id = bot->id; o.leg_type = item.leg_type; o.leg_index = item.leg_index;
                o.etf_basket_id = item.etf_basket_id; o.symbol = item.symbol; o.action = item.action;
                note_leg_failure(ctx, o, row.message);
                const std::int64_t attempts = leg_attempts_of(ctx, bot->id, item.leg_type, item.leg_index, item.symbol);
                const core::RejectCategory cat = row.reject_category.value_or(market::classify_rejection(row.message));
                const bool protective_exit =
                    rem_item.is_trailing_stop || (item.leg_type == storage::LegType::TpTier && item.leg_index == 3);
                const bool counting = market::is_counting_rejection(cat);
                const bool permanent = !protective_exit && counting && (!row.block_code || attempts >= kMaxEtfLegAttempts);
                if (permanent) {
                    const std::string hreason = attempts >= kMaxEtfLegAttempts ? kHaltRejectCap : kHaltRejectPermanent;
                    halt_etf_leg(ctx, bot->id, item.leg_type, item.leg_index, item.symbol, hreason);
                    close_etf_comp(ctx, rem_item, core::CompStatus::Failed, "剩餘拆單遭拒並停止補單：" + row.message);
                    events.push_back(emit_compensation_failed(ctx, rem_item));
                } else {
                    ++rem_item.retry_count;
                    defer(ctx, rem_item, "剩餘拆單暫未成功：" + row.message + "，當日將自動重試",
                          backoff_seconds(rem_item.retry_count, rem_item.is_trailing_stop || protective_exit));
                }
            } else {
                if (out_abort_basket && row.outcome == "offline") *out_abort_basket = true;
                defer(ctx, rem_item,
                      "剩餘拆單暫未送出：" + (row.message.empty() ? std::string("部分送出") : row.message) + "，稍後重試",
                      backoff_seconds(std::max<std::int64_t>(rem_item.retry_count, 1), rem_item.is_trailing_stop));
            }
        }
    } else if (row.outcome == "kill") {
        close_etf_comp(ctx, item, core::CompStatus::CancelledUser, "帳號急停中，取消排隊單");
        halt_baskets(ctx, bot->id, kHaltKill);
    } else if (row.outcome == "cash" || row.outcome == "disposition") {
        item.wait_code = row.outcome == "cash" ? "cash_wait" : "disposition_buy_hold";
        item.cash_deferred = (row.block_code == BlockCode::InsufficientCash);
        if (row.outcome == "cash") {
            ctx.balance().comp_cash_defer_epoch[item.id] = ctx.balance().cash_epoch;
        } else {
            ctx.balance().comp_cash_defer_epoch.erase(item.id);
        }
        defer(ctx, item, row.message + "（保留意圖，自動續等）", 300);
    } else if (row.outcome == "band_wait" || row.outcome == "t1_locked") {
        item.wait_code = row.outcome;
        item.cash_deferred = false;
        item.is_gap_fill = true;
        defer(ctx, item, row.message + "（保留意圖，自動續等）", 180);
    } else if (row.outcome == "rejected") {
        storage::OrderRecord o;
        o.bot_id = bot->id; o.leg_type = item.leg_type; o.leg_index = item.leg_index;
        o.etf_basket_id = item.etf_basket_id; o.symbol = item.symbol; o.action = item.action;
        note_leg_failure(ctx, o, row.message);
        const std::int64_t attempts = leg_attempts_of(ctx, bot->id, item.leg_type, item.leg_index, item.symbol);
        const core::RejectCategory cat = row.reject_category.value_or(market::classify_rejection(row.message));
        const bool protective_exit = item.is_trailing_stop || (item.leg_type == storage::LegType::TpTier && item.leg_index == 3);
        const bool counting = market::is_counting_rejection(cat);
        const bool permanent = !protective_exit && counting && (!row.block_code || attempts >= kMaxEtfLegAttempts);
        if (permanent) {
            const std::string hreason = attempts >= kMaxEtfLegAttempts ? kHaltRejectCap : kHaltRejectPermanent;
            halt_etf_leg(ctx, bot->id, item.leg_type, item.leg_index, item.symbol, hreason);
            close_etf_comp(ctx, item, core::CompStatus::Failed,
                           "自組ETF 成分股 " + item.symbol + " 補單中止（" + hreason + "）：" + row.message);
            events.push_back(emit_compensation_failed(ctx, item));
        } else if (!row.block_code) {
            // P1-15: allow_counting_retry=protective_exit keeps T3 retrying the same comp row with backoff.
            if (requeue_after_broker_reject(ctx, item, row.message, item.action, cat, protective_exit)) {
                item.is_gap_fill = true;
                item.cash_deferred = false;
                ctx.db().save_compensation_order(item, ctx.now_iso());
            } else if (auto existing = find_existing_comp_order(ctx, item.id)) {
                finalize_with_existing_order(ctx, item, *existing);
            } else {
                ++item.retry_count;
                item.is_gap_fill = true;
                item.cash_deferred = false;
                defer(ctx, item, "第 " + std::to_string(item.retry_count) + " 次未成功：" + row.message + "，當日將自動重試",
                      backoff_seconds(item.retry_count, item.is_trailing_stop || protective_exit));
            }
            if (protective_exit) {
                Json ap = Json::object();
                ap["bot_id"] = bot->id;
                ap["symbol"] = item.symbol;
                ap["reason"] = "自組ETF 移動停利 " + item.symbol + " 暫時遭拒（" + row.message + "），已保持重試保護，絕不永久停擺";
                if (auto tev = emit_throttled(ctx, "etf_t3_reject:" + bot->id + ":" + item.symbol,
                                              make_event("trailing_stop_unfilled_alert", std::move(ap)), 300'000, true)) {
                    events.push_back(std::move(*tev));
                }
            }
        } else {
            ++item.retry_count;
            item.is_gap_fill = true;
            item.cash_deferred = false;
            defer(ctx, item, "第 " + std::to_string(item.retry_count) + " 次未成功：" + row.message + "，當日將自動重試",
                  backoff_seconds(item.retry_count, item.is_trailing_stop || protective_exit));
        }
    } else {
        if (out_abort_basket && row.outcome == "offline") *out_abort_basket = true;
        item.quantity = rest;
        item.is_gap_fill = true;
        item.cash_deferred = false;
        defer(ctx, item,
              "第 " + std::to_string(std::max<std::int64_t>(item.retry_count, 1)) + " 次未成功：" +
                  (row.message.empty() ? std::string("部分送出") : row.message) + "，當日將自動重試",
              backoff_seconds(std::max<std::int64_t>(item.retry_count, 1), item.is_trailing_stop));
    }
    refresh_etf_bot(ctx, bot->id);
    if (!row.sent.is_positive()) return std::nullopt;
    return etf_basket_event(ctx, ctx.db().get_bot(bot->id).value_or(*bot), item.action, label, {row}, label);
}

}  // namespace

storage::QueuedCompensationOrder new_etf_comp(EngineContext& ctx, const storage::BotConfig& bot, const BasketRef& b, core::Action action,
                                              const storage::EtfBasketLeg& leg, Shares qty, const market::MarketSessionInfo& session,
                                              const std::string& reason, bool gap, const storage::AppSettings* s_in) {
    const storage::AppSettings s = s_in != nullptr ? *s_in : ctx.settings();
    storage::QueuedCompensationOrder c;
    c.id = new_id("comp-", 10);
    c.source = storage::CompSource::Bot;
    c.bot_id = bot.id;
    c.bot_name = bot.name;
    c.symbol = leg.symbol;
    c.action = action;
    c.leg_type = b.kind;
    c.leg_index = b.index;
    c.cycle_count = bot.cycle_count;
    c.etf_basket_id = b.basket_id();
    c.custom_etf_id = bot.custom_etf_id;
    c.is_gap_fill = gap;
    c.retry_count = gap ? leg.attempts : 0;
    if (gap) c.next_retry_at = retry_at(ctx, leg, b.is_t3());
    c.is_trailing_stop = b.is_t3();
    c.quantity = qty;
    c.original_trigger_price = r2(leg.est_price);
    c.max_chase_pct = s.max_buy_gap_chase_pct;
    c.max_drop_pct = s.max_sell_gap_drop_pct;
    c.slippage_limit_pct = bot.slippage_limit_pct;
    c.tif = default_tif(ctx);
    c.reason = reason;
    c.queued_session = std::string(core::to_string(session.session));
    c.scheduled_open_tw = gap ? "盤中自動補單" : session.next_rth_exec_tw;
    c.target_et_date = b.fired_date();
    c.created_at = ctx.now_iso();
    return c;
}

EngineEvent queue_etf_basket(EngineContext& ctx, const storage::BotConfig& bot, storage::LegType kind, std::int64_t index,
                             core::Action action, const std::vector<std::pair<std::string, Shares>>& qtys, const EtfMarket& m,
                             const std::string& reason, const storage::AppSettings* s_in) {
    const storage::AppSettings s = s_in != nullptr ? *s_in : ctx.settings();  // snapshot outside atomic() (D06-P1-1)
    std::vector<storage::QueuedCompensationOrder> rows;
    ctx.db().atomic([&] {
        auto fresh = ctx.db().get_bot(bot.id).value_or(bot);
        const auto b = find_basket(fresh, kind, index);
        if (!b) return;
        for (const auto& [sym, q] : qtys) {
            for (const auto& l : b->legs()) {
                if (l.symbol != sym) continue;
                auto c = new_etf_comp(ctx, fresh, *b, action, l, q, m.session, "[" + m.session.label_zh + "] 自組ETF " + bot.symbol + "｜" + reason, false, &s);
                rows.push_back(ctx.db().save_compensation_order(c, ctx.now_iso()));
            }
        }
        refresh_basket_status(ctx, fresh);
        ctx.db().save_bot(fresh, ctx.now_iso());
    });
    ctx.touch();
    Json legs = Json::array();
    for (const auto& c : rows) {
        Json l = Json::object();
        l["symbol"] = c.symbol;
        l["action"] = std::string(core::to_string(action));
        l["quantity"] = c.quantity.count();
        l["limit_price"] = px_json(c.original_trigger_price);
        legs.push_back(std::move(l));
    }
    Json p = Json::object();
    p["etf_basket"] = true;
    p["bot_id"] = bot.id;
    p["bot_name"] = bot.name;
    p["ticker"] = bot.symbol;
    p["symbol"] = bot.symbol;
    p["action"] = std::string(core::to_string(action));
    p["queued_count"] = static_cast<std::int64_t>(rows.size());
    p["scheduled_open_tw"] = m.session.next_rth_exec_tw;
    p["legs"] = std::move(legs);
    p["message"] = reason;
    EngineEvent ev = make_event("etf_bot_basket_queued", std::move(p));
    ctx.emit(ev);
    return ev;
}

std::vector<EngineEvent> queue_etf_gaps(EngineContext& ctx, const std::string& bot_id) {
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot) return {};
    const storage::AppSettings s = ctx.settings();
    const market::MarketSessionInfo session = ctx.session(&s);
    if (ctx.must_queue_for_rth(session, s)) return {};  // refills go out while the market is open (A8 carry-over)
    const bool killed = ctx.kill().latched() || ctx.kill().is_active(s.kill_switch);
    const EtfInflight in = etf_inflight(ctx, bot->id);
    // P2-22: pre-fetch free_etf_bot_shares (broker list_positions IPC) strictly OUTSIDE LedgerDb::atomic() write lock!
    std::map<std::string, Shares> free_sell;
    for (const auto& b : baskets(*bot)) {
        if (!b.fired_date() || b.action() == core::Action::Buy) continue;
        for (const auto& l : b.legs()) {
            if (free_sell.count(l.symbol) == 0) free_sell[l.symbol] = free_etf_bot_shares(ctx, *bot, l.symbol);
        }
    }
    std::vector<storage::QueuedCompensationOrder> added;
    ctx.db().atomic([&] {
        for (const auto& b : baskets(*bot)) {
            if (!b.fired_date()) continue;
            const bool buy = b.action() == core::Action::Buy;
            // P1-8: pause ALL gap refills in a basket while ANY leg of that basket has an Unknown/NeedsReview order!
            const bool basket_unclear = std::any_of(in.orders.begin(), in.orders.end(), [&](const auto& o) {
                return o.etf_basket_id == b.basket_id() && unclear_status(o.status);
            });
            if (basket_unclear) continue;
            for (auto& l : b.legs()) {
                Shares missing = etf_missing(b, l, in);
                if (!missing.is_positive() || !l.halt_reason.empty() || leg_held(l, session)) continue;
                if (!b.is_t3() && l.attempts >= kMaxEtfLegAttempts) {
                    l.halt_reason = kHaltRejectCap;
                    continue;
                }
                if (killed || (buy && bot->buy_paused)) {
                    l.halt_reason = killed ? kHaltKill : kHaltBuyPaused;
                    continue;
                }
                if (!buy) {
                    missing = min_shares(missing, free_sell[l.symbol]);
                    if (!missing.is_positive()) continue;
                }
                const std::string why = l.last_error.empty() ? "委託未成交即結束" : "前次失敗：" + l.last_error;
                auto c = new_etf_comp(ctx, *bot, b, b.action(), l, missing, session,
                                      "自組ETF " + bot->symbol + " 缺口" + (buy ? "補買" : "補賣") + "（" + why + "）", true, &s);
                added.push_back(ctx.db().save_compensation_order(c, ctx.now_iso()));
            }
        }
        refresh_basket_status(ctx, *bot);
        ctx.db().save_bot(*bot, ctx.now_iso());
    });
    ctx.touch();
    if (added.empty()) return {};
    Json items = Json::array();
    for (const auto& c : added) items.push_back(comp_item_json(c));
    Json p = Json::object();
    p["items"] = std::move(items);
    EngineEvent ev = make_event("compensation_queued", std::move(p));
    ctx.emit(ev);
    return {ev};
}

std::vector<EngineEvent> process_etf_bot_compensations(EngineContext& ctx, OrderGateway& gw, bool force) {
    std::vector<EngineEvent> events;
    if (!ctx.profile().paper && !ctx.broker().is_healthy()) return events;
    auto all_queued = ctx.db().list_compensation_orders(std::string("queued"));
    std::vector<storage::QueuedCompensationOrder> items;
    for (const auto& c : all_queued) {
        if (c.custom_etf_id && c.source == storage::CompSource::Bot) items.push_back(c);
    }
    std::sort(items.begin(), items.end(),
              [](const auto& a, const auto& b) { return a.created_at != b.created_at ? a.created_at < b.created_at : a.id < b.id; });
    if (items.empty()) return events;
    const storage::AppSettings s = ctx.settings();
    const bool killed = ctx.kill().latched() || ctx.kill().is_active(s.kill_switch);
    const market::MarketSessionInfo session = ctx.session(&s);
    std::map<std::string, bool> ready;
    std::set<std::string> aborted_baskets;
    for (const auto& snap : items) {
        if (!ctx.profile().paper && !ctx.broker().is_healthy()) break;  // P1-8: re-check broker health per leg
        if (snap.etf_basket_id && aborted_baskets.count(*snap.etf_basket_id) != 0) continue;  // P1-8: basket tripped
        auto live = ctx.db().get_compensation_order(snap.id);
        if (!live || live->status != core::CompStatus::Queued) continue;
        auto item = *live;
        auto bot = ctx.db().get_bot(item.bot_id.value_or(""));
        const auto b = bot ? find_basket(*bot, item.leg_type, item.leg_index) : std::nullopt;
        if (!bot || !b || item.cycle_count != std::optional<std::int64_t>(bot->cycle_count) || b->basket_id() != item.etf_basket_id) {
            close_etf_comp(ctx, item, core::CompStatus::CancelledUser, "對應的機器人批次已結束，取消排隊單");
            continue;
        }
        if (bot_paused(*bot) || (item.action == core::Action::Buy && bot->buy_paused)) {
            close_etf_comp(ctx, item, core::CompStatus::CancelledUser, "機器人已暫停或停止加碼，取消排隊單");
            halt_baskets(ctx, bot->id, bot->is_paused ? kHaltPaused : kHaltBuyPaused, item.action);
            continue;
        }
        // M5-Fix ETF queue guard (verifier note #1): a row queued BEFORE a kill / leg halt / user hold is re-checked right
        // before it is sent - halt_baskets and hold_leg_after_user_cancel only mark the legs, never rows already queued
        if (killed) {  // like queue_etf_gaps: nothing refills under a kill, and after the unlock only a fresh trigger does
            close_etf_comp(ctx, item, core::CompStatus::CancelledUser, "帳號急停中，取消排隊單（解除急停後須由新的淨值觸發才會再送出）");
            halt_baskets(ctx, bot->id, kHaltKill);
            continue;
        }
        // V-P1-04: enforce leg halt_reason and user_hold_date on ALL queued ETF bot rows (including off-hours
        // opening baskets where is_gap_fill == false), never letting halted baskets auto-fire after unlock.
        {
            const storage::EtfBasketLeg* leg = nullptr;
            for (const auto& l : b->legs()) {
                if (l.symbol == item.symbol) leg = &l;
            }
            if (leg != nullptr && !leg->halt_reason.empty()) {
                close_etf_comp(ctx, item, core::CompStatus::CancelledUser,
                               "成分股 " + item.symbol + " 已停止補單（" + leg->halt_reason + "），取消排隊單");
                continue;
            }
            if (leg != nullptr && leg_held(*leg, session)) continue;  // the user's cancel is respected for the rest of the day
        }
        // V-P1-06 + V-P1-12: respect next_retry_at backoff for BOTH gap-fill and non-gap opening rows, while
        // waking cash_wait rows immediately whenever pools or live balance cache changed (cash_epoch bumped).
        if (!force && iso_in_future(ctx, item.next_retry_at)) {
            const auto ep = ctx.balance().comp_cash_defer_epoch.find(item.id);
            const bool cash_woken = (item.cash_deferred || item.wait_code == "cash_wait") &&
                                    ep != ctx.balance().comp_cash_defer_epoch.end() &&
                                    ep->second != ctx.balance().cash_epoch;
            if (!cash_woken) continue;
        }
        std::set<std::string> later;
        for (const auto& q : all_queued) {
            if (q.action == core::Action::Buy && std::tie(q.created_at, q.id) > std::tie(item.created_at, item.id)) later.insert(q.id);
        }
        if (!item.is_gap_fill) {
            const std::string bid = item.etf_basket_id.value_or("");
            if (ready.count(bid) == 0) ready[bid] = check_open_basket(ctx, *bot, *b, item, later, events).has_value();
            if (!ready[bid]) continue;
            item = ctx.db().get_compensation_order(item.id).value_or(item);
            if (item.status != core::CompStatus::Queued) continue;
        }
        bool abort_basket = false;
        if (auto ev = run_etf_comp(ctx, gw, item, later, events, &abort_basket)) {
            events.push_back(*ev);
            ctx.notify({*ev});
        }
        if (abort_basket && item.etf_basket_id && !item.etf_basket_id->empty()) {
            aborted_baskets.insert(*item.etf_basket_id);
        }
    }
    return events;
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
