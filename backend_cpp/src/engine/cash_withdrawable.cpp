// GridTrader route C - safe withdrawable bank cash & strictly-downward cash deficit acknowledgment (see cash_sync.hpp).
#include "engine/cash_sync.hpp"
#include "engine/resting_sync.hpp"
#include "broker/broker_message.hpp"

#include "core/civil_time.hpp"
#include "core/log.hpp"
#include "core/text.hpp"
#include "engine/cash_gate.hpp"
#include "engine/classic_grid.hpp"
#include "engine/order_sync.hpp"
#include "engine/reconcile.hpp"
#include "engine/reservations.hpp"
#include "engine/settlement_fallback.hpp"
#include "storage/idempotency.hpp"

#include <cassert>
#include <map>
#include <set>

namespace gt::engine {
namespace {

Money tolerance_of(const storage::AppSettings& s) { return max_money(s.cash_reconcile_tolerance_usd, kCent); }

bool is_forbidden_format_cp(std::uint32_t cp) noexcept {
    if (cp >= 0x80U && cp <= 0x9FU) return true;      // C1 controls
    if (cp >= 0x200BU && cp <= 0x200FU) return true;  // ZWSP/ZWNJ/ZWJ/LRM/RLM
    if (cp >= 0x202AU && cp <= 0x202EU) return true;  // bidi embedding / overrides (RLO/LRO)
    if (cp >= 0x2060U && cp <= 0x206FU) return true;  // word joiner & bidi isolates
    return cp == 0xFEFFU;                             // BOM / ZWNBSP
}

std::string validate_deficit_reason(const std::string& raw) {
    const std::string s(core::text::py_strip(raw));
    if (s.empty()) throw EngineError("請填寫資金短少原因（例如：轉出資金）");
    std::size_t cp = 0;
    for (std::size_t i = 0; i < s.size();) {
        const auto b0 = static_cast<unsigned char>(s[i]);
        if (b0 < 0x20U || b0 == 0x7FU) throw EngineError("資金短少原因不可包含換行或控制字元");
        std::uint32_t code = 0;
        std::size_t len = 1;
        if (b0 < 0x80U) { code = b0; }
        else if (b0 >= 0xC2U && b0 <= 0xDFU) { len = 2; code = b0 & 0x1FU; }
        else if (b0 >= 0xE0U && b0 <= 0xEFU) { len = 3; code = b0 & 0x0FU; }
        else if (b0 >= 0xF0U && b0 <= 0xF4U) { len = 4; code = b0 & 0x07U; }
        else { throw EngineError("資金短少原因包含無效的 UTF-8 字元"); }
        if (i + len > s.size()) throw EngineError("資金短少原因包含無效的 UTF-8 字元");
        for (std::size_t j = 1; j < len; ++j) {
            const auto bx = static_cast<unsigned char>(s[i + j]);
            if ((bx & 0xC0U) != 0x80U) throw EngineError("資金短少原因包含無效的 UTF-8 字元");
            code = (code << 6U) | (bx & 0x3FU);
        }
        if ((len == 3 && (code < 0x800U || (code >= 0xD800U && code <= 0xDFFFU))) ||
            (len == 4 && (code < 0x10000U || code > 0x10FFFFU))) {
            throw EngineError("資金短少原因包含無效的 UTF-8 字元");
        }
        if (is_forbidden_format_cp(code)) throw EngineError("資金短少原因不可包含隱形控制或雙向文字覆寫字元");
        i += len;
        ++cp;
        if (cp > 120) throw EngineError("資金短少原因不可超過 120 字");
    }
    return s;
}

bool has_in_flight_buy_activity(EngineContext& ctx, std::string& reason_out, bool allow_safe_buy, bool prefunded) {
    const auto open_s = ctx.db().list_open_orders_safe();
    if (!open_s.corrupt.empty()) {
        reason_out = "偵測到 " + std::to_string(open_s.corrupt.size()) + " 筆委託帳本異常列，無法確認在途買進狀態，已拒絕登記資金短少";
        return true;
    }
    std::size_t open_buys = 0;
    for (const auto& o : open_s.valid) {
        if (o.action == core::Action::Buy && (!allow_safe_buy || !is_tw_resting_order_safe(ctx, o))) ++open_buys;
    }
    if (open_buys > 0) {
        reason_out = "尚有 " + std::to_string(open_buys) +
                     " 筆在途買進委託，請先撤單或待成交回報同步完成後再登記資金短少，以免成交重複扣款";
        return true;
    }
    const auto proc_s = ctx.db().list_compensation_orders_safe(std::string("processing"));
    if (!proc_s.corrupt.empty()) {
        reason_out = "偵測到異常補償單資料列，已拒絕登記資金短少";
        return true;
    }
    for (const auto& c : proc_s.valid) {
        // V-P1-02: ANY Processing buy comp is actively in flight and MUST unconditionally block deficit acknowledgment.
        if (c.action == core::Action::Buy) {
            reason_out = "尚有正在送出中的買進補償委託，請稍候送單狀態確認後再登記資金短少";
            return true;
        }
    }
    const auto bots_safe = ctx.db().list_bots_safe();
    if (!bots_safe.corrupt.empty()) {
        reason_out = "偵測到 " + std::to_string(bots_safe.corrupt.size()) +
                     " 筆機器人帳本異常列，無法確認在途買進分批狀態，已拒絕登記資金短少";
        return true;
    }
    for (const auto& b : bots_safe.valid) {
        for (const auto& tr : b.tranches) {
            if (tr.status == core::TrancheStatus::Staged || tr.status == core::TrancheStatus::CancelPending ||
                tr.status == core::TrancheStatus::Unknown ||
                (!allow_safe_buy && tr.status == core::TrancheStatus::Submitted)) {
                reason_out = "機器人尚有在途買進分批委託，請先確認委託狀態完成後再登記資金短少";
                return true;
            }
        }
    }
    std::string ps_detail;
    if (has_blocking_post_snap(ctx, !prefunded && allow_safe_buy, open_s.valid, &ps_detail)) {
        reason_out = ps_detail;
        return true;
    }
    return false;
}

broker::BrokerAccountBalance fetch_and_recheck_balance(EngineContext& ctx, std::uint64_t& out_gen,
                                                       const char* sync_err_msg, const std::string& no_bal_msg) {
    bool sync_had_err = false;
    try {
        (void)sync_broker_orders(ctx, false, true, &sync_had_err);
    } catch (const std::exception&) {
        sync_had_err = true;
    }
    if (sync_had_err) throw EngineError(sync_err_msg);
    out_gen = ctx.balance().gen;
    const auto bal = ctx.broker().get_account_balance();
    if (!bal) throw EngineError(no_bal_msg);
    std::string recheck_err;
    if (!recheck_tw_resting_orders_after_balance(ctx, *bal, out_gen, &recheck_err)) throw EngineError(recheck_err);
    return *bal;
}

}  // namespace

Json apply_broker_cash_sync(EngineContext& ctx, bool confirm_tw_t0_settled) {
    if (ctx.profile().simulated_cash) throw EngineError("模擬帳號沒有真實銀行餘額，請直接在錢包手動調整模擬資金");
    // V-P1-02: enforce is_healthy() + recovery_complete() + fresh sync_broker_orders before overwriting local cash!
    if (!ctx.broker().is_healthy()) {
        const std::string m = broker::broker_error_message(ctx.broker().get_status().message);
        throw EngineError("券商尚未連線或處於降級／補同步狀態（" + (m.empty() ? std::string("請稍後重試") : m) +
                          "），禁止覆寫交割戶餘額以防遲來成交雙重記帳");
    }
    if (!ctx.recovery_complete()) throw EngineError("啟動復原尚未完成，禁止此時覆寫交割戶餘額");
    std::uint64_t gen = 0;
    const auto bal = fetch_and_recheck_balance(
        ctx, gen, "券商委託回報同步異常，禁止此時覆寫交割戶餘額以防遲來成交雙重記帳",
        "目前券商模式未回傳實盤 " + std::string(ctx.profile().currency()) + " 餘額，無法自動套用");
    return apply_verified_balance_sync(ctx, bal, std::nullopt, false, false, confirm_tw_t0_settled);
}

Json sync_broker_balance_to_pools(EngineContext& ctx, bool confirm_tw_t0_settled) {
    const AccountProfile& prof = ctx.profile();
    if (prof.paper) throw EngineError("紙上模擬帳號沒有外部券商銀行餘額，請直接手動調整資金池");
    if (!core::is_live(ctx.account())) {
        throw EngineError(std::string("永豐模擬環境不提供真實銀行交割戶餘額，請直接在錢包手動調整模擬資金；真實銀行現金請切換至「") +
                          (prof.tw() ? "永豐台股實盤" : "永豐美股實盤") + "」讀取");
    }
    if (!ctx.broker().is_healthy()) {
        const std::string m = broker::broker_error_message(ctx.broker().get_status().message);
        throw EngineError("券商尚未連線（" + (m.empty() ? std::string("請先檢查 API Key 與 CA 憑證設定") : m) + "），無法讀取銀行交割戶餘額");
    }
    if (!ctx.recovery_complete()) throw EngineError("啟動復原尚未完成，禁止此時同步銀行交割戶餘額");
    std::uint64_t gen = 0;
    const auto bal = fetch_and_recheck_balance(
        ctx, gen, "券商委託回報同步異常，禁止此時同步銀行交割戶餘額以防遲來成交雙重記帳",
        "永豐 API 目前未回傳 " + std::string(prof.currency()) + " 銀行交割戶餘額，請確認帳戶權限或稍後重試");
    return apply_verified_balance_sync(ctx, bal, gen, true, true, confirm_tw_t0_settled);
}

Json compute_safe_withdrawable(EngineContext& ctx, bool force_refresh) {
    const AccountProfile& prof = ctx.profile();
    const storage::AppSettings s = ctx.settings();
    const storage::AccountPools pools = ctx.pools();
    const bool is_live = !prof.paper && !prof.simulated_cash;
    BuyReservations res = buy_reservations(ctx, s, {}, true);
    const auto open_orders = ctx.db().list_open_orders();
    const auto needs_review = ctx.db().list_needs_review_orders();
    const auto bots_safe = ctx.db().list_bots_safe();
    bool reserve_corrupt = !bots_safe.corrupt.empty();
    Money bot_reserve;
    if (!reserve_corrupt) {
        try {
            bot_reserve = active_bots_waiting_reserve(ctx, s);
        } catch (const std::exception&) {
            reserve_corrupt = true;
        }
    }
    const Money skimmed = r2(max_money(pools.skimmed_cash_pool_usd, Money{}));
    const Money local_broker = r2(pools.broker_cash_usd);
    const Money local_expected = r2(local_broker + skimmed);

    Json out = Json::object();
    out["currency"] = std::string(prof.currency());
    out["is_live"] = is_live;
    out["broker_verified"] = false;
    out["balance_source"] = is_live ? "unavailable" : (prof.paper ? "paper" : "simulated");
    out["safe_withdrawable_usd"] = money_json(Money{});
    out["safe_after_bots_usd"] = money_json(Money{});
    out["broker_available_cash_usd"] = nullptr;
    out["broker_total_cash_usd"] = nullptr;
    out["effective_broker_cash_usd"] = nullptr;
    out["pending_payable_usd"] = money_json(Money{});
    out["pending_receivable_usd"] = money_json(Money{});
    out["buy_reservations_usd"] = money_json(res.all);
    out["active_bots_reserve_usd"] = money_json(bot_reserve);
    out["skimmed_cash_pool_usd"] = money_json(skimmed);
    out["local_broker_cash_usd"] = money_json(local_broker);
    out["local_expected_broker_usd"] = money_json(local_expected);
    out["cash_diff_usd"] = nullptr;
    out["buy_settlements_prefunded"] = false;
    out["open_orders_count"] = open_orders.size();
    out["needs_review_count"] = needs_review.size();
    out["unpriced_buys_count"] = res.unpriced_buys;
    out["note"] = "";

    const auto fail_closed = [&](const std::string& note) {
        out["broker_verified"] = false;
        out["safe_withdrawable_usd"] = money_json(Money{});
        out["safe_after_bots_usd"] = money_json(Money{});
        out["note"] = note;
        return out;
    };
    if (reserve_corrupt) return fail_closed("偵測到異常機器人或委託帳本紀錄，請先核對後再轉出資金");
    if (!needs_review.empty()) {
        return fail_closed("尚有 " + std::to_string(needs_review.size()) + " 筆待核對委託，請先確認成交狀態再轉出資金");
    }
    if (res.unpriced_buys > 0) {
        return fail_closed("尚有 " + std::to_string(res.unpriced_buys) + " 筆無法確認價格的在途市價買單，暫不建議轉出資金");
    }

    if (!is_live) {
        const Money safe_w = r2(max_money(local_expected - res.all, Money{}));
        out["broker_verified"] = true;
        out["safe_withdrawable_usd"] = money_json(safe_w);
        out["safe_after_bots_usd"] = money_json(r2(max_money(safe_w - bot_reserve, Money{})));
        out["cash_diff_usd"] = money_json(Money{});
        out["note"] = "模擬帳號以本機資金池扣除在途買單圈存計算";
        return out;
    }

    // D01-P1-02 + D01-P3-1: run read_only=false on this serialized strand so fresh snapshots can absorb post_snap;
    // user-initiated force_refresh (?refresh=1) bypasses the 10 s internal throttle and fail cache.
    auto [bal, src] = live_balance_cached(ctx, force_refresh, false, !force_refresh, !force_refresh);
    out["balance_source"] = src;
    if (!bal) {
        if (prof.tw() && !s.strict_live_balance_check) {
            const auto gap = tw_local_fee_gap(ctx, s);
            out["balance_source"] = "local_only";
            out["local_free_cash_usd"] = money_json(max_money(local_broker - res.all - gap, Money{}));
            out["unabsorbed_fee_usd"] = money_json(gap);
        }
        return fail_closed("目前無法即時驗證券商交割戶餘額，暫不顯示可安全轉出金額以防違約交割");
    }
    // P2-08 + P2: never certify withdrawable cash while startup recovery is incomplete or broker link is unhealthy!
    if (!ctx.recovery_complete() || !ctx.broker().is_healthy()) {
        return fail_closed("券商連線或啟動對帳尚未就緒，暫不顯示可安全轉出金額，待連線與對帳恢復後將自動更新");
    }
    if (bal->available_cash.is_negative() || (bal->total_cash && bal->total_cash->is_negative())) {
        return fail_closed("券商回傳之交割戶餘額數值異常，暫不顯示可安全轉出金額");
    }
    if (local_broker.is_negative() || local_expected.is_negative()) {
        return fail_closed("本機帳本現金池呈現透支（負數），為防違約交割暫不顯示可安全轉出金額");
    }
    const Money raw_avail = r2(bal->available_cash);
    out["broker_available_cash_usd"] = money_json(raw_avail);
    if (bal->total_cash) out["broker_total_cash_usd"] = money_json(r2(*bal->total_cash));
    out["buy_settlements_prefunded"] = bal->buy_settlements_prefunded;
    bool using_fallback = false;
    if (!bal->settlement_verified) {
        const auto fb = evaluate_settlement_fallback(ctx, *bal, {force_refresh, force_refresh, std::nullopt, 0});
        if (!fb.allowed) {
            const std::string why = bal->settlement_error.empty()
                                        ? std::string()
                                        : ("（" + broker::broker_error_message(bal->settlement_error) + "）");
            const std::string fb_why = fb.reason.empty() ? std::string() : ("；補償核對未通過：" + fb.reason);
            return fail_closed("券商 " + std::string(prof.settle_label()) + " 未交割應付款明細暫無法確認" + why + fb_why +
                               "，暫不顯示可安全轉出金額以防違約交割");
        }
        using_fallback = true;
        out["balance_source"] = (src == "live" ? "live_ledger_fallback" : "cached_ledger_fallback");
    }
    res = buy_reservations(ctx, s, {}, true);
    out["buy_reservations_usd"] = money_json(res.all);
    out["unpriced_buys_count"] = res.unpriced_buys;
    if (res.unpriced_buys > 0) {
        return fail_closed("尚有 " + std::to_string(res.unpriced_buys) + " 筆無法確認價格的在途市價買單，暫不建議轉出資金");
    }
    if (bal->buy_settlements_prefunded && has_unabsorbed_filled_post_snap(ctx)) {
        ctx.balance().verified.reset();
        return fail_closed("剛成交之買進委託尚待券商交割戶餘額更新確認，請數秒後重新整理");
    }

    const Money pend = r2(bal->pending_settlement);
    const Money payable = r2(max_money(bal->pending_payable, max_money(-pend, Money{})));
    const Money receivable = r2(max_money(bal->pending_receivable, max_money(pend, Money{})));
    std::pair<Money, Money> recent;
    std::optional<TwCombinedPayable> tw_p;
    try {
        recent = recent_unsettled_fill_cashflows(ctx, 0, 0);
        if (!bal->buy_settlements_prefunded && ctx.market() == core::Market::TW && !prof.paper && !prof.simulated_cash) {
            tw_p = tw_combined_payable(ctx, *bal, payable);
        }
    } catch (const std::exception&) {
        return fail_closed("無法讀取近期成交紀錄以確認未交割應付款，暫不顯示可安全轉出金額");
    }

    const Money local_free = r2(max_money(local_broker - res.all, Money{}));
    const PrefundedSettlementInputs pf = prefunded_settlement_inputs(ctx, *bal);
    const auto& us_sell = pf.us_sell;
    const Money pf_buy = bal->buy_settlements_prefunded ? pf.recent_buy_fills : recent.first;
    const std::optional<Money> pf_pay = bal->buy_settlements_prefunded ? std::optional<Money>(pf.payable) : std::nullopt;
    const std::optional<Money> pf_recv = bal->buy_settlements_prefunded ? std::optional<Money>(pf.receivable) : std::nullopt;
    const Money pf_t0_recv = bal->buy_settlements_prefunded ? pf.t0_receivable : Money{};
    const Money pf_fut_pay = bal->buy_settlements_prefunded ? pf.future_payable : Money{};
    const Money pf_fut_loc = bal->buy_settlements_prefunded ? pf.future_local_buy : Money{};
    const Money stale_bp = us_verified_stale_expired_buy_earmark(
        ctx, s, *bal, res.broker_open, r2(pf_recv.value_or(Money{}) + pf_t0_recv + pf.unposted_sell.value_or(Money{})));
    const LiveBalanceBounds bnd = compute_live_balance_bounds(
        *bal, local_free, local_expected, Money{}, res.all, res.unconfirmed, pf_buy, recent.second, tw_p,
        pf.unposted_sell, us_prefunded_bp_earmark_headroom(ctx, s), res.broker_open, pf_pay, stale_bp, pf_recv,
        pf_t0_recv, pf_fut_pay, pf_fut_loc, res.tw_overlap);
    if (const auto hold_err = validate_balance_maintenance_or_fallback_hold(
            ctx, s, *bal, local_expected, pf_pay.value_or(payable), bnd.effective_payable,
            pf.unposted_sell.value_or(Money{}), {}, res, tolerance_of(s), using_fallback, false)) {
        return fail_closed(*hold_err + "，為防透支或違約交割暫不顯示可安全轉出金額");
    }

    Money safe_payable = bnd.effective_payable;
    const auto bank_unconfirmed = tw_p ? max_money(res.unconfirmed - res.tw_overlap.unconfirmed, Money{}) : res.unconfirmed;
    const auto bank_all = tw_p ? max_money(res.all - res.tw_overlap.all, Money{}) : res.all;
    Money bank_safe;
    if (bal->total_cash) {
        const Money raw_tot = r2(*bal->total_cash);
        if (bal->buy_settlements_prefunded) {
            // CRO-P1-01: always deduct full unsettled_sell from raw_avail (never the algebraic shortcut
            // raw_avail + confirmed_res - raw_tot, which cancels raw_avail and masks external holds).
            const Money unsettled_sell = us_sell ? us_sell->total_unsettled_sell : max_money(receivable, recent.second);
            const Money unbooked_res = r2(max_money(res.unconfirmed, max_money(res.all - res.broker_open, Money{})));
            const Money avail_bound = r2(max_money(raw_avail - unsettled_sell - unbooked_res, Money{}));
            const Money tot_bound = r2(max_money(raw_tot - safe_payable - res.all, Money{}));
            bank_safe = min_money(avail_bound, tot_bound);
        } else {
            if (tw_p) safe_payable = r2(max_money(bnd.effective_payable, tw_p->statutory));
            const Money avail_bound = r2(max_money(raw_avail - bank_unconfirmed - safe_payable, Money{}));
            const Money tot_bound = r2(max_money(raw_tot - safe_payable - bank_all, Money{}));
            bank_safe = min_money(avail_bound, tot_bound);
        }
    } else if (bal->buy_settlements_prefunded) {
        // V-P1-02: without total_cash, buying_power may include unsettled sell proceeds (both T-1 receivable
        // and disjoint T+0 same-day fills) that cannot be transferred out before T+1 settlement.
        const Money unsettled_sell = us_sell ? us_sell->total_unsettled_sell : max_money(receivable, recent.second);
        bank_safe = r2(max_money(raw_avail - unsettled_sell - res.unconfirmed - safe_payable, Money{}));
    } else {
        if (tw_p) safe_payable = r2(max_money(bnd.effective_payable, tw_p->statutory));
        bank_safe = r2(max_money(raw_avail - bank_unconfirmed - safe_payable, Money{}));
    }

    const Money safe_w = r2(max_money(bank_safe, Money{}));
    const Money safe_after_bots = r2(max_money(safe_w - bot_reserve, Money{}));
    const std::string& lst = ctx.last_cash_report().status;
    if (lst == "unverified" || lst == "unavailable" || lst == "unsupported") ctx.runtime().last_reconcile_mono.reset();
    if (ctx.cash_block().has_any()) check_cash_block_recovery_after_pool_change(ctx);
    out["broker_verified"] = true;
    if (using_fallback) out["settlement_fallback"] = true;
    out["safe_withdrawable_usd"] = money_json(safe_w);
    out["safe_after_bots_usd"] = money_json(safe_after_bots);
    out["effective_broker_cash_usd"] = money_json(r2(local_expected + bnd.cash_diff));
    const Money disp_receivable =
        (tw_p && tw_p->has_adjusted_broker_receivable)
            ? tw_p->adjusted_broker_receivable
            : (bal->buy_settlements_prefunded ? bnd.effective_receivable : receivable);
    out["pending_payable_usd"] = money_json(safe_payable);
    out["pending_receivable_usd"] = money_json(disp_receivable);
    out["cash_diff_usd"] = money_json(bnd.cash_diff);
    out["note"] = using_fallback
                      ? "券商未交割明細端點暫時異常，已改以即時餘額、委託紀錄、持倉與本機帳本補償試算（背景持續自動重試恢復）"
                      : "已自動計入帳務淨額並扣除所有在途買單圈存";
    return out;
}

Json acknowledge_cash_deficit(EngineContext& ctx, const std::string& reason, bool reduce_total_capital,
                              const std::string& idempotency_key, bool deduct_skimmed_first, bool* out_replayed,
                              std::vector<EngineEvent>* out_synced_events, bool confirm_tw_t0_settled) {
    if (out_replayed != nullptr) *out_replayed = false;
    if (out_synced_events != nullptr) out_synced_events->clear();
    const AccountProfile& prof = ctx.profile();
    if (prof.simulated_cash || prof.paper) {
        throw EngineError("模擬帳號沒有真實銀行餘額，請直接在錢包手動調整模擬資金");
    }
    if (!idempotency_key.empty()) {
        if (auto cached = storage::get_idempotency_result(ctx.db(), idempotency_key)) {
            if (cached->value("kind", "") != "ack_cash_deficit" || !cached->contains("result")) {
                throw EngineError("冪等鍵已被其他操作類型使用，請重新生成新的請求金鑰");
            }
            if (out_replayed != nullptr) *out_replayed = true;
            return (*cached)["result"];
        }
    }
    if (!ctx.broker().is_healthy() || !ctx.recovery_complete()) {
        throw EngineError("券商尚未健康連線或啟動復原未完成，禁止對齊資金短少以防遲來成交雙重記帳");
    }
    const std::string clean_reason = validate_deficit_reason(reason);

    // P1-1 + V-14: Sync broker orders FIRST with &had_err; refuse on ANY settlement/corrupt error before reading balance.
    std::vector<EngineEvent> synced_evs;
    bool sync_had_err = false;
    try {
        synced_evs = sync_broker_orders(ctx, false, true, &sync_had_err);
    } catch (const std::exception& ex) {
        log_event(core::LogLevel::Warn, "cash_deficit_sync_orders_failed", {{"error", ex.what()}});
        throw EngineError("對齊資金短少前無法同步券商委託狀態，請稍後重試：" + broker::broker_error_message(ex.what()));
    }
    if (sync_had_err) throw EngineError("對齊資金短少前券商委託同步存在未結算異常，請待系統同步完成後再試");
    if (out_synced_events != nullptr) *out_synced_events = synced_evs;
    const auto review = ctx.db().list_needs_review_orders();
    if (!review.empty()) {
        throw EngineError("尚有 " + std::to_string(review.size()) + " 筆待核對委託，請先確認成交結果後再對齊資金短少");
    }

    const std::string ccy(prof.currency()), cur(prof.cur()), settle(prof.settle_label());
    const std::uint64_t bal_gen_before = ctx.balance().gen;
    std::optional<broker::BrokerAccountBalance> bal;
    try {
        bal = ctx.broker().get_account_balance();
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Warn, "cash_deficit_balance_failed", {{"error", e.what()}});
        throw EngineError("無法即時讀取券商餘額以核對短少金額：" + broker::broker_error_message(e.what()));
    }
    if (!bal) throw EngineError("券商目前未回傳實盤 " + ccy + " 交割戶餘額，無法對齊資金短少");
    if (core::text::ascii_upper(bal->currency) != ccy) {
        throw EngineError("券商回傳幣別為 '" + bal->currency + "'（非 " + ccy + "），已阻斷對齊以防幣別錯置");
    }
    if (bal->available_cash.is_negative() || (bal->total_cash && bal->total_cash->is_negative())) {
        throw EngineError("券商回傳之交割戶餘額數值無效，已拒絕操作");
    }
    // CRO-P1-05 & CRO-P1-06: recheck TW resting orders + absorb post_snap on valid non-zero balance before in-flight check.
    std::string recheck_err;
    if (!recheck_tw_resting_orders_after_balance(ctx, *bal, bal_gen_before, &recheck_err)) throw EngineError(recheck_err);
    if (!bal->available_cash.is_zero() || (bal->total_cash && !bal->total_cash->is_zero())) {
        absorb_post_snap_from_balance(ctx, *bal);
    }
    bool using_fallback = false;
    if (!bal->settlement_verified) {
        const auto fb = evaluate_settlement_fallback(ctx, *bal, {true, true, std::nullopt, 0});
        if (!fb.allowed) {
            const std::string why = bal->settlement_error.empty()
                                        ? std::string()
                                        : ("（" + broker::broker_error_message(bal->settlement_error) + "）");
            const std::string fb_why = fb.reason.empty() ? std::string() : ("；補償核對未通過：" + fb.reason);
            throw EngineError("券商 " + settle + " 未交割款明細暫無法確認" + why + fb_why + "，禁止對齊資金短少以免誤判金額");
        }
        using_fallback = true;
    }
    std::string in_flight_err;
    const RestingSyncPolicy rpol = resting_sync_policy(ctx, *bal, using_fallback);
    if (has_in_flight_buy_activity(ctx, in_flight_err, rpol.allow_safe_buy, bal->buy_settlements_prefunded)) {
        throw EngineError(in_flight_err);
    }

