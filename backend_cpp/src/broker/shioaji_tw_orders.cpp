// GridTrader route C - ShioajiTWBroker part 2: place_order (shares <-> lots), trade parsing, positions with the
// yd_quantity unit guard, account balance, reserve_stock / StockInfo parsers (see shioaji_tw.hpp).
#include "broker/quote_safety.hpp"
#include "broker/broker_message.hpp"
#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_identity.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "market/feeds/feed_json_parse.hpp"
#include "market/lot.hpp"
#include "market/status_map.hpp"
#include "market/tick_size.hpp"

#include <algorithm>
#include <limits>
#include <map>

namespace gt::broker {
namespace {

const char* const kHeartbeat = "2330";

BrokerOrderResult rejected(std::string msg, BrokerErrorCode code = BrokerErrorCode::None) {
    BrokerOrderResult r; r.status = OrderOutcome::Rejected; r.message = std::move(msg); r.error_code = code; return r;
}
core::Money to_money(core::Px p) { return core::Money::from_raw(p.raw()); }
std::optional<core::Money> wire_money(const FeedJson& v) { const auto p = wire_px(v); return p ? std::optional<core::Money>(to_money(*p)) : std::nullopt; }

std::string_view tif_wire(TifType t) {
    switch (t) {
        case TifType::Ioc: return "IOC";
        case TifType::Fok: return "FOK";
        case TifType::Day: case TifType::Rod: case TifType::Atc: return "ROD";
    }
    return "ROD";
}
core::Tif tif_core(TifType t) {
    switch (t) {
        case TifType::Ioc: return core::Tif::Ioc;
        case TifType::Fok: return core::Tif::Fok;
        case TifType::Day: case TifType::Rod: case TifType::Atc: return core::Tif::Rod;
    }
    return core::Tif::Rod;
}

}  // namespace

DispositionInfo disposition_from(const FeedJson& info) {
    DispositionInfo d;
    if (!info.is_object()) {
        d.status_unknown = true;
        return d;
    }
    const auto parse_nonneg_ratio = [&](const char* key) -> core::Ratio {
        const FeedJson& v = field(info, key);
        if (v.is_null()) return core::Ratio{};
        if (v.is_string()) {
            const std::string_view s = core::text::py_strip(v.get_ref<const std::string&>());  // R7-28: zero dangling view
            if (s.empty() || s == "None" || s == "null") return core::Ratio{};
        }
        if (v.is_boolean()) {
            d.status_unknown = true;
            return core::Ratio{};
        }
        const auto t = feeds::number_text(v);
        const auto r = t ? feeds::exact_ratio(*t) : std::nullopt;
        if (!r || r->raw() < 0) {
            d.status_unknown = true;
            return core::Ratio{};
        }
        return *r;
    };
    const auto parse_nonneg_int = [&](const char* key) -> std::int64_t {
        // R7-28 + R8-21: validate exact integral decimal text BEFORE any rounding (rejects 0.5, 0.000000001, 1.000000001)!
        const FeedJson& v = field(info, key);
        if (v.is_null()) return 0;
        if (v.is_boolean()) {
            d.status_unknown = true;
            return 0;
        }
        if (v.is_number_integer()) {
            const std::int64_t i = v.get<std::int64_t>();
            if (i < 0) { d.status_unknown = true; return 0; }
            return i;
        }
        if (v.is_number_unsigned()) {
            const std::uint64_t u = v.get<std::uint64_t>();
            if (u > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) { d.status_unknown = true; return 0; }
            return static_cast<std::int64_t>(u);
        }
        std::string raw_s;
        if (v.is_string()) {
            raw_s = std::string(core::text::py_strip(v.get_ref<const std::string&>()));
            if (raw_s.empty() || raw_s == "None" || raw_s == "null") return 0;
        } else if (const auto t = feeds::number_text(v)) {
            raw_s = *t;
        } else {
            d.status_unknown = true;
            return 0;
        }
        const auto dot = raw_s.find('.');
        const std::string_view whole = dot == std::string::npos ? std::string_view(raw_s) : std::string_view(raw_s).substr(0, dot);
        const std::string_view frac = dot == std::string::npos ? std::string_view{} : std::string_view(raw_s).substr(dot + 1);
        if (whole.empty() || (dot != std::string::npos && frac.empty())) { d.status_unknown = true; return 0; }
        for (char c : frac) {
            if (c != '0') { d.status_unknown = true; return 0; }
        }
        std::int64_t out = 0;
        try {
            for (char c : whole) {
                if (c < '0' || c > '9') { d.status_unknown = true; return 0; }
                out = core::checked_add(core::checked_mul(out, 10), static_cast<std::int64_t>(c - '0'));
            }
        } catch (const std::exception&) {
            d.status_unknown = true;
            return 0;
        }
        return out;
    };
    d.level = parse_nonneg_int("disposition_level");
    d.match_interval_min = parse_nonneg_int("disposition_match_interval_min");
    d.max_lots_single_order = parse_nonneg_int("disposition_max_lots_single_order");
    d.max_lots_total_orders = parse_nonneg_int("disposition_max_lots_total_orders");
    d.prepay_ratio = parse_nonneg_ratio("disposition_prepay_ratio");
    return d;
}

// parse_reserve_response lives in shioaji_quote_guards.cpp (keeps shioaji_tw_orders.cpp <= 800 lines).

std::optional<std::set<std::string>> untrusted_yd_symbols(const std::vector<YdRow>& share_rows,
                                                          const std::optional<std::vector<YdRow>>& common_rows) {
    std::set<std::string> suspicious;
    std::map<std::string, std::pair<core::Shares, std::optional<core::Shares>>> share;
    for (const auto& r : share_rows) share[r.symbol] = {r.quantity, r.yd};
    for (const auto& [s, v] : share) {
        const std::int64_t q = v.first.count();
        if (v.second && q >= 1000 && v.second->count() > 0 && v.second->count() <= q / 1000) suspicious.insert(s);
    }
    if (suspicious.empty()) return std::set<std::string>{};
    if (!common_rows) return suspicious;
    std::map<std::string, std::pair<std::int64_t, std::optional<std::int64_t>>> common;
    for (const auto& r : *common_rows) {
        auto& c = common[r.symbol];
        c.first += r.quantity.count();
        if (r.yd) c.second = c.second.value_or(0) + r.yd->count();
    }
    bool lots_bug = false, scales = false;
    for (const auto& s : suspicious) {
        const auto it = common.find(s);
        if (it == common.end() || !it->second.second) continue;
        const std::int64_t s_qty = share[s].first.count(), s_yd = share[s].second->count();
        if (s_qty > it->second.first && *it->second.second == s_yd) lots_bug = true;
        else if (s_qty > it->second.first) scales = true;
    }
    if (lots_bug) return std::nullopt;  // yd is in LOTS even under Unit.Share: every yd unknown
    if (scales) return std::set<std::string>{};
    return suspicious;
}

std::optional<BrokerAccountBalance> parse_tw_balance(const FeedJson& bal, const std::optional<FeedJson>& settlements,
                                                     std::int64_t now_utc_ms, std::string_view settlement_rpc_error) {
    if (!bal.is_object()) return std::nullopt;
    const FeedJson& st = field(bal, "status");
    const std::string raw = wire_str(st);
    const auto [ok, raw_status] = market::balance_fetch_ok(st.is_null() ? std::nullopt : std::optional<std::string_view>(raw));
    if (!ok) return std::nullopt;  // Unfetch / Fetching -> unknown, never 0
    const auto acc = wire_money(field(bal, "acc_balance"));
    if (!acc) return std::nullopt;
    if (!core::text::py_strip(wire_str(field(bal, "errmsg"))).empty()) return std::nullopt;
    BrokerAccountBalance b;
    b.currency = "TWD";
    b.available_cash = core::round_to(*acc, 2, core::Round::HalfEven);
    b.total_cash = b.available_cash;
    b.raw_status = raw_status;
    b.message = "已取得永豐台股交割帳戶餘額 (TWD)";
    core::Money pay, recv;
    // P1-08: validate civil calendar date via core::parse_iso_date so "0000-00-00" or "2026-02-30" NEVER passes as < today!
    const auto norm_date = [](std::string raw_d) -> std::string {
        raw_d = std::string(core::text::py_strip(raw_d));
        if (raw_d.size() < 10) return {};
        std::string d = raw_d.substr(0, 10);
        for (char& ch : d) {
            if (ch == '/') ch = '-';
        }
        return core::parse_iso_date(d).has_value() ? d : std::string{};
    };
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
        const auto now_tp = core::to_taipei(now_utc_ms).local;
        const std::string today_iso = core::to_iso(now_tp.date);
        const bool past = now_tp.time.hour >= 10;  // T+0 nominal debit cutoff 10:00
        std::size_t row_idx = 0;
        for (const FeedJson& row : *settlements) {
            ++row_idx;
            const auto amt = wire_money(field(row, "amount"));
            if (!amt) {
                b.settlement_verified = false;
                b.settlement_payload_malformed = true;
                if (b.settlement_error.empty()) {
                    b.settlement_error = "第 " + std::to_string(row_idx) + " 筆交割列缺少有效金額欄位（" + wire_keys_summary(row) + "）";
                }
                continue;
            }
            const std::string raw_date = std::string(core::text::py_strip(wire_str(field(row, "date"))));
            const std::string bs_date = norm_date(raw_date);
            const auto t = wire_int(field(row, "T"));
            if (bs_date.empty() && !BrokerSettlement::valid_tw_offset(t) && !amt->is_zero()) {
                b.settlement_verified = false;
                b.settlement_payload_malformed = true;
                if (b.settlement_error.empty()) {
                    b.settlement_error = "第 " + std::to_string(row_idx) + " 筆非零交割款缺少有效日期與 T 值（0 至 5），暫停餘額同步";
                }
            }
            // CRO-P1-01 + P1-08: ONLY valid civil dates < today are expired past leftovers; invalid dates like
            // "0000-00-00" fall back to T (or stay conservatively retained as payable if T is absent)!
            const bool is_expired_past = !bs_date.empty() && bs_date < today_iso;
            const bool is_past_t0 = past && ((t && *t == 0) || (!bs_date.empty() && bs_date == today_iso));
            if (!is_expired_past && !is_past_t0) {
                if (amt->is_negative()) pay += -*amt;
                else if (amt->is_positive()) recv += *amt;
            }
            // P1-01 + V-P1-03: always retain T=0 rows (tagged with t_day=0) and amt==0 rows in settlement_rows so
            // tw_combined_payable can verify after 10:00 whether the T=0 bank debit actually succeeded.
            BrokerSettlement bs;
            bs.date = bs_date;
            bs.amount = core::round_to(*amt, 2, core::Round::HalfEven);
            bs.t_day = t;
            bs.currency = "TWD";
            b.settlement_rows.push_back(std::move(bs));
        }
    }
    b.pending_payable = core::round_to(pay, 2, core::Round::HalfEven);
    b.pending_receivable = core::round_to(recv, 2, core::Round::HalfEven);
    b.pending_settlement = core::round_to(recv - pay, 2, core::Round::HalfEven);
    return b;
}

