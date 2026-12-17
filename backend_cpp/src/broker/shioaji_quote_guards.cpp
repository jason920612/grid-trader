// GridTrader route C - US/TW quote spike filters (with BBO spread cap), reserve_stock response & summary reconciliation.
#include "broker/shioaji_tw.hpp"
#include "broker/broker_message.hpp"
#include "broker/shioaji_identity.hpp"
#include "broker/shioaji_us.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "market/feeds/feed_json_parse.hpp"
#include "market/status_map.hpp"

#include <algorithm>
#include <cctype>

namespace gt::broker {
namespace {

std::optional<core::Money> first_us_money_local(const FeedJson& obj, std::initializer_list<const char*> keys) {
    for (const char* k : keys) {
        if (const auto p = wire_px(field(obj, k))) return core::Money::from_raw(p->raw());
    }
    return std::nullopt;
}

}  // namespace

std::optional<BrokerAccountBalance> parse_us_balance(const FeedJson& balance, const std::optional<FeedJson>& settlements,
                                                     std::string_view settlement_rpc_error,
                                                     std::optional<std::int64_t> now_utc_ms) {
    const FeedJson* bal = &balance;
    if (balance.is_array()) {  // a list: require a UNIQUE USD entry (P1-16)
        bal = nullptr;
        int usd_hits = 0;
        for (const FeedJson& e : balance) {
            if (!e.is_object()) return std::nullopt;
            std::string ccy = core::text::ascii_upper(wire_str(field(e, "currency")));
            if (ccy.empty()) ccy = core::text::ascii_upper(wire_str(field(e, "ccy")));
            if (ccy == "USD") {
                bal = &e;
                ++usd_hits;
            }
        }
        if (bal == nullptr || usd_hits != 1) return std::nullopt;
    }
    if (!bal->is_object()) return std::nullopt;
    const FeedJson& st = field(*bal, "status");
    const std::string raw = wire_str(st);
    const auto [ok, raw_status] = market::balance_fetch_ok(st.is_null() ? std::nullopt : std::optional<std::string_view>(raw));
    if (!ok) return std::nullopt;
    if (core::text::ascii_upper(wire_str(field(*bal, "currency"))) != "USD") return std::nullopt;
    for (const char* canonical : {"buying_power", "balance"}) {
        const auto it = bal->find(canonical);
        if (it == bal->end()) continue;
        const auto text = feeds::number_text(*it);
        if (!text || !feeds::py_float_is_finite(*text)) return std::nullopt;
    }
    auto avail = first_us_money_local(*bal, {"buying_power", "available_balance"});
    const auto total = first_us_money_local(*bal, {"balance", "total_balance", "acc_balance"});
    if (!avail) return std::nullopt;
    if (bal->contains("buying_power") && !total) return std::nullopt;
    if (!core::text::py_strip(wire_str(field(*bal, "errmsg"))).empty()) return std::nullopt;
    BrokerAccountBalance b;
    b.currency = "USD";
    b.available_cash = core::round_to(*avail, 2, core::Round::HalfEven);
    if (total) b.total_cash = core::round_to(*total, 2, core::Round::HalfEven);
    b.buy_settlements_prefunded = true;
    b.raw_status = raw_status;
    const std::string msg = wire_str(field(*bal, "message"));
    b.message = msg.empty() ? std::string("已取得永豐複委託美元餘額") : msg;
    core::Money pay, recv;
    if (!settlements) {
        b.settlement_verified = false;
        b.settlement_error = !settlement_rpc_error.empty() ? std::string(settlement_rpc_error) : "券商未交割明細查詢未回傳結果";
    } else if (settlements->is_null()) {
        b.settlement_verified = false;
        b.settlement_error = "券商 API 回傳 null（可能正值系統維護或尚未產生交割資料）";
    } else if (!settlements->is_array()) {
        b.settlement_verified = false;
        b.settlement_payload_malformed = true;
        b.settlement_error = "券商回傳非陣列格式（" + wire_keys_summary(*settlements) + "）";
    } else {
        const std::string today_ny =
            now_utc_ms ? core::to_iso(core::to_new_york(*now_utc_ms).local.date) : std::string();
        std::size_t row_idx = 0;
        for (const FeedJson& row : *settlements) {
            ++row_idx;
            const auto amt = first_us_money_local(row, {"net_amount", "amount", "t1_money"});
            if (!amt) {
                b.settlement_verified = false;
                b.settlement_payload_malformed = true;
                if (b.settlement_error.empty()) {
                    b.settlement_error = "第 " + std::to_string(row_idx) + " 筆交割列缺少有效金額欄位（" + wire_keys_summary(row) + "）";
                }
                continue;
            }
            if (amt->is_zero()) continue;
            std::string ccy = core::text::ascii_upper(wire_str(field(row, "currency")));
            if (ccy.empty()) ccy = core::text::ascii_upper(wire_str(field(row, "ccy")));
            if (ccy.empty()) {
                b.settlement_verified = false;
                b.settlement_payload_malformed = true;
                if (b.settlement_error.empty()) {
                    b.settlement_error = "第 " + std::to_string(row_idx) + " 筆交割列缺少幣別欄位（" + wire_keys_summary(row) + "）";
                }
                continue;
            }
            if (ccy != "USD") continue;
            std::string rdate;
            bool bad_date = false;
            for (const char* dk : {"settlement_date", "date", "settle_date", "t_date"}) {
                const std::string raw_d = std::string(core::text::py_strip(wire_str(field(row, dk))));
                if (raw_d.empty()) continue;
                std::string d = raw_d.size() >= 10 ? raw_d.substr(0, 10) : raw_d;
                for (char& ch : d) {
                    if (ch == '/') ch = '-';
                }
                if (const auto parsed_d = core::parse_iso_date(d)) {
                    rdate = core::to_iso(*parsed_d);
                } else {
                    bad_date = true;
                }
                break;
            }
            if (bad_date) {
                b.settlement_verified = false;
                b.settlement_payload_malformed = true;
                if (b.settlement_error.empty()) b.settlement_error = "交割列日期格式異常（" + wire_keys_summary(row) + "）";
                continue;
            }
            if (!today_ny.empty() && !rdate.empty() && rdate < today_ny) continue;
            b.settlement_rows.push_back(BrokerSettlement{std::move(rdate), core::round_to(*amt, 2, core::Round::HalfEven),
                                                         wire_int(field(row, "T")), "USD"});
            if (amt->is_negative()) pay += -*amt;
            else recv += *amt;
        }
    }
    b.pending_payable = core::round_to(pay, 2, core::Round::HalfEven);
    b.pending_receivable = core::round_to(recv, 2, core::Round::HalfEven);
    b.pending_settlement = core::round_to(recv - pay, 2, core::Round::HalfEven);
    return b;
}

ShioajiUSBroker::UsSpikeAnchor ShioajiUSBroker::find_us_price_anchor_locked(
    const std::string& sym, core::Px eff, core::Px reference, const feeds::Quote* prev_q, std::int64_t mono) const {
    UsSpikeAnchor out;
    if (const auto bit = last_book_.find(sym); bit != last_book_.end()) {
        const std::int64_t age = mono - bit->second.book_age_ms.value_or(mono);
        if (age >= 0 && age <= kUsSnapshotFreshMs) {
            out.anchor = trading_mid(bit->second.bid1, bit->second.ask1);
            if (out.anchor.is_positive() &&
                core::checked_mul(eff.raw(), 100) >= core::checked_mul(bit->second.bid1->raw(), 98) &&
                core::checked_mul(eff.raw(), 100) <= core::checked_mul(bit->second.ask1->raw(), 102)) {
                out.bbo_confirmed = true;
                return out;
            }
        }
    }
    const auto now = deps_.clock.now_utc_ms();
    if (!out.anchor.is_positive() && healthy_rth_today(prev_q, now, false) &&
        prev_q->source == feeds::QuoteSource::ShioajiUs) {
        out.anchor = prev_q->price;
    }
    if (!out.anchor.is_positive() && reference.is_positive()) out.anchor = reference;
    if (!out.anchor.is_positive()) {
        const feeds::Quote base = deps_.market_data.cached_raw_quote_no_override(sym);
        if (trusted_us_anchor_source(base) && !predates_resume(sym, base.ts_utc_ms)) {
            if (base.prev_close.is_positive()) out.anchor = base.prev_close;
            else if (healthy_rth_today(&base, now, false)) out.anchor = base.price;
        }
    }
    return out;
}

// P1-06: 2-print spike filter for US ticks AND RTH snapshots; trusts BBO ONLY when bid1 <= ask1 AND spread <= 10% mid!
bool ShioajiUSBroker::us_tick_spike_passes(const std::string& sym, core::Px eff, core::Px reference,
                                           const feeds::Quote* prev_q, std::int64_t mono, std::int64_t ts_utc_ms) {
    const UsSpikeAnchor a = find_us_price_anchor_locked(sym, eff, reference, prev_q, mono);
    if (a.bbo_confirmed) {
        spike_candidate_.erase(sym);
        return true;
    }
    return spike_price_passes(spike_candidate_, sym, eff, a.anchor, mono, ts_utc_ms);
}

std::optional<bool> ShioajiUSBroker::verify_us_snapshot_price_locked(const std::string& sym, feeds::Quote& q,
                                                                       std::int64_t mono) {
    if (!q.rth_session_ready || q.display_only || q.is_halted) return true;
    const auto prev_it = snap_cache_.find(sym);
    const feeds::Quote* prev_q = prev_it == snap_cache_.end() ? nullptr : &prev_it->second.second;
    const UsSpikeAnchor sa = find_us_price_anchor_locked(sym, q.price, q.prev_close, prev_q, mono);
    if (!sa.bbo_confirmed && !sa.anchor.is_positive() && !spike_candidate_.contains(sym)) {
        q.display_only = true;
        q.rth_session_ready = false;
        return false;
    }
    if (!us_tick_spike_passes(sym, q.price, q.prev_close, prev_q, mono, q.ts_utc_ms)) return std::nullopt;
    return true;
}

// P1-06: symmetric 2-print spike filter for TW foreign-index / no-daily-limit ETFs (e.g. 00646, 00662, 00757, 00830).
bool ShioajiTWBroker::tw_tick_spike_passes(const std::string& code, core::Px eff, core::Px tick_open,
                                           const feeds::Quote* prev_q, std::int64_t mono, std::int64_t ts_utc_ms) {
    core::Px anchor;
    if (const auto bit = common_book_.find(code); bit != common_book_.end() && common_book_day_[code] == today_tw()) {
        const std::int64_t age = mono - bit->second.book_age_ms.value_or(mono);
        if (age >= 0 && age <= 60'000) {
            anchor = trading_mid(bit->second.bid1, bit->second.ask1);
            if (anchor.is_positive() &&
                core::checked_mul(eff.raw(), 100) >= core::checked_mul(bit->second.bid1->raw(), 98) &&
                core::checked_mul(eff.raw(), 100) <= core::checked_mul(bit->second.ask1->raw(), 102)) {
                tw_spike_candidate_.erase(code);
                return true;
            }
        }
    }
    if (!anchor.is_positive() && healthy_rth_today(prev_q, deps_.clock.now_utc_ms(), true) &&
        prev_q->source == feeds::QuoteSource::ShioajiTw) {
        anchor = prev_q->price;
    }
    if (!anchor.is_positive() && tick_open.is_positive()) anchor = tick_open;
    if (!anchor.is_positive()) {
        if (const auto cit = contracts_.find(code); cit != contracts_.end() && contract_fresh(cit->second) &&
            cit->second.reference && cit->second.reference->is_positive()) {
            anchor = *cit->second.reference;
        }
    }
    return spike_price_passes(tw_spike_candidate_, code, eff, anchor, mono, ts_utc_ms);
}

// P1-03 + P0-09 + C7 (Rule 6): reconcile broker-confirmed reserved disposition stock shares via stock.reserve_summary!
std::optional<std::map<std::string, core::Shares>> ShioajiTWBroker::list_reserved_stocks() {
    FeedJson p;
    std::int64_t gen0 = 0;
    std::string sid0;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!connected_ || session_id_.empty()) return std::nullopt;
        gen0 = gen_.load();
        sid0 = session_id_;
        p = session_params();
    }
    auto r = rpc("stock.reserve_summary", std::move(p));
    if (!r) return std::nullopt;
    if (!field(*r, "error").is_null()) return std::nullopt;
    const FeedJson& inner = field(*r, "response");
    const FeedJson& stocks = field(*r, "stocks").is_array()
                                 ? field(*r, "stocks")
                                 : (inner.is_object() ? field(inner, "stocks") : field(*r, "stocks"));
    if (!stocks.is_array()) return std::nullopt;
    std::map<std::string, core::Shares> out;
    for (const FeedJson& row : stocks) {
        if (!row.is_object()) return std::nullopt;
        const FeedJson& c = field(row, "contract");
        std::string code = normalize_code(wire_str(field(c, "code")));
        if (code.empty()) code = normalize_code(wire_str(field(row, "code")));
        // C7 + P1-03 + R6-P2-03: Shioaji 1.8.1 ReserveStockSummary uses `reserved_share` (checked add prevents signed overflow UB).
        const FeedJson& rsh = field(row, "reserved_share");
        const auto sh = !rsh.is_null() ? wire_int(rsh) : wire_int(field(row, "share"));
        if (code.empty() || !sh || *sh < 0) return std::nullopt;
        try {
            out[code] = core::Shares::of(core::checked_add(out[code].count(), *sh));
        } catch (const std::exception&) {
            return std::nullopt;
        }
    }
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (gen_.load() != gen0 || session_id_ != sid0) return std::nullopt;
    return out;
}