    const storage::AppSettings s = ctx.settings();
    const BuyReservations res = buy_reservations(ctx, s, {}, false);
    if (res.unpriced_buys > 0) {
        throw EngineError("尚有 " + std::to_string(res.unpriced_buys) + " 筆無法確認價格的在途市價買單，請待報價恢復後再對齊資金");
    }
    const storage::AccountPools cur_pools = ctx.pools();
    const Money prev_broker = r2(cur_pools.broker_cash_usd);
    const Money prev_skimmed = r2(max_money(cur_pools.skimmed_cash_pool_usd, Money{}));
    const Money prev_total = r2(prev_broker + prev_skimmed);
    const Money local_free = r2(max_money(prev_broker - res.all, Money{}));
    const auto recent = recent_unsettled_fill_cashflows(ctx, 0, 0);
    std::optional<TwCombinedPayable> tw_p;
    bool confirm_t0_commit = false;
    if (!bal->buy_settlements_prefunded && ctx.market() == core::Market::TW && !prof.paper && !prof.simulated_cash) {
        if (confirm_tw_t0_settled) {
            std::string cerr;
            if (!validate_tw_t0_manual_confirm(ctx, *bal, &cerr)) throw EngineError(cerr);
            confirm_t0_commit = true;
        }
        const Money pend0 = r2(bal->pending_settlement);
        const Money pay0 = r2(max_money(bal->pending_payable, max_money(-pend0, Money{})));
        tw_p = tw_combined_payable(ctx, *bal, pay0, confirm_t0_commit);
        if (tw_p->t0_debit_unconfirmed) throw EngineError(tw_t0_unconfirmed_message(ctx, true));
    }
    const PrefundedSettlementInputs pf = prefunded_settlement_inputs(ctx, *bal);
    const Money eff_raw_recv = r2(pf.receivable + pf.t0_receivable);
    const std::optional<Money> ack_unposted =
        (pf.us_sell && pf.us_sell->unkeyed_fallback && eff_raw_recv.is_positive())
            ? std::optional<Money>(r2(max_money(pf.us_sell->future_sell - eff_raw_recv, Money{})))
            : pf.unposted_sell;
    const Money pf_buy = bal->buy_settlements_prefunded ? pf.recent_buy_fills : recent.first;
    const std::optional<Money> pf_pay = bal->buy_settlements_prefunded ? std::optional<Money>(pf.payable) : std::nullopt;
    const std::optional<Money> pf_recv = bal->buy_settlements_prefunded ? std::optional<Money>(pf.receivable) : std::nullopt;
    const Money pf_t0_recv = bal->buy_settlements_prefunded ? pf.t0_receivable : Money{};
    const Money pf_fut_pay = bal->buy_settlements_prefunded ? pf.future_payable : Money{};
    const Money pf_fut_loc = bal->buy_settlements_prefunded ? pf.future_local_buy : Money{};
    const Money stale_bp = us_verified_stale_expired_buy_earmark(
        ctx, s, *bal, res.broker_open, r2(pf_recv.value_or(Money{}) + pf_t0_recv + ack_unposted.value_or(Money{})));
    const LiveBalanceBounds bnd = compute_live_balance_bounds(
        *bal, local_free, prev_total, prev_skimmed, res.all, res.unconfirmed, pf_buy, recent.second, tw_p,
        ack_unposted, us_prefunded_bp_earmark_headroom(ctx, s), res.broker_open, pf_pay, stale_bp, pf_recv,
        pf_t0_recv, pf_fut_pay, pf_fut_loc, res.tw_overlap);
    const Money tol = tolerance_of(s);
    const Money raw_pay = r2(max_money(bal->pending_payable, max_money(-r2(bal->pending_settlement), Money{})));
    if (const auto hold_err = validate_balance_maintenance_or_fallback_hold(
            ctx, s, *bal, prev_total, pf_pay.value_or(raw_pay), bnd.effective_payable,
            ack_unposted.value_or(Money{}), {}, res, tol, using_fallback, false)) {
        throw EngineError(*hold_err + "，禁止對齊資金短少以免誤判金額或覆寫本機帳本");
    }

