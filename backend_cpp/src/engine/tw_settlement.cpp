// GridTrader route C - TW T+2 post-settlement payable & T=0 bank-debit verification (see cash_gate.hpp).
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"
#include "engine/order_sync.hpp"
#include "engine/us_settlement.hpp"

#include "core/civil_time.hpp"
#include "core/log.hpp"
#include "market/settlement.hpp"
#include "storage/codec_common.hpp"

#include <map>
#include <set>

namespace gt::engine {

TwCombinedPayable tw_combined_payable(EngineContext& ctx, const broker::BrokerAccountBalance& bal, Money broker_payable,
                                      bool assume_today_t0_confirmed) {
    if (ctx.market() != core::Market::TW || ctx.profile().paper || ctx.profile().simulated_cash) {
        const Money raw_recv = r2(max_money(bal.pending_receivable, max_money(r2(bal.pending_settlement), Money{})));
        return {broker_payable, broker_payable, {}, {}, {}, false, false, broker_payable, false, raw_recv, false, {}, "", false};
    }
    const std::int64_t now = ctx.now_ms();
    const auto taipei = core::to_taipei(now).local;
    const core::CivilDate today = taipei.date;
    const std::string today_iso = core::to_iso(today);
    const bool before_10 = taipei.time.hour < 10;
    const auto cal = ctx.calendar();

    const std::string t1_iso = core::to_iso(cal->add_settlement_days(today, 1));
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
    static constexpr const char* kT0WatchKv = "tw_t0_settlement_watch";
    static constexpr const char* kT1NextWatchKv = "tw_t1_next_settlement_watch";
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
    } catch (const std::exception& ex) {
        log_event(core::LogLevel::Warn, "tw_t0_confirmed_dates_read_failed", {{"error", ex.what()}});
    }
    if (assume_today_t0_confirmed) confirmed_dates.insert(today_iso);
    // CRO-P2-04: atomic dual-KV persistence for watch + confirmed_dates; returns false on DB error so caller fails closed.
    const auto persist_tw_watch = [&](const std::optional<Json>& watch_obj, const std::string& confirm_date,
                                      const char* kv_key = kT0WatchKv) -> bool {
        if (ctx.db().read_only() || assume_today_t0_confirmed) return true;
        std::set<std::string> next_cd = confirmed_dates;
        bool cd_changed = false;
        if (confirm_date.size() >= 10 && next_cd.count(confirm_date) == 0) {
            next_cd.insert(confirm_date);
            while (next_cd.size() > 14) next_cd.erase(next_cd.begin());
            cd_changed = true;
        }
        if (!watch_obj && !cd_changed) return true;
        try {
            ctx.db().atomic([&] {
                if (watch_obj) ctx.db().set_kv(kv_key, watch_obj->dump(), ctx.now_iso());
                if (cd_changed) {
                    Json arr = Json::array();
                    for (const auto& d : next_cd) arr.push_back(d);
                    ctx.db().set_kv(kT0ConfirmedDatesKv, arr.dump(), ctx.now_iso());
                }
            });
            if (cd_changed) confirmed_dates = std::move(next_cd);
            return true;
        } catch (const std::exception& ex) {
            log_event(core::LogLevel::Warn, "tw_t0_watch_persist_failed",
                      {{"key", kv_key}, {"confirm_date", confirm_date}, {"error", ex.what()}});
            return false;
        }
    };
    // CRO-P1-01: any row dated strictly before today_iso is a dirty Shioaji lingering row (never a future payable).
    const auto is_confirmed_past_row = [&](const broker::BrokerSettlement& row) -> bool {
        const std::string key = row_date_key(row);
        return !key.empty() && key < today_iso;
    };
    const auto is_t0_row = [&](const broker::BrokerSettlement& row) -> bool {
        const std::string key = row_date_key(row);
        if (!key.empty()) return key == today_iso;
        return row.t_day && *row.t_day == 0;
    };