std::optional<std::vector<ReserveStockDetailItem>> ShioajiTWBroker::list_reserve_details() {
    FeedJson p;
    std::int64_t gen0 = 0;
    std::string sid0;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!connected_ || session_id_.empty()) return std::nullopt;
        gen0 = gen_.load();
        sid0 = session_id_;
        p = session_params();
    }
    auto r = rpc("stock.reserve_detail", std::move(p));
    if (!r) return std::nullopt;
    if (!field(*r, "error").is_null()) return std::nullopt;
    const FeedJson& inner = field(*r, "response");
    const FeedJson& stocks = field(*r, "stocks").is_array()
                                 ? field(*r, "stocks")
                                 : (inner.is_object() ? field(inner, "stocks") : field(*r, "stocks"));
    if (!stocks.is_array()) return std::nullopt;
    std::vector<ReserveStockDetailItem> out;
    for (const FeedJson& row : stocks) {
        if (!row.is_object()) return std::nullopt;
        const FeedJson& c = field(row, "contract");
        std::string code = normalize_code(wire_str(field(c, "code")));
        if (code.empty()) code = normalize_code(wire_str(field(row, "code")));
        const auto sh = wire_int(field(row, "share"));
        const FeedJson& st = field(row, "status");
        if (code.empty() || !sh || *sh < 0 || !st.is_boolean()) return std::nullopt;
        ReserveStockDetailItem item;
        item.symbol = code;
        item.shares = core::Shares::of(*sh);
        item.status = st.get<bool>();
        item.info = wire_str(field(row, "info"));
        std::string dt = wire_str(field(row, "order_datetime"));
        if (dt.empty()) dt = wire_str(field(row, "date_time"));
        if (!dt.empty()) item.ts_utc_ms = core::parse_iso8601_utc_ms(dt, core::NaiveTz::Taipei);
        out.push_back(std::move(item));
    }
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (gen_.load() != gen0 || session_id_ != sid0) return std::nullopt;
    return out;
}

