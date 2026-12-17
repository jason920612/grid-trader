// GridTrader route C - Shioaji v1.8.1 trade wire normalization, alias resolution, and terminal cancel evidence.
#include "broker/native/native_protocol.hpp"
#include "broker/shioaji_deal_evidence.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "market/feeds/feed_json_parse.hpp"

#include <algorithm>
#include <limits>
#include <map>

namespace gt::broker::native {
namespace {

bool is_pending_cancel_token(std::string_view compact) noexcept {
    return compact == "pendingcancel" || compact == "pendingcancelation" || compact == "pendingcancellation" ||
           compact == "cancelling" || compact == "canceling" || compact == "cancelsubmitted" ||
           compact == "cancelrequested" || compact == "cancelsent" || compact == "precancel" ||
           compact == "waitcancel" || compact == "cancelpending";
}

bool is_integral_ratio(core::Ratio r) noexcept { return (r.raw() % core::Ratio::kScale) == 0; }

std::string compact_status_local(std::string_view raw) {
    std::string s = core::text::ascii_lower(core::text::py_strip(raw));
    if (const auto dot = s.rfind('.'); dot != std::string::npos) s = s.substr(dot + 1);
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '_' || c == '-' || c == ' ' || c == '\t') continue;
        out.push_back(c);
    }
    return out;
}

// M15: strict no-loss non-negative decimal parser (rejects non-zero digits beyond 8 dp so 0.000000001 NEVER rounds to 0!).
std::optional<core::Ratio> strict_nonneg_ratio_local(const FeedJson& v) {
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
        std::string s(core::text::py_strip(v.get_ref<const std::string&>()));
        if (s.empty() || s.front() == '-' || s.front() == '+') return std::nullopt;
        const auto dot = s.find('.');
        const std::string_view whole = dot == std::string::npos ? std::string_view(s) : std::string_view(s).substr(0, dot);
        const std::string_view frac = dot == std::string::npos ? std::string_view{} : std::string_view(s).substr(dot + 1);
        if (whole.empty() || (dot != std::string::npos && frac.empty())) return std::nullopt;
        for (char c : whole) {
            if (c < '0' || c > '9') return std::nullopt;
        }
        for (char c : frac) {
            if (c < '0' || c > '9') return std::nullopt;
        }
        // Reject ANY non-zero fractional digit beyond 8 decimal places (zero precision loss!).
        for (std::size_t i = 8; i < frac.size(); ++i) {
            if (frac[i] != '0') return std::nullopt;
        }
        std::int64_t w_val = 0;
        try {
            for (char c : whole) w_val = core::checked_add(core::checked_mul(w_val, 10), static_cast<std::int64_t>(c - '0'));
            std::int64_t f_val = 0;
            for (std::size_t i = 0; i < 8; ++i) {
                const int d = i < frac.size() ? (frac[i] - '0') : 0;
                f_val = f_val * 10 + d;
            }
            return core::Ratio::from_raw(core::checked_add(core::checked_mul(w_val, core::Ratio::kScale), f_val));
        } catch (const std::exception&) {
            return std::nullopt;
        }
    }
    const auto r = wire_ratio(v);
    if (!r || r->raw() < 0) return std::nullopt;
    return *r;
}

