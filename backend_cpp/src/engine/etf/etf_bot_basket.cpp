// GridTrader route C - M4-C1 custom-ETF grid bots: baskets (see etf_bot_basket.hpp).
#include "engine/etf/etf_bot_basket.hpp"

#include "engine/bot_rules.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/disposition.hpp"
#include "engine/etf/etf_bot_queue.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_guards.hpp"
#include "engine/reservations.hpp"
#include "market/lot.hpp"
#include "market/reject_classifier.hpp"
#include "storage/ledger_db_engine.hpp"

#include <algorithm>

namespace gt::engine::etf {
namespace {

// Python s[:n] on a UTF-8 string (code points, never a split character).
std::string utf8_prefix(const std::string& s, std::size_t n) {
    std::size_t cps = 0;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if ((static_cast<unsigned char>(s[i]) & 0xC0U) != 0x80U) {
            if (cps == n) return s.substr(0, i);
            ++cps;
        }
    }
    return s;
}

OrderOrigin origin_of(storage::LegType kind) noexcept {
    switch (kind) {
        case storage::LegType::Tranche: return OrderOrigin::BotTranche;
        case storage::LegType::TpTier: return OrderOrigin::BotTier;
        case storage::LegType::ManualBot: return OrderOrigin::ManualBot;
        case storage::LegType::Spot:
        case storage::LegType::CustomEtf: return OrderOrigin::Spot;
    }
    return OrderOrigin::Spot;
}

// Gateway refusal -> ETF leg outcome (kill / cash wait / transient deferral / per-leg failure).
std::string outcome_of(BlockCode code) noexcept {
    switch (code) {
        case BlockCode::KillSwitch: return "kill";
        case BlockCode::InsufficientCash:
        case BlockCode::BalanceUnavailable:
        case BlockCode::CashMismatch: return "cash";
        case BlockCode::BrokerUnhealthy:
        case BlockCode::RecoveryPending:
        case BlockCode::MarketClosed: return "offline";
        case BlockCode::RejectBackoff: return "deferred";  // cooldown must not increment attempts or spam Telegram
        case BlockCode::PriceBand: return "band_wait";     // D04-P1-1: daily price limit gap must wait, never permanently halt TP/T3
        case BlockCode::InsufficientShares: return "t1_locked";  // D04-P1-1: T+0/reserved share lock must wait, never halt
        case BlockCode::InvalidOrder:
        case BlockCode::BrokerMismatch: return "rejected";
    }
    return "rejected";
}

std::vector<Shares> split_etf_order(EngineContext& ctx, core::Action action, Shares qty, Px limit, const std::string& symbol, bool fast_exit) {
    if (ctx.market() != core::Market::TW) return {qty};
    if (fast_exit) {
        std::vector<Shares> chunks;
        std::int64_t whole = (qty.count() / Shares::kTwLot) * Shares::kTwLot;
        while (whole > 0) {
            const std::int64_t c = std::min<std::int64_t>(whole, market::kTwMaxCommonSharesPerOrder);
            chunks.push_back(Shares::of(c));
            whole -= c;
        }
        if (qty.count() % Shares::kTwLot != 0) chunks.push_back(Shares::of(qty.count() % Shares::kTwLot));
        return chunks;
    }
    return optimize_tw_legs(ctx, action, qty, limit, symbol, default_tif(ctx));
}

}  // namespace

Shares EtfInflight::reserved(const storage::OrderRecord& order) const {
    const auto it = unbooked.find(order.id);
    return it == unbooked.end() ? remaining(order) : it->second;
}

EtfInflight etf_inflight(EngineContext& ctx, const std::string& bot_id) {
    EtfInflight in;
    // P1-3: use _safe queries so a single unrelated corrupt order/comp row NEVER rolls back ETF bot fills!
    const auto ord_s = ctx.db().list_reserved_orders_safe(true);
    if (!ord_s.corrupt.empty()) {
        log_event(core::LogLevel::Error, "etf_inflight_corrupt_orders",
                  {{"bot_id", bot_id}, {"corrupt_count", std::to_string(ord_s.corrupt.size())}});
    }
    for (auto o : ord_s.valid) {
        if (o.bot_id.value_or("") != bot_id) continue;
        if (core::is_terminal(o.status)) in.unbooked.emplace(o.id, reserved_quantity(ctx, o));
        in.orders.push_back(std::move(o));
    }
    for (const char* st : {"queued", "processing", "resting_limit"}) {
        const auto c_s = ctx.db().list_compensation_orders_safe(std::string(st));
        if (!c_s.corrupt.empty()) {
            log_event(core::LogLevel::Error, "etf_inflight_corrupt_comps",
                      {{"bot_id", bot_id}, {"status", std::string(st)}, {"corrupt_count", std::to_string(c_s.corrupt.size())}});
        }
        for (auto c : c_s.valid) {
            if (c.bot_id.value_or("") == bot_id && c.custom_etf_id) in.comps.push_back(std::move(c));
        }
    }
    return in;
}

