// GridTrader route C - unified TW/US trade deal parser (C02, M13, M15, H17):
//   - Decouples valid deal quantity accumulation from price validation so unpriced deals NEVER drop filled shares.
//   - Uses strictly checked integer / 128-bit arithmetic (zero signed overflow UB on TW or US).
//   - Detects contradictory duplicate deal seqs and sorts multi-deal lists chronologically by (ts_utc_ms, seq, idx).
#include "broker/shioaji_common.hpp"
#include "broker/shioaji_deal_evidence.hpp"
#include "broker/shioaji_identity.hpp"
#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "storage/execution_order.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <limits>
#include <map>
#include <string>

namespace gt::broker {
namespace {

std::optional<std::int64_t> parse_deal_ts_ms(const FeedJson& v, bool is_tw) {
    if (v.is_null() || v.is_boolean()) return std::nullopt;
    if (v.is_number_integer() || v.is_number_unsigned()) {
        const auto raw_opt = wire_int(v);
        if (!raw_opt || *raw_opt <= 0) return std::nullopt;
        const std::int64_t raw = *raw_opt;
        if (raw >= 1'000'000'000'000'000'000LL) return raw / 1'000'000LL;  // ns
        if (raw >= 1'000'000'000'000'000LL) return raw / 1'000LL;          // us
        if (raw >= 1'000'000'000'000LL) return raw;                        // ms
        if (raw >= 1'000'000'000LL && raw <= 4'102'444'800LL) return raw * 1'000LL;  // s
        return std::nullopt;
    }
    if (v.is_string()) {
        const std::string s(core::text::py_strip(v.get_ref<const std::string&>()));
        if (s.empty()) return std::nullopt;
        if (auto utc = iso_deal_utc_ms(s, is_tw)) return utc;
        // Handle plain epoch string if broker serialized int as string.
        if (const auto raw = wire_int(v); raw && *raw > 0) {
            return parse_deal_ts_ms(FeedJson(*raw), is_tw);
        }
    }
    return std::nullopt;
}


std::string parse_trade_date_ymd_fallback(std::string_view raw) {
    const std::string_view s = core::text::py_strip(raw);
    if (s.size() == 10 && s[4] == '-' && s[7] == '-' && core::parse_iso_date(s).has_value()) return std::string(s);
    if (s.size() == 8) {
        for (char c : s) {
            if (c < '0' || c > '9') return {};
        }
        std::string iso = std::string(s.substr(0, 4)) + "-" + std::string(s.substr(4, 2)) + "-" + std::string(s.substr(6, 2));
        if (core::parse_iso_date(iso).has_value()) return iso;
    }
    return {};
}

}  // namespace

// R7-18: strict zero-loss non-negative 8-dp quantity parser (rejects ANY non-zero digits past 8 dp!).
std::optional<core::Ratio> strict_exact_qty_ratio(const FeedJson& v) {
    if (v.is_null() || v.is_boolean()) return std::nullopt;
    if (v.is_number_integer()) {
        const std::int64_t i = v.get<std::int64_t>();
        if (i < 0) return std::nullopt;
        try {
            return core::Ratio::from_raw(core::checked_mul(i, core::Ratio::kScale));
        } catch (const std::exception&) {
            return std::nullopt;
        }
    }
    if (v.is_number_unsigned()) {
        const std::uint64_t u = v.get<std::uint64_t>();
        if (u > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max() / core::Ratio::kScale)) return std::nullopt;
        return core::Ratio::from_raw(static_cast<std::int64_t>(u) * core::Ratio::kScale);
    }
    if (v.is_string()) {
        const std::string_view s = core::text::py_strip(v.get_ref<const std::string&>());
        if (s.empty() || s.front() == '-' || s.front() == '+') return std::nullopt;
        const auto dot = s.find('.');
        const std::string_view whole = dot == std::string_view::npos ? s : s.substr(0, dot);
        const std::string_view frac = dot == std::string_view::npos ? std::string_view{} : s.substr(dot + 1);
        if (whole.empty() || (dot != std::string_view::npos && frac.empty())) return std::nullopt;
        for (char c : whole) {
            if (c < '0' || c > '9') return std::nullopt;
        }
        for (char c : frac) {
            if (c < '0' || c > '9') return std::nullopt;
        }
        for (std::size_t i = 8; i < frac.size(); ++i) {
            if (frac[i] != '0') return std::nullopt;
        }
        try {
            std::int64_t w_val = 0;
            for (char c : whole) w_val = core::checked_add(core::checked_mul(w_val, 10), static_cast<std::int64_t>(c - '0'));
            std::int64_t f_val = 0;
            for (std::size_t i = 0; i < 8; ++i) f_val = f_val * 10 + (i < frac.size() ? (frac[i] - '0') : 0);
            return core::Ratio::from_raw(core::checked_add(core::checked_mul(w_val, core::Ratio::kScale), f_val));
        } catch (const std::exception&) {
            return std::nullopt;
        }
    }
    return std::nullopt;
}

TradeDates parse_trade_dates(const FeedJson& order, const FeedJson& status, bool is_tw) {
    TradeDates result;
    const auto accept = [&](const std::string& day) {
        if (day.empty() || (!result.day.empty() && result.day != day)) result.conflict = true;
        else result.day = day;
    };
    const auto accept_time = [&](std::int64_t ms) {
        if (!result.utc_ms) result.utc_ms = ms;
        accept(core::to_iso(is_tw ? core::to_taipei(ms).local.date : core::to_new_york(ms).local.date));
    };
    const auto present = [](const FeedJson& v) {
        return !v.is_null() && (!v.is_string() || !core::text::py_strip(v.get_ref<const std::string&>()).empty());
    };
    const FeedJson& dt = field(status, "order_datetime");
    if (present(dt)) {
        const std::string s(core::text::py_strip(wire_str(dt)));
        if (s.size() <= 10) accept(parse_trade_date_ymd_fallback(s));
        else if (const auto ms = core::parse_iso8601_utc_ms(s, is_tw ? core::NaiveTz::Taipei : core::NaiveTz::RejectNaive))
            accept_time(*ms);
        else result.conflict = true;
    }
    const FeedJson& ts = field(status, "order_ts");
    if (present(ts)) {
        const std::string s(core::text::py_strip(wire_str(ts)));
        std::int64_t sec = 0;
        const auto parsed = std::from_chars(s.data(), s.data() + s.size(), sec);
        if (s.size() != 10 || parsed.ec != std::errc{} || parsed.ptr != s.data() + s.size() ||
            sec < 1'000'000'000LL || sec > 4'102'444'800LL) result.conflict = true;
        else accept_time(sec * 1'000LL);
    }
    for (const FeedJson* value : {&field(order, "trade_date"), &field(status, "canonical_trade_date")}) {
        if (present(*value)) accept(parse_trade_date_ymd_fallback(wire_str(*value)));
    }
    if (result.conflict) return {{}, std::nullopt, true};
    return result;
}

void populate_trade_meta(const FeedJson& order, const FeedJson& status, BrokerTradeStatus& st, bool is_tw) {
    const bool valid_terms = read_order_terms(order, is_tw, st);
    st.custom_field = std::string(core::text::py_strip(wire_str(field(order, "custom_field"))));
    const TradeDates dates = parse_trade_dates(order, status, is_tw);
    st.order_datetime_ms = dates.utc_ms;
    st.trade_date_ymd = dates.day;
    if (dates.conflict || !valid_terms) {
        st.identity_conflict = true;
        st.unverified_cancel = true;
        st.status = TradeStatus::Unknown;
    }
}

void parse_trade_deals_and_status(const FeedJson& w, const FeedJson& status, const std::optional<core::Px>& order_price,
                                  std::int64_t mult, bool is_us, const std::string& raw_status, BrokerTradeStatus& st) {
    const bool is_tw = !is_us;
    bool deal_corrupt = false;
    bool wire_anomaly = false;
    core::Ratio cancelled;
    std::optional<core::Ratio> previous_dq, previous_cq;
    std::optional<core::Ratio> reported_avg;
    bool different_averages = false;
    const auto& trade = field(w, "trade");
    for (const auto* source : {&w, &trade, &field(trade, "order"), &status}) {
        for (const char* marker : {"malformed_deals", "invalid_numeric_fields"}) {
            const auto& flag = field(*source, marker);
            if (!flag.is_null() && flag != false) deal_corrupt = true;
        }
        // A rejected order reporting executions is flagged by the sidecar even if its deal rows
        // are individually valid. Quarantine the report while retaining their proven quantities.
        const auto& anomaly = field(*source, "deal_data_anomaly");
        if (!anomaly.is_null() && anomaly != false) wire_anomaly = true;
        const auto& conflict = field(*source, "deal_conflict");
        if (field(*source, "price_conflict") == true) st.price_conflict = true;
        if (!conflict.is_null() && conflict != false) wire_anomaly = true;
        const auto check = [&](const char* name, std::optional<core::Ratio>& previous) {
            const auto& value = field(*source, name);
            if (value.is_null()) return;
            const auto n = strict_exact_qty_ratio(value);
            if (!n || (is_tw && n->raw() % core::Ratio::kScale != 0)) deal_corrupt = true;
            else {
                if (previous && *n != *previous) deal_corrupt = true;
                if (!previous || *n > *previous) previous = n;
            }
        };
        check("deal_quantity", previous_dq);
        check("cancel_quantity", previous_cq);
        const auto& avg_field = field(*source, "avg_price");
        const auto avg = wire_ratio(avg_field);
        if (!avg_field.is_null() && (!avg || avg->raw() < 0)) deal_corrupt = true;
        if (avg && avg->is_positive()) {
            if (reported_avg && *reported_avg != *avg) different_averages = true;
            reported_avg = avg;
        }
    }
    if (previous_cq) {
        try { cancelled = core::Ratio::from_raw(core::checked_mul(previous_cq->raw(), mult)); }
        catch (const std::exception&) { deal_corrupt = true; }
    }
    const bool has_explicit_raw_filled = previous_dq.has_value();
    core::Ratio raw_filled_r;
    if (previous_dq) {
        try { raw_filled_r = core::Ratio::from_raw(core::checked_mul(previous_dq->raw(), mult)); }
        catch (const std::exception&) { deal_corrupt = true; }
    }

    core::Ratio tot_deal_qty_r;
    core::Ratio priced_qty_r;
    core::I128 tot_val_e16;
    bool exact_val_ok = true;
    struct NormDeal {
        core::Ratio qty;
        std::optional<core::Ratio> price;
        std::string seq;
        std::optional<std::int64_t> ts_utc_ms;
        std::size_t orig_idx{0};
    };
    std::vector<NormDeal> norm_deals;
    std::map<std::string, std::size_t> seen_seq_idx;

    // R8-29: two-phase deal normalization by seq so a null-priced 1st row merges cleanly with a priced 2nd row!
    const auto& nested = field(status, "deals");
    const auto& outer = field(w, "deals");
    const FeedJson& deals = nested.is_null() ? outer : nested;
    if (!nested.is_null() && !outer.is_null() && nested != outer) deal_corrupt = true;
    if (!deals.is_null() && !deals.is_array()) {
        deal_corrupt = true;
    } else if (deals.is_array()) {
        std::size_t idx = 0;
        for (const FeedJson& d : deals) {
            const std::size_t orig_idx = idx++;
            if (!d.is_object()) {
                deal_corrupt = true;
                continue;
            }
            std::string dseq(core::text::py_strip(wire_str(field(d, "seq"))));
            const std::string seqno(core::text::py_strip(wire_str(field(d, "seqno"))));
            if (dseq.empty()) dseq = seqno;
            else if (!seqno.empty() && seqno != dseq) deal_corrupt = true;
            const FeedJson& pv = field(d, "price");
            const auto p_r = strict_exact_qty_ratio(pv);
            const bool priced = p_r && p_r->is_positive();
            const auto q_raw = strict_exact_qty_ratio(field(d, "quantity"));
            if (!q_raw || !q_raw->is_positive()) {
                if (!dseq.empty() && !priced) st.unpriced_deals_present = true;
                deal_corrupt = true;
                continue;
            }
            core::Ratio q_r = *q_raw;
            if (is_tw) {
                if ((q_r.raw() % core::Ratio::kScale) != 0) {
                    deal_corrupt = true;
                    continue;
                }
                try {
                    const std::int64_t units = q_r.raw() / core::Ratio::kScale;
                    const std::int64_t shares = core::checked_mul(units, mult);
                    q_r = core::Ratio::from_raw(core::checked_mul(shares, core::Ratio::kScale));
                } catch (const std::exception&) {
                    deal_corrupt = true;
                    continue;
                }
            }

            if (field(d, "invalid_numeric_fields") == true || (!pv.is_null() && !p_r)) deal_corrupt = true;
            if (priced) {
                if (!st.deal_min_price || *p_r < *st.deal_min_price) st.deal_min_price = p_r;
                if (!st.deal_max_price || *p_r > *st.deal_max_price) st.deal_max_price = p_r;
            }
            const auto d_ts = parse_deal_ts_ms(field(d, "ts"), is_tw);
            if (!dseq.empty()) {
                const auto [it, ins] = seen_seq_idx.emplace(dseq, norm_deals.size());
                if (!ins) {
                    auto& prev = norm_deals[it->second];
                    if (prev.qty == q_r && prev.price && priced && *prev.price != *p_r) st.price_conflict = true;
                    if (prev.qty != q_r || (prev.price && priced && prev.price != p_r) ||
                        (prev.ts_utc_ms && d_ts && prev.ts_utc_ms != d_ts)) {
                        deal_corrupt = true;
                    } else {
                        if (!prev.price && priced) prev.price = p_r;
                        if (!prev.ts_utc_ms) prev.ts_utc_ms = d_ts;
                    }
                    continue;
                }
            }
            norm_deals.push_back(NormDeal{q_r, priced ? p_r : std::nullopt, dseq, d_ts, orig_idx});
        }
    }

    bool has_unseq_deal = false;
    bool has_dup_unseq_candidate = false;
    for (std::size_t i = 0; i < norm_deals.size(); ++i) {
        if (norm_deals[i].seq.empty()) has_unseq_deal = true;
        if (!has_dup_unseq_candidate) {
            for (std::size_t j = i + 1; j < norm_deals.size(); ++j) {
                const auto& a = norm_deals[i];
                const auto& b = norm_deals[j];
                if (!a.seq.empty() && !b.seq.empty()) continue;
                // R10-01 (P0): compare normalized valid prices so zero/empty/invalid-priced resends ALWAYS match backfilled deals!
                const bool px_compat = !a.price || !b.price || *a.price == *b.price;
                const bool ts_compat = !a.ts_utc_ms || !b.ts_utc_ms || *a.ts_utc_ms == *b.ts_utc_ms;
                if (a.qty == b.qty && px_compat && ts_compat) {
                    has_dup_unseq_candidate = true;
                    break;
                }
            }
        }
    }

    for (const auto& nd : norm_deals) {
        // C02: ALWAYS accumulate valid deal quantity even if deal price is missing/null!
        try {
            tot_deal_qty_r = core::Ratio::from_raw(core::checked_add(tot_deal_qty_r.raw(), nd.qty.raw()));
        } catch (const std::exception&) {
            deal_corrupt = true;
            continue;
        }
        if (!nd.price || !nd.price->is_positive()) {
            st.unpriced_deals_present = true;
            continue;
        }
        try {
            priced_qty_r = core::Ratio::from_raw(core::checked_add(priced_qty_r.raw(), nd.qty.raw()));
        } catch (const std::exception&) {
            deal_corrupt = true;
            exact_val_ok = false;
            continue;
        }
        core::I128 prod;
        if (!core::I128::mul(core::I128::from_i64(nd.price->raw()), core::I128::from_i64(nd.qty.raw()), prod) ||
            !core::I128::add(tot_val_e16, prod, tot_val_e16)) {
            exact_val_ok = false;
            deal_corrupt = true;
            continue;
        }
        try {
            // R8-02: retain fractional US deals with exact_qty so integer share boundary slicing stays exact!
            const core::Px d_px = core::Px::from_raw(
                core::div_round_or_throw(nd.price->raw(), core::Ratio::kScale / core::Px::kScale, core::Round::HalfEven));
            st.deals.push_back(BrokerDeal{core::Shares::of(nd.qty.raw() / core::Ratio::kScale), d_px, *nd.price,
                                          nd.seq, nd.ts_utc_ms, nd.orig_idx, nd.qty});
        } catch (const std::exception&) {
            deal_corrupt = true;
        }
    }

    // Complete timestamps order mixed/missing sequences too. With no times, only
    // a complete sequence set can order different prices deterministically.
    if (st.deals.size() >= 2U) {
        const auto& parsed = st.deals;
        const bool timed = std::all_of(parsed.begin(), parsed.end(), [](const auto& d) {
            return d.ts_utc_ms && *d.ts_utc_ms > 0;
        });
        if (timed) {
            storage::sort_deals(st.deals);
        } else if (std::all_of(parsed.begin(), parsed.end(), [](const auto& d) {
                       return !d.ts_utc_ms && !d.seq.empty();
                   })) {
            std::stable_sort(st.deals.begin(), st.deals.end(), [](const auto& a, const auto& b) {
                return storage::deal_key(a) < storage::deal_key(b);
            });
        } else if (std::any_of(parsed.begin(), parsed.end(), [&](const auto& d) {
                       return d.exact_price != parsed.front().exact_price;
                   })) {
            st.deals.clear();
        }
    }

    // Only distinct, consistent sequences can lead a lagging cumulative field.
    if (has_unseq_deal && (has_explicit_raw_filled ? tot_deal_qty_r > raw_filled_r : has_dup_unseq_candidate))
        deal_corrupt = true;
    core::Ratio filled_r = std::max(tot_deal_qty_r, raw_filled_r);
    // Placeholder averages in a zero-fill acknowledgement are not execution evidence.
    if (filled_r.is_positive() && different_averages) st.price_conflict = true;
    // R8-01 (P0): reject over-quantity fills (e.g. duplicate unsequenced deals summing > order_qty -> NEVER truncate & book!)
    if (st.order_qty.is_positive()) {
        try {
            const core::Ratio max_r = core::Ratio::from_raw(core::checked_mul(st.order_qty.count(), core::Ratio::kScale));
            if (filled_r > max_r || cancelled.raw() > max_r.raw() - filled_r.raw()) deal_corrupt = true;
            st.no_open_remainder = cancelled.raw() >= max_r.raw() - filled_r.raw();
        } catch (const std::exception&) {
            deal_corrupt = true;
        }
    } else if (st.order_qty.count() < 0 || cancelled.is_positive() || filled_r.is_positive()) {
        deal_corrupt = true;
    }
    // R9-02 (P1): NEVER expose partial or missing-price deals[] to prefix/slice replay; keep aggregate filled/avg only.
    st.priced_filled_qty = priced_qty_r;
    if (!check_deal_summary(w, status, mult, filled_r, !norm_deals.empty(), st)) deal_corrupt = true;
    if (st.unpriced_deals_present || priced_qty_r != filled_r) st.deals.clear();

    // R10-02 (P1): ONLY compute exact_cum_gross & avg_fill_price from deals[] when 100% of filled_r has valid prices!
    // Never extrapolate a partial-deals-only average (e.g. 1 of 100 shares priced) across the entire filled quantity.
    if (priced_qty_r.is_positive() && exact_val_ok && !st.unpriced_deals_present && priced_qty_r == filled_r) {
        try {
            const auto cents = core::narrow(tot_val_e16, 100'000'000'000'000LL, core::Round::HalfEven);
            const auto val4 = core::narrow(tot_val_e16, 1'000'000'000'000LL, core::Round::HalfEven);
            // Keep the existing 8-place aggregate overflow guard even though the average now divides directly.
            if (!cents || !val4 || !core::narrow(tot_val_e16, core::Ratio::kScale, core::Round::HalfEven)) {
                deal_corrupt = true;
            } else {
                st.exact_cum_gross = core::Money::from_raw(core::checked_mul(*cents, 100));
                st.exact_cum_value = core::Money::from_raw(*val4);
            }
            const auto avg8 = core::narrow(tot_val_e16, priced_qty_r.raw(), core::Round::HalfEven);
            if (!avg8) {
                deal_corrupt = true;
            } else {
                const auto avg_r = core::Ratio::from_raw(*avg8);
                st.exact_avg_fill_price = avg_r;
                if (is_us) {
                    // OrderStatusInfo.avg_price rounds half away at 6 dp. Floor first to avoid a double rounding.
                    const auto floor8 = core::narrow(tot_val_e16, priced_qty_r.raw(), core::Round::Floor);
                    if (floor8) st.sdk_deal_avg = core::round_to(core::Ratio::from_raw(*floor8), 6, core::Round::HalfUp);
                }
                // A lagging cumulative field can refer to a different set of executions.
                if (reported_avg && (!previous_dq || raw_filled_r == filled_r) &&
                    *reported_avg != avg_r && reported_avg != st.sdk_deal_avg) st.price_conflict = true;
                st.avg_fill_price = core::Px::from_raw(
                    core::div_round_or_throw(avg_r.raw(), core::Ratio::kScale / core::Px::kScale, core::Round::HalfEven));
            }
        } catch (const std::exception&) {
            // R7-17: localize scaling overflow to this single trade instead of aborting whole refresh_trades batch!
            deal_corrupt = true;
        }
    }

    if (filled_r.is_positive() && (priced_qty_r < filled_r || st.unpriced_deals_present)) {
        // An aggregate can cover omitted rows only at its own cumulative quantity. Explicit missing prices veto it.
        if (reported_avg && !st.unpriced_deals_present && raw_filled_r == filled_r) {
            try {
                st.exact_avg_fill_price = *reported_avg;
                st.avg_fill_price = core::Px::from_raw(
                    core::div_round_or_throw(reported_avg->raw(), core::Ratio::kScale / core::Px::kScale, core::Round::HalfEven));
            } catch (const std::exception&) {
                deal_corrupt = true;
            }
        } else {
            st.price_is_tentative = true;
            if (order_price && order_price->is_positive()) {
                st.avg_price_is_fallback = true;
                st.avg_fill_price = *order_price;
            }
        }
    }

    // R19-02: validate the full sum above, but never publish a corrupt excess as a durable
    // floor. Without a cumulative field, ambiguous anonymous executions prove no minimum.
    if ((deal_corrupt || wire_anomaly) && (has_explicit_raw_filled || has_unseq_deal) && filled_r > raw_filled_r) {
        filled_r = raw_filled_r;
        deal_corrupt = true;
    }
    if (is_us && filled_r.raw() % core::Ratio::kScale != 0) {
        st.has_fractional_fill = true;
        st.exact_filled_qty = filled_r;
    }
    st.filled_qty = core::Shares::of(filled_r.raw() / core::Ratio::kScale);
    st.deals_qty = deal_corrupt ? core::Shares{} : core::Shares::of(priced_qty_r.raw() / core::Ratio::kScale);
    apply_trade_status(w, status, raw_status, st);

    const bool unpriced_without_fallback = filled_r.is_positive() && (!st.avg_fill_price || !st.avg_fill_price->is_positive());
    if (deal_corrupt || wire_anomaly || unpriced_without_fallback || st.price_conflict) {
        // R7-05: quarantine BEFORE formal fill booking; clear untrusted prices so full-qty booking cannot fire!
        // An identified order can retain its proven quantity despite a disputed average.
        // A detached execution summary alone cannot establish a safe cancellation target.
        st.deal_conflict = deal_corrupt || wire_anomaly || unpriced_without_fallback ||
                           st.broker_order_id.empty() || st.identity_conflict;
        if (st.price_conflict) quarantine_price_conflict(st);
        st.status = TradeStatus::Unknown;
        st.deal_data_anomaly = deal_corrupt || wire_anomaly;
        st.unproven_working = true;
        st.unverified_cancel |= has_cancel_context(w, status, raw_status);
        if (deal_corrupt || (wire_anomaly && norm_deals.empty())) st.priced_filled_qty = {};
        st.avg_fill_price.reset();
        st.exact_avg_fill_price.reset();
        st.sdk_deal_avg.reset();
        st.exact_cum_gross.reset();
        st.exact_cum_value.reset();
        st.deals.clear();
        if (st.deal_data_anomaly)
            st.message = "券商成交明細不一致，已保留圈存，系統會自動重新核對。";
        else if (unpriced_without_fallback)
            st.message = "券商尚未提供有效成交價，已保留已知股數，系統會自動重新核對。";
    } else if (st.avg_price_is_fallback &&
               (st.status == TradeStatus::Cancelled || st.status == TradeStatus::Rejected)) {
        // R7-15 + R8-14: order limit price alone NEVER clears cancel quarantine when broker omitted deal price & avg_price
        // (covers BOTH unpriced deals[] rows AND cumulative deal_quantity with empty deals[])!
        st.status = TradeStatus::Unknown;
        st.unverified_cancel |= has_cancel_context(w, status, raw_status);
        st.exact_cum_gross.reset();
        st.exact_cum_value.reset();
        st.message = "券商回報終態但成交缺少官方成交價（僅以委託價暫估），已鎖定待核對";
    }
    if (!st.identity_conflict && !st.deal_conflict && !st.unverified_cancel && !st.unproven_working &&
        st.status != TradeStatus::Unknown && st.exact_avg_fill_price && st.exact_avg_fill_price->is_positive())
        st.raw_avg_fill_price = st.exact_avg_fill_price;
}

std::optional<BrokerTradeStatus> ShioajiUSBroker::parse_trade(const FeedJson& w) {
    const FeedJson& trade = field(w, "trade");
    const FeedJson& order = field(trade, "order");
    const FeedJson& status = field(trade, "status");
    std::string oid = wire_str(field(w, "order_id"));
    if (oid.empty()) oid = wire_str(field(order, "id"));
    oid = std::string(core::text::py_strip(oid));
    if (oid.empty()) return std::nullopt;
    BrokerTradeStatus st;
    st.broker_order_id = oid;
    st.symbol = norm(wire_str(field(field(trade, "contract"), "code")));
    const std::string act = order_action_token(order);
    if (act == "BUY" || act == "B") st.action = core::Action::Buy;
    else if (act == "SELL" || act == "S") st.action = core::Action::Sell;
    else return std::nullopt;
    st.has_action = true;
    st.order_qty = core::Shares::of(wire_int(field(order, "quantity")).value_or(wire_int(field(w, "order_quantity")).value_or(0)));
    const auto price = wire_px(field(order, "price"));
    if (price && price->is_positive()) st.limit_price = price;
    populate_trade_meta(order, status, st, false);
    // P1-13 + P1-15 (Rule 8): Shioaji 1.8.1 OrderResult.currency is Optional[str] (None when unknown; trading currency
    // is contract.currency). Quarantine ONLY contradictory non-USD currency (never lock legitimate currency: null!).
    const std::string ccy = core::text::ascii_upper(std::string(core::text::py_strip(wire_str(field(order, "currency")))));
    const std::string c_ccy =
        core::text::ascii_upper(std::string(core::text::py_strip(wire_str(field(field(trade, "contract"), "currency")))));
    if ((!ccy.empty() && ccy != "USD") || (!c_ccy.empty() && c_ccy != "USD")) {
        const std::string bad_ccy = !ccy.empty() && ccy != "USD" ? ccy : c_ccy;
        st.status = TradeStatus::Unknown;
        st.message = "永豐複委託回傳交割幣別非 USD（" + bad_ccy + "），已鎖定待人工核對";
        return st;
    }
    std::string raw = wire_str(field(w, "status"));
    if (raw.empty()) raw = wire_str(field(status, "status"));
    if (raw.empty()) raw = "PendingSubmit";  // No exchange status yet.
    parse_trade_deals_and_status(w, status, price, 1, true, raw, st);
    check_submitted_terms(st);
    return st;
}

std::string trade_exchange_date_ymd(const BrokerTradeStatus& st, bool is_tw) {
    if (st.order_datetime_ms) {
        const core::ZonedDateTime z = is_tw ? core::to_taipei(*st.order_datetime_ms) : core::to_new_york(*st.order_datetime_ms);
        return core::to_iso(z.local.date);
    }
    if (st.trade_date_ymd.size() == 10 && st.trade_date_ymd[4] == '-' && st.trade_date_ymd[7] == '-') {
        return st.trade_date_ymd;
    }
    return {};
}

bool trade_matches_hint(const BrokerTradeStatus& st, const IBroker::CancelTargetHint& hint, bool is_tw) {
    auto norm_sym = [is_tw](std::string s) {
        s = core::text::ascii_upper(std::string(core::text::py_strip(s)));
        if (is_tw) {
            if (s.size() > 4 && s.substr(s.size() - 4) == ".TWO") s.resize(s.size() - 4);
            else if (s.size() > 3 && s.substr(s.size() - 3) == ".TW") s.resize(s.size() - 3);
        }
        return s;
    };
    // R12-04: require affirmative matching of EVERY supplied hint (no missing-field wildcards at cancel/lookup boundary!).
    if (!hint.symbol.empty() && (st.symbol.empty() || norm_sym(st.symbol) != norm_sym(hint.symbol))) return false;
    if (!hint.action.empty()) {
        if (!st.has_action) return false;
        const std::string ha = core::text::ascii_upper(std::string(core::text::py_strip(hint.action)));
        const bool h_buy = (ha == "BUY" || ha == "B");
        const bool h_sell = (ha == "SELL" || ha == "S");
        if ((!h_buy && !h_sell) || (h_buy && st.action != core::Action::Buy) || (h_sell && st.action != core::Action::Sell)) return false;
    }
    if (hint.quantity > 0 && (!st.order_qty.is_positive() || st.order_qty.count() != hint.quantity)) return false;
    const bool has_date_hint = hint.order_date.size() >= 10 || hint.alt_order_date.size() >= 10;
    if (has_date_hint) {
        const std::string got = trade_exchange_date_ymd(st, is_tw);
        if (got.empty()) return false;
        const bool match_d1 = hint.order_date.size() >= 10 && got == hint.order_date.substr(0, 10);
        const bool match_d2 = hint.alt_order_date.size() >= 10 && got == hint.alt_order_date.substr(0, 10);
        if (!match_d1 && !match_d2) return false;
    }
    return true;
}

OrderLookupResult IBroker::lookup_order_status_with_hint(const std::string& id, const CancelTargetHint& hint) {
    try {
        auto row = get_order_status_with_hint(id, hint);
        if (!row) return {get_status().connected ? OrderLookupReason::NotFoundOnline : OrderLookupReason::OfflineUnavailable, {}};
        if (row->identity_conflict || row->deal_conflict || row->status_detail == kPartialWithoutFill || row->broker_order_id != id)
            return {OrderLookupReason::IdentityConflict, std::move(row)};
        if (!trade_matches_hint(*row, hint, market() == core::Market::TW)) return {OrderLookupReason::HintMismatch, {}};
        return {OrderLookupReason::Found, std::move(row)};
    } catch (const std::exception&) {
        return {OrderLookupReason::OfflineUnavailable, {}};
    }
}

BrokerTradeStatus make_ambiguous_trade_status(const std::string& broker_order_id, const std::string& reason) {
    BrokerTradeStatus st;
    st.broker_order_id = broker_order_id;
    st.status = TradeStatus::Unknown;
    st.unverified_cancel = true;
    st.identity_conflict = true;
    st.message = reason;
    return st;
}

std::optional<BrokerTradeStatus> select_trade_for_hint(const std::string& broker_order_id,
                                                       const std::vector<BrokerTradeStatus>& candidates,
                                                       bool is_ambiguous_id, const IBroker::CancelTargetHint* hint,
                                                       bool is_tw) {
    if (is_ambiguous_id) {
        return make_ambiguous_trade_status(broker_order_id, "券商同日或缺少交易日回傳多筆相同單號，已隔離該單待核對");
    }
    if (candidates.empty()) return std::nullopt;
    if (candidates.size() == 1U) {
        if (candidates.front().identity_conflict || candidates.front().deal_conflict) return candidates.front();
        if (hint != nullptr && !trade_matches_hint(candidates.front(), *hint, is_tw)) return std::nullopt;
        return candidates.front();
    }
    if (hint == nullptr) {
        return make_ambiguous_trade_status(broker_order_id, "券商跨日回傳多筆相同單號且未提供交易日條件，已隔離該單待核對");
    }
    std::vector<const BrokerTradeStatus*> matched;
    const bool has_date_hint = hint->order_date.size() >= 10 || hint->alt_order_date.size() >= 10;
    for (const auto& c : candidates) {
        if (!trade_matches_hint(c, *hint, is_tw)) continue;
        // Cross-day collision MUST match a proven date (never guess an undated candidate when multiple days exist!).
        if (has_date_hint && trade_exchange_date_ymd(c, is_tw).empty()) continue;
        matched.push_back(&c);
    }
    if (matched.size() == 1U) return *matched.front();
    if (matched.empty()) return std::nullopt;
    return make_ambiguous_trade_status(broker_order_id, "券商多筆跨日相同單號仍無法依條件唯一識別，已隔離該單待核對");
}

std::optional<BrokerTradeStatus> ShioajiTWBroker::parse_trade(const FeedJson& w) {
    const FeedJson& trade = field(w, "trade");
    const FeedJson& order = field(trade, "order");
    const FeedJson& status = field(trade, "status");
    std::string oid = wire_str(field(w, "order_id"));
    if (oid.empty()) oid = wire_str(field(order, "id"));
    if (oid.empty() && deps_.sidecar->kind() != ShioajiTransportKind::Http) oid = wire_str(field(status, "id"));
    oid = std::string(core::text::py_strip(oid));
    if (oid.empty()) return std::nullopt;
    BrokerTradeStatus st;
    st.broker_order_id = oid;
    st.symbol = normalize_code(wire_str(field(field(trade, "contract"), "code")));
    const std::string act = order_action_token(order);
    if (act == "BUY" || act == "B") st.action = core::Action::Buy;
    else if (act == "SELL" || act == "S") st.action = core::Action::Sell;
    else return std::nullopt;
    st.has_action = true;
    const std::int64_t raw_qty = wire_int(field(order, "quantity")).value_or(wire_int(field(w, "order_quantity")).value_or(0));
    const auto order_price = wire_px(field(order, "price"));
    if (order_price && order_price->is_positive()) st.limit_price = order_price;
    populate_trade_meta(order, status, st, true);
    const std::string tday = trade_exchange_date_ymd(st, true);
    std::optional<std::int64_t> mult;
    const FeedJson& lot = field(order, "order_lot");
    const auto declared = tw_lot_multiplier(wire_str(lot));
    if (declared > 0) mult = declared;
    else if (!lot.is_null() && (!lot.is_string() || !core::text::py_strip(lot.get_ref<const std::string&>()).empty()))
        return make_ambiguous_trade_status(oid, "永豐台股回傳未知委託單位，已鎖定待核對");
    if (mult) {
        if (!tday.empty()) {
            if (const auto it = lot_mult_.find({oid, tday}); it != lot_mult_.end() &&
                (it->second.mult != *mult || (!it->second.symbol.empty() && !st.symbol.empty() && it->second.symbol != st.symbol) ||
                 it->second.action != st.action)) {
                st.status = TradeStatus::Unknown; st.identity_conflict = true; st.unverified_cancel = true;
                st.order_qty = core::Shares::of(raw_qty); st.price_is_tentative = true;
                st.message = "永豐台股回傳整股／零股單位與既有追蹤紀錄矛盾，已鎖定待人工核對";
                return st;
            }
        }
    } else if (!tday.empty()) {
        if (const auto it = lot_mult_.find({oid, tday}); it != lot_mult_.end() &&
            (it->second.symbol.empty() || st.symbol.empty() || it->second.symbol == st.symbol) && it->second.action == st.action)
            mult = it->second.mult;
    } else {
        for (auto it = lot_mult_.lower_bound({oid, ""}); it != lot_mult_.end() && it->first.first == oid; ++it) {
            if ((!it->second.symbol.empty() && !st.symbol.empty() && it->second.symbol != st.symbol) || it->second.action != st.action) continue;
            if (!mult) mult = it->second.mult; else if (*mult != it->second.mult) { mult.reset(); break; }
        }
    }
    if (!mult) {
        st.status = TradeStatus::Unknown; st.identity_conflict = true; st.order_qty = core::Shares::of(raw_qty);
        st.price_is_tentative = true;
        st.message = "永豐台股回傳缺少整股／零股單位資訊，已轉人工核對以防 1000 倍股數誤判";
        return st;
    }
    if (raw_qty < 0) {
        st.deal_conflict = st.deal_data_anomaly = st.unproven_working = true; st.status = TradeStatus::Unknown;
        st.unverified_cancel = has_cancel_context(w, status, {});
        st.message = "永豐台股回傳負數委託股數，已鎖定待人工核對"; return st;
    }
    try { st.order_qty = core::Shares::of(core::checked_mul(raw_qty, *mult)); }
    catch (const std::exception&) {
        st.deal_conflict = st.deal_data_anomaly = st.unproven_working = true; st.status = TradeStatus::Unknown;
        st.unverified_cancel = has_cancel_context(w, status, {});
        st.message = "永豐台股回傳委託股數數值溢位，已鎖定待人工核對"; return st;
    }
    std::string raw_status = wire_str(field(w, "status"));
    if (raw_status.empty()) raw_status = wire_str(field(status, "status"));
    if (raw_status.empty()) raw_status = "PendingSubmit";
    parse_trade_deals_and_status(w, status, order_price, *mult, false, raw_status, st);
    check_submitted_terms(st);
    return st;
}

void ShioajiTWBroker::remember_lot_mult_locked(const std::string& oid, const std::string& day, const TwLotHint& hint) {
    if (oid.empty() || day.empty() || hint.mult <= 0) return;
    const auto key = std::make_pair(oid, day);
    if (lot_mult_.find(key) != lot_mult_.end()) return;
    lot_mult_[key] = hint;
    lot_mult_order_.push_back(key);
    if (lot_mult_order_.size() > 4096) {
        for (std::size_t i = 0; i < 512; ++i) lot_mult_.erase(lot_mult_order_[i]);
        lot_mult_order_.erase(lot_mult_order_.begin(), lot_mult_order_.begin() + 512);
    }
}

void ShioajiTWBroker::on_trades_batch_validated(const std::vector<FeedJson>& ours,
                                                const std::map<std::string, std::vector<BrokerTradeStatus>>& by_id,
                                                const std::set<std::string>& amb_ids) {
    for (const FeedJson& w : ours) {
        const FeedJson& tr = field(w, "trade"); const FeedJson& ord = field(tr, "order");
        std::string oid = wire_str(field(w, "order_id"));
        if (oid.empty()) oid = wire_str(field(ord, "id"));
        if (oid.empty() && deps_.sidecar->kind() != ShioajiTransportKind::Http) oid = wire_str(field(field(tr, "status"), "id"));
        oid = std::string(core::text::py_strip(oid));
        if (oid.empty() || amb_ids.count(oid) != 0) continue;
        const std::int64_t mult = tw_lot_multiplier(wire_str(field(ord, "order_lot")));
        if (mult <= 0) continue;
        const auto it = by_id.find(oid);
        if (it == by_id.end()) continue;
        BrokerTradeStatus meta_tmp;
        populate_trade_meta(ord, field(tr, "status"), meta_tmp, true);
        const std::string w_day = trade_exchange_date_ymd(meta_tmp, true);
        if (w_day.empty()) continue;
        for (const auto& st : it->second) {
            if (st.identity_conflict || st.deal_conflict || st.unverified_cancel || st.status == TradeStatus::Unknown) continue;
            const std::string tday = trade_exchange_date_ymd(st, true);
            if (tday == w_day) remember_lot_mult_locked(oid, tday, TwLotHint{mult, st.symbol, st.action});
        }
    }
}

}  // namespace gt::broker