    // D01-P1-1: never clamp target_total up to 0 (negative T+2 settlement overdrafts must stay visible & allow
    // subsequent deficit acknowledgments even when prev_total <= 0).
    Money target_total = r2(prev_total + bnd.cash_diff);
    if (!bal->buy_settlements_prefunded) {
        const Money confirmed_res = r2(max_money(res.all - res.unconfirmed, Money{}));
        const Money raw_base = bal->total_cash ? r2(*bal->total_cash) : r2(bal->available_cash + confirmed_res);
        Money conservative_total;
        if (tw_p && tw_p->has_reconcile_net) {
            // V-P0-2: exact per-date statutory net (never raw_base + receivable - gross_payable which double-deducts min(S, B)).
            conservative_total = r2(raw_base + tw_p->net_for_reconcile_statutory);
        } else {
            const Money pend = r2(bal->pending_settlement);
            const Money payable = r2(max_money(bal->pending_payable, max_money(-pend, Money{})));
            const Money receivable = r2(max_money(bal->pending_receivable, max_money(pend, Money{})));
            const Money unposted_sell = tw_p ? tw_p->unposted_sell_only : max_money(recent.second - receivable, Money{});
            const Money safe_payable = r2(max_money(bnd.effective_payable, tw_p ? tw_p->statutory : payable));
            conservative_total = r2(raw_base + receivable + unposted_sell - safe_payable);
        }
        target_total = min_money(target_total, conservative_total);
    }
    const Money effective_diff = r2(target_total - prev_total);
    if (effective_diff >= -tol || target_total >= prev_total - kCent) {
        if (!confirm_t0_commit) {
            throw EngineError("目前券商實盤資金並未低於本機帳本（無短少差額），無需登記短少原因");
        }
        // AUD-P1-02: confirming TW T=0 settlement itself cleared the apparent deficit — commit T=0 confirmation
        // atomically without deducting pools and return 200 OK instead of mutating DB then throwing HTTP 400!
        Json result = Json::object();
        ctx.db().atomic([&] {
            std::string cerr;
            if (!confirm_tw_t0_settlement_manually(ctx, *bal, &cerr)) throw EngineError(cerr);
            const bool short_ord = prev_broker < res.all - kCent;
            result = {{"ok", true}, {"currency", ccy}, {"reason", clean_reason},
                      {"reduce_total_capital", reduce_total_capital}, {"deduct_skimmed_first", deduct_skimmed_first},
                      {"tw_t0_confirmed", true}, {"previous_broker_cash_usd", money_json(prev_broker)},
                      {"new_broker_cash_usd", money_json(prev_broker)}, {"previous_skimmed_pool_usd", money_json(prev_skimmed)},
                      {"new_skimmed_pool_usd", money_json(prev_skimmed)}, {"delta_usd", money_json(Money{})},
                      {"effective_broker_cash_usd", money_json(bnd.effective_broker_total)},
                      {"buy_reservations_usd", money_json(res.all)}, {"short_for_open_orders", short_ord},
                      {"shortfall_for_open_orders_usd", money_json(short_ord ? r2(res.all - prev_broker) : Money{})},
                      {"pools", pools_json(cur_pools)}};
            result["message"] = "已確認今日台股交割完成，券商實盤與本機帳本已一致（無短少差額），無需扣減帳本並已解除警示";
            if (!idempotency_key.empty()) {
                Json payload = Json::object();
                payload["kind"] = "ack_cash_deficit";
                payload["result"] = result;
                storage::save_idempotency_result(ctx.db(), idempotency_key, payload, ctx.now_iso());
            }
        });
        seed_live_balance_cache(ctx, *bal, std::nullopt, false);
        ctx.touch();
        try {
            result["reconciliation"] = reconcile_positions(ctx);
        } catch (const std::exception& ex) {
            log_event(core::LogLevel::Warn, "cash_deficit_reconcile_failed", {{"error", ex.what()}});
        }
        check_cash_block_recovery_after_pool_change(ctx);
        ctx.emit(make_event("cash_deficit_acknowledged", result));
        return result;
    }