BasketStatus BasketRef::status() const {
    if (tr != nullptr) {
        switch (tr->status) {
            case core::TrancheStatus::Waiting: return BasketStatus::Waiting;
            case core::TrancheStatus::Submitted: return BasketStatus::Submitted;
            case core::TrancheStatus::CancelPending: return BasketStatus::CancelPending;
            case core::TrancheStatus::Unknown: return BasketStatus::Unknown;
            case core::TrancheStatus::Filled: return BasketStatus::Filled;
            case core::TrancheStatus::Staged:
            case core::TrancheStatus::PendingApproval:
            case core::TrancheStatus::Skipped: return BasketStatus::Other;
        }
        return BasketStatus::Other;
    }
    switch (tp->status) {
        case core::TierStatus::Waiting: return BasketStatus::Waiting;
        case core::TierStatus::Armed: return BasketStatus::Armed;
        case core::TierStatus::Submitted: return BasketStatus::Submitted;
        case core::TierStatus::CancelPending: return BasketStatus::CancelPending;
        case core::TierStatus::Unknown: return BasketStatus::Unknown;
        case core::TierStatus::Filled: return BasketStatus::Filled;
        case core::TierStatus::Staged:
        case core::TierStatus::Exiting:
        case core::TierStatus::PendingApproval: return BasketStatus::Other;
    }
    return BasketStatus::Other;
}

void BasketRef::set_status(BasketStatus s) const {
    if (tr != nullptr) {
        switch (s) {
            case BasketStatus::Waiting:
            case BasketStatus::Armed: tr->status = core::TrancheStatus::Waiting; return;
            case BasketStatus::Submitted: tr->status = core::TrancheStatus::Submitted; return;
            case BasketStatus::CancelPending: tr->status = core::TrancheStatus::CancelPending; return;
            case BasketStatus::Unknown: tr->status = core::TrancheStatus::Unknown; return;
            case BasketStatus::Filled: tr->status = core::TrancheStatus::Filled; return;
            case BasketStatus::Other: return;
        }
        return;
    }
    switch (s) {
        case BasketStatus::Waiting: tp->status = core::TierStatus::Waiting; return;
        case BasketStatus::Armed: tp->status = core::TierStatus::Armed; return;
        case BasketStatus::Submitted: tp->status = core::TierStatus::Submitted; return;
        case BasketStatus::CancelPending: tp->status = core::TierStatus::CancelPending; return;
        case BasketStatus::Unknown: tp->status = core::TierStatus::Unknown; return;
        case BasketStatus::Filled: tp->status = core::TierStatus::Filled; return;
        case BasketStatus::Other: return;
    }
}

std::vector<BasketRef> baskets(storage::BotConfig& bot) {
    std::vector<BasketRef> out;
    for (auto& t : bot.tranches) out.push_back({storage::LegType::Tranche, t.index, &t, nullptr});
    for (auto& t : bot.tp_tiers) out.push_back({storage::LegType::TpTier, t.tier, nullptr, &t});
    return out;
}

std::optional<BasketRef> find_basket(storage::BotConfig& bot, std::optional<storage::LegType> kind, std::int64_t index) {
    if (!kind) return std::nullopt;
    for (const auto& b : baskets(bot)) {
        if (b.kind == *kind && b.index == index) return b;
    }
    return std::nullopt;
}

Shares etf_missing(const BasketRef& b, const storage::EtfBasketLeg& leg, const EtfInflight& inflight, const std::string& exclude_comp_id) {
    if (b.skipped()) return {};
    Shares live, queued;
    for (const auto& o : inflight.orders) {
        if (o.etf_basket_id == b.basket_id() && o.symbol == leg.symbol) live = live + inflight.reserved(o);
    }
    for (const auto& c : inflight.comps) {
        if (c.etf_basket_id == b.basket_id() && c.symbol == leg.symbol && c.id != exclude_comp_id) queued = queued + c.quantity;
    }
    return max_shares(leg.planned_shares - leg.filled_shares - live - queued, Shares{});
}