ReserveStockOutcome parse_reserve_response_checked(const FeedJson& resp, const std::string& expected_code,
                                                   core::Shares expected_shares, const std::string& expected_account_id,
                                                   const std::string& expected_broker_id, std::string_view expected_exchange) {
    const auto opt_str = [](const FeedJson& v) -> std::string { return v.is_string() ? v.get<std::string>() : std::string(); };
    const auto is_raw_status_diag = [](std::string_view s) -> bool {
        std::string compact;
        for (char c : s) {
            if (c != ' ' && c != '\t' && c != '\r' && c != '\n') compact.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
        return compact.empty() || compact.find("status=false") != std::string::npos ||
               compact.find("status!=true") != std::string::npos || compact.find("status=0") != std::string::npos;
    };
    const auto clean_reject = [&](std::string_view raw) -> std::string {
        const std::string friendly = core::text::user_facing_broker_error(raw, /*allow_retry_hint=*/false);
        return is_raw_status_diag(friendly) ? std::string("券商未接受本次預扣，尚未送出賣單。系統將自動重新確認，您也可以查看可用庫存及券商交易限制。")
                                            : ("處置股預收券遭拒：" + friendly);
    };
    const auto clean_ok = [&](std::string_view raw) -> std::string {
        const std::string friendly = core::text::user_facing_broker_error(raw, /*allow_retry_hint=*/false);
        return is_raw_status_diag(friendly) ? std::string("處置股預收券完成") : friendly;
    };
    // H06 + R7-29 + R8-10 + R10-12 + R12-18 + NEW-R12-P3-4: unified schema & echo validator across Rejection AND Acceptance!
    const auto verify_echo = [&](const FeedJson& primary, const FeedJson& outer, bool require_match) -> bool {
        bool matched_single_obj = expected_code.empty() && !expected_shares.is_positive() && expected_account_id.empty();
        const auto check_obj = [&](const FeedJson& obj) -> bool {
            if (!obj.is_object()) return true;
            const FeedJson& c = field(obj, "contract"); const FeedJson& a = field(obj, "account");
            if ((!c.is_null() && !c.is_object()) || (!a.is_null() && !a.is_object())) return false;
            std::string code;
            for (const FeedJson* cv : {&field(c, "code"), &field(obj, "code"), &field(obj, "symbol")}) {
                if (cv->is_null()) continue;
                if (!cv->is_string()) return false;
                const std::string cand = ShioajiTWBroker::normalize_code(cv->get_ref<const std::string&>());
                if (cand.empty()) continue;
                if (!code.empty() && cand != code) return false;
                code = cand;
            }
            for (const auto& kv : std::array<std::pair<const char*, const char*>, 2>{{{"region", "TW"}, {"security_type", "STK"}}}) {
                const FeedJson& v = field(c, kv.first);
                if (v.is_null()) continue;
                if (!v.is_string()) return false;
                const std::string got = core::text::ascii_upper(std::string(core::text::py_strip(v.get_ref<const std::string&>())));
                if (got.empty()) continue;
                if (got != kv.second) return false;
            }
            std::optional<std::int64_t> sh;
            for (const char* k : {"share", "reserved_share"}) {
                const FeedJson& sv = field(obj, k);
                if (sv.is_null()) continue;
                const auto parsed = wire_int(sv);
                if (!parsed || (sh && *sh != *parsed)) return false;
                sh = parsed;
            }
            const FeedJson& av = field(a, "account_id"); const FeedJson& bv = field(a, "broker_id"); const FeedJson& tv = field(a, "account_type");
            if ((!av.is_null() && !av.is_string()) || (!bv.is_null() && !bv.is_string()) || (!tv.is_null() && !tv.is_string())) return false;
            const std::string acct = opt_str(av), brok = opt_str(bv);
            const std::string at = canonical_account_type(opt_str(tv));
            if (!at.empty() && at != "S") return false;
            if ((!expected_code.empty() && !code.empty() && code != expected_code) ||
                (expected_shares.is_positive() && sh && *sh != expected_shares.count()) ||
                (!expected_account_id.empty() && !acct.empty() && acct != expected_account_id) ||
                (!expected_broker_id.empty() && !brok.empty() && brok != expected_broker_id)) return false;
            if ((expected_code.empty() || code == expected_code) && (!expected_shares.is_positive() || (sh && *sh == expected_shares.count()))) matched_single_obj = true;
            return true;
        };
        for (const FeedJson* root : {&primary, &outer}) {
            if (!root->is_object()) continue;
            const FeedJson& iv = field(*root, "info"); const FeedJson& dv = field(*root, "data");
            if (!(iv.is_null() || iv.is_string() || iv.is_object()) || !(dv.is_null() || dv.is_object())) return false;
            if (!check_obj(*root) || !check_obj(iv) || !check_obj(dv)) return false;
            if (&outer == &primary) break;
        }
        return !require_match || matched_single_obj;
    };
    const auto unk = []() -> ReserveStockOutcome {
        return {ReserveOutcomeKind::OutcomeUnknown, "券商正在確認圈券結果，為避免重複圈券，賣單暫時等待"};
    };
    const auto mismatch = []() -> ReserveStockOutcome {
        return {ReserveOutcomeKind::OutcomeUnknown, "券商回傳之圈券標的或股數與請求不符，已暫緩賣單並待自動核對"};
    };
    if (!resp.is_object()) return unk();
    if (!reserve_exchanges_agree(resp, expected_exchange)) return mismatch();
    const auto check_err = [&](const FeedJson& obj) -> std::optional<ReserveStockOutcome> {
        const FeedJson& err = field(obj, "error");
        if (err.is_null()) return std::nullopt;
        if (!err.is_string() || core::text::py_strip(err.get_ref<const std::string&>()).empty()) return unk();
        return ReserveStockOutcome{ReserveOutcomeKind::Rejected, clean_reject(err.get_ref<const std::string&>())};
    };
    // R9-11 + R10-12: validate outer + nested status/error/echo field types BEFORE returning Rejected OR Accepted!
    const FeedJson& inner = field(resp, "response");
    if (!inner.is_null() && !inner.is_object()) return unk();
    const auto parse_st = [](const FeedJson& o, bool& bad) -> std::optional<bool> {
        if (!o.is_object() || !o.contains("status")) return std::nullopt;
        const FeedJson& sv = o["status"];
        if (!sv.is_boolean()) { bad = true; return std::nullopt; }  // R11-18: explicit status:null -> OutcomeUnknown!
        return sv.get<bool>();
    };
    bool bad_st = false;
    const auto outer_st = parse_st(resp, bad_st);
    const auto inner_st = inner.is_object() ? parse_st(inner, bad_st) : std::nullopt;
    if (bad_st) return unk();
    const auto eo = check_err(resp);
    const auto ei = inner.is_object() ? check_err(inner) : std::nullopt;
    if ((eo && eo->kind == ReserveOutcomeKind::OutcomeUnknown) || (ei && ei->kind == ReserveOutcomeKind::OutcomeUnknown)) {
        return unk();
    }
    const bool any_true = (outer_st == true) || (inner_st == true);
    const bool any_false = (outer_st == false) || (inner_st == false);
    if (any_true && (any_false || eo.has_value() || ei.has_value())) return unk();
    const FeedJson& primary = inner.is_object() ? inner : resp;
    if (!verify_echo(primary, resp, any_true)) return mismatch();
    if (eo) return *eo;
    if (ei) return *ei;
    if (any_false) {
        const std::string m = inner_st == false ? opt_str(field(inner, "info")) : opt_str(field(resp, "info"));
        const std::string fallback_msg = !opt_str(field(primary, "msg")).empty() ? opt_str(field(primary, "msg")) : opt_str(field(resp, "msg"));
        return {ReserveOutcomeKind::Rejected, clean_reject(m.empty() ? fallback_msg : m)};
    }
    if (any_true) {
        const std::string m = opt_str(field(primary, "info"));
        return {ReserveOutcomeKind::Accepted, clean_ok(m.empty() ? opt_str(field(resp, "msg")) : m)};
    }
    return unk();
}

std::pair<bool, std::string> parse_reserve_response(const FeedJson& resp) {
    auto out = parse_reserve_response_checked(resp);
    return {out.accepted(), std::move(out.message)};
}

std::optional<BestBidAsk> ShioajiTWBroker::get_best_bid_ask(const std::string& symbol) {
    const std::string code = normalize_code(symbol);
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto it = common_book_.find(code);
    if (it == common_book_.end() || common_book_day_[code] != today_tw()) return std::nullopt;
    BestBidAsk out = it->second;
    const std::int64_t now = deps_.clock.now_mono_ms();
    out.book_age_ms = std::max<std::int64_t>(now - it->second.book_age_ms.value_or(now), 0);
    return out;
}

std::optional<OddLotQuote> ShioajiTWBroker::get_odd_lot_quote(const std::string& symbol) {
    const std::string code = normalize_code(symbol);
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    const std::int64_t now = deps_.clock.now_mono_ms();
    std::optional<OddLotQuote> out;
    if (const auto it = odd_book_.find(code); it != odd_book_.end() && odd_book_day_[code] == today_tw()) {
        out = it->second;
        out->book_age_ms = std::max<std::int64_t>(now - it->second.book_age_ms.value_or(now), 0);
    }
    if (const auto it = odd_tick_.find(code); it != odd_tick_.end()) {
        if (!out) out = OddLotQuote{code, {}, {}, {}, 0, 0, {}, {}};
        out->last = it->second.second;
        out->trade_age_ms = std::max<std::int64_t>(now - it->second.first, 0);
    }
    return out;
}

std::optional<QuoteLiveness> ShioajiTWBroker::quote_liveness(const std::string& symbol) {
    constexpr std::int64_t kStreamAliveMs = 90'000;
    QuoteLiveness l;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (last_stream_mono_ > 0) l.stream_age_ms = deps_.clock.now_mono_ms() - last_stream_mono_;
    }
    l.stream_alive = is_healthy() && l.stream_age_ms && *l.stream_age_ms <= kStreamAliveMs;
    const auto c = contract(normalize_code(symbol));
    l.symbol_session_today = c && contract_fresh(*c);
    return l;
}

