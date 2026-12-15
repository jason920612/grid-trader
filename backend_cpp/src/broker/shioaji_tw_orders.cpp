// GridTrader route C - ShioajiTWBroker part 2: place_order (shares <-> lots), trade parsing, positions with the
// yd_quantity unit guard, account balance, reserve_stock / StockInfo parsers (see shioaji_tw.hpp).
#include "broker/shioaji_tw.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "market/feeds/feed_json_parse.hpp"
#include "market/lot.hpp"
#include "market/status_map.hpp"
#include "market/tick_size.hpp"

#include <algorithm>
#include <map>

namespace gt::broker {
namespace {

const char* const kHeartbeat = "2330";

BrokerOrderResult rejected(std::string msg, BrokerErrorCode code = BrokerErrorCode::None) {
    BrokerOrderResult r;
    r.status = OrderOutcome::Rejected;
    r.message = std::move(msg);
    r.error_code = code;
    return r;
}

core::Money to_money(core::Px p) { return core::Money::from_raw(p.raw()); }

std::optional<core::Money> wire_money(const FeedJson& v) {
    const auto p = wire_px(v);
    if (!p) return std::nullopt;
    return to_money(*p);
}

// _num: unwrap / bool -> 0 / numeric text, Python int() truncation for the integer fields.
core::Ratio stock_num(const FeedJson& v) {
    if (v.is_boolean() || v.is_null()) return core::Ratio{};
    const auto t = feeds::number_text(v);
    return t ? feeds::exact_ratio(*t).value_or(core::Ratio{}) : core::Ratio{};
}
std::int64_t stock_int(const FeedJson& v) { return stock_num(v).raw() / core::Ratio::kScale; }

std::string_view tif_wire(TifType t) {
    switch (t) {
        case TifType::Ioc: return "IOC";
        case TifType::Fok: return "FOK";
        case TifType::Day:
        case TifType::Rod:
        case TifType::Atc: return "ROD";
    }
    return "ROD";
}

core::Tif tif_core(TifType t) {
    switch (t) {
        case TifType::Ioc: return core::Tif::Ioc;
        case TifType::Fok: return core::Tif::Fok;
        case TifType::Day:
        case TifType::Rod:
        case TifType::Atc: return core::Tif::Rod;
    }
    return core::Tif::Rod;
}

}  // namespace

DispositionInfo disposition_from(const FeedJson& info) {
    DispositionInfo d;
    d.level = stock_int(field(info, "disposition_level"));
    d.match_interval_min = stock_int(field(info, "disposition_match_interval_min"));
    d.max_lots_single_order = stock_int(field(info, "disposition_max_lots_single_order"));
    d.max_lots_total_orders = stock_int(field(info, "disposition_max_lots_total_orders"));
    d.prepay_ratio = stock_num(field(info, "disposition_prepay_ratio"));
    return d;
}

std::pair<bool, std::string> parse_reserve_response(const FeedJson& resp) {
    if (resp.is_null()) return {false, "處置股預收券未回傳結果"};
    const FeedJson& err = field(resp, "error");
    if (!err.is_null()) return {false, "處置股預收券遭拒：" + (err.is_string() ? err.get<std::string>() : err.dump())};
    const FeedJson& inner = field(resp, "response");
    if (!inner.is_null()) {
        const std::string info = wire_str(field(inner, "info"));
        if (field(inner, "status").is_boolean() && field(inner, "status").get<bool>()) {
            return {true, info.empty() ? std::string("處置股預收券完成") : info};
        }
        return {false, "處置股預收券遭拒：" + (info.empty() ? std::string("券商回報 status=False") : info)};
    }
    if (field(resp, "status").is_boolean() && !field(resp, "status").get<bool>()) {
        std::string m = wire_str(field(resp, "info"));
        if (m.empty()) m = wire_str(field(resp, "msg"));
        return {false, "處置股預收券遭拒：" + (m.empty() ? std::string("status=False") : m)};
    }
    if (field(resp, "success").is_boolean() && !field(resp, "success").get<bool>()) {
        std::string m = wire_str(field(resp, "msg"));
        if (m.empty()) m = wire_str(field(resp, "message"));
        return {false, "處置股預收券遭拒：" + m};
    }
    std::string msg = wire_str(field(resp, "msg"));
    if (msg.empty()) msg = wire_str(field(resp, "message"));
    const std::string st = core::text::ascii_lower(wire_str(field(resp, "status")));
    for (const char* bad : {"fail", "error", "reject", "cancel"}) {
        if (st.find(bad) != std::string::npos) return {false, "處置股預收券遭拒：" + (msg.empty() ? st : msg)};
    }
    for (const char* bad : {"失敗", "不足", "拒絕"}) {
        if (msg.find(bad) != std::string::npos) return {false, "處置股預收券遭拒：" + msg};
    }
    return {true, msg.empty() ? std::string("處置股預收券完成") : msg};
}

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
    const auto norm_date = [](std::string raw_d) -> std::string {
        raw_d = std::string(core::text::py_strip(raw_d));
        if (raw_d.size() < 10) return {};
        std::string d = raw_d.substr(0, 10);
        for (char& ch : d) {
            if (ch == '/') ch = '-';
        }
        if (d[4] != '-' || d[7] != '-') return {};
        constexpr std::size_t kDigits[] = {0, 1, 2, 3, 5, 6, 8, 9};
        for (const std::size_t i : kDigits) {
            if (d[i] < '0' || d[i] > '9') return {};
        }
        return d;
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
            const std::string bs_date = norm_date(wire_str(field(row, "date")));
            const auto t = wire_int(field(row, "T"));
            // CRO-P1-01: expired past rows (date < today) are dirty Shioaji leftovers; never count as future payable.
            // Treat row as T=0 when T==0 OR date equals today's Taipei date (Shioaji can leave T=1 overnight).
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

std::optional<BrokerTradeStatus> ShioajiTWBroker::parse_trade(const FeedJson& w) {
    const FeedJson& trade = field(w, "trade");
    const FeedJson& order = field(trade, "order");
    const FeedJson& status = field(trade, "status");
    std::string oid = wire_str(field(w, "order_id"));
    if (oid.empty()) oid = wire_str(field(order, "id"));
    if (oid.empty()) oid = wire_str(field(status, "id"));
    oid = std::string(core::text::py_strip(oid));
    if (oid.empty()) return std::nullopt;
    BrokerTradeStatus st;
    st.broker_order_id = oid;
    st.symbol = normalize_code(wire_str(field(field(trade, "contract"), "code")));
    const std::string act = core::text::ascii_upper(wire_str(field(order, "action")));
    if (act == "BUY" || act == "B") st.action = core::Action::Buy;
    else if (act == "SELL" || act == "S") st.action = core::Action::Sell;
    else return std::nullopt;
    std::optional<std::int64_t> mult;
    const std::string lot = core::text::ascii_lower(wire_str(field(order, "order_lot")));
    if (lot.find("odd") != std::string::npos) mult = 1;
    else if (lot.find("common") != std::string::npos || lot.find("fixing") != std::string::npos ||
             lot.find("block") != std::string::npos) mult = 1000;
    if (mult) lot_mult_[oid] = *mult;
    else if (const auto it = lot_mult_.find(oid); it != lot_mult_.end()) mult = it->second;
    const std::int64_t raw_qty = wire_int(field(order, "quantity")).value_or(wire_int(field(w, "order_quantity")).value_or(0));
    const auto order_price = wire_px(field(order, "price"));
    if (order_price && order_price->is_positive()) st.limit_price = order_price;
    populate_trade_meta(order, status, st, true);
    if (!mult) {  // unknown unit: never guess (a 1,000x share error) -> manual review
        st.status = TradeStatus::Unknown;
        st.order_qty = core::Shares::of(raw_qty);
        st.price_is_tentative = true;
        st.message = "永豐台股回傳缺少整股／零股單位資訊，已轉人工核對以防 1000 倍股數誤判";
        return st;
    }
    st.order_qty = core::Shares::of(core::checked_mul(raw_qty, *mult));
    std::string raw_status = wire_str(field(w, "status"));
    if (raw_status.empty()) raw_status = wire_str(field(status, "status"));
    if (raw_status.empty()) raw_status = "Submitted";
    const FeedJson& dq = !field(w, "deal_quantity").is_null() ? field(w, "deal_quantity") : field(status, "deal_quantity");
    std::int64_t filled = core::checked_mul(std::max<std::int64_t>(wire_int(dq).value_or(0), 0), *mult);
    std::int64_t tot_q = 0;
    core::Money tot_val;
    for (const FeedJson& d : field(status, "deals")) {
        const std::int64_t q = core::checked_mul(wire_int(field(d, "quantity")).value_or(0), *mult);
        const auto p = wire_px(field(d, "price"));
        if (q <= 0 || !p || !p->is_positive()) continue;
        tot_q += q;
        tot_val += core::notional(*p, core::Shares::of(q));
    }
    if (tot_q > 0) {
        filled = std::max(filled, tot_q);
        st.avg_fill_price = core::Px::from_raw(core::div_round_or_throw(tot_val.raw(), tot_q, core::Round::HalfEven));
    }
    if (filled > 0 && tot_q < filled) {
        const auto avg = wire_px(field(status, "avg_price"));
        if (avg && avg->is_positive()) {
            st.avg_fill_price = *avg;
        } else {
            st.price_is_tentative = true;
            if (!st.avg_fill_price && order_price && order_price->is_positive()) st.avg_fill_price = *order_price;
        }
    }
    st.filled_qty = core::Shares::of(filled);
    st.deals_qty = core::Shares::of(tot_q);
    st.status = trade_status_of(market::map_shioaji_status(raw_status, st.filled_qty, st.order_qty));
    std::string msg = wire_str(field(status, "msg"));
    if (msg.empty()) msg = wire_str(field(w, "msg"));
    if (msg.empty()) msg = raw_status;
    if (market::is_inactive_status(raw_status) && st.status == TradeStatus::Unknown) {
        st.status_detail = std::string(kInactivePending);
        msg = "永豐委託尚未取得交易所確認（待受理），維持圈存鎖定待自動回報" + (msg.empty() || msg == raw_status ? std::string() : ("：" + msg));
    }
    st.message = msg;
    return st;
}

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
    FeedJson p;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!deps_.sidecar->ready()) return rejected("永豐台股 sidecar 尚未就緒（未送出），待自動重連恢復後再試。");
        if (!connected_ || session_id_.empty()) {
            return rejected(last_error_.empty() ? std::string("永豐台股 Shioaji S 帳戶尚未完成連線，無法送出委託。") : last_error_);
        }
        if (degraded_ || resync_pending_) return rejected("永豐台股 API 同步降級或重連對帳中，已暫停送出新單，待連線與對帳恢復後再試。");
        if (ca_expired_flag_) return rejected("永豐 CA 憑證已過期（未送出），請更新憑證後重新連線", BrokerErrorCode::CaExpired);
        if (deps_.clock.now_mono_ms() < maintenance_block_until_mono_) {
            return rejected("永豐系統維護中（未送達交易所，稍後自動重試）", BrokerErrorCode::SystemMaintenance);
        }
        p = session_params();
    }
    const auto c = contract(code);
    if (!c) return rejected("永豐台股委託物件建立失敗（未送出）：找不到台股合約 " + code + "（請確認為正確上市 TSE 或上櫃 OTC 代號）。");
    // D05-P2: contract(code) may block up to 60s on daily refresh — re-check health & session_id before placing!
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!deps_.sidecar->ready() || !connected_ || session_id_.empty()) {
            return rejected("永豐台股合約查詢後連線已中斷（未送出），待重連恢復後再試。");
        }
        if (degraded_ || resync_pending_) return rejected("永豐台股 API 同步降級或重連對帳中，已暫停送出新單，待連線與對帳恢復後再試。");
        if (ca_expired_flag_) return rejected("永豐 CA 憑證已過期（未送出），請更新憑證後重新連線", BrokerErrorCode::CaExpired);
        if (deps_.clock.now_mono_ms() < maintenance_block_until_mono_) {
            return rejected("永豐系統維護中（未送達交易所，稍後自動重試）", BrokerErrorCode::SystemMaintenance);
        }
        p = session_params();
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
    auto r = rpc("order.place", std::move(p), kRpcPlaceTimeoutMs);
    if (!r) return classify_place_failure(r.error(), notional, label());
    const std::string oid(core::text::py_strip(wire_str(field(*r, "order_id"))));
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    trades_dirty_ = true;
    if (oid.empty()) {
        BrokerOrderResult u;
        u.status = OrderOutcome::Unknown;
        u.notional = notional;
        u.message = "永豐台股未回傳委託單號，已鎖定該批次並待券商委託紀錄自動對帳確認";
        return u;
    }
    lot_mult_[oid] = odd ? 1 : 1000;
    lot_mult_order_.push_back(oid);
    if (lot_mult_order_.size() > 500) {
        for (std::size_t i = 0; i < 100; ++i) lot_mult_.erase(lot_mult_order_[i]);
        lot_mult_order_.erase(lot_mult_order_.begin(), lot_mult_order_.begin() + 100);
    }
    if (const auto parsed = parse_trade(*r); parsed && parsed->status == TradeStatus::Rejected) {
        BrokerOrderResult x = rejected("永豐台股立即拒單：" + parsed->message);
        x.broker_order_id = oid;
        return x;
    }
    active_ids_.insert(oid);
    BrokerOrderResult ok;
    ok.broker_order_id = oid;
    ok.status = OrderOutcome::Submitted;  // Inactive stays submitted (inactive_pending): never treated as cancelled
    ok.notional = notional;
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
                degrade(label() + "庫存查詢連續異常 " + std::to_string(sync_errors_) + " 次，已觸發自動重連：" + r.error().message, true);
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
    std::map<std::string, Agg> agg;
    std::vector<YdRow> share_rows;
    for (const FeedJson& row : rows_json) {
        const std::string dir = core::text::ascii_upper(wire_str(field(row, "direction")));
        if (dir == "SELL" || dir == "S" || dir.ends_with(".SELL")) continue;
        const std::string cond = core::text::ascii_lower(wire_str(field(row, "cond")));
        if (!cond.empty() && cond.find("cash") == std::string::npos) continue;
        std::string sym = wire_str(field(row, "code"));
        if (sym.empty()) sym = wire_str(field(row, "symbol"));
        sym = normalize_code(sym);
        const std::int64_t q = wire_int(field(row, "quantity")).value_or(0);
        if (sym.empty() || q <= 0) continue;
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
        if (!connected_ || session_id_.empty()) return std::nullopt;
        today = today_tw();
        mono = deps_.clock.now_mono_ms();
        const auto it = stock_info_cache_.find(code);
        if (it != stock_info_cache_.end() && std::get<0>(it->second) == today) {
            const auto& cached = std::get<1>(it->second);
            std::string ud = cached ? std::string(core::text::py_strip(wire_str(field(*cached, "update_date")))) : std::string();
            for (char& ch : ud) { if (ch == '/') ch = '-'; }
            const bool info_today = ud.size() >= 10 && ud.substr(0, 10) == today;
            // V-11: only hold all-day cache when stock_info.update_date == today; otherwise short 60 s TTL!
            if (info_today || mono - std::get<2>(it->second) < 60'000) {
                info = cached;
                cache_hit = true;
            }
        }
        if (!cache_hit) {
            gen0 = gen_.load();
            sid0 = session_id_;
            p = session_params();
        }
    }
    // P1-19: execute blocking 15s contract.info RPC strictly outside mutex_ so shared event dispatcher never freezes
    if (!cache_hit) {
        p["code"] = code;
        auto r = rpc("contract.info", std::move(p));
        if (!r && r.error().code != -32020) return std::nullopt;  // v2 unavailable / transient: not active
        if (r) info = field(*r, "stock_info");
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (gen_.load() == gen0 && session_id_ == sid0) stock_info_cache_[code] = {today, info, mono};
    }
    if (!info) return std::nullopt;
    const DispositionInfo d = disposition_from(*info);
    if (!d.active()) return std::nullopt;
    return d;
}