void refresh_basket_status(EngineContext& ctx, storage::BotConfig& bot) {
    const EtfInflight in = etf_inflight(ctx, bot.id);
    for (const auto& b : baskets(bot)) {
        if (!b.basket_id() || !b.fired_date() || (b.skipped() && !b.filled().is_positive())) continue;
        std::vector<const storage::OrderRecord*> mine;
        for (const auto& o : in.orders) {
            if (o.etf_basket_id == b.basket_id()) mine.push_back(&o);
        }
        Shares planned, filled;
        for (const auto& l : b.legs()) {
            planned = planned + l.planned_shares;
            filled = filled + l.filled_shares;
        }
        b.filled() = max_shares(b.filled(), filled);
        b.planned() = max_shares(planned, b.filled());
        const BasketStatus idle = (b.is_t3() && bot.trailing_armed) ? BasketStatus::Armed : BasketStatus::Waiting;
        const bool unclear = std::any_of(mine.begin(), mine.end(), [](const auto* o) {
            return o->status == core::OrderStatus::Unknown || o->status == core::OrderStatus::NeedsReview;
        });
        const bool done = std::all_of(b.legs().begin(), b.legs().end(), [](const auto& l) { return l.filled_shares >= l.planned_shares; });
        if (unclear) {
            b.set_status(BasketStatus::Unknown);
        } else if (!mine.empty()) {
            const bool all_cp = std::all_of(mine.begin(), mine.end(), [](const auto* o) { return o->status == core::OrderStatus::CancelPending; });
            b.set_status(all_cp ? BasketStatus::CancelPending : BasketStatus::Submitted);
        } else if (done) {
            if (b.is_t3() && bot.total_shares.is_positive()) {
                unfire_basket(b);  // shares that were locked or arrived late still need a working stop
                b.set_status(idle);
                continue;
            }
            if (b.filled().is_positive()) b.set_status(BasketStatus::Filled);
            else if (b.tr) b.tr->status = core::TrancheStatus::Skipped;
            else b.set_status(idle);
        } else if (std::any_of(in.comps.begin(), in.comps.end(), [&](const auto& c) { return c.etf_basket_id == b.basket_id(); })) {
            b.set_status(BasketStatus::Submitted);
        } else {
            b.set_status(idle);
        }
        if (!mine.empty()) {
            b.staged_order_id() = mine.front()->broker_order_id.empty() ? mine.front()->id : mine.front()->broker_order_id;
            if (!b.staged_at()) b.staged_at() = ctx.now_iso();
        } else {
            b.staged_order_id().reset();
            b.staged_at().reset();
        }
    }
}

void refresh_etf_bot(EngineContext& ctx, const std::string& bot_id) {
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot) return;
    refresh_basket_status(ctx, *bot);
    ctx.db().save_bot(*bot, ctx.now_iso());
    ctx.touch();
}

void unfire_basket(const BasketRef& b) {
    b.basket_id().reset();
    b.fired_date().reset();
    b.fired_nav().reset();
    b.staged_order_id().reset();
    b.staged_at().reset();
    for (auto& l : b.legs()) {
        l.filled_shares = Shares{};
        l.filled_value_usd = Money{};
        l.attempts = 0;
        l.last_error.clear();
        l.halt_reason.clear();
        l.user_hold_date.reset();
    }
}

void halt_baskets(EngineContext& ctx, const std::string& bot_id, const std::string& reason, std::optional<core::Action> action) {
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot || !bot->custom_etf_id) return;
    bool changed = false;
    std::set<std::string> halted_baskets;
    for (const auto& b : baskets(*bot)) {
        if (!b.fired_date() || (action && *action != b.action())) continue;
        if (b.basket_id()) halted_baskets.insert(*b.basket_id());
        // V-P1-08: Tier-3 trailing stop MUST NEVER receive a non-resumable permanent halt reason!
        const std::string eff_reason = (b.is_t3() && !is_resumable_halt(reason)) ? std::string(kHaltSelling) : reason;
        for (auto& l : b.legs()) {
            // V-P1-2: never downgrade a permanent reject halt into a resumable halt (e.g. kill-switch toggle).
            if (l.filled_shares < l.planned_shares && l.halt_reason != eff_reason &&
                (l.halt_reason.empty() || is_resumable_halt(l.halt_reason))) {
                l.halt_reason = eff_reason;
                changed = true;
            }
        }
    }
    // V-P1-04: atomically cancel queued ETF bot compensation rows for halted baskets so they cannot auto-fire
    // after kill-switch unlock even though comp_exec skips processing while kill_switch is active.
    const std::string cancel_note = "籃子已中止（" + reason + "），取消排隊單";
    ctx.db().atomic([&] {
        for (auto c : ctx.db().list_compensation_orders_safe(std::string("queued")).valid) {
            if (!c.custom_etf_id || c.source != storage::CompSource::Bot || c.bot_id.value_or("") != bot_id) continue;
            if (action && c.action != *action) continue;
            if (c.etf_basket_id && !halted_baskets.empty() && halted_baskets.count(*c.etf_basket_id) == 0) continue;
            if (core::can_transition(c.status, core::CompStatus::CancelledUser)) {
                c.status = core::CompStatus::CancelledUser;
                c.resolution_note = cancel_note;
                c.resolved_at = ctx.now_iso();
                ctx.db().save_compensation_order(c, ctx.now_iso());
                changed = true;
            }
        }
        if (changed) {
            refresh_basket_status(ctx, *bot);
            ctx.db().save_bot(*bot, ctx.now_iso());
        }
    });
    if (changed) ctx.touch();
}

