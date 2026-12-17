// GridTrader route C - simulated broker (see paper_broker.hpp).
#include "broker/paper_broker.hpp"

#include "core/crypto.hpp"
#include "core/text.hpp"
#include "market/lot.hpp"
#include "market/session_tw.hpp"
#include "market/tick_size.hpp"

namespace gt::broker {
namespace {

BrokerOrderResult rejected(std::string msg) {
    BrokerOrderResult r;
    r.status = OrderOutcome::Rejected;
    r.message = std::move(msg);
    return r;
}

std::string upper(const std::string& s) { return core::text::ascii_upper(core::text::py_strip(s)); }
std::string_view action_str(core::Action a) { return a == core::Action::Buy ? "BUY" : "SELL"; }

std::string_view tif_str(TifType t) {
    switch (t) {
        case TifType::Day: return "DAY";
        case TifType::Atc: return "ATC";
        case TifType::Rod: return "ROD";
        case TifType::Ioc: return "IOC";
        case TifType::Fok: return "FOK";
    }
    return "DAY";
}

}  // namespace

PaperBroker::PaperBroker(PaperOptions options, feeds::MarketDataProvider& market_data, const core::IClock& clock,
                         const market::TwseCalendarRegistry& calendar)
    : opt_(options), md_(market_data), clock_(clock), calendar_(calendar) {}

core::BrokerType PaperBroker::broker_type() const noexcept {
    return tw() ? core::BrokerType::PaperTw : core::BrokerType::Paper;
}

BrokerConnectionStatus PaperBroker::connect() {
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        connected_ = true;
    }
    return get_status();
}

void PaperBroker::disconnect() {
    const std::lock_guard<std::mutex> lock(mutex_);
    connected_ = false;
}

BrokerConnectionStatus PaperBroker::get_status() {
    BrokerConnectionStatus st;
    st.broker_type = broker_type();
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        st.connected = connected_;
    }
    st.supports_us_subbrokerage = true;
    if (tw()) {
        st.account_id = "PAPER-SINOPAC-TW01";
        st.mode_label = "台股紙上模擬 (Paper TW · 手續費 " +
                        core::format_python_g(opt_.tw_fees.fee_discount.raw() * 10, core::Ratio::kDecimals) + " 折)";
        st.market = core::Market::TW;
        st.currency = "TWD";
        st.message = "本機台股模擬撮合就緒（全站以股數計價，支援零股／整股自動對應與滑桿調價測試）";
    } else {
        st.account_id = "PAPER-SINOPAC-H001";
        st.mode_label = "美股紙上模擬 (Paper · " +
                        core::format_python_g(opt_.us_fee_rate.raw() * 100, core::Ratio::kDecimals) + "% 費率模擬)";
        st.market = core::Market::US;
        st.currency = "USD";
        st.message = "本機模擬撮合就緒，使用美股行情並支援滑桿測試觸價與移動停利";
    }
    return st;
}

std::optional<feeds::Quote> PaperBroker::board_quote(const std::string& sym) const {
    if (opt_.board == nullptr) return std::nullopt;
    const auto snap = opt_.board->snapshot(core::Symbol(sym), core::OrderLot::Common);
    if (!snap || !snap->has_trade || !snap->last.is_positive() || snap->trade_ts_ms <= 0) return std::nullopt;
    if (clock_.now_utc_ms() - snap->trade_ts_ms > opt_.board_fresh_ms) return std::nullopt;  // stale tape: market data
    feeds::Quote q = md_.cached_or_fallback_quote(sym);  // the 52W / previous-close context, NEVER a network call
    q.origin = feeds::QuoteOrigin::PaperSim;
    if (q.is_override) return q;  // the paper slider always wins over the tape
    const core::Px last = feeds::r2(snap->last);
    q.symbol = sym;
    q.price = last;
    if (!q.prev_close.is_positive()) q.prev_close = last;
    q.change_pct = feeds::pct_change(last, q.prev_close);
    q.high_52w = core::max_of(q.high_52w, last);
    q.low_52w = q.low_52w.is_positive() ? core::min_of(q.low_52w, last) : last;
    q.drawdown_pct = feeds::pct_change(last, q.high_52w);
    q.ts_utc_ms = snap->trade_ts_ms;
    q.is_stale = false;
    q.rth_session_ready = snap->open.is_positive();
    return q;
}