// ShioajiTWBroker::parse_trade, remember_lot_mult_locked, on_trades_batch_validated live in shioaji_deals.cpp.

BrokerOrderResult ShioajiTWBroker::place_order(const BrokerOrderRequest& request) {
    const BrokerOrderRequest req = normalized_atc(request);  // P1-8: OrderType::Atc is refused exactly like tif ATC
    const std::string code = normalize_code(req.symbol.value());
    const core::Shares qty = req.quantity;
    if (req.tif == TifType::Atc) return rejected("台股不支援收盤價委託 (ATC)，請改用 ROD / IOC / FOK");
    if (!qty.is_positive()) return rejected("台股委託股數必須為大於 0 的整數");
    if (!market::is_valid_tw_order_qty(qty)) {
        const std::int64_t q = qty.count();
        return rejected("台股單筆委託支援 1~999 股（盤中零股）或 1,000 股整數倍；目前 " + fmt_qty(qty) + " 股請分兩筆送出（先 " +
                        core::format_grouped(q / 1000 * 1000) + " 股，再 " + core::format_grouped(q % 1000) + " 股）");
    }
    const TifType tif = req.tif == TifType::Day ? TifType::Rod : req.tif;
    const bool odd = qty.count() < 1000;
    const bool mkt = req.order_type == core::OrderType::Mkt;
    if (odd && mkt) return rejected("台股盤中零股（1~999 股）僅支援限價單 LMT，請改用限價單");
    if (odd && tif != TifType::Rod) return rejected("台股盤中零股（1~999 股）僅支援當日有效 ROD");
    if (!mkt && (!req.limit_price || !req.limit_price->px().is_positive())) return rejected("限價單必須指定大於 0 的限價");
    std::int64_t gen0 = 0;
    std::string sid0;
    FeedJson p;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!deps_.sidecar->ready()) {
            return rejected("永豐台股連線服務尚未就緒（未送出），系統將自動重連後重試。", BrokerErrorCode::BrokerUnhealthy);
        }
        if (!connected_ || session_id_.empty()) {
            return rejected(last_error_.empty() ? std::string("永豐台股 Shioaji S 帳戶尚未完成連線，無法送出委託。") : last_error_,
                            BrokerErrorCode::BrokerUnhealthy);
        }
        if (degraded_ || resync_pending_) {
            return rejected("永豐台股 API 同步降級或重連對帳中，已暫停送出新單，待連線與對帳恢復後再試。",
                            BrokerErrorCode::BrokerUnhealthy);
        }
        if (ca_expired_flag_) return rejected("永豐 CA 憑證已過期（未送出），請更新憑證後重新連線", BrokerErrorCode::CaExpired);
        if (deps_.clock.now_mono_ms() < maintenance_block_until_mono_) {
            return rejected("永豐系統維護中（未送達交易所，稍後自動重試）", BrokerErrorCode::SystemMaintenance);
        }
    }
    const auto lookup = lookup_contract(code);
    if (lookup.status != ContractLookup::Status::Found || !lookup.contract) {
        if (lookup.status == ContractLookup::Status::RefreshInflight) {
            return rejected("永豐台股每日合約更新中（未送出），系統將自動重試。", BrokerErrorCode::BrokerUnhealthy);
        }
        if (lookup.status == ContractLookup::Status::NotFound) {
            return rejected("永豐台股委託物件建立失敗（未送出）：找不到台股合約 " + code + "（請確認為正確上市 TSE 或上櫃 OTC 代號）。");
        }
        // D05-F2 (P1-2): read-only contract.get failed transiently — order was NEVER sent, so ALWAYS return
        // OrderOutcome::Rejected (NEVER OrderOutcome::Unknown!) with transient BrokerErrorCode for Rule 6 auto-retry.
        BrokerErrorCode ec = BrokerErrorCode::BrokerUnhealthy;
        if (lookup.error) {
            if (lookup.error->code == -32026) {
                ec = BrokerErrorCode::KillSwitch;
            } else {
                RpcError e = *lookup.error;
                if (e.data.is_object()) e.data["outcome_unknown"] = false;
                switch (classify_rpc_place_error(e)) {
                    case PlaceFailure::SystemMaintenance: ec = BrokerErrorCode::SystemMaintenance; break;
                    case PlaceFailure::RateLimited: ec = BrokerErrorCode::RateLimited; break;
                    case PlaceFailure::CaExpired: ec = BrokerErrorCode::CaExpired; break;
                    case PlaceFailure::NotSentPreSdk:
                    case PlaceFailure::Auth:
                    case PlaceFailure::Definite:
                    case PlaceFailure::OutcomeUnknownClass:
                    case PlaceFailure::Ambiguous: break;
                }
            }
        }
        return rejected("永豐台股合約查詢暫時失敗（未送出），系統將自動重試。", ec);
    }
    const auto& c = lookup.contract;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!deps_.sidecar->ready() || !connected_ || session_id_.empty()) {
            return rejected("永豐台股合約查詢後連線已中斷（未送出），待重連恢復後再試。", BrokerErrorCode::BrokerUnhealthy);
        }
        if (degraded_ || resync_pending_) {
            return rejected("永豐台股 API 同步降級或重連對帳中，已暫停送出新單，待連線與對帳恢復後再試。",
                            BrokerErrorCode::BrokerUnhealthy);
        }
        if (ca_expired_flag_) return rejected("永豐 CA 憑證已過期（未送出），請更新憑證後重新連線", BrokerErrorCode::CaExpired);
        if (deps_.clock.now_mono_ms() < maintenance_block_until_mono_) {
            return rejected("永豐系統維護中（未送達交易所，稍後自動重試）", BrokerErrorCode::SystemMaintenance);
        }
        p = session_params();
        gen0 = gen_.load();
        sid0 = session_id_;
    }
    core::Px price;
    if (!mkt) {
        market::TwRoundOptions opts;
        if (contract_fresh(*c)) {
            opts.limit_down = c->limit_down;
            opts.limit_up = c->limit_up;
        }
        opts.clamp_action = req.action;
        price = market::round_tw_price(req.limit_price->px(), code,
                                       req.action == core::Action::Buy ? core::Round::Floor : core::Round::Ceil, opts);
    }
    p["code"] = code;
    p["action"] = std::string(core::to_shioaji_string(req.action));
    p["price_type"] = mkt ? "MKT" : "LMT";
    p["time_in_force"] = std::string(tif_wire(tif));
    p["order_lot"] = odd ? "IntradayOdd" : "Common";
    p["order_cond"] = "Cash";
    p["price"] = mkt ? std::string("0") : core::to_string(price);
    p["quantity"] = odd ? qty.count() : qty.count() / 1000;  // Common: LOTS (exact: validated multiple of 1,000)
    if (!req.custom_field.empty()) p["custom_field"] = req.custom_field;
    p["timeout_ms"] = kPlaceSdkTimeoutMs;
    p["max_queue_ms"] = kPlaceMaxQueueMs;
    const core::Px ref_px = mkt ? req.limit_or_zero() : price;
    const core::Money notional = core::round_to(core::notional(ref_px, qty), 2, core::Round::HalfEven);
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (c->trading_suspended || tw_halted(contracts_, tick_halt_, code, today_tw()))
            return rejected("台股標的 " + code + " 目前暫停交易（未送出）。", BrokerErrorCode::ClosingAuctionRestricted);
    }
    auto r = rpc_guarded("order.place", std::move(p), kRpcPlaceTimeoutMs);
    if (!r) return classify_place_failure(r.error(), notional, label());
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    auto ok = validate_place_reply(*r, req, code, notional, odd ? 1 : 1000, gen0, sid0);
    if (ok.status != OrderOutcome::Submitted) return ok;
    if (const auto& row = ok.initial_trade; row && !row->unverified_cancel && row->status != TradeStatus::Unknown) {
        remember_lot_mult_locked(ok.broker_order_id, trade_exchange_date_ymd(*row, true),
                                 TwLotHint{odd ? 1 : 1000, code, req.action});
    }
    ok.fee = market::compute_tw_order_fees(req.action, qty, ref_px, code, fees_, req.order_type, tif_core(tif),
                                           odd ? core::OrderLot::IntradayOdd : core::OrderLot::Common)
                 .total_fees.money();
    ok.message = std::string("已送出永豐台股 ") + (req.action == core::Action::Buy ? "BUY" : "SELL") + " " + fmt_qty(qty) +
                 " 股 " + code + " @ NT$" + fmt_money2(ref_px) + " (" + (mkt ? "MKT" : "LMT") + "/" +
                 std::string(tif_wire(tif)) + " · " + (odd ? "盤中零股" : "整股") + ")";
    return ok;
}

