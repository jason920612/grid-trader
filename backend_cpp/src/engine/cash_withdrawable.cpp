// GridTrader route C - safe withdrawable bank cash & strictly-downward cash deficit acknowledgment (see cash_sync.hpp).
#include "engine/cash_sync.hpp"

#include "core/civil_time.hpp"
#include "core/log.hpp"
#include "core/text.hpp"
#include "engine/cash_gate.hpp"
#include "engine/classic_grid.hpp"
#include "engine/order_sync.hpp"
#include "engine/reconcile.hpp"
#include "engine/reservations.hpp"
#include "market/settlement.hpp"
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

Money active_bots_waiting_reserve(EngineContext& ctx, const storage::AppSettings& s, const std::vector<storage::BotConfig>& bots) {
    std::set<std::pair<std::string, std::int64_t>> comp_tranches;
    for (const char* st : {"queued", "processing"}) {
        for (const auto& c : ctx.db().list_compensation_orders(std::string(st))) {
            if (c.cash_deferred || c.action != core::Action::Buy) continue;
            if ((c.source == storage::CompSource::Bot || c.source == storage::CompSource::CustomEtf) &&
                c.bot_id && c.leg_type == storage::LegType::Tranche) {
                comp_tranches.emplace(*c.bot_id, c.leg_index);
            }
        }
    }
    Money reserve;
    for (const auto& b : bots) {
        if (b.is_paused || b.buy_paused || b.status == core::BotStatus::Paused) continue;
        if (b.strategy_type == storage::StrategyType::ClassicGrid) {
            reserve += classic_grid_waiting_buy_reserve(ctx, s, b);
            continue;
        }
        for (const auto& tr : b.tranches) {
            if (tr.status != core::TrancheStatus::Waiting) continue;
            if (comp_tranches.count(std::make_pair(b.id, tr.index)) != 0) continue;
            Money need = tr.allocated_usd;
            if (!b.custom_etf_id && tr.planned_shares.is_positive() && tr.trigger_price.is_positive()) {
                const Money res_net = buy_cash_reserve_net(ctx, tr.planned_shares, tr.trigger_price, b.symbol, {}, s);
                need = need.is_positive() ? max_money(need, res_net) : res_net;
            }
            if (need.is_positive()) reserve += need;
        }
    }
    return r2(reserve);
}

bool has_in_flight_buy_activity(EngineContext& ctx, std::string& reason_out) {
    std::size_t open_buys = 0;
    for (const auto& o : ctx.db().list_open_orders()) {
        if (o.action == core::Action::Buy) ++open_buys;
    }
    if (open_buys > 0) {
        reason_out = "尚有 " + std::to_string(open_buys) +
                     " 筆在途買進委託，請先撤單或待成交回報同步完成後再登記資金短少，以免成交重複扣款";
        return true;
    }
    const auto processing = ctx.db().list_compensation_orders(std::string("processing"));
    for (const auto& c : processing) {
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
            if (tr.status == core::TrancheStatus::Staged || tr.status == core::TrancheStatus::Submitted ||
                tr.status == core::TrancheStatus::CancelPending || tr.status == core::TrancheStatus::Unknown) {
                reason_out = "機器人尚有在途買進分批委託，請先確認委託狀態完成後再登記資金短少";
                return true;
            }
        }
    }
    if (!ctx.balance().post_snap.empty()) {
        reason_out = "剛送出之買進委託尚待券商交割餘額確認，請數秒後重試登記資金短少";
        return true;
    }
    return false;
}

}  // namespace