    Money t0_broker_pay, t0_broker_recv, confirmed_past_pay, confirmed_past_recv;
    Money non_t0_broker_pay, non_t0_broker_recv, non_t0_broker_net, t1_broker_net;
    std::set<std::string> non_t0_posted_dates;
    for (const auto& row : bal.settlement_rows) {
        if (is_confirmed_past_row(row)) {
            if (row.amount.is_negative()) confirmed_past_pay += -row.amount;
            else if (row.amount.is_positive()) confirmed_past_recv += row.amount;
        } else if (is_t0_row(row)) {
            if (row.amount.is_negative()) t0_broker_pay += -row.amount;
            else if (row.amount.is_positive()) t0_broker_recv += row.amount;
        } else {
            const std::string key = row_date_key(row);
            if (is_intraday_t2_placeholder(row, key)) continue;
            non_t0_broker_net += row.amount;
            if (row.amount.is_negative()) non_t0_broker_pay += -row.amount;
            else if (row.amount.is_positive()) non_t0_broker_recv += row.amount;
            if (!key.empty()) {
                non_t0_posted_dates.insert(key);
                if (key == t1_iso) t1_broker_net += row.amount;
            }
        }
    }

    const Money pend_raw = r2(bal.pending_settlement);
    const Money raw_broker_recv = r2(max_money(bal.pending_receivable, max_money(pend_raw, Money{})));
    // V-P0-01 + V-P1-01 + CRO-P1-01..03: bidirectional Taipei-day T=0 settlement watch with T-1 baseline fallback.
    const bool t0_pay_in_bp = t0_broker_pay.is_positive() && broker_payable > non_t0_broker_pay + confirmed_past_pay + kCent;
    const bool t0_recv_in_br =
        t0_broker_recv.is_positive() && raw_broker_recv > non_t0_broker_recv + confirmed_past_recv + kCent;
    bool include_t0 = before_10 || t0_pay_in_bp || t0_recv_in_br;
    bool t0_debit_unconfirmed = false;
    const Money t0_net_local_pay = max_money(t0_local_stat - t0_local_sell, Money{});
    const Money t0_need = max_money(t0_broker_pay, t0_net_local_pay);
    const Money t0_net_local_recv = max_money(t0_local_sell - t0_local_rec, Money{});
    // CRO-R1-01: when broker already posted T=0 receivable, the bank credits statutory t0_broker_recv (NOT discounted
    // t0_net_local_recv, which is higher by monthly-rebate fee diff > NT$5 on any sell >= NT$5,000).
    const Money t0_recv_need =
        t0_need.is_positive() ? Money{} : (t0_broker_recv.is_positive() ? t0_broker_recv : t0_net_local_recv);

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
    // CRO-P1-02: include unabsorbed T=0 statutory-minus-discounted fee diff in surplus_tol while keeping drop_tol strict!
    const Money t0_fee_diff = r2(max_money(t0_local_stat - t0_local_rec, Money{}) + t0_sell_comm);
    const auto make_watch_json = [&](const std::string& d_iso, const std::string& side, Money pre_b, Money amt,
                                     Money dtol, Money pre_s, bool pre_def, bool conf) -> Json {
        return Json{{"date", d_iso},          {"side", side},
                    {"pre_10_bank_raw", pre_b.raw()}, {"t0_pay_raw", amt.raw()},
                    {"t0_drop_tol_raw", dtol.raw()},  {"pre_10_surplus_raw", pre_s.raw()},
                    {"pre_10_had_deficit", pre_def},  {"debit_confirmed", conf}};
    };
    const auto load_watch_for = [&](const std::string& want_date, const std::string& want_side, bool& ok, bool& pre_def,
                                    bool& conf, bool& has_surplus, bool& has_dtol, Money& pre_bank, Money& t0_amt,
                                    Money& pre_surplus, Money& dtol) {
        for (const char* k : {kT0WatchKv, kT1NextWatchKv}) {
            try {
                if (const auto raw_kv = ctx.db().get_kv(k)) {
                    const Json w = Json::parse(*raw_kv, nullptr, false);
                    const std::string w_side = w.is_object() ? w.value("side", std::string("pay")) : std::string();
                    if (w.is_object() && w.value("date", std::string()) == want_date && w_side == want_side) {
                        pre_bank = Money::from_raw(w.value("pre_10_bank_raw", std::int64_t{0}));
                        t0_amt = Money::from_raw(w.value("t0_pay_raw", std::int64_t{0}));
                        has_surplus = w.contains("pre_10_surplus_raw");
                        pre_surplus = Money::from_raw(w.value("pre_10_surplus_raw", std::int64_t{0}));
                        has_dtol = w.contains("t0_drop_tol_raw");
                        dtol = Money::from_raw(w.value("t0_drop_tol_raw", std::int64_t{0}));
                        pre_def = w.value("pre_10_had_deficit", true);
                        conf = w.value("debit_confirmed", false);
                        ok = t0_amt.is_positive();
                        if (ok) return;
                    }
                }
            } catch (const std::exception&) {
            }
        }
    };

