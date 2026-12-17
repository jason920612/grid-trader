// GridTrader route C - M4-A pool accounting (see pools.hpp).
#include "engine/pools.hpp"

#include "core/text.hpp"
#include "engine/bot_legs.hpp"
#include "engine/cash_gate.hpp"
#include "engine/fills.hpp"
#include "engine/reservations.hpp"
#include "engine/tentative_price.hpp"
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
    // R7-11: check pending price/deals finalization on BOTH source bot AND destination manual position!
    assert_no_pending_price_finalization(ctx, bot_id, {}, false, "機器人");
    assert_no_pending_price_finalization(ctx, std::nullopt, bot->symbol, false, "目標手動現股 " + bot->symbol + " ");
    if (!bot->total_shares.is_positive()) throw EngineError("機器人目前沒有持股可轉移");
    const Shares moved_t0 = ctx.market() == core::Market::TW
                                ? min_shares(bot->total_shares, t0_locked(ctx, T0Owner{bot_id, false, std::nullopt, bot->symbol}))
                                : Shares{};
    Json out = Json::object();
    ctx.db().atomic([&] {
        const auto existing = ctx.db().get_manual_position(bot->symbol);
        const Shares prev_sh = existing ? existing->shares : Shares{};
        const Money prev_basis = existing ? existing->total_cost_basis : Money{};
        const Shares new_sh = prev_sh + bot->total_shares;
        const Money bot_basis = bot->total_cost_basis.is_positive() ? bot->total_cost_basis : notional_2dp(bot->avg_cost, bot->total_shares);
        storage::ManualPosition np;
        np.symbol = bot->symbol;
        np.shares = new_sh;
        np.total_cost_basis = r2(prev_basis + bot_basis);
        const Money combined_gross = r2((existing ? held_gross(*existing) : Money{}) + held_gross(*bot));
        np.pure_cost = combined_gross;
        np.avg_cost = per_share_2dp(combined_gross, new_sh.count());
        np.realized_pnl_usd = existing ? existing->realized_pnl_usd : Money{};
        ctx.db().save_manual_position(np, ctx.now_iso());
        // R12-11: persist reconstructible opening-share & cost-basis checkpoint for dual HalfEven buy replay!
        record_manual_transfer_checkpoint(ctx, bot->symbol, np.shares, np.total_cost_basis, combined_gross);
        // V-P1-01: preserve today's TW T+0 lock on shares transferred into manual_positions
        record_manual_t0_transfer_lock(ctx, bot->symbol, moved_t0);
        out["symbol"] = bot->symbol;
        out["transferred_shares"] = bot->total_shares.count();
        out["manual_shares"] = new_sh.count();
        bot->total_shares = Shares{};
        bot->total_cost_basis = Money{};
        bot->pure_cost.reset();
        bot->avg_cost = Px{};
        record_bot_transfer_checkpoint(ctx, bot->id, bot->cycle_count, Shares{}, Money{}, Money{});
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
            ctx.db().delete_kv("cg_lv_basis:" + bot->id);
            ctx.db().delete_kv("cg_edit_ckpt:" + bot->id);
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
    // R7-11: check pending price/deals finalization on BOTH source manual position AND destination bot!
    assert_no_pending_price_finalization(ctx, std::nullopt, bot->symbol, false, "手動現股 " + bot->symbol + " ");
    assert_no_pending_price_finalization(ctx, bot_id, {}, false, "目標機器人");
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
        const Money source = held_gross(*pos);
        const Money moved = mul_frac_2dp(source, shares.count(), pos->shares.count());
        const Money combined_gross = r2(held_gross(*bot) + moved);
        bot->pure_cost = combined_gross;
        bot->avg_cost = per_share_2dp(combined_gross, new_bot.count());
        bot->total_cost_basis = r2(bot->total_cost_basis + moved_basis);
        bot->total_shares = new_bot;
        if (!bot->is_paused && core::can_transition(bot->status, derive_active_bot_status(*bot))) bot->status = derive_active_bot_status(*bot);
        if (bot->strategy_type == storage::StrategyType::WideGrid) refresh_tp_tiers(ctx, *bot);
        ctx.db().save_bot(*bot, ctx.now_iso());
        record_bot_transfer_checkpoint(ctx, bot->id, bot->cycle_count, bot->total_shares, bot->total_cost_basis, combined_gross);
        const Shares left = pos->shares - shares;
        if (!left.is_positive()) {
            ctx.db().delete_manual_position(bot->symbol);
            record_manual_transfer_checkpoint(ctx, bot->symbol, Shares{}, Money{}, Money{});
        } else {
            pos->shares = left;
            pos->pure_cost = r2(source - moved);
            pos->avg_cost = per_share_2dp(*pos->pure_cost, left.count());
            pos->total_cost_basis = r2(max_money(pos->total_cost_basis - moved_basis, Money{}));
            ctx.db().save_manual_position(*pos, ctx.now_iso());
            record_manual_transfer_checkpoint(ctx, bot->symbol, pos->shares, pos->total_cost_basis, *pos->pure_cost);
        }
        out["symbol"] = bot->symbol;
        out["transferred_shares"] = shares.count();
        out["bot_shares"] = new_bot.count();
    });
    ctx.touch();
    ctx.emit(make_event("pool_transfer", out));
    return out;
}