std::optional<std::vector<BrokerPosition>> ShioajiTWBroker::list_positions() {
    const auto query = [this](const char* unit) -> std::optional<std::vector<YdRow>> {
        FeedJson p;
        {
            const std::lock_guard<std::recursive_mutex> lock(mutex_);
            if (!connected_ || session_id_.empty()) return std::nullopt;
            p = session_params();
        }
        p["unit"] = unit;
        auto r = rpc("account.positions", std::move(p));
        if (!r) return std::nullopt;
        std::vector<YdRow> rows;
        for (const FeedJson& row : field(*r, "positions")) {
            const std::string dir = core::text::ascii_upper(wire_str(field(row, "direction")));
            if (dir == "SELL" || dir == "S" || dir.ends_with(".SELL")) continue;
            const std::string cond = core::text::ascii_lower(wire_str(field(row, "cond")));
            if (!cond.empty() && cond.find("cash") == std::string::npos) continue;  // P3-5: cash positions only
            YdRow y;
            y.symbol = normalize_code(wire_str(field(row, "code")));
            y.quantity = core::Shares::of(wire_int(field(row, "quantity")).value_or(0));
            if (const auto yd = wire_int(field(row, "yd_quantity"))) y.yd = core::Shares::of(*yd);
            rows.push_back(y);
        }
        return rows;
    };
    FeedJson rows_json;
    std::int64_t gen0 = 0;
    std::string sid0;
    {
        FeedJson p;
        {
            const std::lock_guard<std::recursive_mutex> lock(mutex_);
            if (!connected_ || session_id_.empty()) return std::nullopt;
            gen0 = gen_.load();
            sid0 = session_id_;
            p = session_params();
        }
        // D05-P1-3: run blocking 15s account.positions RPC strictly outside mutex_
        p["unit"] = "Share";
        auto r = rpc("account.positions", std::move(p));
        if (!r) {
            const std::lock_guard<std::recursive_mutex> lock(mutex_);
            if (gen_.load() == gen0 && session_id_ == sid0 && ++sync_errors_ >= 3) {
                degrade(label() + "庫存查詢連續異常 " + std::to_string(sync_errors_) + " 次，已觸發自動重連：" + broker::broker_error_message(r.error().message), true);
            }
            return std::nullopt;
        }
        rows_json = field(*r, "positions");
    }
    struct Agg {
        std::int64_t qty{0};
        core::Money cost;
        core::Px last;
        std::optional<std::int64_t> yd;
    };
    if (!rows_json.is_array()) return std::nullopt;
    std::map<std::string, Agg> agg;
    std::vector<YdRow> share_rows;
    for (const FeedJson& row : rows_json) {
        if (!row.is_object()) return std::nullopt;  // P1-16: fail closed on malformed position row
        const std::string dir = core::text::ascii_upper(wire_str(field(row, "direction")));
        if (dir == "SELL" || dir == "S" || dir.ends_with(".SELL")) continue;
        const std::string cond = core::text::ascii_lower(wire_str(field(row, "cond")));
        if (!cond.empty() && cond.find("cash") == std::string::npos) continue;
        std::string sym = wire_str(field(row, "code"));
        if (sym.empty()) sym = wire_str(field(row, "symbol"));
        sym = normalize_code(sym);
        const auto q_opt = wire_int(field(row, "quantity"));
        if (sym.empty() || !q_opt || *q_opt < 0) return std::nullopt;  // P1-16: never silently drop malformed holdings
        if (*q_opt == 0) continue;
        const std::int64_t q = *q_opt;
        core::Px avg = wire_px(field(row, "price")).value_or(wire_px(field(row, "avg_price")).value_or(core::Px{}));
        core::Px last = wire_px(field(row, "last_price")).value_or(wire_px(field(row, "market_price")).value_or(core::Px{}));
        Agg& a = agg[sym];
        if (a.qty == 0 || last.is_positive()) a.last = last;
        a.qty += q;
        a.cost += core::notional(avg, core::Shares::of(q));
        if (const auto yd = wire_int(field(row, "yd_quantity"))) a.yd = a.yd.value_or(0) + *yd;
    }
    for (const auto& [s, a] : agg) share_rows.push_back({s, core::Shares::of(a.qty), a.yd ? std::optional(core::Shares::of(*a.yd)) : std::nullopt});
    std::optional<std::set<std::string>> untrusted;  // nullopt = all yd unknown
    if (!creds_.simulation) {
        untrusted = untrusted_yd_symbols(share_rows, std::nullopt);
        if (untrusted && !untrusted->empty()) untrusted = untrusted_yd_symbols(share_rows, query("Common"));
    }
    std::vector<BrokerPosition> out;
    for (const auto& [s, a] : agg) {
        BrokerPosition bp;
        bp.symbol = s;
        bp.quantity = core::Shares::of(a.qty);
        bp.avg_price = core::Px::from_raw(core::div_round_or_throw(a.cost.raw(), a.qty, core::Round::HalfEven));
        bp.last_price = a.last;
        if (a.yd && untrusted && untrusted->count(s) == 0) bp.yd_quantity = core::Shares::of(*a.yd);
        out.push_back(bp);
    }
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    // P1-18: query-lane list_positions() MUST NEVER call mark_healthy() (which washes away order.sync degraded_!)
    if (gen_.load() != gen0 || session_id_ != sid0) return std::nullopt;
    mark_query_ok();
    return out;
}