std::set<std::string> ShioajiTWBroker::subscribed_common() const {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    return subscribed_;
}

std::set<std::string> ShioajiTWBroker::subscribed_odd() const {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    return odd_subscribed_;
}

// ShioajiTWBroker::reserve_stock_checked and reserve_stock live in shioaji_tw_orders.cpp.

void ShioajiUSBroker::on_resync_completed() {
    std::vector<std::string> desired;
    std::string focus_s;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        desired = desired_;
        focus_s = focus_sym_;
    }
    if (!desired.empty()) (void)sync_subscriptions(desired, {}, {});
    if (!focus_s.empty()) (void)set_book_focus(focus_s, false);
}

bool ShioajiUSBroker::verify_peer_relogin_account(const FeedJson& session_ev) const {
    if (!session_ev.is_object()) return false;
    const FeedJson& us = field(session_ev, "us_account");
    if (!us.is_object()) return false;
    auto strict_id = [](const FeedJson& v) { return v.is_string() ? std::string(core::text::py_strip(v.get_ref<const std::string&>())) : std::string(); };
    const std::string aid = strict_id(field(us, "account_id"));
    const std::string bid = strict_id(field(us, "broker_id"));
    const std::string& exp_aid = !pinned_account_id_.empty() ? pinned_account_id_ : broker_account_id_;
    const std::string& exp_bid = !pinned_broker_id_.empty() ? pinned_broker_id_ : broker_id_;
    if (aid.empty() || exp_aid.empty() || aid != exp_aid) return false;
    if (!creds_.simulation && bid.empty()) return false;
    if (!exp_bid.empty() && bid != exp_bid) return false;
    if (!creds_.simulation && !(field(us, "signed").is_boolean() && field(us, "signed").get<bool>())) return false;
    return true;
}