std::optional<std::string> hold_leg_after_user_cancel(EngineContext& ctx, storage::BotConfig& bot, std::optional<storage::LegType> kind,
                                                      std::int64_t index, const std::string& symbol, const std::string& hold_date) {
    const auto b = find_basket(bot, kind, index);
    if (!b || hold_date.empty()) return std::nullopt;
    for (auto& l : b->legs()) {
        if (l.symbol != symbol) continue;
        l.user_hold_date = hold_date;
        ctx.db().save_bot(bot, ctx.now_iso());
        ctx.touch();
        return hold_date;
    }
    return std::nullopt;
}

bool permanent_leg_rejection(const storage::OrderRecord& order) {
    if (order.status != core::OrderStatus::Rejected || !order.reject_category) return false;
    storage::QueuedCompensationOrder policy;
    policy.source = storage::CompSource::Bot;
    policy.action = order.action;
    policy.leg_type = order.leg_type.value_or(storage::LegType::ManualBot);
    policy.leg_index = order.leg_index;
    policy.is_trailing_stop =
        (policy.leg_type == storage::LegType::TpTier && policy.leg_index == 3 && order.action == core::Action::Sell);
    return !rejection_retry_delay(policy, *order.reject_category, true);
}

bool halt_rejected_leg(storage::BotConfig& bot, const storage::OrderRecord& order) {
    if (!bot.custom_etf_id || !order.etf_basket_id || order.etf_basket_id->empty() ||
        order.bot_id != bot.id || !permanent_leg_rejection(order)) return false;
    // Older orders can lack the tranche index. The basket ID scopes the refusal to its original trigger.
    for (const auto& b : baskets(bot)) {
        if (b.basket_id() != order.etf_basket_id || b.action() != order.action) continue;
        for (auto& leg : b.legs()) {
            if (leg.symbol != order.symbol) continue;
            // V-P1-08: Tier-3 trailing stop must never be halted permanently.
            leg.halt_reason = b.is_t3() ? kHaltSelling : kHaltRejectPermanent;
            return true;
        }
    }
    return false;
}

void note_leg_failure(EngineContext& ctx, const storage::OrderRecord& order, const std::string& message) {
    auto bot = ctx.db().get_bot(order.bot_id.value_or(""));
    if (!bot) return;
    const auto b = find_basket(*bot, order.leg_type, order.leg_index);
    if (!b || b->basket_id() != order.etf_basket_id) return;
    const core::RejectCategory cat = order.reject_category.value_or(market::classify_rejection(message));
    const std::string lbl = cat == core::RejectCategory::Other ? "" : "[" + std::string(core::to_string(cat)) + "] ";
    // D04-P1-1: only count counting rejections, and NEVER count against Tier 3 trailing stop protective exits
    const bool count_attempt = !b->is_t3() && market::is_counting_rejection(cat);
    for (auto& l : b->legs()) {
        if (l.symbol != order.symbol) continue;
        if (permanent_leg_rejection(order)) l.halt_reason = b->is_t3() ? kHaltSelling : kHaltRejectPermanent;
        if (count_attempt) ++l.attempts;
        l.last_error = utf8_prefix(lbl + (message.empty() ? "券商拒單" : message), 160);
    }
    ctx.db().save_bot(*bot, ctx.now_iso());
    ctx.touch();
}

bool leg_held(const storage::EtfBasketLeg& l, const market::MarketSessionInfo& session) {
    return l.user_hold_date && !session.et_date_str.empty() && session.et_date_str <= *l.user_hold_date;
}