std::string norm_deal_ts_key_local(const FeedJson& tv, bool is_tw) {
    if (tv.is_null() || tv.is_boolean()) return {};
    auto normalize_epoch = [](std::uint64_t whole, std::uint64_t frac_ms) -> std::string {
        if (whole >= 100'000'000ULL && whole < 10'000'000'000ULL) return std::to_string(whole * 1'000ULL + frac_ms);
        if (whole >= 10'000'000'000'000ULL && whole < 10'000'000'000'000'000ULL) return std::to_string(whole / 1'000ULL);
        if (whole >= 10'000'000'000'000'000ULL) return std::to_string(whole / 1'000'000ULL);
        return std::to_string(whole);
    };
    // R12-09: parse epoch magnitude directly in uint64_t (never multiply ms/us/ns by 1e8 Ratio scale -> avoids overflow!)
    if (tv.is_number_integer()) {
        const std::int64_t i = tv.get<std::int64_t>();
        return i >= 0 ? normalize_epoch(static_cast<std::uint64_t>(i), 0) : tv.dump();
    }
    if (tv.is_number_unsigned()) return normalize_epoch(tv.get<std::uint64_t>(), 0);
    const std::string raw = tv.is_string() ? std::string(core::text::py_strip(tv.get_ref<const std::string&>())) : tv.dump();
    if (raw.empty() || raw.front() == '-' || raw.front() == '+') return raw;
    if (const auto utc = iso_deal_utc_ms(raw, is_tw)) return std::to_string(*utc);
    const auto dot = raw.find('.');
    const std::string_view whole_s = dot == std::string::npos ? std::string_view(raw) : std::string_view(raw).substr(0, dot);
    const std::string_view frac_s = dot == std::string::npos ? std::string_view{} : std::string_view(raw).substr(dot + 1);
    if (whole_s.empty() || (dot != std::string::npos && frac_s.empty())) return raw;
    std::uint64_t whole = 0;
    for (char c : whole_s) {
        if (c < '0' || c > '9') return raw;
        const std::uint64_t d = static_cast<std::uint64_t>(c - '0');
        if (whole > (std::numeric_limits<std::uint64_t>::max() - d) / 10ULL) return raw;
        whole = whole * 10ULL + d;
    }
    std::uint64_t frac_ms = 0;
    for (std::size_t i = 0; i < frac_s.size(); ++i) {
        if (frac_s[i] < '0' || frac_s[i] > '9') return raw;
        if (i < 3) frac_ms = frac_ms * 10ULL + static_cast<std::uint64_t>(frac_s[i] - '0');
    }
    for (std::size_t i = frac_s.size(); i < 3; ++i) frac_ms *= 10ULL;
    return normalize_epoch(whole, frac_ms);
}

std::int64_t lot_mult_from_order_local(const FeedJson& order, bool is_us) {
    return is_us ? 1 : tw_lot_multiplier(wire_str(field(order, "order_lot")));
}

// P1-16 + P1-05C + M15 + R10-01 + R10-05 + R11-11: unify native deal-quantity validation with shioaji_deals.cpp!
// Quarantines unsequenced excess over explicit deal_quantity AND null-deal_quantity duplicate unsequenced deals
// (including zero/empty-priced resends & sec/ms timestamp-unit aliases!), never returning an unverified fill total.
std::optional<core::Ratio> optional_deal_qty(const FeedJson& status, bool is_tw = false) {
    const FeedJson& dq = field(status, "deal_quantity");
    const bool has_explicit_dq = !dq.is_null();
    std::optional<core::Ratio> raw_dq;
    if (has_explicit_dq) {
        raw_dq = strict_nonneg_ratio_local(dq);
        if (!raw_dq || (is_tw && !is_integral_ratio(*raw_dq))) return std::nullopt;
    }
    const FeedJson& deals = field(status, "deals");
    if (deals.is_null()) return has_explicit_dq ? raw_dq : std::optional<core::Ratio>(core::Ratio{});
    if (!deals.is_array()) return std::nullopt;
    if (deals.empty()) return has_explicit_dq ? raw_dq : std::optional<core::Ratio>(core::Ratio{});

    struct NormDeal {
        core::Ratio qty;
        std::optional<core::Ratio> price;
        std::string px_key;
        std::string seq;
        std::string ts_key;
    };
    std::vector<NormDeal> norm_deals;
    std::map<std::string, std::size_t> seen_seqs;
    for (const FeedJson& d : deals) {
        if (!d.is_object()) return std::nullopt;
        const auto q = strict_nonneg_ratio_local(field(d, "quantity"));
        if (!q || !q->is_positive()) return std::nullopt;
        if (is_tw && !is_integral_ratio(*q)) return std::nullopt;
        std::string seq(core::text::py_strip(wire_str(field(d, "seq"))));
        const std::string seqno(core::text::py_strip(wire_str(field(d, "seqno"))));
        if (seq.empty()) seq = seqno;
        else if (!seqno.empty() && seq != seqno) return std::nullopt;
        const FeedJson& pv = field(d, "price");
        const auto pr = pv.is_null() ? std::nullopt : wire_ratio(pv);
        const bool priced = pr && pr->is_positive();
        const bool zero_px = pr && pr->raw() == 0;
        const std::string px_key = priced ? std::to_string(pr->raw())
                                          : ((pv.is_null() || zero_px) ? std::string() : ("raw:" + pv.dump()));
        const FeedJson& tv = field(d, "ts");
        const std::string ts_key = norm_deal_ts_key_local(tv, is_tw);
        if (!seq.empty()) {
            const auto [it, ins] = seen_seqs.emplace(seq, norm_deals.size());
            if (!ins) {
                auto& prev = norm_deals[it->second];
                if (prev.qty != *q || (!prev.px_key.empty() && !px_key.empty() && prev.px_key != px_key) ||
                    (!prev.ts_key.empty() && !ts_key.empty() && prev.ts_key != ts_key)) {
                    return std::nullopt;  // M15: contradictory duplicate seq -> fail closed!
                }
                if (prev.px_key.empty() && !px_key.empty()) {
                    prev.px_key = px_key;
                    if (priced) prev.price = *pr;
                }
                if (prev.ts_key.empty() && !ts_key.empty()) prev.ts_key = ts_key;
                continue;
            }
        }
        norm_deals.push_back(NormDeal{*q, priced ? pr : std::nullopt, px_key, seq, ts_key});
    }

    bool has_unseq = false;
    bool has_dup_unseq = false;
    core::Ratio sum;
    for (std::size_t i = 0; i < norm_deals.size(); ++i) {
        if (norm_deals[i].seq.empty()) has_unseq = true;
        if (!has_dup_unseq) {
            for (std::size_t j = i + 1; j < norm_deals.size(); ++j) {
                const auto& a = norm_deals[i];
                const auto& b = norm_deals[j];
                if (!a.seq.empty() && !b.seq.empty()) continue;
                const bool px_compat = !a.price || !b.price || *a.price == *b.price;
                const bool ts_compat = a.ts_key.empty() || b.ts_key.empty() || a.ts_key == b.ts_key;
                if (a.qty == b.qty && px_compat && ts_compat) {
                    has_dup_unseq = true;
                    break;
                }
            }
        }
        try {
            sum = core::Ratio::from_raw(core::checked_add(sum.raw(), norm_deals[i].qty.raw()));
        } catch (const std::exception&) {
            return std::nullopt;
        }
    }
    if (has_unseq && ((has_explicit_dq && sum > *raw_dq) || (!has_explicit_dq && has_dup_unseq))) {
        return std::nullopt;  // R10-05: untrusted unsequenced duplicate/excess deals MUST NOT poison tracked deal_qty!
    }
    if (has_explicit_dq) return sum > *raw_dq ? sum : *raw_dq;
    return sum;
}

bool is_terminal_status_token(std::string_view raw) noexcept {
    const std::string c = compact_status_local(raw);
    return c == "cancelled" || c == "canceled" || c == "filled" || c == "failed" || c == "rejected" || c == "expired";
}

std::string norm_action_local(std::string_view raw) {
    std::string s = core::text::ascii_upper(core::text::py_strip(raw));
    if (const auto dot = s.rfind('.'); dot != std::string::npos) s = s.substr(dot + 1);
    if (s == "BUY" || s == "B") return "BUY";
    if (s == "SELL" || s == "S") return "SELL";
    return s;
}

std::optional<core::Ratio> optional_cancel_qty(const FeedJson& status) {
    const FeedJson& cq = field(status, "cancel_quantity");
    if (cq.is_null()) return core::Ratio{};
    return strict_nonneg_ratio_local(cq);
}

std::string norm_code_local(const std::string& raw, bool is_us) {
    std::string s = core::text::ascii_upper(core::text::py_strip(raw));
    if (!is_us) {
        for (const std::string_view suf : {std::string_view(".TWO"), std::string_view(".TW")}) {
            if (s.size() > suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0) {
                return s.substr(0, s.size() - suf.size());
            }
        }
    }
    return s;
}

}  // namespace

