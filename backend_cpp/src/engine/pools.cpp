// GridTrader route C - M4-A pool accounting (see pools.hpp).
#include "engine/pools.hpp"

#include "engine/bot_legs.hpp"
#include "engine/cash_gate.hpp"
#include "engine/fills.hpp"
#include "engine/reservations.hpp"
#include "storage/idempotency.hpp"

namespace gt::engine {

// V-P1-01 + P2-05: when local cash pools change while today's TW T=0 watch is still unconfirmed, clear the stale watch baseline
// so a pre-10:00 skimmed withdrawal or pool edit can never be mistaken for an observed T=0 bank debit.
void reset_unconfirmed_tw_t0_watch(EngineContext& ctx) {
    if (ctx.market() != core::Market::TW || ctx.db().read_only()) return;
    static constexpr const char* kT0WatchKv = "tw_t0_settlement_watch";
    static constexpr const char* kT1NextWatchKv = "tw_t1_next_settlement_watch";
    try {
        if (const auto raw = ctx.db().get_kv(kT0WatchKv)) {
            const Json w = Json::parse(*raw, nullptr, false);
            if (!w.is_object() || !w.value("debit_confirmed", false)) ctx.db().delete_kv(kT0WatchKv);
        }
        ctx.db().delete_kv(kT1NextWatchKv);
    } catch (const std::exception&) {
    }
}

Json patch_pools(EngineContext& ctx, const PoolPatch& patch) {
    storage::AccountPools p = ctx.pools();
    bool cash_edited = false;
    const auto set_money = [&](std::optional<Money> v, Money& field, bool cash) {
        if (!v) return;
        field = *v;
        cash_edited = cash_edited || cash;
    };
    set_money(patch.total_capital_usd, p.total_capital_usd, false);
    set_money(patch.broker_cash_usd, p.broker_cash_usd, true);
    set_money(patch.emergency_cash_usd, p.emergency_cash_usd, true);
    set_money(patch.skimmed_cash_pool_usd, p.skimmed_cash_pool_usd, true);
    set_money(patch.sgov_parked_usd, p.sgov_parked_usd, true);
    if (patch.core_stock_target_pct) p.core_stock_target_pct = *patch.core_stock_target_pct;
    if (patch.emergency_reserve_target_pct) p.emergency_reserve_target_pct = *patch.emergency_reserve_target_pct;
    if (patch.wide_grid_target_pct) p.wide_grid_target_pct = *patch.wide_grid_target_pct;
    std::optional<bool> confirm;
    if (patch.confirm_balance) {
        confirm = *patch.confirm_balance;
    } else if (cash_edited) {
        confirm = true;
    }
    storage::AccountPools saved;
    try {
        saved = ctx.db().save_pools(p, patch.expected_version, confirm, ctx.now_iso());
    } catch (const std::invalid_argument& e) {
        throw EngineError(e.what());  // optimistic version conflict
    }
    if (cash_edited) reset_unconfirmed_tw_t0_watch(ctx);
    invalidate_live_balance_cache(ctx);
    check_cash_block_recovery_after_pool_change(ctx);
    ctx.touch();
    Json j = pools_json(saved);
    ctx.emit(make_event("pools_updated", j));
    return j;
}

Json withdraw_skimmed_cash(EngineContext& ctx, Money amount, const std::string& destination, const std::string& idempotency_key) {
    const AccountProfile& prof = ctx.profile();
    if (!idempotency_key.empty()) {
        if (auto cached = storage::get_idempotency_result(ctx.db(), idempotency_key)) {
            if (cached->value("kind", "") != "withdraw_skimmed" || !cached->contains("result")) {
                throw EngineError("冪等鍵已被其他操作類型使用，請重新生成新的請求金鑰");
            }
            return (*cached)["result"];
        }
    }
    const Money amt = r2(amount);
    if (!amt.is_positive()) throw EngineError("提領金額必須大於 0");
    Json result;
    ctx.db().atomic([&] {
        storage::AccountPools p = ctx.pools();
        if (amt > p.skimmed_cash_pool_usd + kCent) {
            throw EngineError("欲提領 " + std::string(prof.cur()) + fmt2(amt) + " 超過目前抽水現金池餘額 " + std::string(prof.cur()) +
                              fmt2(p.skimmed_cash_pool_usd));
        }
        p.skimmed_cash_pool_usd = r2(max_money(p.skimmed_cash_pool_usd - amt, Money{}));
        if (destination == "emergency") p.emergency_cash_usd = r2(p.emergency_cash_usd + amt);
        const storage::AccountPools saved = ctx.save_pools(p);
        reset_unconfirmed_tw_t0_watch(ctx);
        storage::CashflowEntry e;
        e.id = new_id("wd-", 8);
        e.bot_id = "system";
        e.bot_name = "抽水資金提領稽核";
        e.symbol = std::string(prof.currency());
        e.tier_label = destination == "emergency" ? "抽水轉入玉山應急預備金" : "抽水現金提領匯出";
        e.gross_proceeds_usd = amt;
        e.profit_skimmed_usd = -amt;
        e.created_at = ctx.now_iso();
        ctx.db().save_ledger_entry(e);
        result = pools_json(saved);
        if (!idempotency_key.empty()) {
            Json payload = Json::object();
            payload["kind"] = "withdraw_skimmed";
            payload["result"] = result;
            storage::save_idempotency_result(ctx.db(), idempotency_key, payload, ctx.now_iso());
        }
    });
    invalidate_live_balance_cache(ctx);
    check_cash_block_recovery_after_pool_change(ctx);
    ctx.touch();
    ctx.emit(make_event("pools_updated", result));
    return result;
}

Json transfer_bot_shares_to_manual(EngineContext& ctx, const std::string& bot_id) {
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot) throw EngineError("找不到機器人");
    // M4-Fix-2 P1-23: like Python, an ETF bot's constituents move to manual positions only as part of the delete
    // (delete_bot ?transfer_shares_to_manual=true, one transaction) - a live basket bot is never left half-emptied.
    if (bot->custom_etf_id) throw EngineError("自組 ETF 機器人請改用「刪除機器人並將持股轉入手動現股」，成分股會逐檔連同成本轉入手動現股");
    if (reserved_bot_sell_shares(ctx, bot_id).is_positive()) throw EngineError("機器人仍有在途賣出委託，禁止轉移持股");
    if (!bot->total_shares.is_positive()) throw EngineError("機器人目前沒有持股可轉移");
    const Shares moved_t0 = ctx.market() == core::Market::TW
                                ? min_shares(bot->total_shares, t0_locked(ctx, T0Owner{bot_id, false, std::nullopt, bot->symbol}))
                                : Shares{};
    Json out = Json::object();
    ctx.db().atomic([&] {
        const auto existing = ctx.db().get_manual_position(bot->symbol);
        const Shares prev_sh = existing ? existing->shares : Shares{};
        const Money prev_basis = existing ? existing->total_cost_basis : Money{};
        const Px prev_avg = existing ? existing->avg_cost : Px{};
        const Shares new_sh = prev_sh + bot->total_shares;
        const Money bot_basis = bot->total_cost_basis.is_positive() ? bot->total_cost_basis : notional_2dp(bot->avg_cost, bot->total_shares);
        storage::ManualPosition np;
        np.symbol = bot->symbol;
        np.shares = new_sh;
        np.total_cost_basis = r2(prev_basis + bot_basis);
        np.avg_cost = per_share_2dp(core::notional(prev_avg, prev_sh) + core::notional(bot->avg_cost, bot->total_shares),
                                    std::max<std::int64_t>(new_sh.count(), 1));
        np.realized_pnl_usd = existing ? existing->realized_pnl_usd : Money{};
        ctx.db().save_manual_position(np, ctx.now_iso());
        // V-P1-01: preserve today's TW T+0 lock on shares transferred into manual_positions
        record_manual_t0_transfer_lock(ctx, bot->symbol, moved_t0);
        out["symbol"] = bot->symbol;
        out["transferred_shares"] = bot->total_shares.count();
        out["manual_shares"] = new_sh.count();
        bot->total_shares = Shares{};
        bot->total_cost_basis = Money{};
        bot->avg_cost = Px{};
        if (bot->classic_grid) {
            for (auto& lv : bot->classic_grid->levels) {
                lv.holding_shares = Shares{};
                lv.entry_price = Px{};
                lv.entry_fee_usd = Money{};
                lv.active_buy_order_id.reset();
                lv.active_sell_order_id.reset();
            }
            bot->classic_grid->exit_active = false;
            bot->classic_grid->exit_reason.clear();
        }
        refresh_tp_tiers(ctx, *bot, true);
        if (core::can_transition(bot->status, core::BotStatus::Monitoring) && !bot->is_paused) bot->status = core::BotStatus::Monitoring;
        ctx.db().save_bot(*bot, ctx.now_iso());
    });
    ctx.touch();
    ctx.emit(make_event("pool_transfer", out));
    return out;
}

