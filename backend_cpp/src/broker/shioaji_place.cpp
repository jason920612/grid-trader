// Shared TW / US acknowledgement checks. Nothing economic escapes before ownership is proven.
#include "broker/shioaji_trade_batch.hpp"
#include "broker/shioaji_tw.hpp"
#include "core/civil_time.hpp"

#include <algorithm>

namespace gt::broker {
namespace {
std::string status_token(const FeedJson& value) {
    if (!value.is_string()) return {};
    auto s = core::text::ascii_lower(core::text::py_strip(wire_str(value)));
    if (s.starts_with("status.") || s.starts_with("orderstatus.")) s.erase(0, s.find('.') + 1);
    return s;
}

bool rejection(const std::string& token) { return token == "failed" || token == "rejected"; }

// For undated dispatches the clock scopes a mismatch check only. It never supplies a trade date or proves ownership.
std::string terms_day(const std::string& day, bool tw, std::int64_t now) {
    if (!day.empty()) return day;
    return core::to_iso(tw ? core::to_taipei(now).local.date : core::to_new_york(now).local.date);
}

bool valid_header(const FeedJson& w, const FeedJson& status) {
    const auto inner = status_token(field(status, "status"));
    const auto outer = field(w, "status").is_null() ? inner : status_token(field(w, "status"));
    const auto valid = [](const std::string& token) {
        return rejection(token) || token == "submitted" || token == "presubmitted" || token == "pre_submitted" ||
               token == "pending_submit" || token == "pendingsubmit" || token == "inactive" || token == "filled" ||
               token == "partfilled" || token == "part_filled" || token == "partiallyfilled" ||
               token == "cancelled" || token == "canceled" || token == "expired" || token == "unknown";
    };
    if (!valid(inner) || !valid(outer)) return false;
    if (inner != outer && !(outer == "submitted" &&
        (inner == "pendingsubmit" || inner == "pending_submit" || inner == "inactive"))) return false;
    const auto& raw = field(status, "raw_status");
    if (!raw.is_null() && (status_token(raw).empty() || rejection(status_token(raw)) != rejection(inner))) return false;
    return inner != "unknown" || field(w, "unverified_cancel") == true || field(status, "unverified_cancel") == true;
}
}  // namespace

bool read_order_terms(const FeedJson& order, bool tw, BrokerTradeStatus& row) {
    // Shioaji uses price_type for LMT/MKT. Legacy order_type can carry a TIF instead.
    for (const std::string_view key : {"price_type", "time_in_force", "tif", "order_type"}) {
        const auto& value = field(order, key.data());
        if (value.is_null()) continue;
        if (!value.is_string()) return false;
        auto token = core::text::ascii_upper(core::text::py_strip(wire_str(value)));
        if (token.empty()) continue;
        if (token.starts_with("STOCKPRICETYPE.") || token.starts_with("PRICETYPE.") ||
            token.starts_with("ORDERTYPE.") || token.starts_with("TIMEINFORCE.") || token.starts_with("TIF."))
            token.erase(0, token.find('.') + 1);
        if (const auto kind = storage::enum_from<storage::OrderKind>(token)) {
            if (key == "time_in_force" || key == "tif" || (row.order_type && row.order_type != kind)) return false;
            row.order_type = kind;
        } else {
            const auto tif = storage::enum_from<TifType>(token);
            if (!tif || key == "price_type") return false;
            const auto normalized = market_tif(*tif, tw);
            if (row.tif && row.tif != normalized) return false;
            row.tif = normalized;
        }
    }
    if (row.tif == TifType::Atc) {
        if (tw || row.order_type == storage::OrderKind::Mkt) return false;
        row.order_type = storage::OrderKind::Lmt;
    }
    return true;
}

bool uncertain_place_evidence(const FeedJson& w) {
    const auto& trade = field(w, "trade");
    const auto& status = field(trade, "status");
    const auto& order = field(trade, "order");
    const auto& code = field(field(trade, "contract"), "code");
    const auto qty = strict_exact_qty_ratio(field(order, "quantity"));
    const auto action = order_action_token(order);
    if (!trade.is_object() || !order.is_object() || !status.is_object() || !valid_header(w, status) ||
        !code.is_string() || core::text::py_strip(wire_str(code)).empty() || !qty || !qty->is_positive() ||
        qty->raw() % core::Ratio::kScale != 0 ||
        (action != "BUY" && action != "SELL" && action != "B" && action != "S") ||
        (!field(order, "account").is_null() && !field(order, "account").is_object())) return true;
    for (const auto* id : {&field(w, "order_id"), &field(order, "id")}) {
        if (!id->is_null() && !id->is_string() && (!id->is_number_integer() || !wire_int(*id))) return true;
    }
    const bool closing = rejection(status_token(field(status, "status")));
    for (const FeedJson* source : {&status, &order, &trade, &w}) {
        for (const char* flag : {"malformed_deals", "invalid_numeric_fields", "identity_conflict",
                                 "deal_conflict", "deal_data_anomaly", "price_conflict", "cancel_evidence_conflict"}) {
            if (!field(*source, flag).is_null() && field(*source, flag) != false) return true;
        }
        if (closing && field(*source, "unverified_cancel") == true) return true;
        for (const char* key : {"deal_quantity", "cancel_quantity", "order_quantity"}) {
            const auto& value = field(*source, key);
            if (value.is_null()) continue;
            const auto n = strict_exact_qty_ratio(value);
            if (!n || *n > *qty || (closing && std::string_view(key) == "deal_quantity" && n->is_positive())) return true;
        }
        for (const char* key : {"price", "avg_price"}) {
            const auto& value = field(*source, key);
            if (!value.is_null()) {
                const auto px = wire_ratio(value);
                if (!px || px->raw() < 0) return true;
            }
        }
        const auto& deals = field(*source, "deals");
        if (deals.is_null()) continue;
        if (!deals.is_array() || (closing && !deals.empty())) return true;
        for (const auto& d : deals) {
            const auto q = strict_exact_qty_ratio(field(d, "quantity"));
            const auto& price = field(d, "price");
            const auto px = wire_ratio(price);
            if (!q || !q->is_positive() || field(d, "invalid_numeric_fields") == true ||
                (!price.is_null() && (!px || px->raw() < 0))) return true;
        }
    }
    return false;
}

std::optional<std::string> immediate_place_rejection(const FeedJson& w) {
    const auto& status = field(field(w, "trade"), "status");
    if (!rejection(status_token(field(status, "status"))) || uncertain_place_evidence(w)) return std::nullopt;
    std::string msg(core::text::py_strip(wire_str(field(status, "msg"))));
    if (msg.empty()) msg = std::string(core::text::py_strip(wire_str(field(w, "msg"))));
    return msg.empty() ? std::string("Failed") : msg;
}

void ShioajiBrokerBase::retire_sim_terminals_locked() {
    if (!creds_.simulation) return;
    const auto current = gen_.load();
    std::erase_if(submitted_terms_, [this, current](const auto& entry) {
        const auto& terms = entry.second;
        const auto& id = entry.first.second;
        if (!terms.undated || terms.generation == current || active_ids_.contains(id) || ambiguous_trade_ids_.contains(id))
            return false;
        // A verified refusal can precede the very first sync. Uncertain acknowledgements never qualify.
        if (terms.confirmed_terminal) return true;
        const auto it = cached_trades_by_id_.find(id);
        if (it == cached_trades_by_id_.end() || it->second.size() != 1) return false;
        const auto& row = it->second.front();
        return row.trade_date_ymd.empty() && is_terminal(row.status) && terms.agrees(row);
    });
}

void ShioajiBrokerBase::check_submitted_terms(BrokerTradeStatus& row) const {
    if (row.identity_conflict || submitted_terms_.empty()) return;
    const auto day = terms_day(row.trade_date_ymd, account_kind() != "us", deps_.clock.now_utc_ms());
    const auto it = submitted_terms_.find({day, row.broker_order_id});
    if (it == submitted_terms_.end() || it->second.agrees(row)) return;
    row.identity_conflict = row.unverified_cancel = true;
    row.status = TradeStatus::Unknown;
    row.message = "券商回報與送出委託的條件不符，已保留圈存並重新查詢";
}

BrokerOrderResult ShioajiBrokerBase::validate_place_reply(const FeedJson& w, const BrokerOrderRequest& req,
                                                          const std::string& symbol, core::Money notional,
                                                          std::int64_t mult, std::int64_t gen0, const std::string& sid0) {
    trades_dirty_ = true;
    const bool tw = account_kind() != "us";
    const std::string oid = ShioajiTradeBatch::id_of(field(w, "order_id"));
    BrokerOrderResult result;
    result.broker_order_id = oid;
    const auto uncertain = [&]() {
        if (!oid.empty()) active_ids_.insert(oid);
        result.status = OrderOutcome::Unknown;
        result.notional = notional;
        result.message = label() + "委託回覆無法核實，已保留圈存待券商對帳，請勿重複下單";
        if (result.initial_trade) {
            result.initial_trade->status = TradeStatus::Unknown;
            result.initial_trade->unproven_working = true;
        }
        return std::move(result);
    };
    if (!connected_ || gen_.load() != gen0 || session_id_ != sid0 || ambiguous_trade_ids_.contains(oid)) return uncertain();
    const auto& trade = field(w, "trade");
    const auto& order = field(trade, "order");
    const auto& contract = field(trade, "contract");
    const auto& status = field(trade, "status");
    const auto& acct = field(order, "account");
    const auto echo = ShioajiTradeBatch::id_of(field(order, "id"));
    const bool closing = rejection(status_token(field(status, "status")));
    if ((!closing || !acct.is_null()) && !owns_order(acct, tw, broker_account_id_, broker_id_)) return uncertain();
    if (echo != oid) return uncertain();
    const auto dates = parse_trade_dates(order, status, tw);
    if (dates.conflict) return uncertain();
    const SubmittedTerms expected{symbol, req.action, req.quantity,
        req.order_type == core::OrderType::Mkt ? storage::OrderKind::Mkt : storage::OrderKind::Lmt, market_tif(req.tif, tw),
        gen0, dates.day.empty()};
    SubmittedTerms* recorded = nullptr;
    if (!oid.empty() && !acct.is_null()) {
        // Remember the request even if the echo itself is bad. Never evict same-day or active terms by ID order.
        const auto day = terms_day(dates.day, tw, deps_.clock.now_utc_ms());
        const auto [entry, inserted] = submitted_terms_.try_emplace({day, oid}, expected);
        if (inserted) recorded = &entry->second;
        if (submitted_terms_.size() > 4096) {
            auto it = submitted_terms_.begin();
            while (it != submitted_terms_.end() && it->first.first < day) {
                if (active_ids_.contains(it->first.second)) ++it;
                else it = submitted_terms_.erase(it);
            }
        }
    }
    if (!status.is_object() || !field(contract, "code").is_string() ||
        (tw && tw_lot_multiplier(wire_str(field(order, "order_lot"))) != mult) ||
        wire_int(field(order, "quantity")) != req.quantity.count() / mult) return uncertain();
    // Validate the echo before exposing quantities. A pending or contradictory response can
    // still establish a minimum observed fill, independently of the dispatch outcome.
    for (const auto* source : {&w, &trade, &order, &status}) {
        const auto& conflict = field(*source, "identity_conflict");
        if (!conflict.is_null() && conflict != false) return uncertain();
    }
    if (!tw) {
        for (const auto* source : {&order, &contract}) {
            const auto& currency = field(*source, "currency");
            if (currency.is_null()) continue;
            const auto ccy = core::text::ascii_upper(core::text::py_strip(wire_str(currency)));
            if (!currency.is_string() || (!ccy.empty() && ccy != "USD")) return uncertain();
        }
    }
    std::optional<BrokerTradeStatus> row;
    if (!oid.empty()) {
        try { row = parse_trade(w); }
        catch (const std::exception&) { return uncertain(); }
    } else {
        // A pending reply or refusal can precede allocation of an order number. Never synthesize one.
        const auto action = order_action_token(order);
        const auto code = wire_str(field(contract, "code"));
        auto& snapshot = row.emplace();
        snapshot.symbol = tw ? ShioajiTWBroker::normalize_code(code) : core::text::ascii_upper(core::text::py_strip(code));
        snapshot.has_action = action == "BUY" || action == "B" || action == "SELL" || action == "S";
        snapshot.action = action == "BUY" || action == "B" ? core::Action::Buy : core::Action::Sell;
        snapshot.order_qty = req.quantity;
        populate_trade_meta(order, status, snapshot, tw);
        const auto price = wire_px(field(order, "price"));
        if (price && price->is_positive()) snapshot.limit_price = price;
        parse_trade_deals_and_status(w, status, price, mult, !tw, wire_str(field(status, "status")), snapshot);
    }
    if (!row || row->identity_conflict || !expected.agrees(*row)) return uncertain();
    result.initial_trade = std::move(row);
    const auto& initial = *result.initial_trade;
    if (initial.deal_conflict || uncertain_place_evidence(w)) return uncertain();
    const bool has_fill = initial.filled_qty.is_positive() || initial.deals_qty.is_positive() || initial.has_fractional_fill;
    if (closing) {
        if (has_fill || initial.unverified_cancel || initial.status != TradeStatus::Rejected) return uncertain();
        const auto reason = immediate_place_rejection(w);
        if (!reason) return uncertain();
        if (recorded) recorded->confirmed_terminal = true;
        result.status = OrderOutcome::Rejected;
        result.message = (tw ? "永豐台股立即拒單：" : "永豐複委託立即拒單：") + *reason;
        return result;
    }
    if (oid.empty() || initial.status == TradeStatus::Rejected) return uncertain();
    const bool pending = initial.status_detail == kInactivePending || initial.status_detail == kPendingSubmit;
    if (initial.status == TradeStatus::Unknown && !pending && !initial.unverified_cancel) return uncertain();
    const bool dated = !initial.trade_date_ymd.empty();
    const bool economic = has_fill || initial.status == TradeStatus::Filled || initial.status == TradeStatus::PartiallyFilled ||
                          initial.status == TradeStatus::Cancelled || initial.unverified_cancel;
    if (economic && (!dated || pending)) return uncertain();
    // A synchronous execution can be the only observation before a revised price arrives on sync.
    if (dated && initial.raw_avg_fill_price) {
        auto& previous = cached_trades_by_id_[oid];
        const auto same_day = [&](const BrokerTradeStatus& other) {
            return other.trade_date_ymd.empty() || other.trade_date_ymd == initial.trade_date_ymd;
        };
        if (std::none_of(previous.begin(), previous.end(), same_day)) previous.push_back(initial);
    }
    active_ids_.insert(oid);
    result.status = OrderOutcome::Submitted;
    result.notional = notional;
    return result;
}
}  // namespace gt::broker