std::string norm_trade_action(std::string_view raw) { return norm_action_local(raw); }

bool has_trade_account(const FeedJson& raw_trade) {
    const FeedJson& a = field(field(raw_trade, "order"), "account");
    const std::string kind = canonical_account_type(wire_str(field(a, "account_type")));
    if (kind != "S" && kind != "H") return false;
    for (const char* name : {"broker_id", "account_id"}) {
        const FeedJson& v = field(a, name);
        if (!v.is_string() || core::text::py_strip(v.get_ref<const std::string&>()).empty()) return false;
    }
    return true;
}

bool trade_matches_account(const FeedJson& raw_trade, const AccountSelector& expected) {
    const FeedJson& acct = field(field(raw_trade, "order"), "account");
    if (!has_trade_account(raw_trade) || !expected.valid()) return false;
    // R12-08: canonicalize INTL/SUBBROKERAGE/US->H and STOCK/TW->S symmetrically with Python sidecar & shioaji_wire!
    const std::string atype = canonical_account_type(wire_str(field(acct, "account_type")));
    const std::string exp_type = canonical_account_type(expected.account_type);
    const std::string bid = wire_str(field(acct, "broker_id"));
    const std::string aid = wire_str(field(acct, "account_id"));
    return atype == exp_type && bid == expected.broker_id && aid == expected.account_id;
}

std::string raw_order_id(const FeedJson& raw_trade) {
    const FeedJson& id = field(field(raw_trade, "order"), "id");
    if (!id.is_string() && (!id.is_number_integer() || !wire_int(id))) return {};
    return std::string(core::text::py_strip(wire_str(id)));
}

TradeKey make_trade_key(const AccountSelector& acct, const std::string& id) {
    return TradeKey{canonical_account_type(acct.account_type), acct.broker_id, acct.account_id, id};
}

std::optional<core::Ratio> strict_nonneg_ratio(const FeedJson& v) { return strict_nonneg_ratio_local(v); }

std::optional<std::int64_t> strict_integral_qty(const FeedJson& v) {
    if (const auto i = strict_json_int64(v)) return i;
    const auto r = strict_nonneg_ratio_local(v);
    if (!r || !is_integral_ratio(*r)) return std::nullopt;
    return static_cast<std::int64_t>(r->raw() / core::Ratio::kScale);
}

bool has_any_positive_or_malformed_fill(const FeedJson& raw_trade) {
    const FeedJson& status = field(raw_trade, "status");
    const FeedJson& dq_v = field(status, "deal_quantity");
    if (!dq_v.is_null()) {
        const auto dq = strict_nonneg_ratio_local(dq_v);
        if (!dq || dq->is_positive()) return true;
    }
    const FeedJson& deals = field(status, "deals");
    return !deals.is_null() && (!deals.is_array() || !deals.empty());
}

std::string resolve_alias_locked(const NativeSessionState& st, const AccountSelector& acct, const FeedJson& raw_trade,
                                 const std::string& cur_id, const std::string& trading_day, int cur_daemon_gen) {
    const TradeKey cur_key = make_trade_key(acct, cur_id);
    // R11-13: scope daemon alias bindings strictly to proven exchange day (never bleed across trading days!).
    if (!trading_day.empty()) {
        if (const auto ait = st.alias_by_current.find({cur_key, trading_day}); ait != st.alias_by_current.end()) {
            return ait->second;
        }
    }
    if (trading_day.empty()) return cur_id;
    // P1-07 + P0-07 + R11-12/13: cross-restart unique (account, code, canonical action, qty, same trading_day, seqno/ordno).
    const bool is_us = (canonical_account_type(acct.account_type) == "H");
    const FeedJson& order = field(raw_trade, "order");
    const std::string rcode = norm_code_local(wire_str(field(field(raw_trade, "contract"), "code")), is_us);
    const std::string ract = norm_action_local(wire_str(field(order, "action")));
    const std::string rseq = wire_str(field(order, "seqno"));
    const std::string rord = wire_str(field(order, "ordno"));
    const auto rqty = strict_nonneg_ratio_local(field(order, "quantity"));
    if (rcode.empty() || ract.empty() || (rseq.empty() && rord.empty())) return cur_id;

    std::string found_alias;
    int match_count = 0;
    for (const auto& [tkey, tr] : st.trades_by_alias) {
        if (tr.daemon_gen >= cur_daemon_gen) continue;  // same daemon generation never changes trade_id
        if (tkey.account_type != cur_key.account_type || tkey.broker_id != acct.broker_id || tkey.account_id != acct.account_id) {
            continue;
        }
        if (!tr.trading_day_proven || tr.trading_day.empty() || tr.trading_day != trading_day) continue;
        if (tr.code != rcode || tr.action != ract) continue;
        if (tr.order_qty.is_positive() && rqty && tr.order_qty != *rqty) continue;
        const bool seq_contradicts = !tr.seqno.empty() && !rseq.empty() && tr.seqno != rseq;
        const bool ord_contradicts = !tr.ordno.empty() && !rord.empty() && tr.ordno != rord;
        if (seq_contradicts || ord_contradicts) continue;
        const bool seq_hit = !tr.seqno.empty() && tr.seqno == rseq;
        const bool ord_hit = !tr.ordno.empty() && tr.ordno == rord;
        if (seq_hit || ord_hit) {
            found_alias = tkey.id;
            ++match_count;
            if (match_count > 1) return cur_id;  // ambiguous -> refuse cross-binding
        }
    }
    return match_count == 1 ? found_alias : cur_id;
}