feeds::Quote PaperBroker::priced_quote(const std::string& sym) {
    if (auto b = board_quote(sym)) return *b;
    return md_.get_quote(sym);
}

feeds::Quote PaperBroker::get_quote(const std::string& symbol) {
    feeds::Quote q = priced_quote(upper(symbol));
    q.origin = feeds::QuoteOrigin::PaperSim;  // M4-Fix-2 P1-14: a paper price (flags untouched: paper parity)
    return q;
}

std::pair<std::optional<feeds::Quote>, std::optional<std::int64_t>> PaperBroker::get_cached_quote_with_age(
    const std::string& symbol) {
    if (auto b = board_quote(upper(symbol))) return {*b, std::int64_t{0}};  // M5: a fresh tape trade
    feeds::Quote q = md_.cached_or_fallback_quote(symbol);
    q.origin = feeds::QuoteOrigin::PaperSim;  // M4-Fix-2 P1-14
    return {q, std::int64_t{0}};
}

void PaperBroker::prefetch_quotes(const std::vector<std::string>& symbols) {
    if (opt_.board == nullptr) {
        md_.prefetch_quotes(symbols);
        return;
    }
    std::vector<std::string> need;  // M5: a symbol the fresh tape already prices never costs a market-data fetch
    for (const auto& s : symbols) {
        if (!board_quote(upper(s))) need.push_back(s);
    }
    if (!need.empty()) md_.prefetch_quotes(need);
}

feeds::KbarsResult PaperBroker::get_kbars_with_source(const std::string& symbol, int days, bool allow_synthetic,
                                                      bool apply_override, const std::string& check_date) {
    return md_.get_kbars_with_source(symbol, days, allow_synthetic, apply_override, check_date);
}

core::Money PaperBroker::calc_fee(core::Action action, core::Shares qty, core::Px unit_price, const std::string& symbol) const {
    if (tw()) {
        const auto lot = qty.count() < 1000 ? core::OrderLot::IntradayOdd : core::OrderLot::Common;
        return market::compute_tw_order_fees(action, qty, unit_price, symbol, opt_.tw_fees, core::OrderType::Lmt,
                                             core::Tif::Rod, lot)
            .total_fees.money();
    }
    const core::Money gross = core::round_to(core::notional(unit_price, qty), 2, core::Round::HalfEven);
    return fee_2dp(gross, core::Ratio::from_raw(core::checked_mul(opt_.us_fee_rate.raw(), 100)));  // ONE rounding
}

std::string PaperBroker::new_order_id() const {
    return std::string(tw() ? "PTW-" : "PPR-") + core::text::ascii_upper(core::crypto::hex_encode(core::crypto::random_bytes(5)));
}

core::Px PaperBroker::fill_round(core::Px p, const std::string& symbol) const {
    return tw() ? market::round_tw_price(p, symbol, core::Round::HalfUp) : feeds::r2(p);
}