std::optional<DispositionInfo> ShioajiTWBroker::get_disposition_info(const std::string& symbol) {
    // V-11: trigger post-08:00 daily contract refresh before consulting stock_info_cache_.
    maybe_refresh_daily_contracts();
    const std::string code = normalize_code(symbol);
    std::string today;
    std::int64_t mono = 0;
    std::int64_t gen0 = 0;
    std::string sid0;
    FeedJson p;
    std::optional<FeedJson> info;
    bool cache_hit = false;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!connected_ || session_id_.empty()) {
            if (!creds_.simulation) {
                DispositionInfo unk;
                unk.status_unknown = true;
                return unk;
            }
            return std::nullopt;
        }
        today = today_tw();
        mono = deps_.clock.now_mono_ms();
        const auto it = stock_info_cache_.find(code);
        if (it != stock_info_cache_.end() && std::get<0>(it->second) == today) {
            const auto& cached = std::get<1>(it->second);
            std::string ud = cached ? std::string(core::text::py_strip(wire_str(field(*cached, "update_date")))) : std::string();
            for (char& ch : ud) { if (ch == '/') ch = '-'; }
            const std::string ud10 = ud.size() >= 10 ? ud.substr(0, 10) : std::string();
            const bool post08_ready = (refetch_done_day_ == today || refetch_post08_day_ == today);
            // D12-F1 (P1-3): distinguish Shioaji v1.8.1 optional omitted update_date from explicit stale date!
            const bool info_fresh = cached.has_value() && ((ud10 == today) || (ud10.empty() && post08_ready));
            if (info_fresh || mono - std::get<2>(it->second) < 60'000) {
                info = cached;
                cache_hit = true;
            }
        }
        if (!cache_hit) {
            if (contract_refresh_inflight_locked()) {
                if (!creds_.simulation) {
                    DispositionInfo unk;
                    unk.status_unknown = true;
                    return unk;
                }
                return std::nullopt;
            }
            gen0 = gen_.load();
            sid0 = session_id_;
            p = session_params();
        }
    }
    // P1-19 + P1-20: execute blocking 15s contract.info RPC outside mutex_; on Live return status_unknown on transient/malformed failure!
    const auto make_unknown_disp = []() {
        DispositionInfo d;
        d.status_unknown = true;
        return std::optional<DispositionInfo>(d);
    };
    if (!cache_hit) {
        p["code"] = code;
        auto r = rpc("contract.info", std::move(p));
        if (!r) {
            if (r.error().code == -32020 && r.error().exc_type() != "ContractMismatchError") {
                const std::lock_guard<std::recursive_mutex> lock(mutex_);
                if (gen_.load() == gen0 && session_id_ == sid0) stock_info_cache_[code] = {today, std::nullopt, mono};
                return std::nullopt;
            }
            return !creds_.simulation ? make_unknown_disp() : std::nullopt;
        }
        const FeedJson& si = field(*r, "stock_info");
        if (!si.is_object()) return !creds_.simulation ? make_unknown_disp() : std::nullopt;
        const std::string ret_code = normalize_code(wire_str(field(si, "code")));
        if (!ret_code.empty() && ret_code != code) return !creds_.simulation ? make_unknown_disp() : std::nullopt;
        info = si;
        std::string ud = std::string(core::text::py_strip(wire_str(field(si, "update_date"))));
        for (char& ch : ud) { if (ch == '/') ch = '-'; }
        const std::string ud10 = ud.size() >= 10 ? ud.substr(0, 10) : std::string();
        const bool explicit_stale = !ud10.empty() && ud10 != today;
        bool post08_ready = false;
        {
            const std::lock_guard<std::recursive_mutex> lock(mutex_);
            if (gen_.load() == gen0 && session_id_ == sid0) stock_info_cache_[code] = {today, info, mono};
            post08_ready = (refetch_done_day_ == today || refetch_post08_day_ == today);
        }
        // D12-F1 (P1-3): omitted optional StockInfo update_date after post-08 refresh never loops global contract.fetch.
        if (explicit_stale || !post08_ready) maybe_refresh_daily_contracts(true);
    }
    if (!info) return std::nullopt;
    const DispositionInfo d = disposition_from(*info);
    if (d.status_unknown) return !creds_.simulation ? std::optional<DispositionInfo>(d) : std::nullopt;
    if (!d.active()) return std::nullopt;
    return d;
}