bool remember_trade_locked(NativeSessionState& st, int daemon_gen, const FeedJson& raw_trade, const AccountSelector& acct,
                           const std::string& trading_day, const std::string& alias_override) {
    const std::string cur_id = raw_order_id(raw_trade);
    if (cur_id.empty() || !trade_matches_account(raw_trade, acct)) return false;
    const bool is_us = (canonical_account_type(acct.account_type) == "H");
    bool date_conflict = false;
    const std::string row_day = extract_trade_exchange_day(raw_trade, is_us, &date_conflict);
    if (date_conflict) return false;  // R11-04: contradictory date fields on same trade -> fail closed!
    const bool day_proven = !row_day.empty() || !trading_day.empty();
    const std::string eff_day = !row_day.empty() ? row_day : trading_day;
    const TradeKey cur_key = make_trade_key(acct, cur_id);
    std::string alias_id = alias_override;
    if (alias_id.empty()) {
        alias_id = resolve_alias_locked(st, acct, raw_trade, cur_id, day_proven ? eff_day : std::string(), daemon_gen);
    }
    const TradeKey alias_key = make_trade_key(acct, alias_id);
    const auto existing_it = st.trades_by_alias.find(alias_key);
    const TrackedTrade* prev = existing_it != st.trades_by_alias.end() ? &existing_it->second : nullptr;
    const FeedJson& order = field(raw_trade, "order");
    const FeedJson& status = field(raw_trade, "status");
    const std::string code = norm_code_local(wire_str(field(field(raw_trade, "contract"), "code")), is_us);
    const std::string act = norm_action_local(wire_str(field(order, "action")));
    const std::string sq = wire_str(field(order, "seqno"));
    const std::string ono = wire_str(field(order, "ordno"));
    const FeedJson& oq_raw = field(order, "quantity");
    const auto oq = strict_nonneg_ratio_local(oq_raw);
    if (!oq_raw.is_null() && !oq) return false;
    const std::int64_t lm = lot_mult_from_order_local(order, is_us);
    if (lm == 0 && !field(order, "order_lot").is_null()) return false;
    const auto dq = optional_deal_qty(status, !is_us);
    const auto cq = optional_cancel_qty(status);
    if (!dq || !cq) return false;

    const auto max_r = [](core::Ratio a, core::Ratio b) noexcept { return a > b ? a : b; };
    const auto attrs_conflict = [&](const TrackedTrade* p) noexcept {
        return p != nullptr &&
               ((!p->code.empty() && !code.empty() && p->code != code) ||
                (!p->action.empty() && !act.empty() && p->action != act) ||
                (!p->seqno.empty() && !sq.empty() && p->seqno != sq) ||
                (!p->ordno.empty() && !ono.empty() && p->ordno != ono) ||
                (p->lot_mult > 0 && lm > 0 && p->lot_mult != lm));
    };

    const bool diff_proven_day = prev != nullptr && prev->trading_day_proven && day_proven && prev->trading_day != eff_day;
    if (diff_proven_day) {
        if (eff_day < prev->trading_day) {
            const auto arch_key = std::make_pair(alias_key, eff_day);
            const auto ait = st.archived_trades_by_day.find(arch_key);
            const TrackedTrade* ap = ait != st.archived_trades_by_day.end() ? &ait->second : nullptr;
            // R12-02 + R12-10: apply identical lot/seqno/ordno & overflow-safe d+c<=q checks to archived trades!
            auto fail_arch = [&]() {
                if (ait != st.archived_trades_by_day.end()) ait->second.conflicted = true;
                return false;
            };
            if (ap != nullptr && ap->order_qty.is_positive() && oq && *oq != ap->order_qty) return fail_arch();
            if (attrs_conflict(ap)) return fail_arch();
            const core::Ratio a_oq = (oq && oq->is_positive()) ? *oq : (ap ? ap->order_qty : core::Ratio{});
            if (!a_oq.is_positive() && (dq->is_positive() || cq->is_positive())) return fail_arch();
            const core::Ratio next_ad = max_r(ap ? ap->deal_qty : core::Ratio{}, *dq);
            const core::Ratio next_ac = max_r(ap ? ap->cancel_qty : core::Ratio{}, *cq);
            if (a_oq.is_positive() && (!within_qty_sum_safe(*dq, *cq, a_oq) || !within_qty_sum_safe(next_ad, next_ac, a_oq))) {
                return fail_arch();
            }
            TrackedTrade& atr = st.archived_trades_by_day[arch_key];
            atr.original_key = alias_key;
            atr.current_trade_id = cur_id;
            atr.daemon_gen = daemon_gen;
            atr.trading_day = eff_day;
            atr.trading_day_proven = true;
            if (!code.empty()) atr.code = code;
            if (!act.empty()) atr.action = act;
            if (!sq.empty()) atr.seqno = sq;
            if (!ono.empty()) atr.ordno = ono;
            if (lm > 0) atr.lot_mult = lm;
            if (const std::string st_s = wire_str(field(status, "status")); !st_s.empty()) atr.last_status = st_s;
            if (oq && *oq > atr.order_qty) atr.order_qty = *oq;
            if (atr.order_qty.is_positive()) { atr.deal_qty = next_ad; atr.cancel_qty = next_ac; }
            return true;
        }
        if (!is_terminal_status_token(prev->last_status)) return false;
        if (!oq || !oq->is_positive()) {
            if (dq->is_positive() || cq->is_positive()) return false;
        } else if (!within_qty_sum_safe(*dq, *cq, *oq)) {
            return false;
        }
        st.archived_trades_by_day[{alias_key, prev->trading_day}] = *prev;
        st.trades_by_alias.erase(existing_it);
        prev = nullptr;
    }

    auto fail_active = [&]() {
        if (prev != nullptr && existing_it != st.trades_by_alias.end()) existing_it->second.conflicted = true;
        return false;
    };
    if (prev != nullptr && prev->order_qty.is_positive() && oq && *oq != prev->order_qty) return fail_active();
    if (attrs_conflict(prev)) return fail_active();
    const core::Ratio prev_oq = prev != nullptr ? prev->order_qty : core::Ratio{};
    const core::Ratio eff_q = (oq && *oq > prev_oq) ? *oq : prev_oq;
    const core::Ratio next_d = max_r(prev != nullptr ? prev->deal_qty : core::Ratio{}, *dq);
    const core::Ratio next_c = max_r(prev != nullptr ? prev->cancel_qty : core::Ratio{}, *cq);
    // R12-02: enforce 0<=d<=q && 0<=c<=q-d on BOTH incoming report AND merged maxima before storing!
    if (!eff_q.is_positive()) {
        if (dq->is_positive() || cq->is_positive()) return fail_active();
    } else if (!within_qty_sum_safe(*dq, *cq, eff_q) || !within_qty_sum_safe(next_d, next_c, eff_q)) {
        return fail_active();
    }
    TrackedTrade& tr = st.trades_by_alias[alias_key];
    tr.original_key = alias_key;
    tr.current_trade_id = cur_id;
    tr.daemon_gen = daemon_gen;
    tr.conflicted = false;
    if (day_proven && (!tr.trading_day_proven || tr.trading_day.empty())) {
        tr.trading_day = eff_day;
        tr.trading_day_proven = true;
    }
    if (!code.empty()) tr.code = code;
    if (!act.empty()) tr.action = act;
    if (!sq.empty()) tr.seqno = sq;
    if (!ono.empty()) tr.ordno = ono;
    if (lm > 0) tr.lot_mult = lm;
    if (const std::string st_s = wire_str(field(status, "status")); !st_s.empty()) tr.last_status = st_s;
    if (oq && *oq > tr.order_qty) tr.order_qty = *oq;
    if (tr.order_qty.is_positive()) { tr.deal_qty = next_d; tr.cancel_qty = next_c; }
    if (day_proven) st.alias_by_current[{cur_key, eff_day}] = alias_id;
    return true;
}