namespace {
void write_transfer_checkpoint(EngineContext& ctx, const std::string& key, Shares shares, Money basis, Money gross) {
    basis = r2(basis);
    gross = r2(gross);
    // A displayed two-decimal average may round up. Never manufacture a negative fee.
    if (gross > basis && gross - basis <= Money::from_raw(core::checked_mul(shares.count(), 50))) gross = basis;
    if (gross.is_negative() || gross > basis || (shares.is_positive() && !gross.is_positive())) {
        throw EngineError("持股本金與含費成本不符，已中止轉移。請核對原始成交價及手續費。");
    }
    Json j{{"after_rowid", ctx.db().max_order_fill_rowid()}, {"shares", shares.count()},
           {"basis_raw", basis.raw()}, {"gross_raw", gross.raw()}, {"fee_raw", (basis - gross).raw()},
           {"basis", money_json(basis)}};
    ctx.db().set_kv(key, j.dump(), ctx.now_iso());
}
}  // namespace

void record_manual_transfer_checkpoint(EngineContext& ctx, const std::string& symbol, Shares post_shares, Money post_basis,
                                       Money post_gross) {
    const std::string sym = core::text::ascii_upper(core::text::py_strip(symbol));
    if (!sym.empty()) write_transfer_checkpoint(ctx, "manual_transfer_ckpt:" + sym, post_shares, post_basis, post_gross);
}

void record_bot_transfer_checkpoint(EngineContext& ctx, const std::string& bot_id, std::int64_t cycle_count,
                                    Shares post_shares, Money post_basis, Money post_gross) {
    if (!bot_id.empty()) write_transfer_checkpoint(ctx, "bot_transfer_ckpt:" + bot_id + ":" + std::to_string(cycle_count),
                                                    post_shares, post_basis, post_gross);
}

std::optional<OwnerTransferStart> apply_owner_transfer_checkpoint(
    EngineContext& ctx, const storage::OrderRecord& order, storage::LedgerDb::OwnerFillScope scope,
    std::vector<storage::LedgerDb::OwnerFillChronRow>& fills) {
    std::string key;
    if (scope == storage::LedgerDb::OwnerFillScope::ManualSpot) {
        key = "manual_transfer_ckpt:" + core::text::ascii_upper(core::text::py_strip(order.symbol));
    } else if (scope == storage::LedgerDb::OwnerFillScope::RegularBot && order.bot_id && !order.bot_id->empty()) {
        key = "bot_transfer_ckpt:" + *order.bot_id + ":" + std::to_string(order.cycle_count.value_or(0));
    } else {
        return std::nullopt;
    }
    const auto raw = ctx.db().get_kv(key);
    if (!raw) return std::nullopt;
    const OwnerTransferStart invalid{0, Money{}, Money{}, false};
    const Json j = Json::parse(*raw, nullptr, false);
    if (!j.is_object()) return invalid;
    for (const auto* k : {"after_rowid", "shares", "basis_raw"}) {
        if (!j.contains(k) || !j[k].is_number_integer() || j[k].get<std::int64_t>() < 0) return invalid;
    }
    const auto after_rowid = j["after_rowid"].get<std::int64_t>();
    const auto ckpt_shares = j["shares"].get<std::int64_t>();
    const auto basis = Money::from_raw(j["basis_raw"].get<std::int64_t>());
    Money gross, fee;
    // A basis-only legacy checkpoint proves zero fees only for an empty position.
    if (j.contains("gross_raw")) {
        if (!j["gross_raw"].is_number_integer()) return invalid;
        gross = Money::from_raw(j["gross_raw"].get<std::int64_t>());
    }
    if (j.contains("fee_raw")) {
        if (!j["fee_raw"].is_number_integer()) return invalid;
        fee = Money::from_raw(j["fee_raw"].get<std::int64_t>());
    }
    if (gross.is_negative() || fee.is_negative() || gross > basis || basis - gross != fee ||
        (ckpt_shares > 0) != gross.is_positive() || (ckpt_shares == 0 && !basis.is_zero()) ||
        basis != r2(basis)) return invalid;

    bool has_order_fill = false;
    for (const auto& f : fills) {
        if (f.order_id == order.id && f.action == "BUY" && f.delta_qty.is_positive()) {
            has_order_fill = true;
            if (f.rowid <= after_rowid) return invalid;
        }
    }
    if (!has_order_fill) return std::nullopt;
    std::vector<storage::LedgerDb::OwnerFillChronRow> filtered;
    filtered.reserve(fills.size());
    for (auto& f : fills) {
        if (f.rowid > after_rowid) filtered.push_back(std::move(f));
    }
    fills = std::move(filtered);
    return OwnerTransferStart{ckpt_shares, gross, fee};
}

