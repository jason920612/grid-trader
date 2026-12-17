#include "engine/spot_receipt.hpp"
#include "engine/manual_orders.hpp"
#include "storage/codec_comp.hpp"
#include "storage/idempotency.hpp"

#include <algorithm>

namespace gt::engine {
namespace {

using core::OrderStatus;

bool sent(OrderStatus s) {
    return s == OrderStatus::Filled || s == OrderStatus::Submitted || s == OrderStatus::PartiallyFilled ||
           s == OrderStatus::CancelPending;
}

}  // namespace

Json execution_receipt(EngineContext* ctx, const std::vector<storage::OrderRecord>& legs, Shares requested,
                       const Json& blocked, bool force_summary) {
    std::int64_t uncertain = 0;
    Json orders = Json::array();
    bool any_s = false, any_u = false, all_f = !legs.empty(), estimate_unavailable = false;
    std::int64_t sent_q = 0, filled_q = 0;
    std::int64_t canceled = 0, rejected = 0, blocked_qty = 0, attempted = 0;
    for (const auto& b : blocked) blocked_qty += b.value("quantity", std::int64_t{});
    for (const auto& o : legs) {
        orders.push_back(order_json(o));
        if (!core::is_terminal(o.status) && remaining(o).is_positive() &&
            !o.limit_price.is_positive() && !o.fill_price.value_or(Px{}).is_positive()) estimate_unavailable = true;
        attempted += o.quantity.count();
        if (o.status == OrderStatus::Rejected || (o.status == OrderStatus::Cancelled && o.reject_category))
            rejected += remaining(o).count();
        else if (o.status == OrderStatus::Cancelled || o.status == OrderStatus::Expired) canceled += remaining(o).count();
        any_s = any_s || o.status == OrderStatus::Submitted || o.status == OrderStatus::PartiallyFilled ||
                o.status == OrderStatus::CancelPending;
        if (o.status == OrderStatus::Unknown || o.status == OrderStatus::NeedsReview || o.status == OrderStatus::PendingSubmit) {
            any_u = true;
            uncertain += remaining(o).count();
        }
        all_f = all_f && o.status == OrderStatus::Filled;
        if (sent(o.status)) {
            sent_q += o.quantity.count();
        } else if (o.filled_quantity.is_positive()) {
            // P2-06: TW IOC/FOK partial fill + immediate auto-cancel executed `filled_quantity` (only unfilled remainder failed!)
            sent_q += std::min(o.filled_quantity.count(), o.quantity.count());
        }
        filled_q += o.filled_quantity.count();
    }
    const std::int64_t failed_q = std::max<std::int64_t>(requested.count() - sent_q - uncertain, 0);
    const bool partial = failed_q > 0 && (sent_q > 0 || any_u);
    Json j = Json::object();
    j["queued"] = false;
    j["order"] = orders.empty() ? Json() : orders.front();
    j["split_orders"] = orders;
    j["split_legs_count"] = orders.size();
    j["requested_quantity"] = requested.count();
    j["sent_quantity"] = sent_q;
    j["filled_quantity"] = filled_q;
    j["failed_quantity"] = failed_q;
    j["partial_failure"] = partial;
    j["partially_sent"] = partial;
    j["filled"] = all_f && failed_q == 0 && !any_u;
    j["submitted"] = any_s && !any_u;
    j["unknown"] = any_u;
    const auto unsent = std::max<std::int64_t>(requested.count() - attempted - blocked_qty, 0);
    if (force_summary || estimate_unavailable || legs.size() > 1 || blocked_qty > 0 || unsent > 0 ||
        (!all_f && filled_q > 0) || (partial && sent_q > 0)) {
        Money gross, booked_fee, estimated;
        Shares left;
        for (const auto& o : legs) {
            if (o.filled_quantity.is_positive()) {
                gross += o.notional_usd;
                booked_fee += o.booked_fee_usd;
            }
            if (!sent(o.status) || !remaining(o).is_positive()) continue;
            left = left + remaining(o);
            if (estimate_unavailable) continue;
            try {
                if (ctx && (o.limit_price.is_positive() || o.fill_price.value_or(Px{}).is_positive()))
                    estimated += estimated_remaining_settlement(*ctx, o);
                else estimate_unavailable = true;
            } catch (const std::exception&) {
                estimate_unavailable = true;  // A failed estimate must never suppress a committed receipt.
            }
        }
        j["execution_summary"] = Json{{"executed_quantity", filled_q}, {"booked_notional_usd", money_json(gross)},
            {"booked_fee_usd", money_json(booked_fee)}, {"remaining_quantity", left.count()},
            {"estimated_remaining_settlement_usd", money_json(estimate_unavailable ? Money{} : estimated)},
            {"canceled_shares", canceled}, {"rejected_shares", rejected},
            {"blocked_shares", blocked_qty}, {"unsent_shares", unsent}};
        if (estimate_unavailable) j["execution_summary"]["estimate_unavailable"] = true;
        if (uncertain > 0) j["execution_summary"]["unknown_shares"] = uncertain;
    }
    return j;
}

void include_deferred(Json& receipt, const Json& scheduled) {
    receipt["immediate_quantity"] = scheduled.at("immediate_quantity");
    receipt["requested_quantity"] = scheduled.at("requested_quantity");
    receipt["t1_deferred_quantity"] = scheduled.at("t1_deferred_quantity");
    receipt["compensation"] = scheduled.at("compensation");
    receipt["wait_code"] = "t1_locked";
    receipt["queued"] = !receipt.contains("order") || !receipt.at("order").is_object();
    receipt["filled"] = false;
}

namespace {
std::optional<Json> read_legs(storage::LedgerDb& db, EngineContext* ctx, const std::string& key, Shares requested,
                              bool ignore_rejected, const Json& blocked, bool force_summary) {
    if (key.empty()) return std::nullopt;
    std::vector<storage::OrderRecord> legs;
    if (auto one = db.find_order_by_idempotency_key(key)) {
        if (!ignore_rejected || one->status != OrderStatus::Rejected) legs.push_back(*one);
    } else {
        // A blocked leg has no ledger row. Skip the recorded gaps without truncating a large TW order.
        std::size_t gaps = blocked.size();
        for (std::size_t i = 0;; ++i) {
            auto leg = db.find_order_by_idempotency_key(key + "|twleg|" + std::to_string(i));
            if (!leg) {
                if (gaps == 0) break;
                --gaps;
                continue;
            }
            if (!ignore_rejected || leg->status != OrderStatus::Rejected) legs.push_back(*leg);
        }
    }
    if (legs.empty()) return std::nullopt;
    Json j = execution_receipt(ctx, legs, requested, blocked, force_summary);
    if (!blocked.empty()) j["blocked"] = blocked;
    j["idempotent_replay"] = true;
    return j;
}
}  // namespace

std::optional<Json> replay_legs(EngineContext& ctx, const std::string& key, Shares requested, bool ignore_rejected, const Json& blocked) {
    return read_legs(ctx.db(), &ctx, key, requested, ignore_rejected, blocked, false);
}

std::optional<Json> saved_spot_receipt(storage::LedgerDb& db, const std::string& key, Shares requested, EngineContext* ctx) {
    if (key.empty()) return std::nullopt;
    Json previous = Json::object();
    if (auto cached = storage::get_idempotency_result(db, key)) {
        if (cached->value("kind", "") != "spot") throw EngineError("此下單請求識別碼已被其他操作或自組 ETF 使用，請重新發起下單");
        previous = cached->at("result");
    }
    const bool deferred = previous.contains("t1_deferred_quantity");
    if (!deferred && previous.value("queued", false)) {
        previous["idempotent_replay"] = true;
        return previous;
    }
    const auto immediate = deferred ? Shares::of(previous.at("immediate_quantity").get<std::int64_t>()) : requested;
    const auto blocked = previous.value("blocked", Json::array());
    auto receipt = read_legs(db, ctx, key, immediate, false, blocked, deferred || !ctx);
    if (deferred) {
        if (!receipt) {
            receipt = previous;
            if (!receipt->contains("execution_summary"))
                (*receipt)["execution_summary"] = execution_receipt(ctx, {}, immediate, blocked, true).at("execution_summary");
        }
        include_deferred(*receipt, previous);
        const auto id = previous.at("compensation").at("id").get<std::string>();
        if (const auto c = db.get_compensation_order(id)) (*receipt)["compensation"] = storage::codec::encode_comp(*c);
        (*receipt)["idempotent_replay"] = true;
    }
    if (receipt && previous.contains("message") && (!blocked.empty() || receipt->value("unknown", false)))
        (*receipt)["message"] = previous.at("message");
    // A concurrent HTTP timeout cannot prove that the strand has finished submitting subsequent legs.
    if (!ctx && receipt && receipt->contains("execution_summary")) {
        auto& summary = receipt->at("execution_summary");
        const auto pending = summary.value("unsent_shares", std::int64_t{});
        if (pending > 0) {
            const auto unknown = summary.value("unknown_shares", std::int64_t{}) + pending;
            summary["unknown_shares"] = unknown;
            summary["unsent_shares"] = 0;
            const auto failed = std::max<std::int64_t>(immediate.count() - receipt->value("sent_quantity", std::int64_t{}) - unknown, 0);
            (*receipt)["failed_quantity"] = failed;
            (*receipt)["partial_failure"] = failed > 0;
            (*receipt)["partially_sent"] = failed > 0 && receipt->value("sent_quantity", std::int64_t{}) > 0;
        }
    }
    return receipt;
}

}  // namespace gt::engine