Shares free_etf_bot_shares(EngineContext& ctx, const storage::BotConfig& bot, const std::string& symbol, const std::string& exclude_comp_id) {
    const storage::EtfConstituent* row = nullptr;
    for (const auto& c : bot.etf_constituents) {
        if (c.symbol == symbol) row = &c;
    }
    if (row == nullptr || !row->shares.is_positive()) return Shares{};
    const EtfInflight in = etf_inflight(ctx, bot.id);
    const bool tw = ctx.market() == core::Market::TW;
    const std::string today_str = tw ? tw_today(ctx) : std::string();
    Shares today_res, future_res;
    for (const auto& o : in.orders) {
        if (o.symbol == symbol && o.action == core::Action::Sell) today_res = today_res + in.reserved(o);
    }
    for (const auto& c : in.comps) {
        if (c.symbol == symbol && c.action == core::Action::Sell && c.id != exclude_comp_id) {
            const Shares q = max_shares(c.quantity, Shares{});
            const bool is_future_tw = tw && c.status == core::CompStatus::Queued && c.target_et_date &&
                                      c.target_et_date->size() >= 10 && c.target_et_date->substr(0, 10) > today_str;
            if (is_future_tw) future_res = future_res + q;
            else today_res = today_res + q;
        }
    }
    if (tw) {
        // Wave 2 (A3) + CRO-P1-02: future TW sell comps consume T+0-locked shares first (max(future, t0_locked)).
        T0Owner owner;
        owner.bot_id = bot.id;
        owner.symbol = symbol;
        const Shares locked_t0 = t0_locked(ctx, owner);
        return t1_cap(ctx, max_shares(row->shares - today_res - max_shares(future_res, locked_t0), Shares{}), symbol);
    }
    return max_shares(row->shares - today_res - future_res, Shares{});
}

void close_etf_comp(EngineContext& ctx, storage::QueuedCompensationOrder& c, core::CompStatus status, const std::string& note) {
    if (c.status != status && !core::can_transition(c.status, status)) return;
    c.status = status;
    c.resolution_note = note;
    c.resolved_at = ctx.now_iso();
    c = ctx.db().save_compensation_order(c, ctx.now_iso());
    ctx.touch();
}

Json leg_row_json(const LegRow& r) {
    Json j = Json::object();
    j["symbol"] = r.symbol;
    j["action"] = std::string(core::to_string(r.action));
    j["quantity"] = r.quantity.count();
    j["limit_price"] = px_json(r.limit_price);
    j["fill_price"] = r.fill_price ? px_json(*r.fill_price) : Json(nullptr);
    j["status"] = r.status;
    j["message"] = r.message;
    return j;
}