TwCombinedPayable tw_combined_payable(EngineContext& ctx, const broker::BrokerAccountBalance& bal, Money broker_payable) {
    if (ctx.market() != core::Market::TW || ctx.profile().paper || ctx.profile().simulated_cash) {
        return {broker_payable, broker_payable, {}, {}, {}, false};
    }
    const std::int64_t now = ctx.now_ms();
    const auto taipei = core::to_taipei(now).local;
    const core::CivilDate today = taipei.date;
    const std::string today_iso = core::to_iso(today);
    const bool before_10 = taipei.time.hour < 10;
    const auto cal = ctx.calendar();

    const std::string t2_iso = core::to_iso(cal->add_settlement_days(today, 2));
    constexpr std::int64_t kRateNum = 1425;
    constexpr std::int64_t kRateDen = 1'000'000LL * Money::kScale;
    std::map<std::string, Money> local_stat_by_date, local_rec_by_date, local_sell_by_date, local_sell_comm_by_date;
    Money unparseable_stat, unparseable_rec, unparseable_sell;
    Money t0_local_stat, t0_local_rec, t0_local_sell, t0_sell_comm;
    // D01-P2-4: 28-day lookback covers TW Lunar New Year extended holiday settlement windows.
    for (const auto& r : ctx.db().list_recent_order_fills(core::format_iso_utc(now - 28 * core::kMsPerDay))) {
        const auto settle = market::tw_equity_fill_settlement_date_for_order(r.session_date, r.created_at, *cal, 0, 0);
        const Money notional = max_money(r.notional_usd, Money{});
        const Money rec_fee = max_money(r.fee_usd, Money{});
        const std::int64_t min_whole = r.delta_qty.count() >= 1000 ? 20 : 1;
        const std::int64_t stat_whole =
            std::max<std::int64_t>(core::mul_div_or_throw(notional.raw(), kRateNum, kRateDen, core::Round::Floor), min_whole);
        if (r.action == "BUY") {
            const Money stat_fee = max_money(rec_fee, Money::from_units(stat_whole));
            const Money rec_amt = notional + rec_fee;
            const Money stat_amt = notional + stat_fee;
            if (!settle) {
                unparseable_rec += rec_amt;
                unparseable_stat += stat_amt;
            } else if (today < *settle) {
                const std::string iso = core::to_iso(*settle);
                local_rec_by_date[iso] += rec_amt;
                local_stat_by_date[iso] += stat_amt;
            } else if (today == *settle) {
                t0_local_rec += rec_amt;
                t0_local_stat += stat_amt;
            }
        } else if (r.action == "SELL") {
            const Money sell_net = max_money(notional - rec_fee, Money{});
            const Money sell_comm = Money::from_units(stat_whole);  // P2-02: monthly-rebate sell fee diff upper bound
            if (!settle) {
                unparseable_sell += sell_net;
            } else if (today < *settle) {
                const std::string iso = core::to_iso(*settle);
                local_sell_by_date[iso] += sell_net;
                local_sell_comm_by_date[iso] += sell_comm;
            } else if (today == *settle) {
                t0_local_sell += sell_net;
                t0_sell_comm += sell_comm;
            }
        }
    }

    const auto row_date_key = [&](const broker::BrokerSettlement& row) -> std::string {
        if (!row.date.empty()) return row.date;
        if (row.t_day && *row.t_day >= 0 && *row.t_day <= 5) return core::to_iso(cal->add_settlement_days(today, *row.t_day));
        return {};
    };
    const auto is_intraday_t2_placeholder = [&](const broker::BrokerSettlement& row, const std::string& key) -> bool {
        const bool is_t2 = (row.t_day && *row.t_day == 2) || (!row.t_day && !key.empty() && key == t2_iso);
        if (!is_t2 || !row.amount.is_zero()) return false;
        const bool before_posting = taipei.time.hour < 17;
        const Money loc_rec = (!key.empty() && local_rec_by_date.count(key)) ? local_rec_by_date[key] : Money{};
        const Money loc_sell = (!key.empty() && local_sell_by_date.count(key)) ? local_sell_by_date[key] : Money{};
        return before_posting || loc_rec.is_positive() || loc_sell.is_positive();
    };

    Money t0_broker_pay, t0_broker_recv, non_t0_broker_pay, non_t0_broker_recv, non_t0_broker_net;
    std::set<std::string> non_t0_posted_dates;
    for (const auto& row : bal.settlement_rows) {
        if (row.t_day && *row.t_day == 0) {
            if (row.amount.is_negative()) t0_broker_pay += -row.amount;
            else if (row.amount.is_positive()) t0_broker_recv += row.amount;
        } else {
            const std::string key = row_date_key(row);
            if (is_intraday_t2_placeholder(row, key)) continue;
            non_t0_broker_net += row.amount;
            if (row.amount.is_negative()) non_t0_broker_pay += -row.amount;
            else if (row.amount.is_positive()) non_t0_broker_recv += row.amount;
            if (!key.empty()) non_t0_posted_dates.insert(key);
        }
    }

    // V-P0-01 + V-P1-01: persisted Taipei-day T=0 settlement watch (`tw_t0_settlement_watch`) tracks both bank drop AND
    // pre-10:00 surplus so pre-10 skimmed withdrawals / excess transfers can NEVER fake an observed T=0 bank debit.
    bool include_t0 = before_10 || (t0_broker_pay.is_positive() && broker_payable > non_t0_broker_pay + kCent);
    bool t0_debit_unconfirmed = false;
    const Money t0_net_local_pay = max_money(t0_local_stat - t0_local_sell, Money{});
    const Money t0_need = max_money(t0_broker_pay, t0_net_local_pay);
    if (t0_need.is_positive()) {
        const storage::AccountPools pools = ctx.pools();
        const Money local_expected = r2(pools.broker_cash_usd + max_money(pools.skimmed_cash_pool_usd, Money{}));
        const Money raw_bank = bal.total_cash ? r2(*bal.total_cash) : r2(bal.available_cash);
        Money future_net = non_t0_broker_net + unparseable_sell - unparseable_rec;
        std::set<std::string> future_dates;
        for (const auto& [d, _] : local_sell_by_date) future_dates.insert(d);
        for (const auto& [d, _] : local_rec_by_date) future_dates.insert(d);
        Money posted_fee_diff;
        for (const auto& d : future_dates) {
            const Money lr = local_rec_by_date.count(d) ? local_rec_by_date[d] : Money{};
            const Money ls = local_stat_by_date.count(d) ? local_stat_by_date[d] : Money{};
            const Money sl = local_sell_by_date.count(d) ? local_sell_by_date[d] : Money{};
            const Money sc = local_sell_comm_by_date.count(d) ? local_sell_comm_by_date[d] : Money{};
            if (non_t0_posted_dates.count(d) == 0) future_net += sl - lr;
            else posted_fee_diff += max_money(ls - lr, Money{}) + sc;
        }
        // P0-1: split bank-debit drop_tol (NEVER diluted by T+1/T+2 posted_fee_diff!) from cross-day surplus_tol,
        // and require drop > 0 with strict bounds so zero-debit (drop==0) can NEVER forge debit_confirmed=true!
        const Money t0_drop_tol =
            t0_broker_pay.is_positive()
                ? Money::from_units(5)
                : max_money(r2(max_money(t0_local_stat - t0_local_rec, Money{}) + t0_sell_comm) + Money::from_units(5),
                            Money::from_units(5));
        static constexpr const char* kT0WatchKv = "tw_t0_settlement_watch";
        bool watch_ok = false, watch_pre_def = true, watch_confirmed = false, watch_has_surplus = false, watch_has_dtol = false;
        Money watch_pre_bank, watch_t0_pay, watch_pre_surplus, watch_drop_tol;
        try {
            if (const auto raw_kv = ctx.db().get_kv(kT0WatchKv)) {
                const Json w = Json::parse(*raw_kv, nullptr, false);
                if (w.is_object() && w.value("date", std::string()) == today_iso) {
                    watch_pre_bank = Money::from_raw(w.value("pre_10_bank_raw", std::int64_t{0}));
                    watch_t0_pay = Money::from_raw(w.value("t0_pay_raw", std::int64_t{0}));
                    watch_has_surplus = w.contains("pre_10_surplus_raw");
                    watch_pre_surplus = Money::from_raw(w.value("pre_10_surplus_raw", std::int64_t{0}));
                    watch_has_dtol = w.contains("t0_drop_tol_raw");
                    watch_drop_tol = Money::from_raw(w.value("t0_drop_tol_raw", std::int64_t{0}));
                    watch_pre_def = w.value("pre_10_had_deficit", true);
                    watch_confirmed = w.value("debit_confirmed", false);
                    watch_ok = watch_t0_pay.is_positive();
                }
            }
        } catch (const std::exception&) {
        }
        const auto save_watch = [&](Money pre_b, Money t0_p, Money dtol, Money pre_s, bool pre_def, bool conf) {
            if (ctx.db().read_only()) return;
            try {
                Json w{{"date", today_iso}, {"pre_10_bank_raw", pre_b.raw()}, {"t0_pay_raw", t0_p.raw()},
                       {"t0_drop_tol_raw", dtol.raw()}, {"pre_10_surplus_raw", pre_s.raw()},
                       {"pre_10_had_deficit", pre_def}, {"debit_confirmed", conf}};
                ctx.db().set_kv(kT0WatchKv, w.dump(), ctx.now_iso());
            } catch (const std::exception&) {
            }
        };
        const Money eff_drop_tol = (watch_has_dtol && watch_drop_tol.is_positive()) ? watch_drop_tol : t0_drop_tol;
        const Money surplus_tol = max_money(r2(eff_drop_tol + posted_fee_diff), Money::from_units(5));
        const Money post_no_t0 = r2(raw_bank + future_net);
        const Money cur_surplus = r2(post_no_t0 - local_expected);
        const Money drop = r2(watch_pre_bank - raw_bank);
        const bool drop_ok = drop.is_positive() &&
                             (watch_t0_pay <= eff_drop_tol
                                  ? (drop >= watch_t0_pay && drop <= r2(watch_t0_pay + eff_drop_tol))
                                  : (drop >= r2(watch_t0_pay - eff_drop_tol) && drop <= r2(watch_t0_pay + eff_drop_tol)));
        const bool exact_drop = watch_ok && !watch_pre_def && watch_has_surplus && watch_pre_bank >= watch_t0_pay && drop_ok &&
                                abs_money(cur_surplus - watch_pre_surplus) <= surplus_tol &&
                                post_no_t0 >= local_expected - surplus_tol;
        if (before_10) {
            include_t0 = true;
            t0_debit_unconfirmed = true;
            if (!exact_drop) {
                const Money post_with_t0 = r2(post_no_t0 - t0_need);
                const bool pre_def = pools.broker_cash_usd.is_negative() || raw_bank < t0_need ||
                                     post_with_t0 < local_expected - surplus_tol;
                save_watch(raw_bank, t0_need, t0_drop_tol, r2(post_with_t0 - local_expected), pre_def, false);
            }
        } else if (!include_t0 && watch_ok && watch_confirmed && t0_need <= watch_t0_pay + eff_drop_tol) {
            include_t0 = false;
        } else if (!include_t0 && exact_drop && !pools.broker_cash_usd.is_negative()) {
            include_t0 = false;
            save_watch(watch_pre_bank, watch_t0_pay, eff_drop_tol, watch_pre_surplus, false, true);
        } else {
            include_t0 = true;
            t0_debit_unconfirmed = true;
        }
    } else if (!include_t0 && t0_broker_recv.is_positive() && bal.pending_receivable > non_t0_broker_recv + kCent) {
        include_t0 = true;
    }
    if (include_t0) {
        if (t0_local_rec.is_positive()) local_rec_by_date[today_iso] += t0_local_rec;
        if (t0_local_stat.is_positive()) local_stat_by_date[today_iso] += t0_local_stat;
        if (t0_local_sell.is_positive()) local_sell_by_date[today_iso] += t0_local_sell;
    }

    const Money pend = r2(bal.pending_settlement);
    const Money broker_recv = r2(max_money(bal.pending_receivable, max_money(pend, Money{})));
    if (bal.settlement_rows.empty()) {
        Money sum_rec = unparseable_rec, sum_stat = unparseable_stat, sum_sell = unparseable_sell;
        for (const auto& [d, amt] : local_rec_by_date) sum_rec += amt;
        for (const auto& [d, amt] : local_stat_by_date) sum_stat += amt;
        for (const auto& [d, amt] : local_sell_by_date) sum_sell += amt;
        const bool pure_unposted = broker_payable.is_zero() && broker_recv.is_zero();
        return {r2(max_money(broker_payable, sum_stat)),
                r2(max_money(broker_payable, sum_rec)),
                pure_unposted ? r2(sum_sell - sum_rec) : Money{},
                pure_unposted ? r2(sum_sell - sum_stat) : Money{},
                pure_unposted ? r2(sum_sell) : r2(max_money(sum_sell - broker_recv, Money{})),
                pure_unposted,
                t0_debit_unconfirmed};
    }

    // V-P1-03 + V-P0-1: track posted settlement dates (skipping intraday T=2 placeholder row `{T:2, amount:0}`).
    std::map<std::string, Money> broker_net_by_date;
    Money unkeyed_broker_pay, unkeyed_broker_net;
    bool any_keyed = false;
    for (const auto& row : bal.settlement_rows) {
        if (row.t_day && *row.t_day == 0 && !include_t0) continue;
        const std::string key = row_date_key(row);
        if (is_intraday_t2_placeholder(row, key)) continue;
        if (!key.empty()) {
            broker_net_by_date[key] += row.amount;
            any_keyed = true;
        } else {
            unkeyed_broker_net += row.amount;
            if (row.amount.is_negative()) unkeyed_broker_pay += -row.amount;
        }
    }

    std::set<std::string> dates;
    for (const auto& [d, _] : broker_net_by_date) dates.insert(d);
    for (const auto& [d, _] : local_stat_by_date) dates.insert(d);
    for (const auto& [d, _] : local_sell_by_date) dates.insert(d);
    Money combined_stat = unkeyed_broker_pay + unparseable_stat;
    Money combined_rec = unkeyed_broker_pay + unparseable_rec;
    Money net_reconcile = unkeyed_broker_net + unparseable_sell - unparseable_rec;
    Money net_reconcile_stat = unkeyed_broker_net + unparseable_sell - unparseable_stat;
    Money unposted_sell = unparseable_sell;
    for (const auto& d : dates) {
        const bool posted = broker_net_by_date.count(d) != 0;
        const Money b_net = posted ? broker_net_by_date[d] : Money{};
        const Money b_pay = b_net.is_negative() ? -b_net : Money{};
        const Money ls_amt = local_stat_by_date.count(d) ? local_stat_by_date[d] : Money{};
        const Money lr_amt = local_rec_by_date.count(d) ? local_rec_by_date[d] : Money{};
        const Money sell_amt = local_sell_by_date.count(d) ? local_sell_by_date[d] : Money{};
        if (posted) {
            // V-P0-2: on a posted netted settlement date, broker b_net ALREADY nets day's buys and sells together;
            // compare b_pay against netted local payable max(B - S, 0) instead of gross B, and use min(b_net, S - B_stat)
            // for conservative statutory reconciliation (never double-deducting min(S, B)).
            combined_stat += max_money(b_pay, max_money(ls_amt - sell_amt, Money{}));
            combined_rec += max_money(b_pay, max_money(lr_amt - sell_amt, Money{}));
            net_reconcile += b_net;
            net_reconcile_stat += min_money(b_net, sell_amt - ls_amt);
        } else {
            // Unposted date (e.g. today's T+0 trades settling at D+2): buying power/withdrawable conservatively
            // reserve full statutory gross buy without advancing unposted sell proceeds.
            combined_stat += ls_amt;
            combined_rec += lr_amt;
            net_reconcile += sell_amt - lr_amt;
            net_reconcile_stat += sell_amt - ls_amt;
            unposted_sell += sell_amt;
        }
    }
    const bool has_net = any_keyed || !unkeyed_broker_net.is_zero() || (broker_payable.is_zero() && broker_recv.is_zero());
    return {r2(max_money(combined_stat, broker_payable)),
            r2(max_money(combined_rec, broker_payable)),
            r2(net_reconcile),
            r2(net_reconcile_stat),
            r2(unposted_sell),
            has_net,
            t0_debit_unconfirmed};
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
    const Money bot_reserve = active_bots_waiting_reserve(ctx, s, bots_safe.valid);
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
    if (!bots_safe.corrupt.empty()) return fail_closed("偵測到異常機器人帳本紀錄，請先核對後再轉出資金");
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

    // D01-P1-02: run read_only=false on this serialized strand so fresh snapshots can absorb post_snap; fail closed
    // (and clear c.verified) if any filled/partial-filled prefunded buy is still waiting for broker balance deduction.
    auto [bal, src] = live_balance_cached(ctx, force_refresh, false, true, true);
    out["balance_source"] = src;
    if (!bal) return fail_closed("目前無法即時驗證券商交割戶餘額，暫不顯示可安全轉出金額以防違約交割");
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
    if (!bal->settlement_verified) {
        const std::string why = bal->settlement_error.empty() ? std::string() : ("（" + bal->settlement_error + "）");
        return fail_closed("券商 " + std::string(prof.settle_label()) + " 未交割應付款明細暫無法確認" + why + "，暫不顯示可安全轉出金額以防違約交割");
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
    const LiveBalanceBounds bnd = compute_live_balance_bounds(
        *bal, local_free, local_expected, Money{}, res.all, res.unconfirmed, pf_buy, recent.second, tw_p,
        pf.unposted_sell, us_prefunded_bp_earmark_headroom(ctx, s), res.broker_open, pf_pay);

    Money safe_payable = bnd.effective_payable;
    Money bank_safe;
    if (bal->total_cash) {
        const Money raw_tot = r2(*bal->total_cash);
        if (bal->buy_settlements_prefunded) {
            const Money confirmed_res = r2(max_money(res.all - res.unconfirmed, Money{}));
            const Money unsettled_sell = us_sell ? us_sell->total_unsettled_sell : max_money(receivable, recent.second);
            const Money sell_in_avail =
                (payable.is_positive() || recent.first.is_positive() || raw_avail + confirmed_res < raw_tot)
                    ? unsettled_sell
                    : max_money(raw_avail + confirmed_res - raw_tot, Money{});
            const Money avail_bound = r2(max_money(raw_avail - sell_in_avail - res.unconfirmed, Money{}));
            const Money tot_bound = r2(max_money(raw_tot - safe_payable - res.all, Money{}));
            bank_safe = min_money(avail_bound, tot_bound);
        } else {
            if (tw_p) safe_payable = r2(max_money(bnd.effective_payable, tw_p->statutory));
            const Money avail_bound = r2(max_money(raw_avail - res.unconfirmed - safe_payable, Money{}));
            const Money tot_bound = r2(max_money(raw_tot - safe_payable - res.all, Money{}));
            bank_safe = min_money(avail_bound, tot_bound);
        }
    } else if (bal->buy_settlements_prefunded) {
        // V-P1-02: without total_cash, buying_power may include unsettled sell proceeds (both T-1 receivable
        // and disjoint T+0 same-day fills) that cannot be transferred out before T+1 settlement.
        const Money unsettled_sell = us_sell ? us_sell->total_unsettled_sell : max_money(receivable, recent.second);
        bank_safe = r2(max_money(raw_avail - unsettled_sell - res.unconfirmed - safe_payable, Money{}));
    } else {
        if (tw_p) safe_payable = r2(max_money(bnd.effective_payable, tw_p->statutory));
        bank_safe = r2(max_money(raw_avail - res.unconfirmed - safe_payable, Money{}));
    }

    const Money safe_w = r2(max_money(bank_safe, Money{}));
    const Money safe_after_bots = r2(max_money(safe_w - bot_reserve, Money{}));
    const std::string& lst = ctx.last_cash_report().status;
    if (lst == "unverified" || lst == "unavailable" || lst == "unsupported") ctx.runtime().last_reconcile_mono.reset();
    if (ctx.cash_block().active) check_cash_block_recovery_after_pool_change(ctx);
    out["broker_verified"] = true;
    out["safe_withdrawable_usd"] = money_json(safe_w);
    out["safe_after_bots_usd"] = money_json(safe_after_bots);
    out["effective_broker_cash_usd"] = money_json(r2(local_expected + bnd.cash_diff));
    out["pending_payable_usd"] = money_json(safe_payable);
    out["pending_receivable_usd"] = money_json(receivable);
    out["cash_diff_usd"] = money_json(bnd.cash_diff);
    out["note"] = "已自動計入帳務淨額並扣除所有在途買單圈存";
    return out;
}

Json acknowledge_cash_deficit(EngineContext& ctx, const std::string& reason, bool reduce_total_capital,
                              const std::string& idempotency_key, bool deduct_skimmed_first, bool* out_replayed,
                              std::vector<EngineEvent>* out_synced_events) {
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
        throw EngineError("對齊資金短少前無法同步券商委託狀態，請稍後重試：" + std::string(ex.what()));
    }
    if (sync_had_err) throw EngineError("對齊資金短少前券商委託同步存在未結算異常，請待系統同步完成後再試");
    if (out_synced_events != nullptr) *out_synced_events = synced_evs;
    const auto review = ctx.db().list_needs_review_orders();
    if (!review.empty()) {
        throw EngineError("尚有 " + std::to_string(review.size()) + " 筆待核對委託，請先確認成交結果後再對齊資金短少");
    }
    std::string in_flight_err;
    if (has_in_flight_buy_activity(ctx, in_flight_err)) throw EngineError(in_flight_err);

    const std::string ccy(prof.currency()), cur(prof.cur()), settle(prof.settle_label());
    std::optional<broker::BrokerAccountBalance> bal;
    try {
        bal = ctx.broker().get_account_balance();
    } catch (const std::exception& e) {
        throw EngineError("無法即時讀取券商餘額以核對短少金額：" + std::string(e.what()));
    }
    if (!bal) throw EngineError("券商目前未回傳實盤 " + ccy + " 交割戶餘額，無法對齊資金短少");
    if (core::text::ascii_upper(bal->currency) != ccy) {
        throw EngineError("券商回傳幣別為 '" + bal->currency + "'（非 " + ccy + "），已阻斷對齊以防幣別錯置");
    }
    if (bal->available_cash.is_negative() || (bal->total_cash && bal->total_cash->is_negative())) {
        throw EngineError("券商回傳之交割戶餘額數值無效，已拒絕操作");
    }
    if (!bal->settlement_verified) {
        const std::string why = bal->settlement_error.empty() ? std::string() : ("（" + bal->settlement_error + "）");
        throw EngineError("券商 " + settle + " 未交割款明細暫無法確認" + why + "，禁止對齊資金短少以免誤判金額");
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
    if (!bal->buy_settlements_prefunded && ctx.market() == core::Market::TW && !prof.paper && !prof.simulated_cash) {
        const Money pend0 = r2(bal->pending_settlement);
        const Money pay0 = r2(max_money(bal->pending_payable, max_money(-pend0, Money{})));
        tw_p = tw_combined_payable(ctx, *bal, pay0);
        if (tw_p->t0_debit_unconfirmed) {
            throw EngineError("台股今日 10:00 T+2 交割扣款尚未確認完成，為防重複扣帳或誤解違約鎖定，請待扣款確認或次一交易日後再登記短少原因");
        }
    }
    const PrefundedSettlementInputs pf = prefunded_settlement_inputs(ctx, *bal);
    const Money pf_buy = bal->buy_settlements_prefunded ? pf.recent_buy_fills : recent.first;
    const std::optional<Money> pf_pay = bal->buy_settlements_prefunded ? std::optional<Money>(pf.payable) : std::nullopt;
    const LiveBalanceBounds bnd = compute_live_balance_bounds(
        *bal, local_free, prev_total, prev_skimmed, res.all, res.unconfirmed, pf_buy, recent.second, tw_p,
        pf.unposted_sell, us_prefunded_bp_earmark_headroom(ctx, s), res.broker_open, pf_pay);
    const Money tol = tolerance_of(s);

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
            const Money unposted_sell = max_money(recent.second - receivable, Money{});
            const Money safe_payable = r2(max_money(bnd.effective_payable, tw_p ? tw_p->statutory : payable));
            conservative_total = r2(raw_base + receivable + unposted_sell - safe_payable);
        }
        target_total = min_money(target_total, conservative_total);
    }
    const Money effective_diff = r2(target_total - prev_total);
    if (effective_diff >= -tol || target_total >= prev_total - kCent) {
        throw EngineError("目前券商實盤資金並未低於本機帳本（無短少差額），無需登記短少原因");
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

    seed_live_balance_cache(ctx, *bal, std::nullopt, false);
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