// ------------------------------------------------------------------------------------------- subscriptions
std::int64_t ShioajiTWBroker::sync_subscriptions(const std::vector<std::string>& symbols,
                                                 const std::vector<std::string>& priority,
                                                 const std::vector<std::string>& odd_lot) {
    const auto push_unique = [](std::vector<std::string>& v, const std::string& s) {
        if (!s.empty() && std::find(v.begin(), v.end(), s) == v.end()) v.push_back(s);
    };
    std::vector<std::string> odd_order, prio, ordered;
    for (const auto& s : odd_lot) push_unique(odd_order, normalize_code(s));
    prio = odd_order;
    for (const auto& s : priority) push_unique(prio, normalize_code(s));
    const std::lock_guard<std::mutex> rpc_lock(sub_rpc_mu_);
    std::vector<std::string> unsub_odd, unsub_com, sub_com, sub_odd;
    std::string sid;
    std::int64_t g0 = 0, lid0 = 0;
    bool complete = true;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        const std::int64_t budget = std::max<std::int64_t>(0, stream_budget("tw") - tw_focus_extra_count_locked());
        for (const auto& s : prio) {
            if (static_cast<std::int64_t>(ordered.size()) < budget) ordered.push_back(s);
        }
        std::int64_t used = static_cast<std::int64_t>(ordered.size());
        std::vector<std::string> odd_wanted;
        for (const auto& s : odd_order) {
            if (std::find(ordered.begin(), ordered.end(), s) != ordered.end() && used + 2 <= budget) {
                odd_wanted.push_back(s);
                used += 2;
            }
        }
        const std::set<std::string> prio_set(prio.begin(), prio.end());
        const std::int64_t wl_budget = std::min(budget, used + watchlist_stream_budget("tw", used));
        for (const auto& s : symbols) {
            const std::string c = normalize_code(s);
            if (used >= wl_budget) break;
            if (!c.empty() && std::find(ordered.begin(), ordered.end(), c) == ordered.end()) {
                ordered.push_back(c);
                ++used;
            }
        }
        if (used < budget && std::find(ordered.begin(), ordered.end(), kHeartbeat) == ordered.end()) {
            ordered.emplace_back(kHeartbeat);
            ++used;
        }
        desired_ = ordered;
        if (!is_healthy()) {
            sub_epoch_.fetch_add(1);
            return static_cast<std::int64_t>(subscribed_.size());
        }
        sid = session_id_;
        lid0 = login_id_;
        g0 = gen_.load();
        for (auto it = odd_subscribed_.begin(); it != odd_subscribed_.end();) {
            if (std::find(odd_wanted.begin(), odd_wanted.end(), *it) == odd_wanted.end()) {
                if (*it == focus_active_sym_ && focus_active_odd_) {
                    focus_odd_extra_ = true;
                    it = odd_subscribed_.erase(it);  // P2-01: erase handed-off symbol to avoid double-counting
                    continue;
                }
                unsub_odd.push_back(*it);
            }
            ++it;
        }
        for (auto it = subscribed_.begin(); it != subscribed_.end();) {
            if (std::find(ordered.begin(), ordered.end(), *it) == ordered.end()) {
                if (*it == focus_active_sym_) {
                    focus_tick_extra_ = true;
                    it = subscribed_.erase(it);  // P2-01: erase handed-off symbol to avoid double-counting
                    continue;
                }
                unsub_com.push_back(*it);
            }
            ++it;
        }
        int new_wl_subs = 0;
        for (const auto& s : ordered) {
            if (subscribed_.count(s) != 0) continue;
            const bool is_prio = prio_set.count(s) != 0 || s == kHeartbeat;
            if (!is_prio && new_wl_subs >= kMaxNewWatchlistSubsPerSync) {
                complete = false;
                continue;
            }
            if (!is_prio) ++new_wl_subs;
            sub_com.push_back(s);
        }
        for (const auto& s : odd_wanted) {
            if (odd_subscribed_.count(s) == 0) sub_odd.push_back(s);
        }
    }
    // D05-P1-3 + R7-21: execute every subscribe/unsubscribe/snapshot RPC strictly outside mutex_, carrying login_id!
    const auto sub = [&](const std::string& code, const char* quote_type, bool odd, bool on) {
        FeedJson p = FeedJson::object();
        p["session_id"] = sid;
        if (lid0 > 0) p["login_id"] = lid0;
        p["code"] = code;
        p["quote_type"] = quote_type;
        p["intraday_odd"] = odd;
        return rpc(on ? "quote.subscribe" : "quote.unsubscribe", std::move(p)).has_value();
    };
    for (const auto& s : unsub_odd) { (void)sub(s, "tick", true, false); (void)sub(s, "bidask", true, false); }
    for (const auto& s : unsub_com) (void)sub(s, "tick", false, false);
    std::vector<std::string> ok_com, ok_odd;
    for (const auto& s : sub_com) {
        if (sub(s, "tick", false, true)) ok_com.push_back(s);
        else complete = false;
    }
    std::vector<std::string> seed;
    std::set<std::string> active_com;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (gen_.load() != g0 || session_id_ != sid) return static_cast<std::int64_t>(subscribed_.size());
        for (const auto& s : unsub_odd) odd_subscribed_.erase(s);
        for (const auto& s : unsub_com) subscribed_.erase(s);
        for (const auto& s : ok_com) {
            subscribed_.insert(s);
            if (s == focus_active_sym_) focus_tick_extra_ = false;
            if (snap_cache_.count(s) == 0) seed.push_back(s);
        }
        active_com = subscribed_;
    }
    for (const auto& s : sub_odd) {
        if (active_com.count(s) == 0) continue;
        if (sub(s, "tick", true, true)) {
            if (sub(s, "bidask", true, true)) ok_odd.push_back(s);
            else { (void)sub(s, "tick", true, false); complete = false; }  // D05-P2-6: rollback half-subscribed odd tick
        } else {
            complete = false;
        }
    }
    std::int64_t count = 0;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (gen_.load() == g0 && session_id_ == sid) {
            for (const auto& s : ok_odd) {
                odd_subscribed_.insert(s);
                if (s == focus_active_sym_ && focus_active_odd_) focus_odd_extra_ = false;
            }
            (void)deps_.pool.grant_streams(session_id_, "tw", tw_stream_count_locked());
            if (!complete) sub_epoch_.fetch_add(1);
        }
        count = static_cast<std::int64_t>(subscribed_.size());
    }
    if (!seed.empty()) {
        quota_.record_snapshot_call(static_cast<std::int64_t>(seed.size()));
        FeedJson p = FeedJson::object(); p["session_id"] = sid;
        if (lid0 > 0) p["login_id"] = lid0;
        p["codes"] = FeedJson(seed);
        if (auto r = rpc("quote.snapshots", std::move(p))) {
            const std::lock_guard<std::recursive_mutex> lock(mutex_);
            if (gen_.load() == g0 && session_id_ == sid) {
                for (const FeedJson& s : field(*r, "snapshots")) {
                    const std::string code = normalize_code(wire_str(field(s, "code")));
                    if (std::find(seed.begin(), seed.end(), code) == seed.end()) continue;
                    std::optional<LiveBookEvent> book_hint;
                    if (auto q = parse_snapshot(code, s, &book_hint)) store_quote(code, *q, std::move(book_hint));
                }
            }
        }
    }
    return count;
}