Json transfer_manual_shares_to_bot(EngineContext& ctx, const std::string& bot_id, Shares shares) {
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot) throw EngineError("找不到機器人");
    if (bot->custom_etf_id) throw EngineError("自組 ETF 機器人不支援直接轉入手動現股");
    if (bot->strategy_type == storage::StrategyType::ClassicGrid) {
        throw EngineError("普通網格（Classic Grid）不支援直接轉入手動現股，以免破壞格位對應與套利損益計算");
    }
    if (!shares.is_positive()) throw EngineError("轉移股數必須大於 0");
    const Shares free = free_manual_sell_shares(ctx, bot->symbol);
    if (shares > free) {
        throw EngineError("手動可轉移股數不足（欲轉 " + std::to_string(shares.count()) + " 股，扣除在途委託後僅 " + std::to_string(free.count()) + " 股）");
    }
    Json out = Json::object();
    ctx.db().atomic([&] {
        auto pos = ctx.db().get_manual_position(bot->symbol);
        if (!pos) throw EngineError("找不到手動現股部位");
        const Money moved_basis = (pos->total_cost_basis.is_positive() && pos->shares.is_positive())
                                      ? mul_frac_2dp(pos->total_cost_basis, shares.count(), pos->shares.count())
                                      : notional_2dp(pos->avg_cost, shares);
        const Shares new_bot = bot->total_shares + shares;
        bot->avg_cost = per_share_2dp(core::notional(bot->avg_cost, bot->total_shares) + core::notional(pos->avg_cost, shares),
                                      new_bot.count());
        bot->total_cost_basis = r2(bot->total_cost_basis + moved_basis);
        bot->total_shares = new_bot;
        if (!bot->is_paused && core::can_transition(bot->status, derive_active_bot_status(*bot))) bot->status = derive_active_bot_status(*bot);
        if (bot->strategy_type == storage::StrategyType::WideGrid) refresh_tp_tiers(ctx, *bot);
        ctx.db().save_bot(*bot, ctx.now_iso());
        const Shares left = pos->shares - shares;
        if (!left.is_positive()) {
            ctx.db().delete_manual_position(bot->symbol);
        } else {
            pos->shares = left;
            pos->total_cost_basis = r2(max_money(pos->total_cost_basis - moved_basis, Money{}));
            ctx.db().save_manual_position(*pos, ctx.now_iso());
        }
        out["symbol"] = bot->symbol;
        out["transferred_shares"] = shares.count();
        out["bot_shares"] = new_bot.count();
    });
    ctx.touch();
    ctx.emit(make_event("pool_transfer", out));
    return out;
}

}  // namespace gt::engine