    const Money total_delta = r2(target_total - prev_total);  // strictly < 0
    const Money deficit_mag = -total_delta;
    Money new_skimmed;
    Money new_broker;
    // P1-R2-1 & P2-2: Strictly downward monotonic split preserving exact sum (new_broker + new_skimmed == target_total)
    // and NEVER raising broker_cash_usd (even when prev_broker < 0: negative cash is never masked).
    if (deduct_skimmed_first) {
        const Money take_skimmed = r2(min_money(prev_skimmed, deficit_mag));
        new_skimmed = r2(prev_skimmed - take_skimmed);
        new_broker = r2(target_total - new_skimmed);
    } else {
        const Money avail_broker = max_money(prev_broker, Money{});
        const Money take_broker_pos = r2(min_money(avail_broker, deficit_mag));
        const Money rem_after_broker = r2(deficit_mag - take_broker_pos);
        const Money take_skimmed = r2(min_money(prev_skimmed, rem_after_broker));
        new_skimmed = r2(prev_skimmed - take_skimmed);
        new_broker = r2(target_total - new_skimmed);
    }
    assert(r2(new_broker + new_skimmed) == target_total);
    assert(new_broker <= prev_broker);
    assert(new_skimmed <= prev_skimmed && !new_skimmed.is_negative());
    const Money skimmed_delta = r2(new_skimmed - prev_skimmed);
    const Money broker_delta = r2(new_broker - prev_broker);
    const bool short_for_orders = new_broker < res.all - kCent;
    const Money open_order_shortfall = short_for_orders ? r2(res.all - new_broker) : Money{};