ReserveStockOutcome ShioajiTWBroker::reserve_stock_checked(const std::string& symbol, core::Shares shares) {
    FeedJson p;
    const std::string code = normalize_code(symbol);
    std::string acct_id, brok_id, exchange;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!connected_ || session_id_.empty() || degraded_ || resync_pending_ || ca_expired_flag_) {
            return {ReserveOutcomeKind::DefinitelyUnsent, "圈券尚未送出，系統將在連線恢復後自動重試"};
        }
        p = session_params();
        acct_id = broker_account_id_;
        brok_id = broker_id_;
        if (const auto it = contracts_.find(code); it != contracts_.end() && contract_fresh(it->second))
            exchange = it->second.exchange;
    }
    if (is_kill_latched()) return {ReserveOutcomeKind::DefinitelyUnsent, "全域急停（Kill Switch）已啟動，圈券尚未送出"};
    p["code"] = code;
    p["share"] = shares.count();
    p["timeout_ms"] = kPlaceSdkTimeoutMs;
    p["max_queue_ms"] = kPlaceMaxQueueMs;
    auto r = rpc_guarded("stock.reserve", std::move(p), kRpcPlaceTimeoutMs);
    if (!r) {
        if (r.error().code == -32026 && !r.error().outcome_unknown())
            return {ReserveOutcomeKind::DefinitelyUnsent, "全域急停（Kill Switch）已啟動，圈券尚未送出"};
        if (r.error().code == -32020 && !r.error().outcome_unknown())
            return {ReserveOutcomeKind::DefinitelyUnsent, "找不到 " + symbol + " 合約，圈券尚未送出"};
        if (r.error().outcome_unknown())
            return {ReserveOutcomeKind::OutcomeUnknown, "券商正在確認圈券結果，為避免重複圈券，賣單暫時等待"};
        return {ReserveOutcomeKind::DefinitelyUnsent, "圈券尚未送出，系統將在連線恢復後自動重試"};
    }
    if (!reserve_exchanges_agree(*r, exchange))
        return {ReserveOutcomeKind::OutcomeUnknown, "券商圈券回報的交易所不一致，已暫緩賣單待核對"};
    return parse_reserve_response_checked(field(*r, "response"), code, shares, acct_id, brok_id, exchange);
}

std::pair<bool, std::string> ShioajiTWBroker::reserve_stock(const std::string& symbol, core::Shares shares) {
    auto out = reserve_stock_checked(symbol, shares);
    return {out.accepted(), std::move(out.message)};
}

}  // namespace gt::broker
