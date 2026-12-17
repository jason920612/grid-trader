// GridTrader route C - M4-A OrderGateway (see order_gateway.hpp).
#include "engine/us_fee_timeline.hpp"
#include "engine/order_gateway.hpp"

#include "core/int128.hpp"
#include "core/text.hpp"
#include "engine/bot_legs.hpp"
#include "engine/cash_gate.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/etf/etf_bot_basket.hpp"
#include "engine/fills.hpp"
#include "engine/order_guards.hpp"
#include "market/reject_classifier.hpp"
#include "market/tick_size.hpp"

namespace gt::engine {
namespace {

using storage::LegType;
using storage::OrderKind;
using storage::OrderRecord;

bool is_bot_leg(const OrderRecord& o) {
    return o.bot_id && !o.bot_id->empty() && o.leg_type && *o.leg_type != LegType::Spot && *o.leg_type != LegType::CustomEtf;
}

std::optional<broker::BrokerOrderRequest> to_request(const OrderRecord& o, core::Market market) {
    broker::BrokerOrderRequest r;
    r.symbol = core::Symbol(o.symbol);
    r.action = o.action;
    r.quantity = o.quantity;
    r.order_type = to_core_order_type(o.order_type, o.tif);
    r.tif = o.tif;
    if (market == core::Market::TW) r.custom_field = broker::tw_order_custom_field(o.id);
    if (o.order_type == OrderKind::Lmt) {
        const Px tick = market == core::Market::TW ? market::tw_tick_size(o.limit_price, market::is_tw_etf(o.symbol))
                                                   : market::us_tick_size(o.limit_price);
        const auto snapped = core::OrderPx::snap(o.limit_price, tick, core::Round::HalfEven);
        if (!snapped || snapped->px() != o.limit_price) return std::nullopt;
        r.limit_price = *snapped;
    }
    return r;
}

// Leg lock written in the pre-write transaction (Python: tranche -> submitted / staged_order_id = order.id).
void lock_leg(EngineContext& ctx, const OrderRecord& o) {
    if (!is_bot_leg(o) || (*o.leg_type != LegType::Tranche && *o.leg_type != LegType::TpTier)) return;
    auto bot = ctx.db().get_bot(*o.bot_id);
    if (!bot || (o.cycle_count && *o.cycle_count != bot->cycle_count)) return;
    const std::string now = ctx.now_iso();
    if (*o.leg_type == LegType::Tranche) {
        if (auto* tr = find_tranche(*bot, o.leg_index)) {
            set_tranche_status(*tr, core::TrancheStatus::Submitted);
            tr->staged_order_id = o.id;
            tr->staged_at = now;
        }
    } else if (auto* t = find_tier(*bot, o.leg_index)) {
        if (!(t->tier == 3 && t->exit_active)) set_tier_status(*t, core::TierStatus::Submitted);
        t->staged_order_id = o.id;
        t->staged_at = now;
    }
    ctx.db().save_bot(*bot, now);
}

}  // namespace

std::string_view to_string(SubmitKind k) noexcept {
    switch (k) {
        case SubmitKind::Blocked: return "blocked";
        case SubmitKind::Rejected: return "rejected";
        case SubmitKind::Cancelled: return "cancelled";
        case SubmitKind::Unknown: return "unknown";
        case SubmitKind::Submitted: return "submitted";
        case SubmitKind::Filled: return "filled";
    }
    return "blocked";
}

Px tw_mkt_buy_reserve_price(EngineContext& ctx, const std::string& symbol) {
    const auto [ld, lu] = tw_price_limits(ctx, symbol);
    (void)ld;
    if (lu && lu->is_positive()) return market::round_tw_price(*lu, symbol, core::Round::Floor);
    return Px{};
}

Px queued_mkt_buy_reserve_price(EngineContext& ctx, const std::string& symbol, Px ref, const storage::AppSettings& s) {
    if (!ref.is_positive()) return Px{};
    constexpr std::int64_t k100Pct = 100 * Ratio::kScale;  // 100 % in Ratio raw units
    const std::int64_t n1 = core::checked_add(k100Pct, s.max_buy_gap_chase_pct.raw());
    const std::int64_t n2 = core::checked_add(k100Pct, 30'000'000);  // + 0.3 % slippage
    core::I128 p = core::I128::from_i64(ref.raw());
    core::I128 t = p;
    bool ok = core::I128::mul(p, core::I128::from_i64(n1), t) && core::I128::mul(t, core::I128::from_i64(n2), p);
    // ceil(ceil(P / a) / b) == ceil(P / (a b)): one exact upward rounding to 1e-4 (every TW tick is a multiple of it)
    ok = ok && core::I128::div_round(p, k100Pct, core::Round::Ceil, t) && core::I128::div_round(t, k100Pct, core::Round::Ceil, p);
    if (!ok || !p.fits_i64()) throw core::FixedOverflow("queued MKT BUY reserve price overflow");
    return round_market_price(ctx, Px::from_raw(p.to_i64()), symbol, core::Round::Ceil, false, std::nullopt);
}

bool rollback_unsent_order(EngineContext& ctx, const OrderRecord& order) {
    ctx.unsent_rollbacks()[order.id] = order.bot_id.value_or("");
    try {
        ctx.db().atomic([&] {
            const auto row = ctx.db().get_order_by_id(order.id);
            if (row && row->status == core::OrderStatus::PendingSubmit) ctx.db().delete_order(order.id);
            if (!is_bot_leg(order)) return;
            auto bot = ctx.db().get_bot(*order.bot_id);
            if (!bot) return;
            bool changed = false;
            const auto owns = [&](const std::optional<std::string>& st) { return !st || st->empty() || *st == order.id; };
            if (*order.leg_type == LegType::Tranche) {
                auto* tr = find_tranche(*bot, order.leg_index);
                if (tr && owns(tr->staged_order_id) &&
                    (tr->status == core::TrancheStatus::Submitted || tr->status == core::TrancheStatus::Staged)) {
                    const auto sibs = open_buy_orders_for_tranche(ctx, bot->id, tr->index, bot->cycle_count, order.id);
                    if (!sibs.empty()) {
                        const bool unclear = std::any_of(sibs.begin(), sibs.end(), [](const auto& s) {
                            return s.status == core::OrderStatus::Unknown || s.status == core::OrderStatus::NeedsReview ||
                                   s.status == core::OrderStatus::PendingSubmit;
                        });
                        set_tranche_status(*tr, unclear ? core::TrancheStatus::Unknown : core::TrancheStatus::Submitted);
                        tr->staged_order_id = sibs.front().broker_order_id.empty() ? sibs.front().id : sibs.front().broker_order_id;
                    } else {
                        set_tranche_status(*tr, core::TrancheStatus::Waiting);
                        tr->staged_order_id.reset();
                        tr->staged_at.reset();
                    }
                    changed = true;
                }
            } else if (*order.leg_type == LegType::TpTier) {
                auto* t = find_tier(*bot, order.leg_index);
                if (t && owns(t->staged_order_id) &&
                    (t->status == core::TierStatus::Submitted || t->status == core::TierStatus::Staged ||
                     t->status == core::TierStatus::Exiting)) {
                    set_tier_status(*t, idle_tier_status(ctx, *bot, *t));
                    t->staged_order_id.reset();
                    t->staged_at.reset();
                    changed = true;
                }
            }
            if (changed) ctx.db().save_bot(*bot, ctx.now_iso());
        });
        ctx.unsent_rollbacks().erase(order.id);
        return true;
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Error, "unsent_rollback_deferred", {{"order_id", order.id}, {"error", std::string(e.what())}});
        return false;
    }
}