BrokerOrderResult PaperBroker::place_order(const BrokerOrderRequest& request) {
    const BrokerOrderRequest req = normalized_atc(request);  // P1-8: OrderType::Atc is ATC too
    const std::string sym = upper(req.symbol.value());
    const core::Shares qty = req.quantity;
    if (!qty.is_positive()) return rejected("委託股數必須為大於 0 的整數");
    TifType tif = req.tif;
    std::optional<core::Px> limit;
    if (req.limit_price) limit = req.limit_price->px();
    if (tw()) {
        if (!market::is_valid_tw_order_qty(qty)) {
            const std::int64_t q = qty.count();
            return rejected("台股單筆委託支援 1~999 股或 1,000 股整數倍；目前 " + fmt_qty(qty) + " 股請分兩筆送出（先 " +
                            core::format_grouped(q / 1000 * 1000) + " 股，再 " + core::format_grouped(q % 1000) + " 股）");
        }
        if (tif == TifType::Day) tif = TifType::Rod;
        if (tif == TifType::Atc) return rejected("台股不支援 ATC（收盤價）委託，請使用 ROD / IOC / FOK");
        if (qty.count() < 1000) {
            if (req.order_type == core::OrderType::Mkt) return rejected("台股盤中零股（1~999 股）僅支援限價單 LMT，請改用限價單");
            if (tif != TifType::Rod) return rejected("台股盤中零股（1~999 股）僅支援當日有效 ROD");
        }
        if (req.order_type == core::OrderType::Lmt && limit && limit->is_positive()) {
            limit = market::round_tw_price(*limit, sym, req.action == core::Action::Buy ? core::Round::Floor : core::Round::Ceil);
        }
    }
    const feeds::Quote q = priced_quote(sym);
    const std::string oid = new_order_id();
    const std::int64_t now = clock_.now_utc_ms();
    if (req.order_type != core::OrderType::Mkt) {
        if (!limit || !limit->is_positive()) return rejected("限價單必須指定大於 0 的限價");
        const auto cal = calendar_.snapshot();
        const auto sess = market::market_session(opt_.market, now, *cal);
        const std::string eff_date = market::target_trading_date_for_session(sess, opt_.market);
        const bool marketable = tif != TifType::Atc &&
                                (req.action == core::Action::Buy ? *limit >= q.price : *limit <= q.price);
        if (!marketable) {
            if (tw() && (tif == TifType::Ioc || tif == TifType::Fok)) {
                return rejected("台股模擬盤 " + std::string(tif_str(tif)) + " 限價單未達立即成交條件已自動取消（委託 " + ccy() +
                                fmt_money2(*limit) + "，現價 " + ccy() + fmt_money2(q.price) + "）");
            }
            BrokerOrderResult r;  // everything that can throw (overflow) runs BEFORE the order is stored (P2-15)
            r.broker_order_id = oid;
            r.status = OrderOutcome::Submitted;
            r.notional = core::round_to(core::notional(*limit, qty), 2, core::Round::HalfEven);
            r.fee = calc_fee(req.action, qty, *limit, sym);
            r.message = std::string("模擬盤已掛出") + (tif == TifType::Atc ? "收盤(ATC)" : "當日") + "限價單 " +
                        std::string(action_str(req.action)) + " " + fmt_qty(qty) + " 股 " + sym + " @ " + ccy() +
                        fmt_money2(*limit) + "（現價 " + ccy() + fmt_money2(q.price) + "，待撮合成交）";
            BrokerOrderRequest stored = req;
            stored.symbol = core::Symbol(sym);
            stored.tif = tif;
            const std::lock_guard<std::mutex> lock(mutex_);
            resting_[oid] = Resting{stored, *limit, tif, eff_date};
            return r;
        }
    }
    const core::Px fill = fill_round(q.price, sym);  // MKT and marketable LMT fill AT THE QUOTE
    BrokerOrderResult r;
    r.broker_order_id = oid;
    r.status = OrderOutcome::Filled;
    r.fill_price = fill;
    r.notional = core::round_to(core::notional(fill, qty), 2, core::Round::HalfEven);
    r.fee = calc_fee(req.action, qty, fill, sym);
    r.message = "模擬盤成交 " + std::string(action_str(req.action)) + " " + fmt_qty(qty) + " 股 " + sym + " @ " + ccy() +
                fmt_money2(fill);
    return r;
}