std::optional<BrokerAccountBalance> ShioajiTWBroker::get_account_balance() {
    FeedJson p;
    std::int64_t gen0 = 0;
    std::string sid0;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!connected_ || session_id_.empty() || creds_.simulation) return std::nullopt;  // simulation: unknown
        gen0 = gen_.load();
        sid0 = session_id_;
        p = session_params();
    }
    const std::int64_t t0 = deps_.clock.now_mono_ms();
    FeedJson bp = p;
    bp["timeout_ms"] = kBalanceSdkTimeoutMs;
    auto bal = rpc("account.balance", std::move(bp), kBalanceRpcTimeoutMs);
    if (!bal) return std::nullopt;  // isolated: never degrades the broker (exits stay possible)
    const int rem_ms = static_cast<int>(std::max<std::int64_t>(0, kBalanceTotalBudgetMs - (deps_.clock.now_mono_ms() - t0)));
    const SettlementFetch sf = fetch_settlements(p, rem_ms);
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (gen_.load() != gen0 || session_id_ != sid0) return std::nullopt;
    }
    auto out = parse_tw_balance(field(*bal, "balance"), sf.settlements, deps_.clock.now_utc_ms(), sf.error_detail);
    if (out && !out->settlement_error.empty()) out->settlement_error = scrub_error(out->settlement_error);
    return out;
}