LegRow execute_etf_bot_leg(EngineContext& ctx, OrderGateway& gw, const storage::BotConfig& bot, const LegArgs& a,
                           std::vector<EngineEvent>& events, std::vector<LegRow>* receipts) {
    LegRow res;
    res.symbol = a.symbol;
    res.action = a.action;
    res.quantity = a.quantity;
    const bool buy = a.action == core::Action::Buy;
    const bool is_stop = a.kind == storage::LegType::TpTier && a.index == 3;
    const Ratio slip = is_stop ? core::max_of(bot.slippage_limit_pct, kExitSlipPct) : bot.slippage_limit_pct;
    Px limit = round_market_price(ctx, px_scale_pct(a.ref_price, slip, buy), a.symbol, buy ? core::Round::Ceil : core::Round::Floor, true,
                                  a.action);
    std::optional<Px> bound_px;
    if (a.price_bound && a.price_bound->is_positive()) {
        bound_px = round_market_price(ctx, *a.price_bound, a.symbol, buy ? core::Round::Floor : core::Round::Ceil, false, std::nullopt);
        limit = buy ? core::min_of(limit, *bound_px) : core::max_of(limit, *bound_px);
    }
    res.limit_price = limit;
    const storage::AppSettings s = ctx.settings();
    if (ctx.kill().latched() || ctx.kill().is_active(s.kill_switch)) {
        res.outcome = "kill";
        res.message = "帳號急停中";
        return res;
    }
    if (!ctx.profile().paper && !ctx.broker().is_healthy()) {
        res.outcome = "offline";
        res.message = std::string(ctx.profile().broker_zh()) + "連線異常，暫停送單";
        return res;
    }
    Shares qty = a.quantity;
    if (!buy) qty = min_shares(qty, free_etf_bot_shares(ctx, bot, a.symbol, a.comp_id));
    if (!qty.is_positive()) {
        res.quantity = Shares{};
        res.message = buy ? "股數為 0" : "無可賣股數";
        return res;
    }
    res.quantity = qty;
    if (buy && disposition_blocks_buy(ctx, a.symbol, qty)) {
        res.outcome = "disposition";
        res.message = a.symbol + " 為需預收款之處置股，暫停買進（意圖保留）";
        return res;
    }
    if (!buy && ctx.profile().tw()) {
        const ReserveResult rr = ensure_disposition_sell_reserve(ctx, a.symbol, qty);
        if (!rr.ok) {
            res.outcome = "disposition";
            res.message = a.symbol + " 處置股預收券失敗：" + rr.message;
            return res;
        }
    }
    const storage::TifType tif = default_tif(ctx);
    const auto chunks = split_etf_order(ctx, a.action, qty, limit, a.symbol, is_stop);
    Shares sent, filled;
    for (std::size_t i = 0; i < chunks.size(); ++i) {
        const Shares cq = chunks[i];
        res = LegRow{};
        res.symbol = a.symbol;
        res.action = a.action;
        res.quantity = cq;
        Px lim = limit;
        if (ctx.profile().tw() && cq.count() < Shares::kTwLot) {
            // Wave 0 P0-3: adjust marketable odd-lot leg from odd-lot book, then strictly re-clamp to price_bound
            lim = tw_odd_lot_adjusted_limit(ctx, a.action, cq, a.symbol, limit, a.ref_price);
            if (bound_px && bound_px->is_positive()) {
                lim = buy ? core::min_of(lim, *bound_px) : core::max_of(lim, *bound_px);
            }
        }
        res.limit_price = lim;
        SubmitIntent in;
        auto& o = in.draft;
        o.bot_id = bot.id;
        o.bot_name = bot.name;
        o.leg_type = a.kind;
        o.leg_index = a.index;
        o.cycle_count = bot.cycle_count;
        o.etf_basket_id = a.basket_id;
        o.custom_etf_id = bot.custom_etf_id;
        // Wave 0 P0-4: link order to comp_id so recover_stuck_processing() and find_existing_comp_order() detect it
        if (!a.comp_id.empty()) o.comp_id = a.comp_id;
        if (!a.idempotency_key.empty()) o.idempotency_key = a.idempotency_key + "|" + std::to_string(i);
        o.symbol = a.symbol;
        o.action = a.action;
        o.order_type = storage::OrderKind::Lmt;
        o.tif = tif;
        o.quantity = cq;
        o.limit_price = lim;
        o.note = a.note + (chunks.size() > 1 ? "（拆單 " + std::to_string(i + 1) + "/" + std::to_string(chunks.size()) + "）" : "");
        in.origin = !a.comp_id.empty() ? OrderOrigin::Compensation : origin_of(a.kind);
        in.lock_leg = false;  // ETF baskets derive their status from the orders (refresh_basket_status)
        in.exclude_comp_id = a.comp_id;
        in.ex.comp_ids = a.exclude_comp_ids;
        if (!a.comp_id.empty()) {
            in.ex.comp_ids.insert(a.comp_id);
            in.persist_pending = [&](const auto&) {
                if (!check_processing_compensation(ctx, a.comp_id)) throw EngineError("補償單已停止，未送出委託");
            };
        }
        const std::int64_t cycle_before = bot.cycle_count;
        SubmitOutcome out = gw.submit(std::move(in));
        events.insert(events.end(), out.events.begin(), out.events.end());
        switch (out.kind) {
            case SubmitKind::Blocked:
                res.block_code = out.block_code;
                res.outcome = outcome_of(out.block_code.value_or(BlockCode::InvalidOrder));
                res.message = out.message;
                break;
            case SubmitKind::Unknown:
                // may or may not be live at the exchange: locked for review, this constituent is never re-sent
                res.outcome = "unknown";
                res.status = "needs_review";
                res.message = "自組 ETF 機器人 " + bot.name + " 的 " + a.symbol + " 委託結果不明，已鎖定待核對且不會自動重送（" +
                              (out.message.empty() ? std::string("無回應") : out.message) + "）";
                break;
            case SubmitKind::Cancelled:
                res.sent = res.filled = out.order.filled_quantity;
                if (out.order.reject_category) {
                    res.outcome = "rejected";
                    res.reject_category = out.order.reject_category;
                }
                res.status = "cancelled";
                res.message = out.message;
                break;
            case SubmitKind::Rejected:
                res.outcome = "rejected";
                res.status = "rejected";
                res.sent = res.filled = out.order.filled_quantity;
                res.message = out.message.empty() ? "券商拒單" : out.message;
                res.reject_category = out.reject_category.value_or(market::classify_rejection(res.message));
                break;
            case SubmitKind::Submitted:
                res.sent = cq;
                res.filled = out.order.filled_quantity;
                res.status = res.filled.is_positive() ? "partially_filled" : "submitted";
                break;
            case SubmitKind::Filled: {
                res.sent = res.filled = cq;
                res.fill_price = out.order.fill_price.value_or(lim);
                res.status = "filled";
                const auto fresh = ctx.db().get_bot(bot.id);
                if (fresh && fresh->cycle_count != cycle_before) {
                    const auto evs = cancel_old_cycle_open_orders(ctx, bot.id, cycle_before);
                    events.insert(events.end(), evs.begin(), evs.end());
                }
                break;
            }
        }
        if (receipts) receipts->push_back(res);
        sent = sent + res.sent;
        filled = filled + res.filled;
        if (out.kind != SubmitKind::Submitted && out.kind != SubmitKind::Filled) break;
    }
    // Queue refills use totals and the stop reason. Basket receipts retain each exchange order.
    res.sent = sent;
    res.filled = filled;
    res.quantity = qty;
    return res;
}

