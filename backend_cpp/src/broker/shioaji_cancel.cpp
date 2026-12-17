// Preserve the strongest cancellation evidence across transport replies and fresh order lookups.
#include "broker/shioaji_trade_batch.hpp"
#include "broker/cancel_eligibility.hpp"

namespace gt::broker {

namespace {
// A legacy four-place official average can be compared exactly by widening it, never by rounding its peer.
std::optional<core::Ratio> official_average(const BrokerTradeStatus& row) {
    if (row.avg_price_is_fallback) return std::nullopt;
    if (row.exact_avg_fill_price) return row.exact_avg_fill_price;
    if (!row.avg_fill_price) return std::nullopt;
    const auto scaled = core::mul_div(row.avg_fill_price->raw(), core::Ratio::kScale, core::Px::kScale, core::Round::HalfEven);
    if (!scaled) return std::nullopt;
    return core::Ratio::from_raw(*scaled);
}
}  // namespace

bool fill_prices_conflict(const BrokerTradeStatus& a, const BrokerTradeStatus& b) {
    if (a.filled_qty != b.filled_qty || a.exact_filled_qty != b.exact_filled_qty ||
        (!a.filled_qty.is_positive() && !a.has_fractional_fill)) return false;
    // Compare observations only. A checked cancellation separately accumulates every conflict in observe().
    if (a.avg_price_is_fallback || b.avg_price_is_fallback) return false;
    const auto pa = a.raw_avg_fill_price ? a.raw_avg_fill_price : official_average(a);
    const auto pb = b.raw_avg_fill_price ? b.raw_avg_fill_price : official_average(b);
    if (!pa || !pb) return a.avg_fill_price && b.avg_fill_price && a.avg_fill_price != b.avg_fill_price;
    // Only complete US executions can explain the SDK's six-place rounding.
    const bool sdk_rounding = (!a.sdk_deal_avg && b.sdk_deal_avg == pa) || (!b.sdk_deal_avg && a.sdk_deal_avg == pb);
    if (pa != pb && !sdk_rounding) return true;
    if (a.exact_cum_gross && b.exact_cum_gross && a.exact_cum_gross != b.exact_cum_gross) return true;
    if (a.exact_cum_value && b.exact_cum_value && a.exact_cum_value != b.exact_cum_value) return true;
    if (a.exact_cum_value && b.exact_cum_value && a.deal_min_price && b.deal_min_price &&
        (a.deal_min_price != b.deal_min_price || a.deal_max_price != b.deal_max_price)) return true;
    if (a.deals.empty() || b.deals.empty()) return false;
    // A matching average can still conceal a changed execution. Only match individual fills by sequence.
    std::map<std::string_view, const BrokerDeal*> by_seq;
    for (const auto& d : a.deals) if (!d.seq.empty()) by_seq.emplace(d.seq, &d);
    for (const auto& d : b.deals) {
        const auto it = by_seq.find(d.seq);
        if (it != by_seq.end() && it->second->exact_qty == d.exact_qty && it->second->exact_price != d.exact_price)
            return true;
    }
    return false;
}

void quarantine_price_conflict(BrokerTradeStatus& st) {
    // Two individually valid polls can disagree. Preserve the new price and any independent deal flags.
    st.no_open_remainder |= st.status == TradeStatus::Filled || st.status == TradeStatus::Cancelled ||
                            st.status == TradeStatus::Rejected;
    st.price_conflict = st.unproven_working = true;
    st.price_corroborated = false;
    st.status = TradeStatus::Unknown;
    st.message = "券商回報相同成交股數但成交價格不一致，已保留圈存，系統會自動重新核對。";
}

namespace {
void observe(BrokerCancelOutcome& out, const BrokerTradeStatus& row, bool waived_price = false) {
    const bool preflight = !out.sent_or_unknown();
    out.price_conflict |= row.price_conflict;
    out.evidence_conflict |= row.identity_conflict || row.deal_conflict || row.deal_data_anomaly ||
                             row.cancel_evidence_conflict || row.status_detail == kPartialWithoutFill ||
                             (!waived_price && row.price_conflict && (!preflight || row.unverified_cancel));
    if (row.identity_conflict) return;
    const auto& prev = out.observed_trade;
    const auto qty = row.filled_qty;
    if (prev && ((!prev->symbol.empty() && !row.symbol.empty() && prev->symbol != row.symbol) ||
                 (prev->has_action && row.has_action && prev->action != row.action) ||
                 (prev->order_qty.is_positive() && row.order_qty.is_positive() && prev->order_qty != row.order_qty) ||
                 (prev->order_type && row.order_type && prev->order_type != row.order_type) ||
                 (prev->tif && row.tif && prev->tif != row.tif) ||
                 (!prev->trade_date_ymd.empty() && !row.trade_date_ymd.empty() && prev->trade_date_ymd != row.trade_date_ymd))) {
        out.evidence_conflict = true;
        return;
    }
    // The parser has already excluded untrusted executions from the cumulative floor.
    const auto current = row.exact_filled_qty ? *row.exact_filled_qty : core::Ratio::from_units(qty.count());
    const auto previous = out.observed_exact_qty.value_or(core::Ratio{});
    if (current < previous) {
        out.evidence_conflict = true;
        return;
    }
    const auto price = row.avg_price_is_fallback ? std::nullopt : row.avg_fill_price;
    const auto exact_price = official_average(row);
    bool corroborated = row.price_corroborated;
    if (prev && current == previous && fill_prices_conflict(*prev, row)) {
        out.price_conflict = true;
        if (!waived_price && (!preflight || prev->unverified_cancel || row.unverified_cancel)) {
            out.evidence_conflict = true;
            return;
        }
        // Preserve the candidate for ledger comparison. A waiver never clears the price lock.
    } else if (prev && current == previous) {
        // The first poll after a waiver may mask the same terminal quantity as
        // Unknown for price corroboration. Preserve the actual cancellation receipt.
        if (waived_price && prev->status == TradeStatus::Cancelled && !prev->unverified_cancel &&
            row.price_conflict && row.no_open_remainder && !row.unverified_cancel) return;
        if (prev->price_corroborated && row.raw_avg_fill_price && same_dated_order(*prev, row))
            corroborated = true;
        // A newly visible unpriced execution invalidates aggregate-only evidence at this quantity, in either
        // observation order. A complete execution sum can still resolve it within the same cancellation.
        if (prev->unpriced_deals_present && !row.exact_cum_value) return;
        if ((!row.unpriced_deals_present || prev->exact_cum_value) &&
            ((!exact_price && out.observed_exact_avg_price) || (!prev->deals.empty() && row.deals.empty()))) return;
    }
    out.observed_deal_qty = qty;
    out.observed_exact_qty = current;
    out.has_fractional_observed = current.raw() % core::Ratio::kScale != 0;
    out.observed_avg_price = price;
    out.observed_exact_avg_price = exact_price;
    out.observed_trade = row;
    out.observed_trade->price_corroborated = corroborated;
    if (preflight && out.price_conflict && !out.evidence_conflict) quarantine_price_conflict(*out.observed_trade);
}

BrokerCancelOutcome finish(BrokerCancelOutcome& out, bool ok, std::string message) {
    if (out.evidence_conflict) {
        if (out.observed_trade && out.sent_or_unknown()) {
            out.observed_trade->status = TradeStatus::Unknown;
            out.observed_trade->cancel_evidence_conflict = true;
            out.observed_trade->unverified_cancel = true;
            if (out.price_conflict) {
                // Inconsistent executions within a cancellation still invalidate the combined evidence.
                out.observed_trade->deal_conflict = true;
                quarantine_price_conflict(*out.observed_trade);
            }
        }
        ok = false;
        message = !out.sent_or_unknown() ? "撤單前券商回報矛盾，尚未送出撤單，請核對成交明細。"
                : out.price_conflict ? "撤單期間券商回報的成交價格不一致，已保留圈存。請核對券商成交明細。"
                                     : "撤單後成交或撤銷數量矛盾，已保留成交證據待核對";
    } else if (out.price_conflict && !out.sent_or_unknown()) {
        ok = false;
        message = "撤單前成交價格有變動，尚未送出撤單，待重新確認。";
    }
    out.ok = ok;
    out.message = std::move(message);
    return std::move(out);
}
}  // namespace

void ShioajiBrokerBase::observe_cancel_wire(BrokerCancelOutcome& out, const FeedJson& w, const std::string& id,
                                             const CancelTargetHint& hint, bool waived_price) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    const bool tw = account_kind() != "us";
    const auto& trade = field(w, "trade");
    const auto& order = field(trade, "order");
    const auto& acct = field(order, "account");
    const auto& status = field(trade, "status");
    const bool wire_price = field(w, "price_conflict") == true || field(status, "price_conflict") == true;
    out.price_conflict |= wire_price;
    out.evidence_conflict |= (!waived_price && wire_price && out.sent_or_unknown()) ||
                             field(w, "deal_data_anomaly") == true || field(status, "deal_data_anomaly") == true ||
                             field(w, "cancel_evidence_conflict") == true || field(w, "deal_conflict") == true ||
                             field(status, "cancel_evidence_conflict") == true || field(status, "deal_conflict") == true;
    if (field(w, "identity_conflict") == true || field(status, "identity_conflict") == true) {
        out.evidence_conflict = true;
        return;
    }
    for (const auto* key : {&field(w, "order_id"), &field(order, "id")}) {
        if (!key->is_null() && ShioajiTradeBatch::id_of(*key) != id) {
            out.evidence_conflict = true;
            return;
        }
    }
    if (!acct.is_null() && !owns_order(acct, tw, broker_account_id_, broker_id_)) {
        out.evidence_conflict = true;
        return;
    }
    if (order.is_object() && status.is_object()) {
        try {
            const auto row = parse_trade(w);
            if (row && !row->identity_conflict && trade_matches_hint(*row, hint, tw)) {
                observe(out, *row, waived_price);
                return;
            }
        } catch (const std::exception&) {}
        out.evidence_conflict = true;
        return;
    }
    // Sparse replies can carry just an aggregate or executions. Keep the same precision and validation as sync.
    FeedJson detail = status.is_object() ? status : FeedJson::object();
    if (field(detail, "deals").is_null() && !field(w, "deals").is_null()) detail["deals"] = field(w, "deals");
    if (field(w, "deal_quantity").is_null() && field(status, "deal_quantity").is_null() && field(detail, "deals").is_null()) return;
    const auto mult = tw ? tw_lot_multiplier(wire_str(field(order, "order_lot"))) : 1;
    if (mult == 0) {
        out.evidence_conflict = true;
        return;
    }
    BrokerTradeStatus row;
    row.broker_order_id = id;
    if (hint.quantity > 0) row.order_qty = core::Shares::of(hint.quantity);
    else if (out.observed_trade) row.order_qty = out.observed_trade->order_qty;
    parse_trade_deals_and_status(w, detail, std::nullopt, mult, !tw, "Unknown", row);
    row.unverified_cancel |= out.sent_or_unknown();
    row.status = TradeStatus::Unknown;
    observe(out, row, waived_price);
}