    Json result = Json::object();
    ctx.db().atomic([&] {
        if (confirm_t0_commit) {
            std::string cerr;
            if (!confirm_tw_t0_settlement_manually(ctx, *bal, &cerr)) throw EngineError(cerr);
        }
        storage::AccountPools p = ctx.pools();
        p.broker_cash_usd = new_broker;
        p.skimmed_cash_pool_usd = new_skimmed;
        // Only trading-cash outflow (broker_delta <= 0) reduces total_capital_usd; skimmed profit never shrinks principal.
        if (reduce_total_capital) p.total_capital_usd = r2(max_money(p.total_capital_usd + broker_delta, Money{}));
        const storage::AccountPools saved = ctx.save_pools(p);
        mark_tw_fee_rebate_absorbed_up_to(ctx, s, deficit_mag);

        storage::CashflowEntry e;
        e.id = new_id("cadj-", 8);
        e.bot_id = "system";
        e.bot_name = deduct_skimmed_first ? "抽水提領／短少對齊"
                                          : (reduce_total_capital ? "資金轉出／短少對齊" : "帳本資金短少對齊");
        e.symbol = ccy;
        e.tier_label = "資金短少對齊（" + clean_reason + "）";
        e.gross_proceeds_usd = -total_delta;
        e.principal_returned_usd = broker_delta;
        e.profit_skimmed_usd = skimmed_delta;
        e.created_at = ctx.now_iso();
        ctx.db().save_ledger_entry(e);

        result = {{"ok", true}, {"currency", ccy}, {"reason", clean_reason}, {"reduce_total_capital", reduce_total_capital},
                  {"deduct_skimmed_first", deduct_skimmed_first}, {"previous_broker_cash_usd", money_json(prev_broker)},
                  {"new_broker_cash_usd", money_json(new_broker)}, {"previous_skimmed_pool_usd", money_json(prev_skimmed)},
                  {"new_skimmed_pool_usd", money_json(new_skimmed)}, {"delta_usd", money_json(total_delta)},
                  {"effective_broker_cash_usd", money_json(bnd.effective_broker_total)}, {"buy_reservations_usd", money_json(res.all)},
                  {"short_for_open_orders", short_for_orders}, {"shortfall_for_open_orders_usd", money_json(open_order_shortfall)},
                  {"ledger_entry_id", e.id}, {"pools", pools_json(saved)}};
        result["message"] = "已記錄原因「" + clean_reason + "」並將本機帳本向下對齊至 " + cur + fmt2(target_total) + "（差額 " +
                            signed2(total_delta) + "）" +
                            (new_broker.is_negative() ? "；⚠️ 交割淨現金為負數，請立即補足資金以防違約交割！"
                                                      : (short_for_orders ? "；注意：目前排隊買進圈存高於剩餘現金，請留意是否需取消部分預約單" : ""));
        if (!idempotency_key.empty()) {
            Json payload = Json::object();
            payload["kind"] = "ack_cash_deficit";
            payload["result"] = result;
            storage::save_idempotency_result(ctx.db(), idempotency_key, payload, ctx.now_iso());
        }
    });