std::optional<MarketOpenEvidence> ShioajiTWBroker::market_open_evidence() {
    const std::string today = today_tw();
    bool probe = false;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        const std::int64_t mono = deps_.clock.now_mono_ms();
        probe = contract_update_seen_day_ != today && connected_ && !degraded_ &&
                core::to_taipei(deps_.clock.now_utc_ms()).local.time.hour >= 8 && mono - probe_last_mono_ >= 60'000;
        if (probe) probe_last_mono_ = mono;
    }
    if (probe) (void)contract("2330");  // throttled heartbeat-contract probe (08:00+)
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    return MarketOpenEvidence{today, contract_update_seen_day_ == today, real_tick_after_open_day_ == today};
}

std::optional<bool> ShioajiTWBroker::probe_market_activity_today() {
    if (!is_healthy() || !contract("2330")) return std::nullopt;
    quota_.record_snapshot_call(1);
    FeedJson p = session_params();
    p["codes"] = FeedJson::array({"2330"});
    auto r = rpc("quote.snapshots", std::move(p));
    if (!r || !field(*r, "snapshots").is_array() || field(*r, "snapshots").empty()) return std::nullopt;
    const FeedJson& s = field(*r, "snapshots")[0];
    const auto ns = wire_int(field(s, "ts"));
    if (!ns) return std::nullopt;
    const auto local = core::to_taipei(*ns / 1'000'000).local;
    const std::string today = today_tw();
    if (core::to_iso(local.date) == today && local.time.minute_of_day() >= 9 * 60 &&
        wire_int(field(s, "total_volume")).value_or(0) > 0) {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        real_tick_after_open_day_ = today;
        return true;
    }
    return false;
}