std::pair<bool, std::string> ShioajiTWBroker::reserve_stock(const std::string& symbol, core::Shares shares) {
    FeedJson p;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!connected_ || session_id_.empty()) return {false, "永豐台股尚未連線，無法預收券"};
        p = session_params();
    }
    p["code"] = normalize_code(symbol);
    p["share"] = shares.count();
    p["timeout_ms"] = kPlaceSdkTimeoutMs;
    p["max_queue_ms"] = kPlaceMaxQueueMs;
    auto r = rpc("stock.reserve", std::move(p), kRpcPlaceTimeoutMs);
    if (!r) {
        if (r.error().code == -32020) return {false, "找不到 " + symbol + " 合約，無法預收券：" + r.error().message};
        return {false, "處置股預收券 reserve_stock 失敗：" + r.error().message};
    }
    return parse_reserve_response(field(*r, "response"));
}

std::optional<BrokerAccountBalance> ShioajiTWBroker::get_account_balance() {
    FeedJson p;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!connected_ || session_id_.empty() || creds_.simulation) return std::nullopt;  // simulation: unknown
        p = session_params();
    }
    const std::int64_t t0 = deps_.clock.now_mono_ms();
    FeedJson bp = p;
    bp["timeout_ms"] = kBalanceSdkTimeoutMs;
    auto bal = rpc("account.balance", std::move(bp), kBalanceRpcTimeoutMs);
    if (!bal) return std::nullopt;  // isolated: never degrades the broker (exits stay possible)
    const int rem_ms = static_cast<int>(std::max<std::int64_t>(0, kBalanceTotalBudgetMs - (deps_.clock.now_mono_ms() - t0)));
    const SettlementFetch sf = fetch_settlements(p, rem_ms);
    auto out = parse_tw_balance(field(*bal, "balance"), sf.settlements, deps_.clock.now_utc_ms(), sf.error_detail);
    if (out && !out->settlement_error.empty()) out->settlement_error = scrub_error(out->settlement_error);
    return out;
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
    std::int64_t g0 = 0;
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
    // D05-P1-3: execute every subscribe/unsubscribe/snapshot RPC strictly outside mutex_
    const auto sub = [&](const std::string& code, const char* quote_type, bool odd, bool on) {
        FeedJson p = FeedJson::object();
        p["session_id"] = sid;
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
        FeedJson p = FeedJson::object();
        p["session_id"] = sid;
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

// ------------------------------------------------------------------------------------------- market open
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
    if (probe) (void)contract(kHeartbeat);  // throttled heartbeat-contract probe (08:00+)
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    return MarketOpenEvidence{today, contract_update_seen_day_ == today, real_tick_after_open_day_ == today};
}

std::optional<bool> ShioajiTWBroker::probe_market_activity_today() {
    if (!is_healthy() || !contract(kHeartbeat)) return std::nullopt;
    quota_.record_snapshot_call(1);
    FeedJson p = session_params();
    p["codes"] = FeedJson::array({kHeartbeat});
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

}  // namespace gt::broker