bool feasible_fill_suffix(const storage::OrderRecord& order, std::int64_t qty, Money cumulative, Money booked) {
    if (qty <= 0 || !cumulative.is_positive() || !booked.is_positive()) return false;
    const Px px = per_share_4dp(cumulative, qty);
    if (!px.is_positive()) return false;
    if (order.order_type != storage::OrderKind::Lmt || !order.limit_price.is_positive()) return true;
    // Compare at native price precision. The difference of two cent-rounded principals
    // may differ from the exact residual by at most one cent (two half-cent errors).
    const auto limit = notional_4dp(order.limit_price, Shares::of(qty));
    if (order.action == core::Action::Buy)
        return cumulative <= limit && px <= order.limit_price && (booked <= limit || booked - limit <= kCent);
    return cumulative >= limit && px >= order.limit_price && (booked >= limit || limit - booked <= kCent);
}

namespace {

struct ConfirmedPrefixTotals {
    std::int64_t got_qty{0};
    std::size_t split_idx{0};
    Money gross;
    Money fee;
    Money cum;
};

std::optional<ConfirmedPrefixTotals> load_confirmed_prefix_totals(
    EngineContext& ctx, const storage::OrderRecord& order, const std::vector<storage::OrderFill>& rows,
    std::int64_t pref_qty, bool require_full_rows) {
    ConfirmedPrefixTotals out;
    std::int64_t total_q = 0;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto& r = rows[i];
        if (!r.delta_qty.is_positive()) return std::nullopt;
        total_q = core::checked_add(total_q, r.delta_qty.count());
        if (r.cum_filled_qty.count() != total_q) return std::nullopt;
        if (out.got_qty < pref_qty && total_q <= pref_qty) {
            out.got_qty = core::checked_add(out.got_qty, r.delta_qty.count());
            out.gross = r2(out.gross + r2(r.notional_usd));
            out.fee = r2(out.fee + r2(r.fee_usd));
            const Money row_4dp = notional_4dp(r.fill_price, r.delta_qty);
            const Money row_r2 = r2(r.notional_usd);
            out.cum = out.cum + (abs_money(row_4dp - row_r2) > Money::from_raw(50) ? row_r2 : row_4dp);
            out.split_idx = i + 1;
        }
    }
    if (out.got_qty != pref_qty || (require_full_rows && total_q != order.filled_quantity.count())) return std::nullopt;
    if (const auto cum_kv = ctx.db().get_kv("confirmed_fill_prefix_cum:" + order.id)) {
        try {
            std::size_t pos = 0;
            const std::int64_t raw = std::stoll(*cum_kv, &pos);
            if (pos != cum_kv->size() || raw <= 0) return std::nullopt;
            out.cum = Money::from_raw(raw);
        } catch (const std::exception&) {
            return std::nullopt;
        }
    }
    return out;
}

}  // namespace