std::optional<std::vector<BrokerPosition>> ShioajiUSBroker::list_positions() {
    FeedJson p;
    std::int64_t gen0 = 0;
    std::string sid0;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!connected_ || session_id_.empty()) return std::nullopt;
        gen0 = gen_.load();
        sid0 = session_id_;
        p = session_params();
        p["account"] = "us";
    }
    auto r = rpc("account.positions", std::move(p));
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (gen_.load() != gen0 || session_id_ != sid0) return std::nullopt;
    if (!r) {
        if (++sync_errors_ >= 3) {
            degrade("永豐庫存查詢連續異常 " + std::to_string(sync_errors_) + " 次，已觸發自動重連：" + broker::broker_error_message(r.error().message), true);
        }
        return std::nullopt;
    }
    const FeedJson& pos_arr = field(*r, "positions");
    if (!pos_arr.is_array()) return std::nullopt;
    std::vector<BrokerPosition> out;
    for (const FeedJson& row : pos_arr) {
        if (!row.is_object()) return std::nullopt;  // P1-16: fail closed on malformed position row
        const std::string ccy = core::text::ascii_upper(wire_str(field(row, "currency")));
        if (!ccy.empty() && ccy != "USD") continue;
        const std::string dir = core::text::ascii_upper(wire_str(field(row, "direction")));
        if (dir == "SELL" || dir == "S" || dir.ends_with(".SELL")) continue;
        std::string sym = wire_str(field(row, "code"));
        if (sym.empty()) sym = wire_str(field(row, "symbol"));
        const auto qty_text = feeds::number_text(field(row, "quantity"));
        const auto qty = qty_text ? feeds::exact_ratio(*qty_text) : std::nullopt;
        if (sym.empty() || !qty || qty->raw() < 0) return std::nullopt;  // P1-16: never silently drop malformed holdings
        const std::int64_t whole = qty->raw() / core::Ratio::kScale;
        const core::Ratio frac = core::Ratio::from_raw(qty->raw() - whole * core::Ratio::kScale);
        if (whole == 0 && frac.is_zero()) continue;
        BrokerPosition bp;
        bp.symbol = norm(sym);
        bp.quantity = core::Shares::of(whole);
        bp.avg_price = wire_px(field(row, "price")).value_or(wire_px(field(row, "avg_price")).value_or(core::Px{}));
        bp.last_price = wire_px(field(row, "market_price")).value_or(wire_px(field(row, "last_price")).value_or(core::Px{}));
        bp.fractional_quantity = frac;
        out.push_back(bp);
    }
    // P1-18: query-lane list_positions() MUST NEVER call mark_healthy() (never wash away order.sync degraded_!)
    mark_query_ok();
    return out;
}

std::optional<BrokerAccountBalance> ShioajiUSBroker::get_account_balance() {
    FeedJson p;
    std::int64_t gen0 = 0;
    std::string sid0;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!connected_ || session_id_.empty() || creds_.simulation) return std::nullopt;
        gen0 = gen_.load();
        sid0 = session_id_;
        p = session_params();
        p["account"] = "us";
    }
    const std::int64_t t0 = deps_.clock.now_mono_ms();
    FeedJson bp = p;
    bp["timeout_ms"] = kBalanceSdkTimeoutMs;
    auto bal = rpc("account.balance", std::move(bp), kBalanceRpcTimeoutMs);
    if (!bal) return std::nullopt;
    const int rem_ms = static_cast<int>(std::max<std::int64_t>(0, kBalanceTotalBudgetMs - (deps_.clock.now_mono_ms() - t0)));
    const SettlementFetch sf = fetch_settlements(p, rem_ms);
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        // P0-03: discard cross-relogin balance/settlement combination!
        if (gen_.load() != gen0 || session_id_ != sid0) return std::nullopt;
    }
    auto out = parse_us_balance(field(*bal, "balance"), sf.settlements, sf.error_detail, deps_.clock.now_utc_ms());
    if (out && !out->settlement_error.empty()) out->settlement_error = scrub_error(out->settlement_error);
    return out;
}