std::int64_t flush_unsent_rollbacks(EngineContext& ctx) {
    if (ctx.unsent_rollbacks().empty()) return 0;
    std::int64_t repaired = 0;
    const auto pending = ctx.unsent_rollbacks();
    for (const auto& [oid, bot_id] : pending) {
        auto row = ctx.db().get_order_by_id(oid);
        OrderRecord o = row ? *row : OrderRecord{};
        if (!row) {
            o.id = oid;
            if (!bot_id.empty()) o.bot_id = bot_id;
        }
        if (rollback_unsent_order(ctx, o)) ++repaired;
    }
    return repaired;
}

bool OrderGateway::should_push_rejection(const std::string& owner, core::Action side, core::RejectCategory cat) {
    if (market::is_counting_rejection(cat)) return true;
    const std::string key = owner + ":" + std::string(core::to_string(side)) + ":" + std::string(core::to_string(cat));
    const std::int64_t now_m = ctx_.mono_ms();
    const auto it = reject_notify_last_.find(key);
    if (it != reject_notify_last_.end() && now_m - it->second < 600'000) return false;
    reject_notify_last_[key] = now_m;
    return true;
}

SubmitOutcome OrderGateway::blocked(SubmitIntent& in, BlockCode code, std::string message) {
    SubmitOutcome out;
    out.kind = SubmitKind::Blocked;
    out.order = std::move(in.draft);
    out.block_code = code;
    out.message = std::move(message);
    Json p = Json::object();
    p["symbol"] = out.order.symbol;
    p["action"] = std::string(core::to_string(out.order.action));
    p["block_code"] = std::string(to_string(code));
    p["reason"] = out.message;
    out.events.push_back(make_event(code == BlockCode::KillSwitch ? "blocked_kill_switch" : "order_blocked", std::move(p)));
    ctx_.emit(out.events.back());
    return out;
}

SubmitOutcome OrderGateway::submit(SubmitIntent in) {
    EngineContext& ctx = ctx_;
    OrderRecord& o = in.draft;
    const bool immediate_child = in.origin == OrderOrigin::Spot && ctx.profile().tw() &&
        o.action == core::Action::Sell && o.submitted_et_date.has_value();
    const storage::AppSettings s = ctx.settings();
    const market::MarketSessionInfo sess = ctx.session(&s);
    if (o.id.empty()) o.id = new_order_id();  // M4-Fix-1 P2-4: "ord-" + 96-bit CSPRNG hex
    if (!ctx.recovery_complete()) {
        return blocked(in, BlockCode::RecoveryPending, "啟動復原尚未完成券商委託對帳（待確認委託核對中），暫停送出新委託");
    }
    // 1. kill latch (lock-free) + persisted kill switch (fail closed)
    if (ctx.kill().latched() || ctx.kill().is_active(s.kill_switch)) {
        return blocked(in, BlockCode::KillSwitch, "緊急急停已啟動，送單前最終閘門已攔截委託");
    }
    // 2. reject back-off + guards
    if (auto msg = ctx.backoff().blocked(o.symbol, o.action, in.origin, ctx.mono_ms(), ctx.profile())) {
        return blocked(in, BlockCode::RejectBackoff, *msg);
    }
    try {
        check_order_guards(ctx, GuardRequest{o.symbol, o.action, o.quantity, o.order_type, o.tif, o.limit_price, in.bypass_session},
                           s, sess);
    } catch (const GateBlocked& g) {
        return blocked(in, g.code(), g.what());
    }
    const auto req = to_request(o, ctx.market());
    if (!req) return blocked(in, BlockCode::InvalidOrder, "限價不在最小升降單位上，委託未送出");
    // 3. BUY cash gate / SELL free shares (a SELL is NEVER cash-gated)
    CashGateResult gate;
    FeeQuote est;
    if (o.action == core::Action::Buy) {
        try {
            Px eff_price = o.order_type == OrderKind::Lmt ? o.limit_price : Px{};
            if (o.order_type == OrderKind::Mkt || !eff_price.is_positive()) {
                Px ref;
                try {
                    ref = ctx.broker().get_quote(o.symbol).price;
                } catch (const std::exception&) {
                    ref = Px{};
                }
                eff_price = (ctx.market() == core::Market::TW && o.order_type == OrderKind::Mkt) ? tw_mkt_buy_reserve_price(ctx, o.symbol) : ref;
            }
            if (!eff_price.is_positive()) {
                return blocked(in, BlockCode::InsufficientCash, "防違約安全閘門：無法確認 " + o.symbol + " 買進價格，禁止送出買單");
            }
            // M4-Fix-1 P0-1: a MKT BUY row persists its reservation price (Python: limit_price = unit_price) so every
            // later reservation / fill fallback prices it at the upper bound, never NT$0 (the broker request has no limit)
            if (o.order_type == OrderKind::Mkt && !o.limit_price.is_positive()) o.limit_price = eff_price;
            ReservationExclusions ex = in.ex;
            ex.order_id = o.id;
            if (o.leg_type == LegType::Tranche && o.bot_id) ex.staged_bot_leg = std::make_pair(*o.bot_id, o.leg_index);
            UsBuyBook us_book;
            const BuyReservations other = buy_reservations(ctx, s, ex, false, &us_book);
            FeeArgs fa;
            fa.extra_monthly_volume = other.open_buy_gross;
            fa.order_type = req->order_type;
            fa.tif = to_core_tif(o.tif);
            if (ctx.profile().tw()) fa.actual_lot = tw_lot_for(o.quantity);
            est = ctx.calc_fees(core::Action::Buy, o.quantity, eff_price, o.symbol, fa, &s);
            if (ctx.profile().tw()) est.net_settlement = buy_cash_reserve_net(ctx, o.quantity, eff_price, o.symbol, fa, s);
            else est.net_settlement = us_book.incremental(est.gross, s);
            CashGateOptions go;
            go.ex = ex;
            go.symbol = o.symbol;
            go.notify_on_block = true;
            go.respect_fail_cache = !is_user_initiated(in.origin);
            go.force_refresh_broker = is_user_initiated(in.origin);
            go.user_initiated = is_user_initiated(in.origin) || in.user_action;  // M5-Fix P1-A: never throttled
            go.precomputed_reservations = other;
            go.reserve_active_bots = o.leg_type == LegType::Spot || o.leg_type == LegType::CustomEtf;
            gate = evaluate_buy_cash_gate(ctx, est.net_settlement, go);
            if (!gate.allowed) return blocked(in, gate.block_code.value_or(BlockCode::InsufficientCash), gate.reason);
            maybe_emit_buy_cash_recovered(ctx, gate, o.symbol);
        } catch (const GateBlocked& g) {
            return blocked(in, g.code(), g.what());
        } catch (const std::exception& e) {
            log_event(core::LogLevel::Warn, "cash_gate_exception", {{"symbol", o.symbol}, {"error", e.what()}});
            return blocked(in, BlockCode::BalanceUnavailable,
                           "防違約安全閘門檢查異常（未送單，將自動重試）：" + core::text::user_facing_broker_error(e.what()));
        }
    } else if (o.leg_type == LegType::CustomEtf) {
        // M4-C1: a manual custom-ETF leg sells only the ETF's own FREE constituent shares
        const auto etf = ctx.db().get_custom_etf(o.bot_id.value_or(""));
        const Shares free = etf ? etf::free_sell_shares(ctx, *etf, o.symbol, in.exclude_comp_id) : Shares{};
        if (o.quantity > free) {
            return blocked(in, BlockCode::InsufficientShares,
                           "自組 ETF 成分股 " + o.symbol + " 可賣股數不足（欲賣 " + std::to_string(o.quantity.count()) + " 股，扣除在途委託後僅可賣 " +
                               std::to_string(free.count()) + " 股），委託未送出");
        }
    } else if (o.bot_id && !o.bot_id->empty() && is_bot_leg(o)) {
        const auto bot = ctx.db().get_bot(*o.bot_id);
        const Shares free = !bot ? Shares{}
                            : bot->custom_etf_id ? etf::free_etf_bot_shares(ctx, *bot, o.symbol, in.exclude_comp_id)
                                                 : free_bot_sell_shares(ctx, *bot, o.id, in.exclude_comp_id);
        if (o.quantity > free) {
            return blocked(in, BlockCode::InsufficientShares,
                           (bot ? bot->name : o.symbol) + " 可賣股數不足（欲賣 " + std::to_string(o.quantity.count()) +
                               " 股，扣除在途委託後僅可賣 " + std::to_string(free.count()) + " 股），委託未送出");
        }
    } else {
        const Shares free = free_manual_sell_shares(ctx, o.symbol, in.exclude_comp_id);
        if (o.quantity > free) {
            return blocked(in, BlockCode::InsufficientShares,
                           "手動可賣股數不足（欲賣 " + std::to_string(o.quantity.count()) + " 股，扣除在途委託後僅可賣 " +
                               std::to_string(free.count()) + " 股）");
        }
    }
    // 4. synchronous WAL pre-write: the PendingSubmit row (+ leg lock) is durable BEFORE the broker is called
    const std::string now = ctx.now_iso();
    o.status = core::OrderStatus::PendingSubmit;
    o.broker_order_id.clear();
    o.broker_type = ctx.broker().broker_type();
    if (o.created_at.empty()) o.created_at = now;
    o.updated_at = now;
    if (!o.submitted_et_date) o.submitted_et_date = sess.et_date_str;
    if (ctx.profile().paper && !o.effective_et_date) {
        const std::string eff = market::target_trading_date_for_session(sess, ctx.market());
        if (!eff.empty() && eff != sess.et_date_str) o.effective_et_date = eff;
    }
    if (o.notional_usd.is_zero() && o.action == core::Action::Buy) {
        o.notional_usd = est.gross;
        o.fee_usd = est.total_fees;
    }
    ctx.db().atomic([&] {
        ctx.db().save_order(o);
        if (in.lock_leg) lock_leg(ctx, o);
        if (in.persist_pending) in.persist_pending(o);
    });
    ctx.touch();
    // final non-blocking latch re-check AFTER the DB I/O (closes the wait window)
    if (ctx.kill().latched()) {
        rollback_unsent_order(ctx, o);
        return blocked(in, BlockCode::KillSwitch, "緊急急停已啟動（等待資料庫期間觸發），送單前最終閘門已攔截委託");
    }
    // 5. the broker (TW 13:25-13:30 closing auction: a definitely-unsent rejection at Python's exact point)
    broker::BrokerOrderResult res;
    if (auto auction = closing_auction_block(ctx, o.order_type, o.tif, sess)) {
        res = *auction;
    } else {
        if (ctx.before_place_hook) ctx.before_place_hook(o);
        const auto current = ctx.session(&s);
        const bool etf_auction = o.etf_basket_id && ctx.profile().tw() && sess.can_execute_rth_now;
        if ((immediate_child || etf_auction) && (!current.can_execute_rth_now || o.submitted_et_date != current.et_date_str ||
            (current.is_preopen_auction && (o.order_type == OrderKind::Mkt || o.mkt_reprice_anchor_price)))) {
            rollback_unsent_order(ctx, o);
            return blocked(in, BlockCode::MarketClosed, "市場時段已變更，本日委託未送出。");
        }
        if (const auto refusal = closing_auction_block(ctx, o.order_type, o.tif, current, o.mkt_reprice_anchor_price.has_value())) {
            rollback_unsent_order(ctx, o);
            return blocked(in, BlockCode::MarketClosed, refusal->message);
        }
        if (o.comp_id && o.custom_etf_id && is_bot_leg(o) && !check_processing_compensation(ctx, *o.comp_id)) {
            rollback_unsent_order(ctx, o);
            throw EngineError("補償單已停止，未送出委託");
        }
        try {
            res = ctx.broker().place_order(*req);
        } catch (const std::exception& e) {
            log_event(core::LogLevel::Warn, "place_order_exception", {{"symbol", o.symbol}, {"error", e.what()}});
            res = broker::BrokerOrderResult{};
            res.status = broker::OrderOutcome::Unknown;
            res.error_code = broker::BrokerErrorCode::OutcomeUnknown;
            const std::string friendly = core::text::user_facing_broker_error(e.what(), false);
            res.message = "送單過程發生異常，委託可能已送達（系統已鎖定防重複送單，約 10 秒內將自動向券商對帳確認，無需人工操作）" +
                          (friendly.empty() ? std::string() : ("：" + friendly));
        }
    }
    // R6-RT-P1-03: transport/queue KillSwitch abort (-32026) is provably unsent; roll back cleanly as BlockCode::KillSwitch
    // so queued compensation orders stay Queued and bots/protections are NEVER faulted as broker rejections!
    if (res.status == broker::OrderOutcome::Rejected && res.error_code == broker::BrokerErrorCode::KillSwitch) {
        rollback_unsent_order(ctx, o);
        return blocked(in, BlockCode::KillSwitch,
                       res.message.empty() ? "緊急急停已啟動，送單前最終閘門已攔截委託" : res.message);
    }
    return finish(in, res, gate, est);
}

}  // namespace gt::engine