std::optional<BrokerTradeStatus> PaperBroker::get_order_status(const std::string& id) {
    Resting rest;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (const auto cit = cancelled_.find(id); cit != cancelled_.end()) {
            BrokerTradeStatus st;
            st.broker_order_id = id;
            st.status = TradeStatus::Cancelled;
            st.message = "模擬盤已撤銷委託單";
            if (cit->second) {
                st.symbol = cit->second->req.symbol.value();
                st.action = cit->second->req.action;
                st.has_action = true;
                st.order_qty = cit->second->req.quantity;
                st.limit_price = cit->second->limit;
                st.trade_date_ymd = cit->second->date;
            }
            return st;
        }
        const auto it = resting_.find(id);
        if (it == resting_.end()) return std::nullopt;
        rest = it->second;
    }
    BrokerTradeStatus st;
    st.broker_order_id = id;
    st.symbol = rest.req.symbol.value();
    st.action = rest.req.action;
    st.has_action = true;
    st.order_qty = rest.req.quantity;
    st.limit_price = rest.limit;
    st.trade_date_ymd = rest.date;
    const auto cal = calendar_.snapshot();
    const auto sess = market::market_session(opt_.market, clock_.now_utc_ms(), *cal);
    // P2-15: the lock was released while the quote was read - a concurrent cancel (or another status poll) may have
    // settled the order meanwhile.  Only the caller that removes the resting entry reports the transition.
    const auto settle = [this, &id, &rest](bool to_cancelled) -> std::optional<TradeStatus> {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (cancelled_.count(id) != 0) return TradeStatus::Cancelled;   // cancel won: never a fill after a cancel
        if (resting_.erase(id) == 0) return std::nullopt;                // already reported by another caller
        if (to_cancelled) cancelled_[id] = rest;
        return to_cancelled ? TradeStatus::Cancelled : TradeStatus::Filled;
    };
    const auto cancelled_status = [&id, &rest]() {
        BrokerTradeStatus c;
        c.broker_order_id = id;
        c.symbol = rest.req.symbol.value();
        c.action = rest.req.action;
        c.has_action = true;
        c.order_qty = rest.req.quantity;
        c.limit_price = rest.limit;
        c.trade_date_ymd = rest.date;
        c.status = TradeStatus::Cancelled;
        c.message = "模擬盤已撤銷委託單";
        return c;
    };
    if (!rest.date.empty() && sess.et_date_str > rest.date) {
        const auto outcome = settle(true);
        if (!outcome) return std::nullopt;
        st.status = TradeStatus::Cancelled;
        st.message = "模擬盤 " + std::string(tif_str(rest.tif)) + " 限價單已跨日收盤自動過期";
        return st;
    }
    if (rest.tif == TifType::Atc) {
        const bool after_close = sess.session == core::SessionCode::AfterHours ||
                                 sess.session == core::SessionCode::SettlementPause;
        const bool rolled = (sess.session == core::SessionCode::Overnight23h || sess.session == core::SessionCode::Weekend) &&
                            market::target_trading_date_for_session(sess, opt_.market) > rest.date;
        if (rest.date.empty() || sess.et_date_str != rest.date || !(after_close || rolled)) {
            st.status = TradeStatus::Submitted;
            st.message = "模擬盤 ATC 收盤限價單等待美東 " + (rest.date.empty() ? sess.et_date_str : rest.date) + " 收盤撮合中";
            return st;
        }
    }
    const feeds::Quote q = priced_quote(upper(st.symbol));
    const bool touched = rest.req.action == core::Action::Buy ? q.price <= rest.limit : q.price >= rest.limit;
    if (!touched) {
        st.status = TradeStatus::Submitted;
        st.message = "模擬盤限價掛單等待觸價中";
        return st;
    }
    const core::Px fill = feeds::r2(rest.req.action == core::Action::Buy ? core::min_of(q.price, rest.limit)
                                                                          : core::max_of(q.price, rest.limit));
    const auto outcome = settle(false);
    if (!outcome) return std::nullopt;
    if (*outcome == TradeStatus::Cancelled) return cancelled_status();
    st.status = TradeStatus::Filled;
    st.filled_qty = rest.req.quantity;
    st.deals_qty = rest.req.quantity;
    st.avg_fill_price = fill;
    st.message = "模擬盤限價單觸價成交 @ " + ccy() +
                 core::format_scaled_fixed(fill.raw(), core::Px::kDecimals, 2, core::Round::HalfEven);
    return st;
}

std::pair<bool, std::string> PaperBroker::cancel_order(const std::string& id) {
    const std::lock_guard<std::mutex> lock(mutex_);
    std::optional<Resting> meta;
    if (const auto it = resting_.find(id); it != resting_.end()) {
        meta = it->second;
        resting_.erase(it);
    }
    cancelled_[id] = std::move(meta);
    return {true, "模擬盤已撤銷限價單 " + id + "，釋放圈存資金"};
}

BrokerCancelOutcome PaperBroker::cancel_order_checked(const std::string& id, const CancelTargetHint& hint,
                                                       bool /*force_through_price_conflict*/) {
    // Paper fills are all-or-nothing and have no broker price dispute to resolve.
    return IBroker::cancel_order_checked(id, hint, false);
}

void PaperBroker::restore_resting_order(const std::string& id, const BrokerOrderRequest& req, const std::string& date) {
    if (id.empty() || !req.limit_price) return;
    const std::lock_guard<std::mutex> lock(mutex_);
    if (cancelled_.count(id) != 0) return;
    resting_.emplace(id, Resting{req, req.limit_price->px(), req.tif, date});
}

std::size_t PaperBroker::resting_count() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return resting_.size();
}

void PaperBroker::reset_sandbox() {
    const std::lock_guard<std::mutex> lock(mutex_);
    resting_.clear();
    cancelled_.clear();
}

}  // namespace gt::broker