bool within_qty_sum_safe(core::Ratio d, core::Ratio c, core::Ratio q) noexcept {
    if (d.raw() < 0 || c.raw() < 0 || q.raw() <= 0 || d.raw() > q.raw()) return false;
    return c.raw() <= (q.raw() - d.raw());
}

bool exact_covers_qty_safe(core::Ratio d, core::Ratio c, core::Ratio q) noexcept {
    if (d.raw() < 0 || c.raw() < 0 || q.raw() <= 0 || d.raw() > q.raw()) return false;
    return c.raw() == (q.raw() - d.raw());
}

bool covers_qty_safe(core::Ratio d, core::Ratio c, core::Ratio q) noexcept {
    if (d.raw() < 0 || c.raw() < 0 || q.raw() <= 0) return false;
    if (d.raw() >= q.raw()) return true;
    return c.raw() >= (q.raw() - d.raw());
}

std::string extract_trade_exchange_day(const FeedJson& raw_trade, bool is_us, bool* out_conflict) {
    const auto dates = parse_trade_dates(field(raw_trade, "order"), field(raw_trade, "status"), !is_us);
    if (out_conflict != nullptr) *out_conflict = dates.conflict;
    return dates.day;
}

bool raw_trade_matches_cancel_hint(const FeedJson& raw_trade, const FeedJson& params, bool is_us, bool& has_hints) {
    const std::string exp_sym = norm_code_local(wire_str(field(params, "symbol")), is_us);
    const std::string exp_act = norm_action_local(wire_str(field(params, "action")));
    const auto exp_qty = strict_nonneg_ratio_local(field(params, "quantity"));
    std::vector<std::string> exp_dates;
    for (const char* k : {"order_date", "alt_order_date"}) {
        const std::string d = std::string(core::text::py_strip(wire_str(field(params, k)))).substr(0, 10);
        if (d.size() == 10) exp_dates.push_back(d);
    }
    if (const FeedJson& od = field(params, "order_dates"); od.is_array()) {
        for (const FeedJson& dv : od) {
            const std::string d = std::string(core::text::py_strip(wire_str(dv))).substr(0, 10);
            if (d.size() == 10) exp_dates.push_back(d);
        }
    }
    const bool has_date = !exp_dates.empty();
    has_hints = !exp_sym.empty() || !exp_act.empty() || (exp_qty && exp_qty->is_positive()) || has_date;
    bool date_conflict = false;
    const std::string day = extract_trade_exchange_day(raw_trade, is_us, &date_conflict);
    if (date_conflict || (has_date && (day.empty() || std::find(exp_dates.begin(), exp_dates.end(), day) == exp_dates.end())))
        return false;
    const FeedJson& order = field(raw_trade, "order");
    if (!has_trade_account(raw_trade) ||
        canonical_account_type(wire_str(field(field(order, "account"), "account_type"))) != (is_us ? "H" : "S")) return false;
    const auto lm = lot_mult_from_order_local(order, is_us);
    const auto rq = strict_nonneg_ratio_local(field(order, "quantity"));
    if (lm <= 0 || !rq || !rq->is_positive() || (!is_us && !is_integral_ratio(*rq))) return false;
    const std::string got = norm_code_local(wire_str(field(field(raw_trade, "contract"), "code")), is_us);
    const std::string act = norm_action_local(wire_str(field(order, "action")));
    if (got.empty() || (!exp_sym.empty() && got != exp_sym) || (act != "BUY" && act != "SELL") ||
        (!exp_act.empty() && act != exp_act)) return false;
    if (!field(params, "quantity").is_null()) {
        if (!exp_qty || !exp_qty->is_positive()) return false;
        try {
            if (core::Ratio::from_raw(core::checked_mul(rq->raw(), lm)) != *exp_qty) return false;
        } catch (const std::exception&) {
            return false;
        }
    }
    return true;
}

