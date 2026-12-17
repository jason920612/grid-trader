// GridTrader route C - Shioaji v1.8.1 order placement, sync, and verified cancellation handlers (see native_protocol.hpp).
#include "broker/native/native_protocol.hpp"
#include "broker/native/native_order_reply.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "market/feeds/feed_json_parse.hpp"

#include <algorithm>
#include <chrono>
#include <set>
#include <thread>

namespace gt::broker::native {
namespace {

std::string norm_code(const std::string& raw, bool is_us) {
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

bool valid_price_precision(std::string_view txt, int max_dp) noexcept {
    if (txt.empty()) return false;
    std::size_t dot = std::string_view::npos;
    for (std::size_t i = 0; i < txt.size(); ++i) {
        const char c = txt[i];
        if (c == '.') { if (dot != std::string_view::npos) return false; dot = i; }
        else if (c < '0' || c > '9') return false;
    }
    if (dot == std::string_view::npos) return true;
    if (dot == 0 || dot + 1 == txt.size()) return false;
    std::size_t end = txt.size();
    while (end > dot + 1 && txt[end - 1] == '0') --end;
    return static_cast<int>(end - dot - 1) <= max_dp;
}

bool is_allowed_placed_status(std::string_view st_low) noexcept {
    return st_low == "pendingsubmit" || st_low == "pending_submit" || st_low == "presubmitted" ||
           st_low == "pre_submitted" || st_low == "submitted" || st_low == "partfilled" || st_low == "part_filled" ||
           st_low == "partiallyfilled" || st_low == "filled" || st_low == "cancelled" || st_low == "canceled" ||
           st_low == "inactive";
}

tl::expected<AccountSelector, RpcError> select_order_account(const RequestFence& fence, const std::string& rpc_method, bool us) {
    if (!fence.snap) return tl::unexpected(make_unsent_error(rpc_method, -32011, "session snapshot unavailable", "SessionNotFoundError"));
    const AccountSelector& sel = us ? fence.snap->h_acct : fence.snap->s_acct;
    if (!sel.valid() || canonical_account_type(sel.account_type) != (us ? "H" : "S")) {
        return tl::unexpected(make_unsent_error(rpc_method, -32022, us ? "US H account not available on native session" : "TW S account not available on native session", "AccountNotFoundError"));
    }
    return sel;
}

RpcError make_unknown_mutation(const std::string& rpc_method, std::string msg) {
    RpcError e; e.code = -32000; e.method = rpc_method; e.message = std::move(msg);
    e.data = FeedJson{{"outcome_unknown", true}, {"exc_type", "OrderOutcomeUnknownError"},
                      {"exc_mro", FeedJson::array({"OrderOutcomeUnknownError"})}, {"retryable", false}};
    return e;
}

std::string current_rollover_day(const core::IClock& clock) {
    return core::to_iso(core::to_taipei(clock.now_utc_ms() - 6 * 3'600'000LL).local.date);
}

}  // namespace

RpcResult handle_order_place(NativeSessionState& st, const RequestFence& fence, const core::IClock& clock,
                             const FeedJson& params, InstanceLossCallback on_inst) {
    const auto us = parse_strict_account_us(params);
    if (!us) return tl::unexpected(make_unsent_error("order.place", -32602, "invalid account kind", "ValueError"));
    const auto acct = select_order_account(fence, "order.place", *us);
    if (!acct) return tl::unexpected(acct.error());

    const std::string region = *us ? "US" : "TW";
    const std::string code = norm_code(wire_str(field(params, "code")), *us);
    const auto cc = resolve_contract(st, fence, clock, "order.place", region, code, on_inst);
    if (!cc) return tl::unexpected(cc.error());

    const std::string action = std::string(core::text::py_strip(wire_str(field(params, "action"))));
    const std::string price_type = std::string(core::text::py_strip(wire_str(field(params, "price_type"))));
    const std::string tif = std::string(core::text::py_strip(wire_str(field(params, "time_in_force"))));
    const auto qty = strict_json_int64(field(params, "quantity"));
    const auto price_txt = feeds::number_text(field(params, "price"));
    if ((action != "Buy" && action != "Sell") || (price_type != "LMT" && price_type != "MKT") || !qty || *qty <= 0 ||
        !price_txt) {
        return tl::unexpected(make_unsent_error("order.place", -32602, "invalid order.place parameters", "ValueError"));
    }
    const auto parsed_px = feeds::exact_px(*price_txt);
    if (!parsed_px || parsed_px->raw() < 0) {
        return tl::unexpected(make_unsent_error("order.place", -32602, "non-finite or negative order price", "ValueError"));
    }
    if (price_type == "LMT" && !parsed_px->is_positive()) {
        return tl::unexpected(make_unsent_error("order.place", -32602, "LMT order requires positive price", "ValueError"));
    }
    if (price_type == "MKT" && !parsed_px->is_zero()) {
        return tl::unexpected(make_unsent_error("order.place", -32602, "MKT order must serialize price \"0\"", "ValueError"));
    }
    // P2-02: US >= $1.00 allows max 2 dp ($0.01), US < $1.00 allows max 4 dp ($0.0001), TW max 2 dp; reject exponents!
    const int max_dp = (*us && *parsed_px < core::Px::from_units(1)) ? 4 : 2;
    if (price_type == "LMT" && !valid_price_precision(*price_txt, max_dp)) {
        return tl::unexpected(make_unsent_error("order.place", -32602, "price exceeds allowed decimal precision", "ValueError"));
    }

    FeedJson contract_j = FeedJson{
        {"security_type", "STK"}, {"region", region}, {"exchange", cc->exchange}, {"code", cc->code}, {"target_code", nullptr}};
    FeedJson order_j = FeedJson::object();
    order_j["action"] = action;
    order_j["price"] = price_type == "MKT" ? std::string("0") : *price_txt;
    order_j["quantity"] = *qty;
    order_j["price_type"] = price_type;
    order_j["time_in_force"] = tif;

    std::string expected_lot;
    if (*us) {
        if (tif != "DAY" && tif != "ATC") {
            return tl::unexpected(make_unsent_error("order.place", -32602, "unsupported US time_in_force: " + tif, "ValueError"));
        }
        if (action == "Buy" && price_type == "MKT") {
            return tl::unexpected(make_unsent_error("order.place", -32602, "US market buy is prohibited", "ValueError"));
        }
        if (tif == "ATC" && price_type == "MKT") {
            return tl::unexpected(make_unsent_error("order.place", -32602, "US ATC requires LMT", "ValueError"));
        }
        if (*qty > 1'000'000) {
            return tl::unexpected(make_unsent_error("order.place", -32602, "US quantity exceeds 1,000,000 cap", "ValueError"));
        }
        order_j["currency"] = "USD";
        order_j["account"] = acct->to_json();
    } else {
        if (tif != "ROD" && tif != "IOC" && tif != "FOK") {
            return tl::unexpected(make_unsent_error("order.place", -32602, "illegal TW time_in_force: " + tif, "ValueError"));
        }
        std::string lot = wire_str(field(params, "order_lot"));
        if (lot.empty()) lot = "Common";
        if (lot != "Common" && lot != "IntradayOdd") {
            return tl::unexpected(make_unsent_error("order.place", -32602, "unsupported TW order_lot: " + lot, "ValueError"));
        }
        if (lot == "IntradayOdd" && (price_type != "LMT" || tif != "ROD")) {
            return tl::unexpected(make_unsent_error("order.place", -32602, "TW IntradayOdd requires LMT + ROD", "ValueError"));
        }
        if ((lot == "Common" && *qty > 499) || (lot == "IntradayOdd" && *qty > 999)) {
            return tl::unexpected(make_unsent_error("order.place", -32602, "TW quantity exceeds lot/odd-lot cap", "ValueError"));
        }
        std::string cond = wire_str(field(params, "order_cond"));
        if (cond.empty()) cond = "Cash";
        if (cond != "Cash") {
            return tl::unexpected(make_unsent_error("order.place", -32602, "only Cash order_cond is allowed", "ValueError"));
        }
        // P2-02: GridTrader is cash-only — reject daytrade_short=true directly in native validator!
        if (field(params, "daytrade_short").is_boolean() && field(params, "daytrade_short").get<bool>()) {
            return tl::unexpected(make_unsent_error("order.place", -32602, "daytrade_short is prohibited", "ValueError"));
        }
        expected_lot = lot;
        order_j["order_lot"] = lot;
        order_j["order_cond"] = cond;
        order_j["daytrade_short"] = false;
        const std::string cf = std::string(core::text::py_strip(wire_str(field(params, "custom_field"))));
        if (!cf.empty()) {
            bool cf_ok = cf.size() <= 6;
            for (const char ch : cf) {
                const bool alnum = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9');
                if (!alnum) cf_ok = false;
            }
            if (!cf_ok) return tl::unexpected(make_unsent_error("order.place", -32602, "invalid custom_field", "ValueError"));
            order_j["custom_field"] = cf;
        }
        order_j["account"] = acct->to_json();
    }

    // H4: authoritative Order-lane pre-dispatch US halt & halt-coverage gate (eliminates queue-lag TOCTOU!).
    if (*us) {
        const bool exit_halt_verified =
            field(params, "halt_snapshot_verified").is_boolean() && field(params, "halt_snapshot_verified").get<bool>();
        const std::lock_guard<std::mutex> lock(st.mu);
        if (st.active_snap != fence.snap) {
            return tl::unexpected(make_unsent_error("order.place", -32011, "session changed", "SessionNotFoundError"));
        }
        if (st.halt_book.is_halted_with_exchange(cc->code, cc->exchange)) {
            return tl::unexpected(make_unsent_error(
                "order.place", -32022,
                "標的 " + cc->code + " 目前處於交易所停牌（Halt）狀態，已於送單佇列攔截（未送出）。", "TradingHaltedError"));
        }
        if (!st.halt_coverage_ok && (action == "Buy" || !exit_halt_verified)) {
            return tl::unexpected(make_unsent_error(
                "order.place", -32022, "永豐美股停牌覆蓋尚未完成同步（未送出），待自動恢復後重試。",
                "HaltCoverageUnavailableError"));
        }
    }

    FeedJson body = FeedJson{{"contract", std::move(contract_j)}, {"stock_order", std::move(order_j)}};
    const auto r =
        native_json_rpc(fence, clock, "order.place", "POST", "/api/v1/order/place_order", body, true, std::move(on_inst));
    if (!r) return tl::unexpected(r.error());
    if (!r->is_object()) return tl::unexpected(make_unknown_mutation("order.place", "place_order returned non-object"));

    if (!valid_place_echo(*r, *acct, *us, cc->code, action, *qty, price_type, tif, expected_lot))
        return tl::unexpected(make_unknown_mutation("order.place", "malformed or contradictory order acknowledgement"));
    const auto raw_s = core::text::ascii_lower(core::text::py_strip(wire_str(field(field(*r, "status"), "status"))));
    if (raw_s == "failed" || raw_s == "rejected") return normalize_trade_wire(*r, {}, *us);
    if (!is_allowed_placed_status(raw_s) || raw_order_id(*r).empty())
        return tl::unexpected(make_unknown_mutation("order.place", "place_order returned missing id or unknown status"));
    // R12-04: never inject rollover_day as a broker-proven exchange day on undated rows!
    const std::string row_day = extract_trade_exchange_day(*r, *us);
    FeedJson norm = normalize_trade_wire(*r, {}, *us);
    {
        const std::lock_guard<std::mutex> lock(st.mu);
        const bool same_snap = (st.active_snap == fence.snap);
        const std::string cid = raw_order_id(*r);
        const TradeKey key = make_trade_key(*acct, cid);
        const TrackedTrade* prev_ptr = nullptr;
        if (same_snap) {
            if (const auto tit = st.trades_by_alias.find(key); tit != st.trades_by_alias.end()) {
                if (!tit->second.trading_day_proven || row_day.empty() || tit->second.trading_day == row_day) prev_ptr = &tit->second;
            }
        }
        enforce_cancel_evidence_on_wire(norm, *r, *us, *acct, prev_ptr, same_snap);
        if (same_snap && !remember_trade_locked(st, fence.snap->daemon_gen, *r, *acct, row_day, cid)) {
            return tl::unexpected(make_unknown_mutation("order.place", "place_order response contradicted tracked trade"));
        }
    }
    return norm;
}

RpcResult handle_order_sync(NativeSessionState& st, const RequestFence& fence, const core::IClock& clock,
                            const FeedJson& params, bool report_degraded, InstanceLossCallback on_inst,
                            std::optional<ReportWatermark> report_wm) {
    const auto us = parse_strict_account_us(params);
    if (!us) return tl::unexpected(make_unsent_error("order.sync", -32602, "invalid account kind", "ValueError"));
    const auto acct = select_order_account(fence, "order.sync", *us);
    if (!acct) return tl::unexpected(acct.error());

    bool refresh = true;
    const std::string rollover_day = current_rollover_day(clock);
    if (field(params, "refresh").is_boolean()) refresh = field(params, "refresh").get<bool>();
    if (!refresh) {
        const std::lock_guard<std::mutex> lock(st.mu);
        const bool base = *us ? st.h_baseline : st.s_baseline;
        const std::string& bday = *us ? st.h_baseline_day : st.s_baseline_day;
        const bool health_ok = *us ? st.h_health_ok : st.s_health_ok;
        if (!st.sse_live || !base || bday != rollover_day || !health_ok || report_degraded) refresh = true;
    }

    FeedJson body = acct->to_json();
    body["refresh"] = refresh;
    const auto r = native_json_rpc(fence, clock, "order.sync", "POST", "/api/v1/order/trades", body, false, std::move(on_inst));
    if (!r) return tl::unexpected(r.error());
    if (!r->is_array()) {
        auto e = make_unsent_error("order.sync", -32000, "order/trades response is not an array");
        e.data["has_incomplete_batch"] = true;
        return tl::unexpected(std::move(e));
    }

    // P1-03 + P1-11 + R10-06 + R10-07 (Rule 8): preserve distinct-day recycled IDs without rejecting unrelated orders!
    // Same-day or undated duplicate IDs are quarantined per-ID only.
    struct SyncRow {
        FeedJson raw;
        std::string cid;
        std::string day;
        std::size_t idx{0};
    };
    std::vector<SyncRow> valid_ours;
    std::map<std::string, std::vector<std::string>> seen_days_by_id;
    std::set<std::string> amb_cids;
    std::size_t row_idx = 0;
    bool incomplete = false;
    for (const FeedJson& raw : *r) {
        const std::string cid = raw_order_id(raw);
        if (!trade_matches_account(raw, *acct)) {
            if (has_trade_account(raw)) continue;
            if (!cid.empty()) amb_cids.insert(cid);
        }
        if (cid.empty()) { incomplete = true; continue; }
        const auto action = norm_trade_action(wire_str(field(field(raw, "order"), "action")));
        const auto& order = field(raw, "order");
        const auto& status = field(raw, "status");
        const auto qty = strict_nonneg_ratio(field(order, "quantity"));
        if ((action != "BUY" && action != "SELL") || norm_code(wire_str(field(field(raw, "contract"), "code")), *us).empty() ||
            !qty || !qty->is_positive() || (!*us && !wire_int(field(order, "quantity"))) ||
            !field(status, "status").is_string() || core::text::py_strip(wire_str(field(status, "status"))).empty())
            amb_cids.insert(cid);
        bool row_dconf = false;
        const std::string d = extract_trade_exchange_day(raw, *us, &row_dconf);
        if (row_dconf) amb_cids.insert(cid);
        auto& days = seen_days_by_id[cid];
        if (!days.empty()) {
            bool distinct = !d.empty();
            for (const auto& pd : days) {
                if (pd.empty() || pd == d) { distinct = false; break; }
            }
            if (!distinct) amb_cids.insert(cid);
        }
        days.push_back(d);
        valid_ours.push_back(SyncRow{raw, cid, d, row_idx++});
    }
    // Sort rows chronologically ascending by proven exchange day (strict weak ordering) so prior-day terminal closes out BEFORE today's rollover!
    std::stable_sort(valid_ours.begin(), valid_ours.end(), [](const SyncRow& a, const SyncRow& b) {
        if (a.day != b.day) return a.day < b.day;
        return a.idx < b.idx;
    });

    bool all_accts_healthy = false;
    FeedJson trades = FeedJson::array();
    {
        const std::lock_guard<std::mutex> lock(st.mu);
        if (st.active_snap != fence.snap) {
            return tl::unexpected(make_unsent_error("order.sync", -32011, "session changed during order.sync", "SessionNotFoundError"));
        }
        for (const SyncRow& sr : valid_ours) {
            const FeedJson& raw = sr.raw;
            const std::string& cid = sr.cid;
            // R12-04: NEVER synthesize rollover_day as a proven exchange day on undated sync rows!
            const std::string eff_day = sr.day;
            const std::string alias_id = resolve_alias_locked(st, *acct, raw, cid, eff_day, fence.snap->daemon_gen);
            const TradeKey alias_key = make_trade_key(*acct, alias_id);
            const TrackedTrade* prev_ptr = nullptr;
            if (const auto tit = st.trades_by_alias.find(alias_key); tit != st.trades_by_alias.end()) {
                if (!tit->second.trading_day_proven || eff_day.empty() || tit->second.trading_day == eff_day) {
                    prev_ptr = &tit->second;
                } else if (const auto ait = st.archived_trades_by_day.find({alias_key, eff_day});
                           ait != st.archived_trades_by_day.end()) {
                    prev_ptr = &ait->second;
                }
            }
            const bool auth_gen = refresh || (prev_ptr == nullptr) || (prev_ptr->daemon_gen == fence.snap->daemon_gen);
            FeedJson norm = normalize_trade_wire(raw, alias_id, *us);
            enforce_cancel_evidence_on_wire(norm, raw, *us, *acct, prev_ptr, auth_gen);
            const bool is_amb = amb_cids.count(cid) != 0;
            // Skip a malformed observation without overwriting a healthy tracker or implying a cancel.
            if (is_amb || (field(norm, "deal_data_anomaly") != true &&
                           !remember_trade_locked(st, fence.snap->daemon_gen, raw, *acct, eff_day, alias_id))) {
                if (const auto cit = st.trades_by_alias.find(alias_key);
                    cit != st.trades_by_alias.end() && (eff_day.empty() || !cit->second.trading_day_proven || cit->second.trading_day == eff_day)) {
                    cit->second.conflicted = true;
                }
                norm["trade"]["status"]["raw_status"] = wire_str(field(norm, "status"));
                norm["trade"]["status"]["unverified_cancel"] = true;
                norm["trade"]["status"]["identity_conflict"] = true;
                norm["trade"]["status"]["deal_quantity"] = 0;
                norm["trade"]["status"]["deals"] = FeedJson::array();
                norm["unverified_cancel"] = true;
                norm["identity_conflict"] = true;
                norm["deal_quantity"] = 0;
                norm["status"] = "Unknown";
                norm["trade"]["status"]["status"] = "Unknown";
                norm["msg"] = is_amb ? "券商同日或缺少交易日回傳多筆相同單號，已鎖定待人工核對"
                                     : "券商回傳委託屬性與歷史追蹤紀錄矛盾，已鎖定待人工核對";
                norm["trade"]["status"]["msg"] = norm["msg"];
            }
            trades.push_back(std::move(norm));
        }
        if (incomplete) {
            if (*us) st.h_health_ok = false;
            else st.s_health_ok = false;
        } else if (refresh) {
            if (*us) {
                st.h_baseline = true;
                st.h_baseline_day = rollover_day;
                st.h_health_ok = true;
            } else {
                st.s_baseline = true;
                st.s_baseline_day = rollover_day;
                st.s_health_ok = true;
            }
            all_accts_healthy = (!fence.snap->s_acct.valid() || st.s_health_ok) && (!fence.snap->h_acct.valid() || st.h_health_ok);
        }
    }
    FeedJson out = FeedJson{{"trades", std::move(trades)}};
    if (incomplete) out["has_incomplete_batch"] = true;
    if (!incomplete && refresh && all_accts_healthy && report_wm) {
        out["report_watermark"] = FeedJson{{"sse_gen", report_wm->sse_gen}, {"watermark", report_wm->watermark}};
    }
    return out;
}

RpcResult handle_trade_cache_health(const RequestFence& fence, const core::IClock& clock, const FeedJson& params,
                                    InstanceLossCallback on_inst) {
    const auto us = parse_strict_account_us(params);
    if (!us) return tl::unexpected(make_unsent_error("order.trade_cache_health", -32602, "invalid account kind", "ValueError"));
    const auto acct = select_order_account(fence, "order.trade_cache_health", *us);
    if (!acct) return tl::unexpected(acct.error());
    return native_json_rpc(fence, clock, "order.trade_cache_health", "POST", "/api/v1/order/trade_cache_health", acct->to_json(),
                           false, std::move(on_inst));
}

RpcResult handle_order_cancel(NativeSessionState& st, const RequestFence& fence, const core::IClock& clock,
                              const FeedJson& params, const ProtocolTiming& timing, bool report_degraded,
                              InstanceLossCallback on_inst) {
    const auto us = parse_strict_account_us(params);
    if (!us) return tl::unexpected(make_unsent_error("order.cancel", -32602, "invalid account kind", "ValueError"));
    const auto acct = select_order_account(fence, "order.cancel", *us);
    if (!acct) return tl::unexpected(acct.error());

    const std::string req_id = std::string(core::text::py_strip(wire_str(field(params, "order_id"))));
    if (req_id.empty()) return tl::unexpected(make_unsent_error("order.cancel", -32602, "missing order_id", "ValueError"));
    const std::string rollover_day = current_rollover_day(clock);

    TrackedTrade known;
    bool have_known = false;
    bool trusted_continuity = false;
    {
        const std::lock_guard<std::mutex> lock(st.mu);
        if (st.active_snap != fence.snap) {
            return tl::unexpected(make_unsent_error("order.cancel", -32011, "session changed", "SessionNotFoundError"));
        }
        const TradeKey req_key = make_trade_key(*acct, req_id);
        const std::string hd1 = std::string(core::text::py_strip(wire_str(field(params, "order_date")))).substr(0, 10);
        const std::string hd2 = std::string(core::text::py_strip(wire_str(field(params, "alt_order_date")))).substr(0, 10);
        const std::string lookup_day = hd1.size() == 10 ? hd1 : (hd2.size() == 10 ? hd2 : rollover_day);
        std::string alias_id = req_id;
        if (const auto ait = st.alias_by_current.find({req_key, lookup_day}); ait != st.alias_by_current.end()) alias_id = ait->second;
        const TradeKey alias_key = make_trade_key(*acct, alias_id);
        if (const auto it = st.trades_by_alias.find(alias_key); it != st.trades_by_alias.end()) {
            known = it->second;
            have_known = true;
            const bool base = *us ? st.h_baseline : st.s_baseline;
            const std::string& bday = *us ? st.h_baseline_day : st.s_baseline_day;
            const bool h_ok = *us ? st.h_health_ok : st.s_health_ok;
            const bool has_rem = known.order_qty.is_positive() && !covers_qty_safe(known.deal_qty, known.cancel_qty, known.order_qty);
            // R12-04: fast-path requires broker-proven day, known lot_mult, and affirmative match on symbol/action/qty/date!
            const bool h_has_date = (hd1.size() == 10) || (hd2.size() == 10);
            const bool h_date_ok = h_has_date && known.trading_day_proven &&
                                   ((hd1.size() == 10 && known.trading_day == hd1) ||
                                    (hd2.size() == 10 && known.trading_day == hd2));
            const std::string h_sym = norm_code(wire_str(field(params, "symbol")), *us);
            const bool h_sym_ok = !h_sym.empty() && !known.code.empty() && h_sym == known.code;
            const std::string h_act = norm_trade_action(wire_str(field(params, "action")));
            const bool h_act_ok = !h_act.empty() && !known.action.empty() && h_act == known.action;
            const auto h_qty = strict_nonneg_ratio(field(params, "quantity"));
            bool h_qty_ok = false;
            if (h_qty && h_qty->is_positive() && known.lot_mult > 0 && known.order_qty.is_positive()) {
                try {
                    h_qty_ok = (core::Ratio::from_raw(core::checked_mul(known.order_qty.raw(), known.lot_mult)) == *h_qty);
                } catch (const std::exception&) { h_qty_ok = false; }
            }
            trusted_continuity = st.sse_live && base && bday == rollover_day && h_ok && !report_degraded && !known.conflicted &&
                                 has_rem && h_date_ok && h_sym_ok && h_act_ok && h_qty_ok &&
                                 known.daemon_gen == fence.snap->daemon_gen && !known.current_trade_id.empty();
        }
    }

    const auto fetch_trades_raw = [&](bool refresh) -> tl::expected<FeedJson, RpcError> {
        FeedJson body = acct->to_json();
        body["refresh"] = refresh;
        auto res = native_json_rpc(fence, clock, "order.cancel", "POST", "/api/v1/order/trades", body, false, on_inst);
        if (!res) {
            RpcError error = res.error();
            if (!error.data.is_object()) error.data = FeedJson::object();
            error.data["outcome_unknown"] = false;
            error.data["cancel_dispatched"] = false;
            return tl::unexpected(std::move(error));
        }
        if (!res->is_array()) return tl::unexpected(make_unsent_error("order.cancel", -32000, "order/trades not an array"));
        return *res;
    };

    std::string resolved_id = (have_known && trusted_continuity) ? known.current_trade_id : std::string();
    std::string matched_day = (have_known && trusted_continuity) ? known.trading_day : std::string();
    bool re_resolved = false;
    CancelPrices prices;
    FeedJson before;

    if (*us || !trusted_continuity || resolved_id.empty()) {
        const auto rows = fetch_trades_raw(true);
        if (!rows) return tl::unexpected(rows.error());
        std::vector<FeedJson> exact_matches;
        std::vector<FeedJson> ident_matches;
        int raw_req_id_hits = 0;
        std::map<std::string, std::vector<std::string>> seen_days;
        bool target_amb_same_day = false;
        for (const FeedJson& row : *rows) {
            const std::string cid = raw_order_id(row);
            if (cid.empty()) continue;
            const bool is_exact_id = (cid == req_id || (have_known && cid == known.current_trade_id));
            if (is_exact_id) ++raw_req_id_hits;
            if (!trade_matches_account(row, *acct)) {
                if (is_exact_id && !has_trade_account(row)) target_amb_same_day = true;
                continue;
            }
            bool date_conflict = false;
            const std::string rday = extract_trade_exchange_day(row, *us, &date_conflict);
            if (date_conflict && is_exact_id) target_amb_same_day = true;
            auto& dvec = seen_days[cid];
            if (!dvec.empty()) {
                bool distinct = !rday.empty();
                for (const auto& pd : dvec) { if (pd.empty() || pd == rday) { distinct = false; break; } }
                if (!distinct && (cid == req_id || (have_known && cid == known.current_trade_id))) target_amb_same_day = true;
            }
            dvec.push_back(rday);
            bool has_hints = false;
            if (!raw_trade_matches_cancel_hint(row, params, *us, has_hints)) continue;
            const std::string rcode = norm_code(wire_str(field(field(row, "contract"), "code")), *us);
            const std::string ract = norm_trade_action(wire_str(field(field(row, "order"), "action")));
            if (rcode.empty() || (ract != "BUY" && ract != "SELL")) continue;
            const std::string rseq = wire_str(field(field(row, "order"), "seqno"));
            const std::string rord = wire_str(field(field(row, "order"), "ordno"));
            const auto rqty = strict_nonneg_ratio(field(field(row, "order"), "quantity"));
            const bool same_day_as_known = !have_known || known.trading_day.empty() || rday.empty() || rday == known.trading_day;
            const bool contradicts =
                have_known && same_day_as_known &&
                ((!known.code.empty() && !rcode.empty() && rcode != known.code) ||
                 (!known.action.empty() && !ract.empty() && ract != known.action) ||
                 (!known.seqno.empty() && !rseq.empty() && rseq != known.seqno) ||
                 (!known.ordno.empty() && !rord.empty() && rord != known.ordno) ||
                 (known.order_qty.is_positive() && rqty && rqty->is_positive() && *rqty != known.order_qty));
            if (contradicts) continue;
            if (is_exact_id) {
                exact_matches.push_back(row);
                continue;
            }
            const bool day_ok = known.trading_day_proven && !rday.empty() && known.trading_day == rday;
            const bool qty_ok = !known.order_qty.is_positive() || (rqty && *rqty == known.order_qty);
            if (have_known && known.daemon_gen < fence.snap->daemon_gen && day_ok && qty_ok && !known.code.empty() &&
                !known.action.empty() && rcode == known.code && ract == known.action) {
                if ((!known.seqno.empty() && rseq == known.seqno) || (!known.ordno.empty() && rord == known.ordno)) {
                    ident_matches.push_back(row);
                }
            }
        }
        auto make_amb_err = [&](std::string msg) {
            RpcError e = make_unsent_error("order.cancel", -32021, std::move(msg), "OrderAmbiguousError", 409);
            e.data["ambiguous"] = true;
            return e;
        };
        if (target_amb_same_day) {
            return tl::unexpected(make_amb_err("無法核實委託 " + req_id + " 的帳戶或交易日，已停止撤單"));
        }
        const auto& picked = !exact_matches.empty() ? exact_matches : ident_matches;
        if (picked.empty()) {
            if (raw_req_id_hits > 0) {
                return tl::unexpected(make_amb_err("券商同號委託 " + req_id + " 與預期的標的、方向、股數或交易日不符，已停止盲目撤單"));
            }
            return tl::unexpected(make_unsent_error("order.cancel", -32021, "找不到委託單 " + req_id, "OrderNotFoundError", 404));
        }
        if (picked.size() > 1) {
            return tl::unexpected(make_amb_err("券商回傳多筆相同委託編號 " + req_id + "，無法唯一確認目標，已停止盲目撤單"));
        }
        const FeedJson& matched = picked[0];
        resolved_id = raw_order_id(matched);
        matched_day = extract_trade_exchange_day(matched, *us);
        re_resolved = (resolved_id != req_id) || !trusted_continuity;
        {
            const std::lock_guard<std::mutex> lock(st.mu);
            if (st.active_snap != fence.snap) {
                return tl::unexpected(make_unsent_error("order.cancel", -32011, "session changed", "SessionNotFoundError"));
            }
            if (!remember_trade_locked(st, fence.snap->daemon_gen, matched, *acct, matched_day, req_id)) {
                return tl::unexpected(make_unsent_error("order.cancel", -32000, "cancel target contradicted tracked trade"));
            }
            const TradeKey rk = make_trade_key(*acct, req_id);
            const auto active_it = st.trades_by_alias.find(rk);
            if (active_it != st.trades_by_alias.end() &&
                (!active_it->second.trading_day_proven || matched_day.empty() || active_it->second.trading_day == matched_day)) {
                known = active_it->second;
            } else if (!matched_day.empty()) {
                if (const auto arch_it = st.archived_trades_by_day.find({rk, matched_day});
                    arch_it != st.archived_trades_by_day.end()) {
                    known = arch_it->second;
                } else {
                    return tl::unexpected(make_unsent_error("order.cancel", -32000, "tracked cancel target missing after update"));
                }
            } else {
                return tl::unexpected(make_unsent_error("order.cancel", -32000, "tracked cancel target missing after update"));
            }
            have_known = true;
        }
        if (known.deal_qty.is_positive()) {
            // Keep the disputed preflight for accounting. Compare post-send reports independently.
            if (field(params, "waive_preflight_price") != true) prices.observe(matched, *us);
            before = normalize_trade_wire(matched, req_id, *us);
        }
        const CancelVerifyOutcome pre_v =
            *us ? verify_us_cancel_evidence(known.order_qty, known.deal_qty, known.cancel_qty, matched, *acct, resolved_id, true, false)
                : verify_tw_cancel_evidence(known.order_qty, known.deal_qty, known.cancel_qty, matched, *acct, resolved_id, true);
        if (pre_v != CancelVerifyOutcome::Unconfirmed) {
            FeedJson out = normalize_trade_wire(matched, req_id, *us);
            out["cancel_dispatched"] = false;
            out["cancel_verified"] = (pre_v == CancelVerifyOutcome::ConfirmedCancelled);
            out["cancel_verdict"] = (pre_v == CancelVerifyOutcome::ConfirmedCancelled) ? "confirmed_cancelled" : "filled";
            return out;
        }
        if (!known.order_qty.is_positive() || covers_qty_safe(known.deal_qty, known.cancel_qty, known.order_qty)) {
            FeedJson out = normalize_trade_wire(matched, req_id, *us);
            out["status"] = "Unknown";
            out["trade"]["status"]["status"] = "Unknown";
            out["unverified_cancel"] = true;
            out["cancel_dispatched"] = false;
            out["cancel_verified"] = false;
            out["cancel_verdict"] = "unverified";
            return out;
        }
    }

    if (fence.aborted() || fence.remaining_ms(clock) < 500) {
        auto error = make_unsent_error("order.cancel", -32025, "cancel budget expired pre-dispatch", "QueueExpiredError");
        if (before.is_object()) error.data["cancel_evidence"] = before;
        return tl::unexpected(std::move(error));
    }

    const core::Ratio q_before = known.order_qty;
    const core::Ratio d_before = known.deal_qty;
    const core::Ratio c_before = known.cancel_qty;

    const auto cancel_r = native_json_rpc(fence, clock, "order.cancel", "POST", "/api/v1/order/cancel_order",
                                          FeedJson{{"trade_id", resolved_id}}, true, on_inst);
    if (!cancel_r) {
        auto error = cancel_r.error();
        if (before.is_object()) error.data["cancel_evidence"] = before;
        return tl::unexpected(std::move(error));
    }
    if (!cancel_r->is_object()) {
        auto error = make_unknown_mutation("order.cancel", "cancel_order returned non-object");
        error.data["cancel_dispatched"] = true;
        if (before.is_object()) error.data["cancel_evidence"] = before;
        return tl::unexpected(std::move(error));
    }

    const std::uint64_t dispatch_barrier = st.read_seq.fetch_add(1, std::memory_order_acq_rel) + 1;
    const auto fetch_post_barrier = [&](bool refresh) -> tl::expected<FeedJson, RpcError> {
        const std::uint64_t started_seq = st.read_seq.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (started_seq <= dispatch_barrier || fence.aborted()) {
            return tl::unexpected(make_unsent_error("order.cancel", -32000, "post-barrier check failed"));
        }
        return fetch_trades_raw(refresh);
    };

    core::Ratio high_d = d_before, high_c = c_before;
    FeedJson latest_raw = *cancel_r;
    const bool valid_post = seed_cancel_evidence(latest_raw, known, *acct, resolved_id, *us, high_d, high_c, prices);
    bool post_corrupt = !valid_post || prices.conflict;
    // Never replace an unverified POST identity with the requested alias and publish it as ours.
    if (!valid_post && high_d == d_before) latest_raw = FeedJson::object();
    bool got_post_barrier_row = false;
    const bool post_has_fill = high_d > d_before || !field(field(latest_raw, "status"), "deals").empty();
    std::optional<RpcError> session_error;
    const auto check_session = [&](const RpcError& e) {
        if (field(e.data, "session_invalid") == true || e.code == -32011) session_error = e;
    };
    CancelVerifyOutcome verdict = CancelVerifyOutcome::Unconfirmed;
    const auto poll = [&](bool refresh) {
        const auto rows = fetch_post_barrier(refresh);
        if (!rows) { check_session(rows.error()); return; }
        const FeedJson* hit = nullptr;
        for (const FeedJson& row : *rows) {
            if (raw_order_id(row) != resolved_id) continue;
            if (!trade_matches_account(row, *acct)) {
                if (!has_trade_account(row)) post_corrupt = true;
                continue;
            }
            bool date_bad = false, has_hints = false;
            const std::string day = extract_trade_exchange_day(row, *us, &date_bad);
            if (!matched_day.empty() && !day.empty() && day != matched_day) continue;
            if (date_bad || hit || !raw_trade_matches_cancel_hint(row, params, *us, has_hints)) {
                post_corrupt = true;
                return;
            }
            hit = &row;
        }
        if (!hit) return;
        prices.observe(*hit, *us);
        if (prices.conflict) post_corrupt = true;
        const auto qty = cancel_quantities(*hit, !*us, q_before);
        if (!qty || qty->dealt < high_d) {
            post_corrupt = true;
            return;
        }
        if (qty->cancelled < high_c) post_corrupt = true;
        FeedJson candidate = *hit;
        if ((got_post_barrier_row || post_has_fill) && !retain_poll_deals(candidate, latest_raw, !*us, qty->dealt)) {
            post_corrupt = true;
            if (qty->dealt > high_d) high_d = qty->dealt;
            return;
        }
        if (qty->dealt == high_d && field(candidate["status"], "avg_price").is_null() &&
            !field(field(latest_raw, "status"), "avg_price").is_null())
            candidate["status"]["avg_price"] = latest_raw["status"]["avg_price"];
        if (qty->dealt == high_d && prices.conflict) return;
        const bool same_gen = !fence.aborted() && !post_corrupt;
        verdict = *us ? verify_us_cancel_evidence(q_before, high_d, high_c, candidate, *acct, resolved_id, same_gen, true)
                      : verify_tw_cancel_evidence(q_before, high_d, high_c, candidate, *acct, resolved_id, same_gen);
        high_d = qty->dealt;
        high_c = std::max(high_c, qty->cancelled);
        latest_raw = std::move(candidate);
        got_post_barrier_row = true;
    };

    if (!*us) {
        if (trusted_continuity && !re_resolved) {
            const std::int64_t poll_end =
                clock.now_mono_ms() + std::min(timing.tw_cancel_poll_window_ms, std::max(fence.remaining_ms(clock) - 2'500, 0));
            while (verdict == CancelVerifyOutcome::Unconfirmed && clock.now_mono_ms() <= poll_end &&
                   fence.remaining_ms(clock) > 2'500 && !fence.aborted()) {
                poll(false);
                if (session_error || verdict != CancelVerifyOutcome::Unconfirmed) break;
                if (clock.now_mono_ms() + timing.tw_cancel_poll_step_ms > poll_end) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(std::max(timing.tw_cancel_poll_step_ms, 10)));
            }
            if (!session_error && verdict == CancelVerifyOutcome::Unconfirmed && fence.remaining_ms(clock) > 1'500 && !fence.aborted()) {
                const auto health = native_json_rpc(fence, clock, "order.trade_cache_health", "POST",
                                                    "/api/v1/order/trade_cache_health", acct->to_json(), false, on_inst);
                if (!health) check_session(health.error());
            }
        } else if (timing.tw_cancel_poll_step_ms > 0 && fence.remaining_ms(clock) > 1'200 && !fence.aborted()) {
            // P1-01: untrusted TW path waits one step before authoritative refresh so exchange cancel ack lands.
            std::this_thread::sleep_for(std::chrono::milliseconds(std::min(timing.tw_cancel_poll_step_ms, 300)));
        }
        if (!session_error && verdict == CancelVerifyOutcome::Unconfirmed && fence.remaining_ms(clock) > 800 && !fence.aborted()) {
            poll(true);
        }
    } else {
        for (const int delay_ms : timing.us_cancel_delays_ms) {
            if (session_error || verdict != CancelVerifyOutcome::Unconfirmed || fence.remaining_ms(clock) <= 800 || fence.aborted()) break;
            const int wait = std::min(delay_ms, std::max(fence.remaining_ms(clock) - 800, 0));
            if (wait > 0) std::this_thread::sleep_for(std::chrono::milliseconds(wait));
            poll(true);
        }
    }

    if (got_post_barrier_row || post_corrupt || post_has_fill) {
        const std::lock_guard<std::mutex> lock(st.mu);
        if (st.active_snap != fence.snap) post_corrupt = true;
        else {
            if ((got_post_barrier_row || (post_has_fill && valid_post)) &&
                !remember_trade_locked(st, fence.snap->daemon_gen, latest_raw, *acct, matched_day, req_id)) post_corrupt = true;
            if (post_corrupt) {
                const auto it = st.trades_by_alias.find(make_trade_key(*acct, req_id));
                if (it != st.trades_by_alias.end() && it->second.trading_day == matched_day) it->second.conflicted = true;
            }
        }
    }
    if (post_corrupt) verdict = CancelVerifyOutcome::Unconfirmed;

    FeedJson norm = normalize_trade_wire(latest_raw, req_id, *us);
    norm["cancel_dispatched"] = true;
    if (before.is_object()) norm["cancel_evidence"] = std::move(before);
    if (prices.conflict) norm["price_conflict"] = true;
    if (post_corrupt) norm["cancel_evidence_conflict"] = true;
    if (high_d.is_positive()) {
        norm["deal_quantity"] = core::to_string(high_d);
        norm["trade"]["status"]["deal_quantity"] = norm["deal_quantity"];
    }
    // P1-01 + R10-05: overflow-safe newly_cancelled_qty = max(0, min(remaining_before - delta_d, delta_c)).
    const core::Ratio rem_before =
        !covers_qty_safe(d_before, c_before, q_before) ? (q_before - d_before - c_before) : core::Ratio{};
    const core::Ratio delta_d = high_d > d_before ? (high_d - d_before) : core::Ratio{};
    const core::Ratio delta_c = high_c > c_before ? (high_c - c_before) : core::Ratio{};
    const core::Ratio rem_after_d = rem_before > delta_d ? (rem_before - delta_d) : core::Ratio{};
    const core::Ratio newly_cancelled = delta_c < rem_after_d ? delta_c : rem_after_d;
    norm["newly_cancelled_qty"] = core::to_string(newly_cancelled);

    if (verdict == CancelVerifyOutcome::ConfirmedCancelled) {
        const std::string rs = wire_str(field(norm, "status"));
        if (core::text::ascii_lower(rs) != "cancelled") {
            norm["trade"]["status"]["raw_status"] = rs;
            norm["status"] = "Cancelled";
            norm["trade"]["status"]["status"] = "Cancelled";
        }
        norm["cancel_verified"] = true;
        norm["cancel_verdict"] = "confirmed_cancelled";
    } else if (verdict == CancelVerifyOutcome::Filled) {
        norm["status"] = "Filled";
        norm["trade"]["status"]["status"] = "Filled";
        norm["cancel_verified"] = false;
        norm["cancel_verdict"] = "filled";
    } else {
        // NEW-P0-04 + P0-08: NEVER downgrade an unverified cancel to Submitted/PartFilled!
        const std::string rs = core::text::ascii_lower(wire_str(field(norm, "status")));
        if (session_error || post_corrupt || !got_post_barrier_row || rs == "cancelled" || rs == "canceled" || rs == "expired") {
            norm["trade"]["status"]["raw_status"] = wire_str(field(norm, "status"));
            norm["status"] = "Unknown";
            norm["trade"]["status"]["status"] = "Unknown";
            norm["unverified_cancel"] = true;
            norm["trade"]["status"]["unverified_cancel"] = true;
        }
        norm["cancel_verified"] = false;
        norm["cancel_verdict"] = "unverified";
    }
    if (session_error) {
        session_error->method = "order.cancel";
        auto& data = session_error->data;
        data["session_invalid"] = true;
        data["outcome_unknown"] = true;
        data["cancel_dispatched"] = true;
        data["retryable"] = false;
        data["cancel_evidence"] = std::move(norm);
        return tl::unexpected(std::move(*session_error));
    }
    return norm;
}

}  // namespace gt::broker::native
