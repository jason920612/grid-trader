// GridTrader route C - TW T+2 post-settlement payable & T=0 bank-debit verification (see cash_gate.hpp).
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"

#include "core/civil_time.hpp"
#include "market/settlement.hpp"
#include "storage/codec_common.hpp"

#include <map>
#include <set>

namespace gt::engine {

TwCombinedPayable tw_combined_payable(EngineContext& ctx, const broker::BrokerAccountBalance& bal, Money broker_payable) {
    if (ctx.market() != core::Market::TW || ctx.profile().paper || ctx.profile().simulated_cash) {
        return {broker_payable, broker_payable, {}, {}, {}, false, false, broker_payable, false};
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

    static constexpr const char* kT0ConfirmedDatesKv = "tw_t0_confirmed_dates";
    std::set<std::string> confirmed_dates;
    try {
        if (const auto raw_cd = ctx.db().get_kv(kT0ConfirmedDatesKv)) {
            const Json arr = Json::parse(*raw_cd, nullptr, false);
            if (arr.is_array()) {
                for (const auto& v : arr) {
                    if (v.is_string()) confirmed_dates.insert(v.get<std::string>());
                }
            }
        }
    } catch (const std::exception&) {
    }
    const auto record_confirmed_date = [&](const std::string& d_iso) {
        if (ctx.db().read_only() || d_iso.size() < 10) return;
        if (confirmed_dates.count(d_iso) != 0) return;
        confirmed_dates.insert(d_iso);
        while (confirmed_dates.size() > 14) confirmed_dates.erase(confirmed_dates.begin());
        Json arr = Json::array();
        for (const auto& d : confirmed_dates) arr.push_back(d);
        try {
            ctx.db().set_kv(kT0ConfirmedDatesKv, arr.dump(), ctx.now_iso());
        } catch (const std::exception&) {
        }
    };
    const auto is_confirmed_past_row = [&](const broker::BrokerSettlement& row) -> bool {
        const std::string key = row_date_key(row);
        return !key.empty() && key < today_iso && confirmed_dates.count(key) != 0;
    };
    const auto is_t0_row = [&](const broker::BrokerSettlement& row) -> bool {
        const std::string key = row_date_key(row);
        if (!key.empty()) return key == today_iso;
        return row.t_day && *row.t_day == 0;
    };

    Money t0_broker_pay, t0_broker_recv, confirmed_past_pay, non_t0_broker_pay, non_t0_broker_recv, non_t0_broker_net;
    std::set<std::string> non_t0_posted_dates;
    for (const auto& row : bal.settlement_rows) {
        if (is_confirmed_past_row(row)) {
            if (row.amount.is_negative()) confirmed_past_pay += -row.amount;
        } else if (is_t0_row(row)) {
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
    bool include_t0 =
        before_10 || (t0_broker_pay.is_positive() && broker_payable > non_t0_broker_pay + confirmed_past_pay + kCent);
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
            if (exact_drop && !pools.broker_cash_usd.is_negative()) {
                // SinoPac Bank debits acc_balance overnight (~01:39 CST on settlement day) while Shioaji
                // settlements() still retains the T=0 row until the next day. Bank drop == exact t0_pay already
                // occurred -> exclude T=0 from reconciliation & payable to prevent 8+ hours of double deduction,
                // while keeping t0_debit_unconfirmed = true until 10:00 CST (V-01 blocks deficit ack / auto-sync).
                include_t0 = false;
                t0_debit_unconfirmed = true;
            } else {
                include_t0 = true;
                t0_debit_unconfirmed = true;
                if (!exact_drop) {
                    const Money post_with_t0 = r2(post_no_t0 - t0_need);
                    const bool pre_def = pools.broker_cash_usd.is_negative() || raw_bank < t0_need ||
                                         post_with_t0 < local_expected - surplus_tol;
                    save_watch(raw_bank, t0_need, t0_drop_tol, r2(post_with_t0 - local_expected), pre_def, false);
                }
            }
        } else if (!include_t0 && watch_ok && watch_confirmed && t0_need <= watch_t0_pay + eff_drop_tol) {
            include_t0 = false;
            record_confirmed_date(today_iso);
        } else if (!include_t0 && exact_drop && !pools.broker_cash_usd.is_negative()) {
            include_t0 = false;
            save_watch(watch_pre_bank, watch_t0_pay, eff_drop_tol, watch_pre_surplus, false, true);
            record_confirmed_date(today_iso);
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

    const Money excl_broker_pay = (!include_t0 ? t0_broker_pay : Money{}) + confirmed_past_pay;
    const Money adj_broker_pay = excl_broker_pay.is_positive() && broker_payable > non_t0_broker_pay + kCent
                                     ? r2(max_money(non_t0_broker_pay, broker_payable - excl_broker_pay))
                                     : broker_payable;
    const bool has_adj_pay = adj_broker_pay < broker_payable;
    const Money pend = r2(bal.pending_settlement);
    const Money broker_recv = r2(max_money(bal.pending_receivable, max_money(pend, Money{})));
    if (bal.settlement_rows.empty()) {
        Money sum_rec = unparseable_rec, sum_stat = unparseable_stat, sum_sell = unparseable_sell;
        for (const auto& [d, amt] : local_rec_by_date) sum_rec += amt;
        for (const auto& [d, amt] : local_stat_by_date) sum_stat += amt;
        for (const auto& [d, amt] : local_sell_by_date) sum_sell += amt;
        const bool pure_unposted = adj_broker_pay.is_zero() && broker_recv.is_zero();
        return {r2(max_money(adj_broker_pay, sum_stat)),
                r2(max_money(adj_broker_pay, sum_rec)),
                pure_unposted ? r2(sum_sell - sum_rec) : Money{},
                pure_unposted ? r2(sum_sell - sum_stat) : Money{},
                pure_unposted ? r2(sum_sell) : r2(max_money(sum_sell - broker_recv, Money{})),
                pure_unposted,
                t0_debit_unconfirmed,
                adj_broker_pay,
                has_adj_pay};
    }

    // V-P1-03 + V-P0-1: track posted settlement dates (skipping intraday T=2 placeholder row `{T:2, amount:0}`).
    std::map<std::string, Money> broker_net_by_date;
    Money unkeyed_broker_pay, unkeyed_broker_net;
    bool any_keyed = false;
    for (const auto& row : bal.settlement_rows) {
        if (is_confirmed_past_row(row) || (is_t0_row(row) && !include_t0)) continue;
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
    const bool has_net = any_keyed || !unkeyed_broker_net.is_zero() || (adj_broker_pay.is_zero() && broker_recv.is_zero());
    return {r2(max_money(combined_stat, adj_broker_pay)),
            r2(max_money(combined_rec, adj_broker_pay)),
            r2(net_reconcile),
            r2(net_reconcile_stat),
            r2(unposted_sell),
            has_net,
            t0_debit_unconfirmed,
            adj_broker_pay,
            has_adj_pay};
}

namespace {
constexpr const char* kTwFeeRebateAbsorbedKv = "tw_fee_rebate_absorbed";
}  // namespace

TwFeeRebateState load_tw_fee_rebate_state(EngineContext& ctx, const storage::AppSettings& s) {
    TwFeeRebateState st;
    if (ctx.market() != core::Market::TW || ctx.profile().paper || ctx.profile().simulated_cash) return st;
    const std::int64_t now = ctx.now_ms();
    const auto rows = ctx.db().list_recent_order_fills(core::format_iso_utc(now - 28 * core::kMsPerDay));
    const auto cal = ctx.calendar();
    const core::Ratio one = core::Ratio::from_units(1);
    const core::Ratio discount = s.tw_fee_discount.raw() < 0 ? core::Ratio{} : (s.tw_fee_discount > one ? one : s.tw_fee_discount);
    constexpr std::int64_t kRateNum = 1425;
    constexpr std::int64_t kRateDen = 1'000'000LL * Money::kScale;
    const Money kOneTwd = Money::from_units(1);
    for (const auto& r : rows) {
        core::Action act{};
        if (r.action == "BUY") act = core::Action::Buy;
        else if (r.action == "SELL") act = core::Action::Sell;
        else continue;
        if (!market::is_tw_equity_fill_unsettled_for_order(r.session_date, r.created_at, act, now, *cal, 0, 0)) continue;
        std::string trade_d;
        if (r.session_date.size() >= 10) {
            trade_d = r.session_date.substr(0, 10);
        } else {
            const auto ts_ms = core::parse_iso8601_utc_ms(r.created_at, core::NaiveTz::Utc);
            if (!ts_ms) continue;
            trade_d = core::to_iso(core::to_taipei(*ts_ms).local.date);
        }
        const Money notional = max_money(r.notional_usd, Money{});
        const Money rec_fee = max_money(r.fee_usd, Money{});
        const std::int64_t min_whole = r.delta_qty.count() >= 1000 ? 20 : 1;
        const std::int64_t stat_whole =
            std::max<std::int64_t>(core::mul_div_or_throw(notional.raw(), kRateNum, kRateDen, core::Round::Floor), min_whole);
        const Money statutory = Money::from_units(stat_whole);
        Money rec_comm = rec_fee;
        if (act == core::Action::Sell) {
            const Money disc_notional = core::mul_ratio(notional, discount, core::Round::Floor);
            const std::int64_t disc_whole = std::max<std::int64_t>(
                core::mul_div_or_throw(disc_notional.raw(), kRateNum, kRateDen, core::Round::Floor), min_whole);
            rec_comm = Money::from_units(disc_whole);
        }
        const Money row_cap = r2(max_money(statutory - rec_comm, Money{}) + kOneTwd);
        st.budget_by_date[trade_d] = r2(st.budget_by_date[trade_d] + row_cap);
    }
    if (const auto raw_kv = ctx.db().get_kv(kTwFeeRebateAbsorbedKv)) {
        const Json parsed = Json::parse(*raw_kv, nullptr, false);
        if (parsed.is_discarded() || !parsed.is_object()) {
            st.kv_corrupt = true;
            return st;
        }
        for (const auto& [k, v] : parsed.items()) {
            try {
                const Money m = Money::from_raw(storage::codec::number_to_raw(v, Money::kDecimals, {}, kTwFeeRebateAbsorbedKv));
                if (m.raw() < 0) {
                    st.kv_corrupt = true;
                    return st;
                }
                if (st.budget_by_date.count(k) != 0 && m.is_positive()) st.absorbed_by_date[k] = r2(m);
            } catch (const std::exception&) {
                st.kv_corrupt = true;
                return st;
            }
        }
    }
    return st;
}

bool consume_tw_fee_rebate_budget(EngineContext& ctx, Money shortfall, const TwFeeRebateState& st) {
    if (st.kv_corrupt) return false;
    Money rem_total;
    for (const auto& [d, cap] : st.budget_by_date) {
        const auto it = st.absorbed_by_date.find(d);
        const Money used = it == st.absorbed_by_date.end() ? Money{} : it->second;
        rem_total = r2(rem_total + max_money(cap - used, Money{}));
    }
    if (shortfall <= kCent || shortfall > rem_total) return false;
    Money left = r2(shortfall);
    std::map<std::string, Money> updated = st.absorbed_by_date;
    for (const auto& [d, cap] : st.budget_by_date) {
        if (!left.is_positive()) break;
        const Money used = updated.count(d) ? updated[d] : Money{};
        const Money room = r2(max_money(cap - used, Money{}));
        if (!room.is_positive()) continue;
        const Money take = r2(min_money(room, left));
        updated[d] = r2(used + take);
        left = r2(left - take);
    }
    if (left > kCent) return false;
    Json out = Json::object();
    for (const auto& [d, amt] : updated) out[d] = money_json(amt);
    ctx.db().set_kv(kTwFeeRebateAbsorbedKv, out.dump(), ctx.now_iso());
    return true;
}

void mark_tw_fee_rebate_absorbed_up_to(EngineContext& ctx, const storage::AppSettings& s, Money downward_alignment) {
    if (ctx.market() != core::Market::TW || ctx.profile().paper || ctx.profile().simulated_cash) return;
    if (downward_alignment <= kCent) return;
    const TwFeeRebateState st = load_tw_fee_rebate_state(ctx, s);
    if (st.kv_corrupt || st.budget_by_date.empty()) return;
    Money rem_total;
    for (const auto& [d, cap] : st.budget_by_date) {
        const auto it = st.absorbed_by_date.find(d);
        const Money used = it == st.absorbed_by_date.end() ? Money{} : it->second;
        rem_total = r2(rem_total + max_money(cap - used, Money{}));
    }
    const Money take = r2(min_money(downward_alignment, rem_total));
    if (take > kCent) (void)consume_tw_fee_rebate_budget(ctx, take, st);
}

}  // namespace gt::engine