FeedJson normalize_trade_wire(const FeedJson& raw_trade, const std::string& alias_id_override,
                              std::optional<bool> is_us_override) {
    if (!raw_trade.is_object()) return raw_trade;
    FeedJson trade = raw_trade;
    if (!field(trade, "order").is_object()) trade["order"] = FeedJson::object();
    if (!field(trade, "status").is_object()) trade["status"] = FeedJson::object();
    FeedJson& order = trade["order"];
    FeedJson& status = trade["status"];
    const bool is_us = is_us_override.value_or(canonical_account_type(wire_str(field(field(order, "account"), "account_type"))) == "H");
    if (order.contains("account") && order["account"].is_object()) {
        const std::string cat = canonical_account_type(wire_str(field(order["account"], "account_type")));
        if (!cat.empty()) order["account"]["account_type"] = cat;
    }

    // R11-04: preserve canonical exchange day (incl. date-only/order_ts/trade_date) & surface date contradictions!
    bool date_conflict = false;
    const std::string canon_day = extract_trade_exchange_day(trade, is_us, &date_conflict);
    if (date_conflict) status["canonical_trade_date"] = "CONFLICT";
    else if (!canon_day.empty()) status["canonical_trade_date"] = canon_day;

    // P1-17: strict epoch seconds range for order_ts (2001..2100 UTC).
    if (field(status, "order_datetime").is_null() || wire_str(field(status, "order_datetime")).empty()) {
        if (const auto ots = strict_json_int64(field(status, "order_ts"))) {
            constexpr std::int64_t kMinSec = 1'000'000'000LL;
            constexpr std::int64_t kMaxSec = 4'102'444'800LL;
            if (*ots >= kMinSec && *ots <= kMaxSec) status["order_datetime"] = core::format_iso_utc(*ots * 1'000LL);
        }
    }

    const std::string oid = !alias_id_override.empty() ? alias_id_override : raw_order_id(trade);
    if (!alias_id_override.empty() && !oid.empty()) {
        order["id"] = oid;
        status["id"] = oid;
    }

    FeedJson out = FeedJson::object();
    out["order_id"] = oid;
    out["seqno"] = wire_str(field(order, "seqno"));
    out["ordno"] = wire_str(field(order, "ordno"));
    out["status"] = date_conflict ? std::string("Unknown") : wire_str(field(status, "status"));
    out["status_code"] = wire_str(field(status, "status_code"));
    out["msg"] = wire_str(field(status, "msg"));
    out["order_quantity"] = field(order, "quantity");
    out["deal_quantity"] = field(status, "deal_quantity");
    out["cancel_quantity"] = field(status, "cancel_quantity");
    std::optional<core::Ratio> low, high;
    for (const auto& d : field(status, "deals")) {
        const auto price = strict_exact_qty_ratio(field(d, "price"));
        const auto qty = strict_exact_qty_ratio(field(d, "quantity"));
        if (!qty || !qty->is_positive() || !price || !price->is_positive()) continue;
        if (!low || *price < *low) low = price;
        if (!high || *price > *high) high = price;
    }
    if (low && high) {
        status["deal_min_price"] = out["deal_min_price"] = core::to_string(*low);
        status["deal_max_price"] = out["deal_max_price"] = core::to_string(*high);
    }
    if (date_conflict) {
        out["identity_conflict"] = true;
        out["unverified_cancel"] = true;
        status["identity_conflict"] = true;
        status["unverified_cancel"] = true;
        status["status"] = "Unknown";
    }
    out["trade"] = std::move(trade);
    return out;
}

// Keep detail across cumulative reports. Merge only by proven sequence, never by guessing
// that two identical unsequenced fills are distinct. The aggregate must still agree with the poll.
bool retain_poll_deals(FeedJson& row, const FeedJson& previous, bool is_tw, core::Ratio dealt) {
    const FeedJson& old = field(field(previous, "status"), "deals");
    if (!old.is_array() || old.empty()) return true;
    FeedJson& status = row["status"];
    FeedJson& current = status["deals"];
    if (current.is_null() || current.empty()) {
        current = old;
    } else {
        // Validate repeated sequences with the same parser as a single poll, including
        // conflicting prices and quantities. Keep earlier detail if a resend omits it.
        const auto sequence = [](const FeedJson& item) {
            return std::string(core::text::py_strip(wire_str(field(item, "seq"))));
        };
        FeedJson combined = status;
        std::map<std::string, std::size_t> by_seq;
        std::map<std::string, std::size_t> unsequenced;
        for (std::size_t i = 0; i < current.size(); ++i) {
            const std::string seq = sequence(current[i]);
            if (seq.empty()) ++unsequenced[current[i].dump()];
            else by_seq.emplace(seq, i);
        }
        for (const auto& item : old) {
            const std::string seq = sequence(item);
            if (seq.empty()) {
                auto& count = unsequenced[item.dump()];
                if (count == 0) return false;
                --count;
                continue;
            }
            combined["deals"].push_back(item);
            const auto [it, added] = by_seq.emplace(seq, current.size());
            if (added) current.push_back(item);
            else {
                auto& newest = current[it->second];
                const auto px = wire_ratio(field(newest, "price"));
                if ((!px || !px->is_positive()) && !field(item, "price").is_null()) newest["price"] = item["price"];
                if (field(newest, "ts").is_null() && !field(item, "ts").is_null()) newest["ts"] = item["ts"];
            }
        }
        const auto total = optional_deal_qty(combined, is_tw);
        if (!total || *total != dealt) return false;
    }
    const auto merged = optional_deal_qty(status, is_tw);
    return merged && *merged == dealt;
}

std::optional<CancelQuantities> cancel_quantities(const FeedJson& raw, bool is_tw, core::Ratio original) {
    const FeedJson& status = field(raw, "status");
    if (!status.is_object()) return std::nullopt;
    const auto q = strict_nonneg_ratio_local(field(field(raw, "order"), "quantity"));
    const auto d = optional_deal_qty(status, is_tw);
    const auto c = optional_cancel_qty(status);
    if (!q || !q->is_positive() || !d || !c || (original.is_positive() && *q != original) || !within_qty_sum_safe(*d, *c, *q))
        return std::nullopt;
    if (is_tw && (!is_integral_ratio(*q) || !is_integral_ratio(*d) || !is_integral_ratio(*c))) return std::nullopt;
    return CancelQuantities{*q, *d, *c};
}

CancelVerifyOutcome verify_tw_cancel_evidence(core::Ratio orig_order_qty, core::Ratio prev_deal_qty,
                                              core::Ratio prev_cancel_qty, const FeedJson& raw_trade,
                                              const AccountSelector& expected_acct, std::string_view expected_trade_id,
                                              bool same_daemon_gen) {
    if (!same_daemon_gen || !raw_trade.is_object()) return CancelVerifyOutcome::Unconfirmed;
    if (!trade_matches_account(raw_trade, expected_acct)) return CancelVerifyOutcome::Unconfirmed;
    if (raw_order_id(raw_trade) != expected_trade_id) return CancelVerifyOutcome::Unconfirmed;

    const FeedJson& order = field(raw_trade, "order");
    const FeedJson& status = field(raw_trade, "status");
    const auto qty = cancel_quantities(raw_trade, true, orig_order_qty);
    if (!qty || qty->dealt < prev_deal_qty || qty->cancelled < prev_cancel_qty) return CancelVerifyOutcome::Unconfirmed;
    const auto [Q, dealt, cancelled] = *qty;

    const std::string st = compact_status_local(wire_str(field(status, "status")));
    if (st == "failed" || st == "rejected" || is_pending_cancel_token(st)) return CancelVerifyOutcome::Unconfirmed;
    if (st == "filled" && dealt == Q && !cancelled.is_positive()) return CancelVerifyOutcome::Filled;

    const bool full_cov = exact_covers_qty_safe(dealt, cancelled, Q);
    if (st == "cancelled" || st == "canceled" || st == "expired") {
        if (full_cov) return CancelVerifyOutcome::ConfirmedCancelled;
        const auto st_oq = strict_nonneg_ratio_local(field(status, "order_quantity"));
        std::string tif = core::text::ascii_upper(wire_str(field(order, "time_in_force")));
        if (tif.empty()) tif = core::text::ascii_upper(wire_str(field(order, "order_type")));
        const bool ioc_fok = (tif == "IOC" || tif == "FOK");
        // optional_deal_qty defaults missing evidence to zero for arithmetic only.
        const bool deal_qty_present = !field(status, "deal_quantity").is_null();
        const auto& deals = field(status, "deals");
        const bool deals_present = deals.is_array();
        const bool zero_rem_autocancel = st != "expired" && ioc_fok && (deal_qty_present || deals_present) &&
            dealt.is_zero() && deals.empty() && cancelled.is_zero() && st_oq && st_oq->is_zero();
        return zero_rem_autocancel ? CancelVerifyOutcome::ConfirmedCancelled : CancelVerifyOutcome::Unconfirmed;
    }
    if (!full_cov) return CancelVerifyOutcome::Unconfirmed;
    const bool tw_qty_upgrade_allowed =
        (st == "submitted" || st == "partfilled" || st == "partiallyfilled" || st == "inactive" ||
         (st == "filled" && dealt < Q));
    if (cancelled.is_positive() && tw_qty_upgrade_allowed) return CancelVerifyOutcome::ConfirmedCancelled;
    return CancelVerifyOutcome::Unconfirmed;
}

CancelVerifyOutcome verify_us_cancel_evidence(core::Ratio q_before, core::Ratio d_before, core::Ratio c_before,
                                              const FeedJson& raw_trade, const AccountSelector& expected_acct,
                                              std::string_view expected_trade_id, bool same_daemon_gen,
                                              bool require_positive_delta_c) {
    if (!same_daemon_gen || !raw_trade.is_object()) return CancelVerifyOutcome::Unconfirmed;
    if (!trade_matches_account(raw_trade, expected_acct)) return CancelVerifyOutcome::Unconfirmed;
    if (raw_order_id(raw_trade) != expected_trade_id) return CancelVerifyOutcome::Unconfirmed;

    const FeedJson& status = field(raw_trade, "status");
    const auto qty = cancel_quantities(raw_trade, false, q_before);
    if (!qty || qty->dealt < d_before || qty->cancelled < c_before) return CancelVerifyOutcome::Unconfirmed;
    const auto [Q, dealt, cancelled] = *qty;
    const core::Ratio delta_c = cancelled - c_before;
    const bool full_cov = exact_covers_qty_safe(dealt, cancelled, Q);
    const std::string st = compact_status_local(wire_str(field(status, "status")));
    if (st == "failed" || st == "rejected" || is_pending_cancel_token(st)) return CancelVerifyOutcome::Unconfirmed;
    if (st == "filled" && dealt == Q && !cancelled.is_positive()) return CancelVerifyOutcome::Filled;
    if (st == "cancelled" || st == "canceled" || st == "expired") {
        return full_cov ? CancelVerifyOutcome::ConfirmedCancelled : CancelVerifyOutcome::Unconfirmed;
    }
    if (((st == "filled" && dealt < Q) || st == "inactive") && cancelled.is_positive() && full_cov) {
        if (require_positive_delta_c ? delta_c.is_positive() : (dealt < Q || delta_c.is_positive())) {
            return CancelVerifyOutcome::ConfirmedCancelled;
        }
    }
    return CancelVerifyOutcome::Unconfirmed;
}

void enforce_cancel_evidence_on_wire(FeedJson& norm, const FeedJson& raw, bool is_us, const AccountSelector& acct,
                                     const TrackedTrade* tracked, bool authoritative_gen) {
    const std::string cid = raw_order_id(raw);
    const core::Ratio orig_q = tracked != nullptr ? tracked->order_qty : core::Ratio{};
    const core::Ratio prev_d = tracked != nullptr ? tracked->deal_qty : core::Ratio{};
    const core::Ratio prev_c = tracked != nullptr ? tracked->cancel_qty : core::Ratio{};
    const FeedJson& status = field(raw, "status");
    const auto obs_q = strict_nonneg_ratio_local(field(field(raw, "order"), "quantity"));
    const auto obs_d = optional_deal_qty(status, !is_us);
    const auto obs_c = optional_cancel_qty(status);
    const bool qty_bad = (orig_q.is_positive() && (!obs_q || *obs_q != orig_q)) ||
                         (!field(field(raw, "order"), "quantity").is_null() && !obs_q);
    const bool sum_bad = qty_bad || !obs_d || !obs_c || (obs_q && !within_qty_sum_safe(*obs_d, *obs_c, *obs_q));
    const bool regressed = tracked != nullptr && (!obs_d || *obs_d < prev_d || !obs_c || *obs_c < prev_c);
    if (sum_bad || regressed) {
        norm["trade"]["status"]["raw_status"] = wire_str(field(norm, "status"));
        if (!qty_bad && !obs_d && obs_c && !prev_c.is_positive() &&
            !has_cancel_context(norm, status, tracked ? tracked->last_status : std::string{})) {
            norm["trade"]["status"]["deal_data_anomaly"] = norm["deal_data_anomaly"] = true;
            norm["trade"]["status"]["deal_conflict"] = norm["deal_conflict"] = true;
        } else {
            norm["trade"]["status"]["unverified_cancel"] = true;
            norm["unverified_cancel"] = true;
        }
        norm["status"] = "Unknown";
        norm["trade"]["status"]["status"] = "Unknown";
        return;
    }
    const std::string raw_s = compact_status_local(wire_str(field(norm, "status")));
    // R7-04 + AG-P1-2: PendingCancel tokens MUST stay non-terminal and NEVER be promoted to Cancelled!
    if (is_pending_cancel_token(raw_s)) return;
    const bool is_terminal_cancel = (raw_s == "cancelled" || raw_s == "canceled" || raw_s == "expired");
    const bool is_unknown_cancel_like =
        !is_terminal_cancel && (raw_s.find("cancel") != std::string::npos || raw_s.find("expire") != std::string::npos);
    const CancelVerifyOutcome v =
        is_us ? verify_us_cancel_evidence(orig_q, prev_d, prev_c, raw, acct, cid, authoritative_gen, false)
              : verify_tw_cancel_evidence(orig_q, prev_d, prev_c, raw, acct, cid, authoritative_gen);

    if (is_terminal_cancel || is_unknown_cancel_like) {
        // NEW-P0-04 + P0-08 + C01: unverified terminal cancel/expired OR unrecognized cancel-like token -> Unknown!
        if (is_unknown_cancel_like || v != CancelVerifyOutcome::ConfirmedCancelled) {
            norm["trade"]["status"]["raw_status"] = wire_str(field(norm, "status"));
            norm["trade"]["status"]["unverified_cancel"] = true;
            norm["unverified_cancel"] = true;
            norm["status"] = "Unknown";
            norm["trade"]["status"]["status"] = "Unknown";
        }
    } else if (v == CancelVerifyOutcome::ConfirmedCancelled) {
        norm["trade"]["status"]["raw_status"] = wire_str(field(norm, "status"));
        norm["status"] = "Cancelled";
        norm["trade"]["status"]["status"] = "Cancelled";
    }
}

}  // namespace gt::broker::native