bool build_confirmed_prefix_overrides(EngineContext& ctx, const storage::OrderRecord& order,
                                      const std::vector<storage::OrderFill>& pre_rows, Money target_cum,
                                      Money target_gross, Money eff_fee,
                                      std::vector<std::pair<Px, Money>>& out_chunk_ov,
                                      std::vector<Money>& out_fee_ov) {
    out_chunk_ov.clear();
    out_fee_ov.clear();
    const auto pref_kv = ctx.db().get_kv("confirmed_fill_prefix:" + order.id);
    if (!pref_kv) return true;
    if (pref_kv->empty() || pre_rows.empty()) return false;
    std::int64_t pref_qty = 0;
    try {
        std::size_t pos = 0;
        pref_qty = std::stoll(*pref_kv, &pos);
        if (pos != pref_kv->size() || pref_qty <= 0) return false;
    } catch (const std::exception&) {
        return false;
    }
    const auto pref = load_confirmed_prefix_totals(ctx, order, pre_rows, pref_qty, true);
    if (!pref) return false;
    const std::int64_t total_q = order.filled_quantity.count();
    const std::size_t split_idx = pref->split_idx;
    const Money confirmed_gross = pref->gross, confirmed_fee = pref->fee, confirmed_cum = pref->cum;
    const Money tot_g = r2(target_gross);
    const Money tot_f = r2(eff_fee);
    const std::int64_t suf_qty = total_q - pref_qty;
    out_chunk_ov.reserve(pre_rows.size());
    if (suf_qty <= 0) {
        if (tot_g != confirmed_gross) return false;
        for (const auto& r : pre_rows) out_chunk_ov.emplace_back(r.fill_price, r2(r.notional_usd));
        if (tot_f == confirmed_fee) {
            for (const auto& r : pre_rows) out_fee_ov.push_back(r2(r.fee_usd));
        }
        return true;
    }
    const Money suf_gross = r2(tot_g - confirmed_gross);
    const Money suf_cum = target_cum - confirmed_cum;
    if (!feasible_fill_suffix(order, suf_qty, suf_cum, suf_gross)) return false;
    const Px suf_px = per_share_4dp(suf_cum, suf_qty);
    for (std::size_t i = 0; i < split_idx; ++i) {
        out_chunk_ov.emplace_back(pre_rows[i].fill_price, r2(pre_rows[i].notional_usd));
    }
    std::int64_t suf_cum_q = 0;
    Money suf_booked_g;
    for (std::size_t i = split_idx; i < pre_rows.size(); ++i) {
        suf_cum_q = core::checked_add(suf_cum_q, pre_rows[i].delta_qty.count());
        const Money tgt = (i + 1 == pre_rows.size()) ? suf_gross : mul_frac_2dp(suf_gross, suf_cum_q, suf_qty);
        const Money part = r2(tgt - suf_booked_g);
        if (!part.is_positive()) return false;
        suf_booked_g = tgt;
        out_chunk_ov.emplace_back(suf_px, part);
    }
    if (tot_f >= confirmed_fee) {
        out_fee_ov.reserve(pre_rows.size());
        for (std::size_t i = 0; i < split_idx; ++i) out_fee_ov.push_back(r2(pre_rows[i].fee_usd));
        const Money suf_fee = r2(tot_f - confirmed_fee);
        std::int64_t sf_cum_q = 0;
        Money sf_booked;
        for (std::size_t i = split_idx; i < pre_rows.size(); ++i) {
            sf_cum_q = core::checked_add(sf_cum_q, pre_rows[i].delta_qty.count());
            const Money tgt = (i + 1 == pre_rows.size()) ? suf_fee : mul_frac_2dp(suf_fee, sf_cum_q, suf_qty);
            const Money part = r2(tgt - sf_booked);
            sf_booked = tgt;
            out_fee_ov.push_back(part);
        }
    }
    return true;
}

bool compute_prefix_aware_prev_targets(EngineContext& ctx, const storage::OrderRecord& order, Shares new_filled,
                                       Money new_total_cum, Money new_total_gross,
                                       std::optional<Money>& prev_cum, std::optional<Money>& prev_gross) {
    const Shares prev_filled = order.filled_quantity;
    if (!prev_filled.is_positive() || new_filled <= prev_filled) return true;
    const auto pref_kv = ctx.db().get_kv("confirmed_fill_prefix:" + order.id);
    if (!pref_kv) return true;
    std::int64_t pref_qty = 0;
    try {
        std::size_t pos = 0;
        pref_qty = std::stoll(*pref_kv, &pos);
        if (pos != pref_kv->size() || pref_qty <= 0 || pref_qty >= prev_filled.count()) return false;
    } catch (const std::exception&) {
        return false;
    }
    const auto pre_rows = ctx.db().list_order_fills(order.id);
    const auto pref = load_confirmed_prefix_totals(ctx, order, pre_rows, pref_qty, false);
    if (!pref) return false;
    const Money confirmed_gross = pref->gross, confirmed_cum = pref->cum;
    const Money tot_suf_g = r2(r2(new_total_gross) - confirmed_gross);
    const auto tot_suf_c = new_total_cum - confirmed_cum;
    const auto tot_suf_q = new_filled.count() - pref_qty;
    if (!feasible_fill_suffix(order, tot_suf_q, tot_suf_c, tot_suf_g)) return false;
    const std::int64_t prev_suf_q = prev_filled.count() - pref_qty;
    const Money prev_suf_g = mul_frac_2dp(tot_suf_g, prev_suf_q, tot_suf_q);
    prev_gross = r2(confirmed_gross + prev_suf_g);
    prev_cum = confirmed_cum + Money::from_raw(core::mul_div_or_throw(tot_suf_c.raw(), prev_suf_q, tot_suf_q, core::Round::HalfEven));
    return true;
}

}  // namespace gt::engine