std::pair<bool, std::string> ShioajiBrokerBase::cancel_order(const std::string& id) {
    return cancel_order_with_hint(id, CancelTargetHint{});
}

std::pair<bool, std::string> ShioajiBrokerBase::cancel_order_with_hint(const std::string& id,
                                                                       const CancelTargetHint& hint) {
    auto out = cancel_order_checked(id, hint);
    return {out.ok, std::move(out.message)};
}

BrokerCancelOutcome ShioajiBrokerBase::cancel_order_checked(const std::string& id, const CancelTargetHint& hint,
                                                            bool force_through_price_conflict) {
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!connected_ || session_id_.empty()) return {false, label() + " Shioaji 尚未連線，無法撤單", CancelDispatchState::Unsent};
    }
    BrokerCancelOutcome out;
    out.dispatch = CancelDispatchState::Unsent;
    auto lookup = lookup_order_status_with_hint(id, hint);
    // A caller with a ledger target must see the first cold observation before dispatch.
    // Bare-ID cancellations have no ledger comparison, so recheck the price here instead.
    const bool recheck = lookup.trade && needs_price_poll(*lookup.trade) && hint.quantity <= 0 && hint.symbol.empty() &&
                         hint.action.empty() && hint.order_date.empty() && hint.alt_order_date.empty();
    if (recheck) {
        auto fresh = lookup_order_status_with_hint(id, hint);
        if (!fresh.trade || !same_dated_order(*lookup.trade, *fresh.trade)) {
            observe(out, *lookup.trade);
            return finish(out, false, "撤單前無法再次確認委託，尚未送出撤單。");
        }
        lookup = std::move(fresh);
    }
    const auto& target = lookup.trade;
    const bool matches = target && (force_through_price_conflict || target->price_conflict) &&
        !target->identity_conflict && trade_matches_hint(*target, hint, account_kind() != "us");
    // Only waive price corroboration for a positively identified, still open remainder.
    // Keep the disputed execution evidence for the caller, including after dispatch.
    const bool waive_price = force_through_price_conflict && matches &&
        lookup.reason == OrderLookupReason::Found && can_waive_cancel_price_check(*target);
    if (matches && target->price_conflict && !waive_price) {
        observe(out, *lookup.trade);
        // This is a preflight price dispute. No cancellation was sent or needs verification.
        out.message = lookup.trade->message;
        return out;
    }
    if (lookup.reason == OrderLookupReason::IdentityConflict || lookup.reason == OrderLookupReason::HintMismatch)
        return {false, "券商回報不完整或委託特徵不符，無法唯一確認撤單目標，已停止盲目撤單", CancelDispatchState::Unsent};
    if (const auto& cur = lookup.trade) {
        observe(out, *cur);
        if (cur->unverified_cancel || cur->cancel_evidence_conflict)
            return finish(out, false, "委託 " + id + " 已有撤單狀態待確認");
        if (cur->status == TradeStatus::Filled || (cur->order_qty.is_positive() && cur->filled_qty >= cur->order_qty))
            return finish(out, false, "委託 " + id + " 已全部成交，無法撤單");
        if (cur->status == TradeStatus::Cancelled || cur->status == TradeStatus::Rejected) {
            const std::lock_guard<std::recursive_mutex> lock(mutex_); active_ids_.erase(id);
            return finish(out, true, label() + "委託 " + id + " 已處於撤單／拒單終態");
        }
        if (!waive_price && (needs_price_poll(*cur) || (recheck && !cur->price_corroborated)))
            return finish(out, false, "撤單前首次查得部分成交，尚未送出撤單，待重新確認成交價。");
    } else {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (omitted_trade_prices_.contains(id))
            return finish(out, false, "撤單前未查得先前有成交的委託，尚未送出撤單，待重新確認。");
        if (lookup.reason == OrderLookupReason::OfflineUnavailable &&
            (cached_trades_by_id_.count(id) != 0 || ambiguous_trade_ids_.count(id) != 0))
            return {false, "券商同號委託與預期的標的、方向、股數或交易日不符，已停止盲目撤單", CancelDispatchState::Unsent};
    }
    FeedJson p;
    {
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        trades_dirty_ = true; p = session_params(); p["order_id"] = id; p["account"] = account_kind();
        if (!hint.symbol.empty()) p["symbol"] = hint.symbol;
        if (!hint.action.empty()) p["action"] = hint.action;
        if (hint.quantity > 0) p["quantity"] = hint.quantity;
        if (!hint.order_date.empty()) p["order_date"] = hint.order_date;
        if (!hint.alt_order_date.empty()) p["alt_order_date"] = hint.alt_order_date;
        p["timeout_ms"] = 22'000; p["max_queue_ms"] = 12'000;
    }
    // A forced cold poll with no dispute still has to detect a new post-dispatch price conflict.
    const bool waived_price = waive_price && out.price_conflict;
    if (waived_price) p["waive_preflight_price"] = true;
    out.dispatch = CancelDispatchState::Unknown;
    auto r = rpc("order.cancel", std::move(p), kRpcCancelTimeoutMs);
    const auto observe_reply = [&](const FeedJson& reply) {
        const auto& before = field(reply, "cancel_evidence");
        if (before.is_object()) observe_cancel_wire(out, before, id, hint, waived_price);
        observe_cancel_wire(out, reply, id, hint, waived_price);
    };
    if (!r) {
        const FeedJson& dispatched = field(r.error().data, "cancel_dispatched");
        const auto dst = dispatched.is_boolean() ? (dispatched.get<bool>() ? CancelDispatchState::Dispatched : CancelDispatchState::Unsent)
                       : r.error().outcome_unknown() ? CancelDispatchState::Unknown : CancelDispatchState::Unsent;
        out.dispatch = dst;
        const auto& evidence = field(r.error().data, "cancel_evidence");
        if (evidence.is_object()) observe_reply(evidence);
        const bool unsent = dst == CancelDispatchState::Unsent;
        const FeedJson& amb = field(r.error().data, "ambiguous");
        if (amb.is_boolean() && amb.get<bool>())
            return finish(out, false, "券商回傳多筆同號委託或委託特徵不符，無法唯一確認撤單目標，請核對交易日期、標的與股數");
        if (r.error().code == -32021 && !r.error().outcome_unknown()) return finish(out, false, "找不到" + label() + "委託單 " + id);
        if (!unsent) return finish(out, false, label() + "撤單結果不明（待自動對帳確認）：" + r.error().message);
        return finish(out, false, label() + "撤單失敗：" + r.error().message);
    }
    const FeedJson& cd = field(*r, "cancel_dispatched");
    const bool invalid_dispatch = r->contains("cancel_dispatched") && !cd.is_boolean();
    const auto dst = invalid_dispatch ? CancelDispatchState::Unknown :
                     cd == false ? CancelDispatchState::Unsent : CancelDispatchState::Dispatched;
    out.dispatch = dst;
    observe_reply(*r);
    if (invalid_dispatch)
        return finish(out, false, label() + "撤單送出狀態不明，待自動對帳確認");
    const auto [resp_ok, resp_msg] = inspect_cancel_response(*r);
    const FeedJson& cv = field(*r, "cancel_verified");
    const bool explicit_unverified = (cv == false && out.sent_or_unknown()) || field(*r, "unverified_cancel") == true ||
        field(field(field(*r, "trade"), "status"), "unverified_cancel") == true;
    { const std::lock_guard<std::recursive_mutex> lock(mutex_); trades_dirty_ = true; }
    if (const auto after = get_order_status_with_hint(id, hint)) {
        observe(out, *after, waived_price);
        if (out.evidence_conflict || after->unverified_cancel)
            return finish(out, false, label() + "撤單後狀態待核對");
        if (after->status == TradeStatus::Filled) return finish(out, false, "撤單瞬間委託 " + id + " 已成交，將改以成交入帳");
        if (after->status == TradeStatus::Cancelled) {
            const std::lock_guard<std::recursive_mutex> lock(mutex_); active_ids_.erase(id);
            return finish(out, true, label() + "已確認撤銷委託單 " + id);
        }
        if (after->status == TradeStatus::Rejected) {
            const std::lock_guard<std::recursive_mutex> lock(mutex_); active_ids_.erase(id);
            return finish(out, false, label() + "委託單 " + id + " 狀態為拒單（非撤單確認）");
        }
    }
    if (explicit_unverified && out.observed_trade && out.observed_trade->status != TradeStatus::Filled) {
        out.observed_trade->unverified_cancel = true;
        out.observed_trade->status = TradeStatus::Unknown;
    }
    if (resp_ok == false) return finish(out, false, label() + "撤單遭拒：" + (resp_msg.empty() ? std::string("券商回報撤單失敗") : resp_msg));
    if (dst == CancelDispatchState::Unsent && cv == true)
        return finish(out, true, label() + "委託 " + id + " 已處於撤單終態");
    if (explicit_unverified || dst == CancelDispatchState::Unsent) {
        return finish(out, false, dst == CancelDispatchState::Unsent
                           ? ("尚未向" + label() + "送出撤單請求 " + id + "（目標委託狀態待確認，已維持待核對）")
                           : ("已向" + label() + "送出撤單請求 " + id + "（尚未獲交易所確認，維持撤單中待自動對帳）"));
    }
    return finish(out, true, "已向" + label() + "送出撤單請求 " + id + "（等待交易所確認撤銷）");
}

}  // namespace gt::broker