std::vector<LegRow> send_etf_basket(EngineContext& ctx, OrderGateway& gw, const storage::BotConfig& bot, storage::LegType kind,
                                    std::int64_t index, const std::string& basket_id, core::Action action,
                                    const std::vector<std::pair<std::string, Shares>>& qtys, const std::map<std::string, Px>& prices,
                                    const std::string& note, const std::string& idempotency_key, std::vector<EngineEvent>& events) {
    std::vector<LegRow> rows;
    std::string stop;
    for (const auto& [sym, qty] : qtys) {
        const auto pit = prices.find(sym);
        const Px ref = pit == prices.end() ? Px{} : pit->second;
        if (!stop.empty()) {
            LegRow r;
            r.symbol = sym;
            r.action = action;
            r.quantity = qty;
            r.limit_price = ref;
            r.outcome = stop;
            r.status = "deferred";
            r.message = "券商狀態異常，暫緩送出";
            rows.push_back(std::move(r));
            continue;
        }
        LegArgs a;
        a.kind = kind;
        a.index = index;
        a.basket_id = basket_id;
        a.symbol = sym;
        a.action = action;
        a.quantity = qty;
        a.ref_price = ref;
        a.note = note;
        if (!idempotency_key.empty()) a.idempotency_key = idempotency_key + "|" + sym;
        // fresh bot (an earlier leg's synchronous fill may have changed the rows)
        const auto fresh = ctx.db().get_bot(bot.id);
        const auto before = rows.size();
        LegRow row = execute_etf_bot_leg(ctx, gw, fresh.value_or(bot), a, events, &rows);
        if (row.outcome == "unknown" || row.outcome == "offline") {
            stop = "deferred";
        } else if (row.outcome == "kill") {
            stop = "kill";
        }
        if (rows.size() == before) rows.push_back(std::move(row));  // blocked before splitting
    }
    return rows;
}

std::vector<EngineEvent> record_etf_send(EngineContext& ctx, const std::string& bot_id, storage::LegType kind, std::int64_t index,
                                         const std::vector<LegRow>& rows) {
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot) return {};
    const auto b = find_basket(*bot, kind, index);
    if (!b || !b->fired_date()) return {};
    for (auto& l : b->legs()) {
        const auto it = std::find_if(rows.rbegin(), rows.rend(), [&](const LegRow& r) { return r.symbol == l.symbol; });
        if (it == rows.rend()) continue;
        if (it->outcome == "rejected") {
            const auto cat = it->reject_category.value_or(market::classify_rejection(it->message));
            // Initial BUYs use the same broker retry policy as a dispatched gap.
            if (it->action == core::Action::Buy && it->reject_category &&
                !rejection_retry_delay(storage::QueuedCompensationOrder{}, cat)) l.halt_reason = kHaltRejectPermanent;
            if (!b->is_t3() && market::is_counting_rejection(cat)) ++l.attempts;
            l.last_error = utf8_prefix(it->message, 160);
        } else if (it->outcome == "kill") {
            l.halt_reason = kHaltKill;
        } else if (it->outcome == "cash" || it->outcome == "disposition" || it->outcome == "deferred" ||
                   it->outcome == "band_wait" || it->outcome == "t1_locked") {
            // Transient wait states never increment attempts or exhaust kMaxEtfLegAttempts
            l.last_error = utf8_prefix(it->message, 160);
        }
    }
    refresh_basket_status(ctx, *bot);
    ctx.db().save_bot(*bot, ctx.now_iso());
    ctx.touch();
    return queue_etf_gaps(ctx, bot_id);
}