    if (using_fallback) {
        auto& c = ctx.balance();
        c.verified.reset();
        c.unverified = bal;
        c.settlement_fallback_active = true;
        c.fail_until_mono_ms = ctx.mono_ms() + 10'000;
        result["settlement_fallback"] = true;
    } else {
        seed_live_balance_cache(ctx, *bal, std::nullopt, false);
    }
    ctx.touch();
    try {
        result["reconciliation"] = reconcile_positions(ctx);
    } catch (const std::exception& ex) {
        // D01-P1-1: never claim status="synced" with diff=0 when reconcile failed or net cash is negative!
        CashReport fb;
        fb.supported = true;
        fb.status = new_broker.is_negative() ? "mismatch" : "unverified";
        fb.tolerance = tol;
        fb.local_expected = target_total;
        const Money fb_diff = new_broker.is_negative() ? new_broker : Money{};
        fb.diff = fb_diff;
        fb.adjusted_diff = fb_diff;
        Json sj = {{"currency", ccy},
                   {"supported", true},
                   {"status", fb.status},
                   {"local_broker_cash_usd", money_json(new_broker)},
                   {"local_skimmed_pool_usd", money_json(new_skimmed)},
                   {"local_expected_broker_usd", money_json(target_total)},
                   {"local_reserved_buy_usd", money_json(res.all)},
                   {"broker_available_cash_usd", money_json(r2(bal->available_cash))},
                   {"broker_total_cash_usd", bal->total_cash ? money_json(r2(*bal->total_cash)) : money_json(bnd.effective_broker_total)},
                   {"effective_broker_cash_usd", money_json(bnd.effective_broker_total)},
                   {"tolerance_usd", money_json(tol)},
                   {"diff_usd", money_json(fb_diff)},
                   {"adjusted_diff_usd", money_json(fb_diff)},
                   {"auto_synced", false}};
        sj["message"] = new_broker.is_negative()
                            ? "資金短少對齊後交割淨現金為負數 (" + cur + fmt2(new_broker) + ") 且對帳重查失敗，請立即補足資金並確認交割戶餘額"
                            : "已完成資金短少對齊（" + clean_reason + "），但即時重對帳暫時失敗，待下次對帳確認";
        fb.json = std::move(sj);
        ctx.last_cash_report() = std::move(fb);
        log_event(core::LogLevel::Warn, "cash_deficit_reconcile_failed", {{"error", ex.what()}});
    }
    if (new_broker.is_negative()) {
        Json al = Json::object();
        al["broker_cash_usd"] = money_json(new_broker);
        al["reason"] = clean_reason;
        al["message"] = "資金短少對齊（「" + clean_reason + "」）後" + std::string(prof.pool_zh()) + "淨現金為負數 (" + cur +
                        fmt2(new_broker) + ")！已鎖定新買單，" + std::string(prof.overdraft_check_zh());
        ctx.emit_and_notify(make_event("cash_overdraft_alert", std::move(al)));
    }
    check_cash_block_recovery_after_pool_change(ctx);
    log_event(core::LogLevel::Info, "cash_deficit_acknowledged",
              {{"account", std::string(core::to_string(ctx.account()))}, {"currency", ccy}, {"reason", clean_reason},
               {"reduce_total_capital", reduce_total_capital ? "true" : "false"},
               {"deduct_skimmed_first", deduct_skimmed_first ? "true" : "false"},
               {"delta_usd", signed2(total_delta)}, {"new_broker_cash_usd", fmt2(new_broker)},
               {"new_skimmed_pool_usd", fmt2(new_skimmed)}});
    ctx.emit(make_event("cash_deficit_acknowledged", result));
    return result;
}

}  // namespace gt::engine