void ShioajiUSBroker::apply_halt_event_locked(const FeedJson& params, std::vector<feeds::Quote>* pushed) {
    // A rejected first print can leave a candidate without a cached quote. Fence even unseen symbols.
    const auto cutoff = deps_.clock.now_utc_ms() - 1;
    const auto reset_symbol = [&](const std::string& sym) {
        spike_candidate_.erase(sym);
        last_book_.erase(sym);
        auto& after = resume_after_ms_[sym];
        after = std::max(after, cutoff);
    };
    const auto reset_market = [&] {
        spike_candidate_.clear();
        last_book_.clear();
        market_resume_after_ms_ = std::max(market_resume_after_ms_, cutoff);
    };
    const auto refresh = [&](const std::string& sym, feeds::Quote& q) {
        const bool halted = halted_locked(sym);
        if (q.is_halted == halted) return;
        // Resuming changes trading status, never the validity of the last halted print.
        reset_symbol(sym);
        if (!halted) resume_after_ms_[sym] = std::max(q.ts_utc_ms, resume_after_ms_[sym]);
        q.is_halted = halted;
        q.rth_session_ready = q.halt_status_verified = false;
        q.is_stale = true;
        deps_.market_data.put_live_quote(q);
        if (pushed) pushed->push_back(q);
    };
    const auto valid_halt_row = [](const FeedJson& h) -> bool {
        if (!h.is_object()) return false;
        const std::string sc = core::text::ascii_lower(core::text::py_strip(wire_str(field(h, "scope"))));
        if (sc == "market") return true;
        if (sc == "exchange") return !wire_str(field(h, "exchange")).empty();
        if (sc == "symbol") return !wire_str(field(h, "code")).empty();
        return false;
    };
    const auto scope = core::text::ascii_lower(core::text::py_strip(wire_str(field(params, "scope"))));
    // R10-10: drop stale out-of-order snapshot / coverage emissions using unified publish_seq captured under state_.mu!
    if (scope == "snapshot" || scope == "coverage") {
        const auto ps = wire_int(field(params, "publish_seq")).value_or(0);
        if (ps > 0) {
            const auto u = static_cast<std::uint64_t>(ps);
            if (u <= last_halt_publish_seq_) return;
            last_halt_publish_seq_ = u;
        }
    }
    if (scope == "snapshot") {
        // P1-04 + H10: authoritative full halt snapshot replacement into a temporary UsHaltBook + atomic swap!
        const auto sg = wire_int(field(params, "snapshot_gen")).value_or(0);
        if (sg > 0 && static_cast<std::uint64_t>(sg) < halt_snapshot_gen_) return;
        const std::int64_t snap_wm = wire_int(field(params, "watermark_seq")).value_or(-1);
        if (halt_watermark_seq_ > 0 && snap_wm < halt_watermark_seq_) { halt_coverage_ok_ = false; return; }
        const FeedJson& arr = field(params, "halts");
        if (!arr.is_array()) { halt_coverage_ok_ = false; return; }
        UsHaltBook next_book;
        halt_book_.copy_exchanges_to(next_book);
        std::int64_t max_wm = snap_wm;
        for (const FeedJson& h : arr) {
            if (!valid_halt_row(h)) { halt_coverage_ok_ = false; return; }
            const bool halted = !field(h, "is_halted").is_boolean() || field(h, "is_halted").get<bool>();
            const auto hseq = wire_int(field(h, "seq"));
            if (hseq && *hseq > max_wm) max_wm = *hseq;
            (void)next_book.apply_event(wire_str(field(h, "scope")), wire_str(field(h, "exchange")),
                                        norm(wire_str(field(h, "code"))), halted, hseq);
        }
        std::deque<FeedJson> newer_live;
        for (auto& ev : recent_live_halts_) {
            const auto lseq = wire_int(field(ev, "seq"));
            if (!lseq || *lseq <= max_wm) continue;
            const bool halted = !field(ev, "is_halted").is_boolean() || field(ev, "is_halted").get<bool>();
            (void)next_book.apply_event(wire_str(field(ev, "scope")), wire_str(field(ev, "exchange")),
                                        norm(wire_str(field(ev, "code"))), halted, lseq);
            newer_live.push_back(std::move(ev));
        }
        resume_snapshot_symbols_locked(arr, next_book, cutoff);
        if (sg > 0) halt_snapshot_gen_ = static_cast<std::uint64_t>(sg);
        if (max_wm > halt_watermark_seq_) halt_watermark_seq_ = max_wm;
        if (halt_book_.market_halted() != next_book.market_halted()) reset_market();
        for (const auto& sym : halt_book_.halted_symbols())
            if (!next_book.halted_symbols().contains(sym)) reset_symbol(sym);
        for (const auto& sym : next_book.halted_symbols())
            if (!halt_book_.halted_symbols().contains(sym)) reset_symbol(sym);
        const auto previous_exchanges = halt_book_.halted_exchanges();
        halt_book_ = std::move(next_book);
        reset_changed_exchanges_locked(previous_exchanges, cutoff);
        recent_live_halts_ = std::move(newer_live);
        if (const FeedJson& cov = field(params, "halt_coverage_ok"); cov.is_boolean()) {
            if (recent_live_halts_overflowed_ && cov.get<bool>() && snap_wm >= 0 &&
                (overflow_max_seq_ < 0 || snap_wm >= overflow_max_seq_)) {
                recent_live_halts_overflowed_ = false;
                overflow_max_seq_ = -1;
            }
            halt_coverage_ok_ = cov.get<bool>() && !recent_live_halts_overflowed_;
        } else if (recent_live_halts_overflowed_) {
            halt_coverage_ok_ = false;
        }
        for (auto& [sym, entry] : snap_cache_) refresh(sym, entry.second);
        return;
    }
    if (const FeedJson& cov = field(params, "halt_coverage_ok"); cov.is_boolean()) {
        halt_coverage_ok_ = cov.get<bool>() && !recent_live_halts_overflowed_;
    }
    if (scope == "coverage") return;
    const bool valid_row = valid_halt_row(params) && field(params, "is_halted").is_boolean();
    if (!valid_row) halt_coverage_ok_ = false;
    const bool halted = !field(params, "is_halted").is_boolean() || field(params, "is_halted").get<bool>();
    const std::string ex = wire_str(field(params, "exchange"));
    const std::string code = norm(wire_str(field(params, "code")));
    const auto seq = wire_int(field(params, "seq"));
    if (seq && *seq >= 0) {
        if (valid_row && !halted && halt_book_.resume_seen(scope, ex, code, *seq)) return;
        if (recent_live_halts_.size() >= 256) {
            recent_live_halts_.pop_front();
            recent_live_halts_overflowed_ = true;
            overflow_max_seq_ = std::max(overflow_max_seq_, *seq);
            halt_coverage_ok_ = false;
        }
        recent_live_halts_.push_back(params);
    }
    const auto previous_exchanges = halt_book_.halted_exchanges();
    if (halt_book_.apply_event(scope, ex, code, halted, (seq && *seq >= 0) ? seq : std::nullopt)) {
        if (valid_row && !halted) resume_quote_halts_locked(scope, code, ex, cutoff);
        if (scope != "exchange" || ex.empty()) reset_market();
        else reset_changed_exchanges_locked(previous_exchanges, cutoff);
        for (auto& [sym, entry] : snap_cache_) refresh(sym, entry.second);
    } else if (!code.empty()) {
        if (halt_book_.halted_symbols().contains(code) == halted) {
            if (valid_row && scope == "symbol" && !halted) resume_quote_halts_locked(scope, code, ex, cutoff);
            reset_symbol(code);
        }
        if (const auto it = snap_cache_.find(code); it != snap_cache_.end()) refresh(code, it->second.second);
    }
}

}  // namespace gt::broker