EngineEvent etf_basket_event(EngineContext& ctx, const storage::BotConfig& bot, core::Action action, const std::string& reason,
                             const std::vector<LegRow>& rows, const std::string& title, bool emit, const std::string& basket_id) {
    std::map<std::string, Shares> queued;
    Json comp_ids = Json::array();
    Shares queued_shares;
    if (!basket_id.empty()) {
        for (const auto& c : ctx.db().list_compensation_orders_by_basket(basket_id)) {
            if (c.bot_id != bot.id || c.action != action || c.cycle_count != bot.cycle_count ||
                c.source != storage::CompSource::Bot || !c.is_gap_fill ||
                (c.status != core::CompStatus::Queued && c.status != core::CompStatus::Processing &&
                 c.status != core::CompStatus::RestingLimit) || storage::comp_lineage_cancelled(ctx.db(), c)) continue;
            queued[c.symbol] = queued[c.symbol] + c.quantity;
            comp_ids.push_back(c.id);
            queued_shares = queued_shares + c.quantity;
        }
    }
    std::int64_t n_filled = 0, n_sub = 0, n_review = 0, n_rej = 0, n_cancel = 0;
    Shares sent, filled;
    std::map<std::string, Shares> accepted, missing;
    std::vector<std::string> waiting, cash;
    bool any_fail = false, any_sent = false;
    Json legs = Json::array();
    for (const auto& r : rows) {
        n_filled += r.status == "filled" ? 1 : 0;
        n_sub += (r.status == "submitted" || r.status == "partially_filled" || r.status == "cancel_pending") ? 1 : 0;
        n_review += (r.status == "needs_review" || r.status == "unknown" || r.status == "pending_submit") ? 1 : 0;
        n_rej += r.status == "rejected" ? 1 : 0;
        n_cancel += r.status == "cancelled" ? 1 : 0;
        filled = filled + r.filled;
        accepted[r.symbol] = accepted[r.symbol] + r.sent;
        if (r.outcome != "unknown" && r.outcome != "cash" && r.quantity > r.sent)
            missing[r.symbol] = missing[r.symbol] + (r.quantity - r.sent);
        if (r.outcome == "cash") cash.push_back(r.symbol);
        any_fail = any_fail || r.outcome != "ok" || (r.status == "cancelled" && r.quantity > r.sent);
        any_sent = any_sent || r.sent.is_positive();
        sent = sent + r.sent;
        auto leg = leg_row_json(r);
        if (r.status == "rejected" && queued[r.symbol].is_positive()) leg["retry_queued"] = true;
        legs.push_back(std::move(leg));
    }
    const auto join = [](const std::vector<std::string>& v) {
        std::string out;
        for (std::size_t i = 0; i < v.size(); ++i) out += (i > 0 ? "、" : "") + v[i];
        return out;
    };
    std::vector<std::string> parts;
    if (!reason.empty()) parts.push_back(reason);
    if (n_cancel) parts.push_back("券商已確認撤銷 " + std::to_string(n_cancel) + " 筆委託，請核對成交明細");
    for (const auto& [sym, qty] : missing) {
        if (accepted[sym].is_positive())
            parts.push_back(sym + " 已送出 " + fmt_qty(accepted[sym]) + " 股，未送出 " + fmt_qty(qty) + " 股");
        else waiting.push_back(sym + " " + fmt_qty(qty) + " 股");
    }
    if (!waiting.empty()) parts.push_back(join(waiting) + " 未送出");
    if (!cash.empty()) parts.push_back(join(cash) + " 因可用資金不足未送出");
    if (n_review > 0) parts.emplace_back("含狀態不明委託，請核對券商 App，切勿重複下單");
    std::string msg;
    for (std::size_t i = 0; i < parts.size(); ++i) msg += (i > 0 ? "；" : "") + parts[i];
    Json p = Json::object();
    p["etf_basket"] = true;
    p["bot_id"] = bot.id;
    p["bot_name"] = bot.name;
    p["ticker"] = bot.symbol;
    p["symbol"] = bot.symbol;
    p["action"] = std::string(core::to_string(action));
    p["title"] = title;
    p["planned_count"] = rows.size();
    p["cancelled_count"] = n_cancel;
    p["filled_quantity"] = filled.count();
    p["filled_count"] = n_filled;
    p["submitted_count"] = n_sub;
    p["sent_quantity"] = sent.count();
    p["unknown_count"] = n_review;
    p["rejected_count"] = n_rej;
    p["unknown"] = n_review > 0;
    p["partial_failure"] = any_fail && any_sent;
    p["legs"] = std::move(legs);
    if (action == core::Action::Buy && queued_shares.is_positive()) {
        p["queued"] = true;
        p["queued_comp_ids"] = comp_ids;
        p["queued_shares"] = queued_shares.count();
    }
    if (action == core::Action::Buy && !any_sent && !n_review && queued_shares.is_positive()) {
        msg = std::string(n_rej ? "整籃初次送單遭券商暫時拒單" : "整籃暫時無法送出") + "，已自動排入 " + std::to_string(comp_ids.size()) +
              " 筆補償續買（共 " + std::to_string(queued_shares.count()) + " 股），券商恢復後將自動補單；如需中止可取消排隊補償單。";
        for (const auto& r : rows) if (!r.message.empty()) msg += r.symbol + "：" + r.message + "。";
    }
    p["message"] = msg;
    EngineEvent ev = make_event("etf_bot_basket_sent", std::move(p));
    if (emit) ctx.emit(ev);
    return ev;
}

}  // namespace gt::engine::etf