    if (t0_need.is_positive()) {
        // P0-1 + CRO-P1-02: strict drop_tol (NT$5 when broker posted) guards drop_ok, while surplus_tol includes t0_fee_diff.
        const Money t0_drop_tol = t0_broker_pay.is_positive()
                                      ? Money::from_units(5)
                                      : max_money(r2(t0_fee_diff + Money::from_units(5)), Money::from_units(5));
        bool watch_ok = false, watch_pre_def = true, watch_confirmed = false, watch_has_surplus = false, watch_has_dtol = false;
        Money watch_pre_bank, watch_t0_pay, watch_pre_surplus, watch_drop_tol;
        load_watch_for(today_iso, "pay", watch_ok, watch_pre_def, watch_confirmed, watch_has_surplus, watch_has_dtol,
                       watch_pre_bank, watch_t0_pay, watch_pre_surplus, watch_drop_tol);
        const Money eff_drop_tol = (watch_has_dtol && watch_drop_tol.is_positive()) ? watch_drop_tol : t0_drop_tol;
        const Money surplus_tol = max_money(r2(eff_drop_tol + posted_fee_diff + t0_fee_diff), Money::from_units(5));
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
        const bool confirmed_match =
            confirmed_dates.count(today_iso) != 0 || (watch_ok && watch_confirmed && t0_need <= watch_t0_pay + eff_drop_tol);
        // CRO-P1-01: post-10:00 cold-start/restart recovery when bank >= t0_need (cannot bounce) & post_no_t0 == local.
        const bool cold_post_debit_ok = !before_10 && !include_t0 && (!watch_ok || watch_pre_def) &&
                                        !pools.broker_cash_usd.is_negative() && raw_bank >= t0_need &&
                                        t0_need > r2(surplus_tol + surplus_tol) &&
                                        abs_money(post_no_t0 - local_expected) <= surplus_tol;
        if (before_10) {
            if (confirmed_match && persist_tw_watch(std::nullopt, today_iso)) {
                include_t0 = false;
                t0_debit_unconfirmed = false;
            } else if (exact_drop && !pools.broker_cash_usd.is_negative() &&
                       persist_tw_watch(make_watch_json(today_iso, "pay", watch_pre_bank, watch_t0_pay, eff_drop_tol,
                                                        watch_pre_surplus, false, true),
                                        today_iso)) {
                include_t0 = false;
                t0_debit_unconfirmed = false;
            } else {
                include_t0 = true;
                t0_debit_unconfirmed = true;
                if (!exact_drop && !confirmed_match) {
                    const Money post_with_t0 = r2(post_no_t0 - t0_need);
                    const bool pre_def = pools.broker_cash_usd.is_negative() || raw_bank < t0_need ||
                                         post_with_t0 < local_expected - surplus_tol;
                    // CRO-P1-03: never clobber an existing healthy pre-debit baseline with a degraded/deficit snapshot.
                    if (!watch_ok || watch_pre_def || !pre_def) {
                        (void)persist_tw_watch(make_watch_json(today_iso, "pay", raw_bank, t0_need, t0_drop_tol,
                                                               r2(post_with_t0 - local_expected), pre_def, false),
                                               "");
                    }
                }
            }
        } else if (!include_t0 && confirmed_match && persist_tw_watch(std::nullopt, today_iso)) {
            include_t0 = false;
        } else if (!include_t0 && exact_drop && !pools.broker_cash_usd.is_negative() &&
                   persist_tw_watch(make_watch_json(today_iso, "pay", watch_pre_bank, watch_t0_pay, eff_drop_tol,
                                                    watch_pre_surplus, false, true),
                                    today_iso)) {
            include_t0 = false;
        } else if (cold_post_debit_ok &&
                   persist_tw_watch(make_watch_json(today_iso, "pay", r2(raw_bank + t0_need), t0_need, t0_drop_tol,
                                                    cur_surplus, false, true),
                                    today_iso)) {
            include_t0 = false;
        } else {
            include_t0 = true;
            t0_debit_unconfirmed = true;
        }
    } else if (t0_recv_need.is_positive()) {
        // CRO-P1-01: bidirectional T=0 SELL receivable verification prevents pre-10 early credit or next-day lingering
        // positive settlement rows from double-counting +S into broker_cash_usd!
        const Money t0_rise_tol = t0_broker_recv.is_positive()
                                      ? Money::from_units(5)
                                      : max_money(r2(t0_fee_diff + Money::from_units(5)), Money::from_units(5));
        bool watch_ok = false, watch_pre_def = true, watch_confirmed = false, watch_has_surplus = false, watch_has_dtol = false;
        Money watch_pre_bank, watch_t0_recv, watch_pre_surplus, watch_drop_tol;
        load_watch_for(today_iso, "recv", watch_ok, watch_pre_def, watch_confirmed, watch_has_surplus, watch_has_dtol,
                       watch_pre_bank, watch_t0_recv, watch_pre_surplus, watch_drop_tol);
        const Money eff_rise_tol = (watch_has_dtol && watch_drop_tol.is_positive()) ? watch_drop_tol : t0_rise_tol;
        const Money surplus_tol = max_money(r2(eff_rise_tol + posted_fee_diff + t0_fee_diff), Money::from_units(5));
        const Money post_no_t0 = r2(raw_bank + future_net);
        const Money cur_surplus = r2(post_no_t0 - local_expected);
        const Money rise = r2(raw_bank - watch_pre_bank);
        const bool rise_ok = rise.is_positive() &&
                             (watch_t0_recv <= eff_rise_tol
                                  ? (rise >= watch_t0_recv && rise <= r2(watch_t0_recv + eff_rise_tol))
                                  : (rise >= r2(watch_t0_recv - eff_rise_tol) && rise <= r2(watch_t0_recv + eff_rise_tol)));
        const bool exact_credit = watch_ok && !watch_pre_def && watch_has_surplus && rise_ok &&
                                  abs_money(cur_surplus - watch_pre_surplus) <= surplus_tol &&
                                  post_no_t0 >= local_expected - surplus_tol;
        const bool confirmed_match =
            confirmed_dates.count(today_iso) != 0 || (watch_ok && watch_confirmed && t0_recv_need <= watch_t0_recv + eff_rise_tol);
        if (before_10) {
            if (confirmed_match && persist_tw_watch(std::nullopt, today_iso)) {
                include_t0 = false;
                t0_debit_unconfirmed = false;
            } else if (exact_credit && !pools.broker_cash_usd.is_negative() &&
                       persist_tw_watch(make_watch_json(today_iso, "recv", watch_pre_bank, watch_t0_recv, eff_rise_tol,
                                                        watch_pre_surplus, false, true),
                                        today_iso)) {
                include_t0 = false;
                t0_debit_unconfirmed = false;
            } else {
                include_t0 = true;
                t0_debit_unconfirmed = true;
                if (!exact_credit && !confirmed_match) {
                    const Money post_with_t0 = r2(post_no_t0 + t0_recv_need);
                    const bool pre_def = pools.broker_cash_usd.is_negative() || post_with_t0 < local_expected - surplus_tol;
                    // CRO-R1-01: protect healthy pre-credit baseline from being clobbered after bank already credited.
                    const bool post_credit_jump =
                        (watch_ok && !watch_pre_def && raw_bank > watch_pre_bank + eff_rise_tol) ||
                        post_with_t0 > local_expected + surplus_tol;
                    if (!post_credit_jump && (!watch_ok || watch_pre_def || !pre_def)) {
                        (void)persist_tw_watch(make_watch_json(today_iso, "recv", raw_bank, t0_recv_need, t0_rise_tol,
                                                               r2(post_with_t0 - local_expected), pre_def, false),
                                               "");
                    }
                }
            }
        } else if (!t0_recv_in_br && (confirmed_match || exact_credit || post_no_t0 >= local_expected - surplus_tol)) {
            // Post-10:00 SELL receivable already dropped by parse_tw_balance & bank reflects credited cash: excluding +S
            // is strictly conservative and persisting today_iso prevents next-day lingering positive rows from minting.
            const std::optional<Json> wj =
                exact_credit
                    ? std::optional<Json>(make_watch_json(today_iso, "recv", watch_pre_bank, watch_t0_recv, eff_rise_tol,
                                                          watch_pre_surplus, false, true))
                    : std::nullopt;
            if (persist_tw_watch(wj, today_iso)) {
                include_t0 = false;
                t0_debit_unconfirmed = false;
            } else {
                include_t0 = false;
                t0_debit_unconfirmed = true;
            }
        } else {
            // CRO-R1-01: post-10:00 unconfirmed SELL must NEVER optimistically add +S back (could mask a real deficit).
            include_t0 = false;
            t0_debit_unconfirmed = true;
        }
    }
    // CRO-P1-03 + CRO-P1-01: pre-record healthy T-1 cross-day baseline for next business day (`t1_iso`); after 10:00 CST
    // save even if today's T=0 had an ambiguous deposit/restart so tomorrow never suffers a cross-day domino lock!
    if ((!t0_debit_unconfirmed || !before_10) && !t1_broker_net.is_zero() && !pools.broker_cash_usd.is_negative()) {
        const std::string t1_side = t1_broker_net.is_negative() ? "pay" : "recv";
        const Money t1_amt = t1_broker_net.is_negative() ? -t1_broker_net : t1_broker_net;
        const Money t1_tol = max_money(r2(Money::from_units(5) + posted_fee_diff), Money::from_units(5));
        const Money post_all = r2(raw_bank + future_net);
        const bool t1_pre_def = (t1_side == "pay" && raw_bank < t1_amt) || post_all < local_expected - t1_tol;
        if (!t1_pre_def || raw_bank.is_positive()) {
            // P2-A: if a non-zero T-1 balance later enters deficit, overwrite pre_10_had_deficit=true so an evening
            // withdrawal matching t1_amt cannot fake exact_drop next morning; 0.00 maintenance glitches never clobber.
            (void)persist_tw_watch(make_watch_json(t1_iso, t1_side, raw_bank, t1_amt, Money::from_units(5),
                                                   r2(post_all - local_expected), t1_pre_def, false),
                                   "", kT1NextWatchKv);
        }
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
    const Money excl_broker_recv = (!include_t0 ? t0_broker_recv : Money{}) + confirmed_past_recv;
    const Money broker_recv = excl_broker_recv.is_positive() && raw_broker_recv > non_t0_broker_recv + kCent
                                  ? r2(max_money(non_t0_broker_recv, raw_broker_recv - excl_broker_recv))
                                  : raw_broker_recv;
    const bool has_adj_recv = broker_recv < raw_broker_recv;
    if (bal.settlement_rows.empty()) {
        Money sum_rec = unparseable_rec, sum_stat = unparseable_stat, sum_sell = unparseable_sell;
        for (const auto& [d, amt] : local_rec_by_date) sum_rec += amt;
        for (const auto& [d, amt] : local_stat_by_date) sum_stat += amt;
        for (const auto& [d, amt] : local_sell_by_date) sum_sell += amt;
        const bool pure_unposted = adj_broker_pay.is_zero() && broker_recv.is_zero();
        const Money t0_p_amt = t0_need.is_positive()
                                   ? (t0_broker_pay.is_positive() ? t0_broker_pay : t0_need)
                                   : (t0_broker_recv.is_positive() ? t0_broker_recv : t0_recv_need);
        const std::string t0_p_side = t0_need.is_positive() ? "pay" : (t0_recv_need.is_positive() ? "recv" : "");
        return {r2(max_money(adj_broker_pay, sum_stat)),
                r2(max_money(adj_broker_pay, sum_rec)),
                pure_unposted ? r2(sum_sell - sum_rec) : Money{},
                pure_unposted ? r2(sum_sell - sum_stat) : Money{},
                pure_unposted ? r2(sum_sell) : r2(max_money(sum_sell - broker_recv, Money{})),
                pure_unposted,
                t0_debit_unconfirmed,
                adj_broker_pay,
                has_adj_pay,
                broker_recv,
                has_adj_recv,
                t0_p_amt,
                t0_p_side,
                before_10};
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
    const Money t0_p_amt = t0_need.is_positive()
                               ? (t0_broker_pay.is_positive() ? t0_broker_pay : t0_need)
                               : (t0_broker_recv.is_positive() ? t0_broker_recv : t0_recv_need);
    const std::string t0_p_side = t0_need.is_positive() ? "pay" : (t0_recv_need.is_positive() ? "recv" : "");
    return {r2(max_money(combined_stat, adj_broker_pay)),
            r2(max_money(combined_rec, adj_broker_pay)),
            r2(net_reconcile),
            r2(net_reconcile_stat),
            r2(unposted_sell),
            has_net,
            t0_debit_unconfirmed,
            adj_broker_pay,
            has_adj_pay,
            broker_recv,
            has_adj_recv,
            t0_p_amt,
            t0_p_side,
            before_10};
}

namespace {
constexpr const char* kTwFeeRebateAbsorbedKv = "tw_fee_rebate_absorbed";
}  // namespace

TwFeeRebateState load_tw_fee_rebate_state(EngineContext& ctx, const storage::AppSettings& s,
                                          const broker::BrokerAccountBalance* bal) {
    TwFeeRebateState st;
    if (ctx.market() != core::Market::TW || ctx.profile().paper || ctx.profile().simulated_cash) return st;
    const std::int64_t now = ctx.now_ms();
    const core::CivilDate today = core::to_taipei(now).local.date;
    const auto rows = ctx.db().list_recent_order_fills(core::format_iso_utc(now - 28 * core::kMsPerDay));
    const auto cal = ctx.calendar();
    std::set<std::string> posted_settle_dates;
    const bool filter_by_posted = bal != nullptr && !bal->settlement_rows.empty();
    if (filter_by_posted) {
        for (const auto& sr : bal->settlement_rows) {
            if (sr.amount.is_zero()) continue;
            if (!sr.date.empty()) {
                posted_settle_dates.insert(sr.date);
            } else if (sr.t_day && *sr.t_day >= 0 && *sr.t_day <= 5) {
                posted_settle_dates.insert(core::to_iso(cal->add_settlement_days(today, *sr.t_day)));
            }
        }
    }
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
        // CRO-P1-02: include SELL fills through T=0 settlement day (today <= *settle), because the bank debits
        // netted BUY+SELL statutory commissions on T=0 morning (01:39-10:00 CST) even though SELL proceeds are
        // not advanced for buying power on T=0. When per-date broker rows exist, only include dates whose statutory
        // settlement has actually been posted by the broker or debited on T=0 (never unposted intraday T+0 fills).
        const auto settle = market::tw_equity_fill_settlement_date_for_order(r.session_date, r.created_at, *cal, 0, 0);
        if (!settle) {
            if (act != core::Action::Buy || filter_by_posted) continue;
        } else if (today > *settle) {
            continue;
        } else if (filter_by_posted && today != *settle && posted_settle_dates.count(core::to_iso(*settle)) == 0) {
            continue;
        }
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

Money tw_unabsorbed_fee_rebate_headroom(EngineContext& ctx, const storage::AppSettings& s,
                                        const broker::BrokerAccountBalance* bal) {
    if (ctx.market() != core::Market::TW || ctx.profile().paper || ctx.profile().simulated_cash) return Money{};
    const TwFeeRebateState st = load_tw_fee_rebate_state(ctx, s, bal);
    if (st.kv_corrupt || st.budget_by_date.empty()) return Money{};
    Money rem_total;
    for (const auto& [d, cap] : st.budget_by_date) {
        const auto it = st.absorbed_by_date.find(d);
        const Money used = it == st.absorbed_by_date.end() ? Money{} : it->second;
        rem_total = r2(rem_total + max_money(cap - used, Money{}));
    }
    return rem_total;
}

bool tw_resting_sync_allowed(const EngineContext& ctx, const broker::BrokerAccountBalance& bal) {
    return ctx.market() == core::Market::TW && !ctx.profile().paper && !ctx.profile().simulated_cash &&
           !bal.buy_settlements_prefunded && bal.total_cash.has_value();
}

// CRO-P1-05 + AUD-P1-03: safe resting SELLs never block sync; US safe resting 0-fill BUYs unlock sync when
// settlements are verified and no BUY fill occurred within the 90s balance propagation window (post_snap + recheck guard races).
RestingSyncPolicy resting_sync_policy(EngineContext& ctx, const broker::BrokerAccountBalance& bal) {
    if (ctx.profile().paper || ctx.profile().simulated_cash || !bal.total_cash.has_value()) return {};
    if (tw_resting_sync_allowed(ctx, bal)) return {true, true};
    if (bal.buy_settlements_prefunded) {
        if (!bal.settlement_verified) return {true, false};
        bool fresh_buy_fill = false;
        for (const auto& r : ctx.db().list_recent_order_fills(core::format_iso_utc(ctx.now_ms() - 90'000))) {
            if (r.action == "BUY") { fresh_buy_fill = true; break; }
        }
        return {true, !fresh_buy_fill};
    }
    return {};
}

bool is_tw_resting_order_safe(const storage::OrderRecord& o) {
    if (o.broker_order_id.empty() || o.user_cancel_requested) return false;
    return o.status == core::OrderStatus::Submitted ||
           (o.status == core::OrderStatus::PartiallyFilled && !o.tentative_fill_price);
}

bool has_blocking_post_snap(EngineContext& ctx, bool allow_tw_resting,
                            const std::vector<storage::OrderRecord>& open_orders, std::string* out_detail) {
    const auto& ps = ctx.balance().post_snap;
    if (ps.empty()) return false;
    std::set<std::string> syms;
    bool has_open = false;
    std::size_t n = 0;
    for (const auto& [oid, meta] : ps) {
        const auto it = std::find_if(open_orders.begin(), open_orders.end(), [&](const auto& o) { return o.id == oid; });
        if (allow_tw_resting && !meta.closed_pending_drop && it != open_orders.end() && is_tw_resting_order_safe(*it)) continue;
        ++n;
        if (!meta.closed_pending_drop) has_open = true;
        if (it != open_orders.end() && !it->symbol.empty()) syms.insert(it->symbol);
    }
    if (n == 0) return false;
    if (out_detail) {
        std::string sp;
        for (const auto& s : syms) sp += (sp.empty() ? "" : "、") + s;
        *out_detail = "剛送出或剛成交的委託（" + (!sp.empty() ? sp : ("共 " + std::to_string(n) + " 筆")) +
                      "）尚待券商更新最新餘額，系統將於最長約 " + std::string(has_open ? "90" : "60") + " 秒內自動解除鎖定，屆時再重試即可";
    }
    return true;
}

bool recheck_tw_resting_orders_after_balance(EngineContext& ctx, const broker::BrokerAccountBalance& bal,
                                             std::uint64_t gen_before, std::string* out_err) {
    const RestingSyncPolicy pol = resting_sync_policy(ctx, bal);
    if (!pol.allow_safe_sell && !pol.allow_safe_buy) return true;
    const auto open_s = ctx.db().list_open_orders_safe();
    if (!open_s.corrupt.empty()) {
        if (out_err) *out_err = "帳本存在損毀資料列，禁止覆寫本機交割戶餘額";
        return false;
    }
    if (open_s.valid.empty()) return true;
    bool err = false;
    try {
        (void)sync_broker_orders(ctx, false, true, &err);
    } catch (const std::exception&) {
        err = true;
    }
    if (err) {
        if (out_err) *out_err = "同步期間委託回報二次核對異常，請重新同步交割戶餘額";
        return false;
    }
    if (ctx.balance().gen != gen_before) {
        if (out_err) *out_err = "同步期間偵測到委託成交或餘額變動，請重新操作以取得最新餘額";
        return false;
    }
    return true;
}

bool validate_tw_t0_manual_confirm(EngineContext& ctx, const broker::BrokerAccountBalance& bal, std::string* out_err) {
    if (ctx.market() != core::Market::TW || ctx.profile().paper || ctx.profile().simulated_cash ||
        bal.buy_settlements_prefunded) return true;
    if (!bal.settlement_verified) {
        if (out_err) *out_err = "券商未交割明細查詢異常，暫無法確認今日交割狀態，請待恢復後再試";
        return false;
    }
    const Money raw_bank = bal.total_cash ? r2(*bal.total_cash) : r2(bal.available_cash);
    const storage::AccountPools p = ctx.pools();
    const Money loc = r2(max_money(p.broker_cash_usd, Money{}) + max_money(p.skimmed_cash_pool_usd, Money{}));
    if (raw_bank.is_zero() && loc > Money::from_units(500)) {
        if (out_err) *out_err = "永豐交割戶目前回傳餘額為 NT$0.00（疑似夜間維護），禁止確認今日交割並覆寫餘額";
        return false;
    }
    return true;
}

bool confirm_tw_t0_settlement_manually(EngineContext& ctx, const broker::BrokerAccountBalance& bal, std::string* out_err) {
    if (ctx.market() != core::Market::TW || ctx.profile().paper || ctx.profile().simulated_cash ||
        bal.buy_settlements_prefunded) return true;
    if (!validate_tw_t0_manual_confirm(ctx, bal, out_err)) return false;
    const Money raw_bank = bal.total_cash ? r2(*bal.total_cash) : r2(bal.available_cash);
    const storage::AccountPools p = ctx.pools();
    const Money loc = r2(max_money(p.broker_cash_usd, Money{}) + max_money(p.skimmed_cash_pool_usd, Money{}));
    const std::string today_iso = core::to_iso(core::to_taipei(ctx.now_ms()).local.date);
    std::set<std::string> dates;
    try {
        if (const auto raw_cd = ctx.db().get_kv("tw_t0_confirmed_dates")) {
            const Json arr = Json::parse(*raw_cd, nullptr, false);
            if (arr.is_array()) {
                for (const auto& v : arr) { if (v.is_string()) dates.insert(v.get<std::string>()); }
            }
        }
        dates.insert(today_iso);
        while (dates.size() > 14) dates.erase(dates.begin());
        Json out_arr = Json::array();
        for (const auto& d : dates) out_arr.push_back(d);
        const std::string now_s = ctx.now_iso();
        ctx.db().atomic([&] {
            ctx.db().set_kv("tw_t0_confirmed_dates", out_arr.dump(), now_s);
            ctx.db().delete_kv("tw_t0_settlement_watch");
        });
        log_event(core::LogLevel::Info, "tw_t0_operator_confirmed",
                  {{"date", today_iso}, {"bank_balance", fmt2(raw_bank)}, {"local_expected", fmt2(loc)}});
        return true;
    } catch (const std::exception& ex) {
        if (out_err) *out_err = "寫入今日交割確認狀態失敗：" + std::string(ex.what());
        return false;
    }
}

std::string tw_t0_unconfirmed_message(const EngineContext& ctx, bool for_deficit_ack) {
    const bool before_10 = core::to_taipei(ctx.now_ms()).local.time.hour < 10;
    const char* action = for_deficit_ack ? "登記短少原因" : "同步交割戶餘額";
    if (before_10) {
        return std::string("今日台股 T+2 到期交割款尚待確認銀行是否已扣款／入帳（通常於上午 10:00 前自動確認；若您已核對永豐網銀確認已完成交割，可點選「確認今日交割已完成並同步」立即解除）後再") +
               action;
    }
    return std::string("今日台股 T+2 交割款因同時有其他出入金或缺少扣款前基準，系統無法自動判斷銀行是否已交割；請核對永豐網銀確認今日交割已完成後，點選「確認今日交割已完成並同步」即可立即解除並") +
           action;
}

}  // namespace gt::engine
