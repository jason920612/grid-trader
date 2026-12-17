// GridTrader route C - M4-C1 custom-ETF trade receipts / idempotent replay (see etf_replay.hpp).
#include "engine/etf/etf_replay.hpp"

#include "core/text.hpp"
#include "core/crypto.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/bot_rules.hpp"
#include "engine/order_guards.hpp"
#include "engine/working_evidence.hpp"
#include "engine/tentative_price.hpp"
#include "engine/cash_gate.hpp"
#include "storage/idempotency.hpp"
#include "engine/etf/etf_rebase.hpp"
#include "storage/codec_comp.hpp"

#include <map>
#include <set>
#include <tuple>

namespace gt::engine::etf {
namespace {

using Key = std::tuple<std::string, std::string, std::int64_t>;

std::string jstr(const Json& j, const char* k) { return j.contains(k) && j[k].is_string() ? j[k].get<std::string>() : std::string(); }
std::int64_t jint(const Json& j, const char* k) { return j.contains(k) && j[k].is_number_integer() ? j[k].get<std::int64_t>() : 0; }

// The TW whole / odd sub-leg index encoded in an order's idempotency key (|twleg|i or |etf|SYM|ACT|i).
std::optional<std::int64_t> sub_leg_of(const storage::OrderRecord& o) {
    const std::string idem = o.idempotency_key.value_or("");
    auto digits = [](const std::string& s) -> std::optional<std::int64_t> {
        if (s.empty() || !core::text::all_ascii_digits(s)) return std::nullopt;
        return std::stoll(s);
    };
    if (const auto p = idem.rfind("|twleg|"); p != std::string::npos) return digits(idem.substr(p + 7));
    if (const auto p = idem.find("|etf|"); p != std::string::npos) {
        std::vector<std::string> parts;
        std::string rest = idem.substr(p + 5);
        std::size_t start = 0;
        for (std::size_t i = 0; i <= rest.size(); ++i) {
            if (i == rest.size() || rest[i] == '|') {
                parts.push_back(rest.substr(start, i - start));
                start = i + 1;
            }
        }
        if (parts.size() >= 3) return digits(parts[2]);
    }
    return std::nullopt;
}

Json leg_from_order(const storage::OrderRecord& o, const std::string& status, std::optional<std::int64_t> sub) {
    Json l = Json::object();
    l["symbol"] = o.symbol;
    l["action"] = std::string(core::to_string(o.action));
    if (sub) l["sub_leg_idx"] = *sub;
    l["quantity"] = o.quantity.count();
    l["limit_price"] = px_json(o.limit_price);
    l["fill_price"] = o.fill_price ? px_json(*o.fill_price) : Json(nullptr);
    l["status"] = status;
    l["order"] = order_json(o);
    l["message"] = o.note;
    return l;
}

struct Counts {
    std::int64_t filled{0}, submitted{0}, unknown{0}, rejected{0}, cancelled{0}, partial_cancelled{0}, partial{0}, skipped{0}, queued{0};
};

// Classifies one order; returns its leg status.
std::string classify(const storage::OrderRecord& o, Counts& n) {
    switch (o.status) {
        case core::OrderStatus::Filled: ++n.filled; return "filled";
        case core::OrderStatus::PendingSubmit:
        case core::OrderStatus::Unknown:
        case core::OrderStatus::NeedsReview: ++n.unknown; return std::string(core::to_string(o.status));
        case core::OrderStatus::Rejected: ++n.rejected; return "rejected";
        case core::OrderStatus::Cancelled:
            if (o.filled_quantity.is_positive()) {
                ++n.partial_cancelled;  // P3-6: never mislabel a partially filled cancel as a 0-fill cancel
                return "partially_filled_cancelled";
            }
            ++n.cancelled;
            return "cancelled";
        case core::OrderStatus::PartiallyFilled: ++n.partial; return "partially_filled";
        case core::OrderStatus::Submitted:
        case core::OrderStatus::CancelPending:
            ++n.submitted; return std::string(core::to_string(o.status));
        case core::OrderStatus::Expired: ++n.cancelled; return "expired";
    }
    return "submitted";
}

void put_counts(Json& j, const Counts& n) {
    put_working_quantities(j);
    j["filled_count"] = n.filled;
    j["submitted_count"] = n.submitted;
    j["unknown_count"] = n.unknown;
    j["rejected_count"] = n.rejected;
    j["cancelled_count"] = n.cancelled;
    if (n.partial) j["partially_filled_count"] = n.partial;
    else j.erase("partially_filled_count");
    j["partial_cancelled_count"] = n.partial_cancelled;
    j["skipped_count"] = n.skipped;
    j["unknown"] = n.unknown > 0;
}

}  // namespace

void put_working_quantities(Json& receipt) {
    std::int64_t working = 0, live = 0, filled = 0;
    for (auto& leg : receipt.at("legs")) {
        const auto it = leg.find("order");
        const bool present = it != leg.end() && it->is_object();
        const auto qty = present ? jint(*it, "filled_quantity") : 0;
        const auto status = present ? jstr(*it, "status") : std::string{};
        const bool active = status == "submitted" || status == "partially_filled" || status == "cancel_pending";
        const auto rem = active ? std::max<std::int64_t>(0, jint(*it, "quantity") - qty) : 0;
        leg["filled_shares"] = qty;
        leg["working_shares"] = rem;
        filled = core::checked_add(filled, qty);
        live = core::checked_add(live, rem);
        if (rem > 0) ++working;
    }
    receipt["working_count"] = working;
    receipt["working_shares"] = live;
    receipt["filled_shares"] = filled;
}
namespace {
std::string basket_hash(const Json& value) {
    const auto raw = value.dump();
    const auto hash = core::crypto::sha256(core::crypto::bytes_of(raw));
    return core::crypto::hex_encode(core::crypto::ByteView(hash.data(), hash.size()));
}

std::string planned_key(const Json& leg, const std::string& key) {
    return key + "|etf|" + jstr(leg, "symbol") + "|" + jstr(leg, "action") +
           (leg.at("split").get<bool>() ? "|" + std::to_string(jint(leg, "sub_leg_idx")) : "");
}
}  // namespace

std::string basket_request_digest(const TradeRequest& req) {
    return basket_hash(Json::array({std::string(storage::enum_name(req.action)), req.budget.value_or(Money{}).raw(),
        req.sell_ratio_pct.value_or(Ratio{}).raw(), std::string(storage::enum_name(req.tif)),
        req.slippage_limit_pct ? Json(req.slippage_limit_pct->raw()) : Json(nullptr), req.queue_for_open, req.note}));
}

std::string basket_fingerprint(EngineContext& ctx, const storage::CustomEtf& etf, const Json& legs,
                               const storage::AppSettings& s, const std::string& tif) {
    const auto session = ctx.session(&s);
    Json members = Json::array();
    for (const auto& c : etf.constituents)
        members.push_back(Json::array({c.symbol, c.target_weight_pct.raw()}));
    // Only execution settings and immutable plan data belong in the fingerprint. Use exact fixed-point values.
    Json plan = legs;
    for (auto& l : plan) l.erase("limit_price");
    return basket_hash(Json::array({etf.id, etf.ticker, etf.created_at, etf.slippage_limit_pct.raw(), members, plan,
        session.et_date_str, ctx.profile().tw() && session.is_preopen_auction ? std::string(core::to_string(core::SessionCode::Rth)) : std::string(core::to_string(session.session)),
        ctx.kill().epoch(), tif,
        s.open_buffer_minutes, s.buy_cash_buffer_pct.raw(), s.protect_active_bot_reserve, s.strict_live_balance_check,
        s.cash_reconcile_tolerance_usd.raw(), s.block_buy_on_cash_mismatch, s.protect_sell_avg_cost,
        s.max_buy_gap_chase_pct.raw(), s.max_sell_gap_drop_pct.raw(), s.fee_rate_pct.raw(), s.monthly_fee_cap_usd.raw(),
        s.overflow_fee_rate_pct.raw(), s.overflow_min_fee_usd.raw(), s.taf_fee_per_share_usd.raw(), s.taf_max_fee_usd.raw(),
        s.sec_fee_rate_per_million.raw(), s.tw_fee_discount.raw(), s.tw_odd_lot_min_fee_twd.raw(),
        s.tw_common_lot_min_fee_twd.raw(), s.tw_stock_tax_rate_pct.raw(), s.tw_etf_tax_rate_pct.raw()}));
}

// PaperBroker stores a resting limit synchronously and returns Submitted
// without an initial trade. Do not poll here: polling can itself execute it.
void record_paper_working_leg(EngineContext& ctx, const SubmitOutcome& outcome) {
    const auto& o = outcome.order;
    if (!ctx.profile().paper || outcome.kind != SubmitKind::Submitted || o.status != core::OrderStatus::Submitted ||
        o.order_type != storage::OrderKind::Lmt || o.broker_order_id.empty() || outstanding_evidence(ctx, o)) return;
    ctx.db().set_kv("etf_working:" + o.id, Json::array({o.broker_order_id, o.filled_quantity.count()}).dump(), ctx.now_iso());
}

bool has_unclear_orders(EngineContext& ctx, const std::string& etf_id, const std::vector<storage::OrderRecord>& reserved) {
    // An exit uses free shares after reservations. Only automatic continuation
    // of a previous basket needs its additional per-leg working proof.
    for (const auto& o : reserved)
        if ((o.status != core::OrderStatus::Submitted && o.status != core::OrderStatus::PartiallyFilled) ||
            o.broker_order_id.empty() || o.user_cancel_requested || o.cancel_attempts || outstanding_evidence(ctx, o) ||
            o.tentative_fill_price || o.pricing_requires_deals || ctx.db().get_kv("review_closed:" + o.id)) return true;
    for (const auto& o : tentative_orders(ctx, etf_id))
        if (o.status != core::OrderStatus::Filled || o.filled_quantity != o.quantity || outstanding_evidence(ctx, o) ||
            o.pricing_requires_deals || !booked_fills_match(o, ctx.db().list_order_fills(o.id))) return true;
    for (const auto& c : ctx.db().list_compensation_orders(std::string("failed")))
        if (c.bot_id == etf_id && c.source == storage::CompSource::CustomEtf && c.wait_code == "unknown_reconcile") return true;
    return false;
}

bool failed_rebalance_sale(std::string_view action, const storage::OrderRecord& o, bool blocked) {
    return action == storage::enum_name(storage::EtfTradeAction::Rebalance) &&
           o.action == core::Action::Sell && o.filled_quantity == Shares{} &&
           (blocked || o.status == core::OrderStatus::Rejected || o.status == core::OrderStatus::Cancelled ||
            o.status == core::OrderStatus::Expired);
}

static void queued_legs(EngineContext& ctx, const std::string& etf_id, const std::string& basket_id,
                        const Json& cached_result, Json& legs, Json& live, Counts& n) {
    Json saved = cached_result.contains("legs") && cached_result["legs"].is_array() ? cached_result["legs"] : Json::array();
    // Split remainders and deferred retries have their own order links, outside the original receipt.
    std::set<std::string> visited;
    for (const auto& lg : saved) visited.insert(jstr(lg, "compensation_id"));
    for (const auto& child : ctx.db().list_compensation_orders_by_basket(basket_id)) {
        if (child.source != storage::CompSource::CustomEtf || child.bot_id != etf_id ||
            (!child.id.ends_with("-rem") && !child.id.ends_with("-retry")) || !visited.insert(child.id).second) continue;
        saved.push_back(Json{{"symbol", child.symbol}, {"action", core::to_string(child.action)}, {"compensation_id", child.id}});
    }
    // A stored receipt may already contain multiple TW orders from one compensation.
    visited.clear();
    for (const auto& lg : saved) {
        const std::string sym = upper_strip(jstr(lg, "symbol"));
        const std::string act = jstr(lg, "action").empty() ? "BUY" : upper_strip(jstr(lg, "action"));
        const std::string comp_id = jstr(lg, "compensation_id");
        if (!comp_id.empty() && !visited.insert(comp_id).second) continue;
        std::optional<storage::QueuedCompensationOrder> comp;
        if (!comp_id.empty()) {
            try {
                comp = ctx.db().get_compensation_order(comp_id);
            } catch (const std::exception&) {
                comp.reset();
            }
        }
        const auto comp_orders = comp_id.empty() ? std::vector<storage::OrderRecord>{} : ctx.db().find_orders_by_comp_id(comp_id);
        if (comp && (comp->bot_id != etf_id || comp->etf_basket_id != basket_id ||
                     comp->source != storage::CompSource::CustomEtf)) throw ConflictError("籃子補償單歸屬不符");
        if (comp) live.push_back(storage::codec::encode_comp(*comp));
        if (!comp_orders.empty()) {
            for (const auto& o : comp_orders) {
                if (o.bot_id != etf_id || o.leg_type != storage::LegType::CustomEtf) throw ConflictError("籃子委託歸屬不符");
                const Json base = leg_from_order(o, classify(o, n), std::nullopt);
                Json l = Json::object();  // Python key order: ..., order, compensation_id, compensation_status, message
                for (const char* k : {"symbol", "action", "quantity", "limit_price", "fill_price", "status", "order"}) l[k] = base[k];
                if (!sym.empty()) l["symbol"] = sym;
                if (!act.empty()) l["action"] = act;
                l["compensation_id"] = comp_id;
                l["compensation_status"] = comp ? Json(std::string(core::to_string(comp->status))) : Json(nullptr);
                l["message"] = comp && !comp->resolution_note.empty() && comp_orders.size() == 1 ? comp->resolution_note : o.note;
                legs.push_back(std::move(l));
            }
            continue;
        }
        Json l = Json::object();
        l["symbol"] = sym;
        l["action"] = act;
        l["quantity"] = comp ? comp->quantity.count() : jint(lg, "quantity");
        l["limit_price"] = lg.contains("limit_price") ? lg["limit_price"] : Json(0);
        l["fill_price"] = nullptr;
        l["status"] = "";
        l["order"] = nullptr;
        if (comp) {
            const core::CompStatus st = comp->status;
            if (st == core::CompStatus::Queued || st == core::CompStatus::RestingLimit || st == core::CompStatus::Processing) {
                ++n.queued;
            } else if (st == core::CompStatus::CancelledUser || st == core::CompStatus::CancelledGapChase || st == core::CompStatus::ExpiredUnfilled) {
                ++n.cancelled;
            } else {
                ++n.skipped;
            }
            l["quantity"] = comp->quantity.count();
            l["status"] = std::string(core::to_string(st));
            l["compensation_id"] = comp_id;
            l["compensation_status"] = std::string(core::to_string(st));
            l["message"] = comp->resolution_note.empty() ? comp->reason : comp->resolution_note;
        } else {
            ++n.cancelled;
            l["quantity"] = jint(lg, "quantity");
            l["status"] = "cancelled";
            l["compensation_id"] = comp_id.empty() ? Json(nullptr) : Json(comp_id);
            l["compensation_status"] = nullptr;
            l["message"] = "原預約開盤補償單已不存在或已取消";
        }
        legs.push_back(std::move(l));
    }
}

static void retirement_flags(Json& result, std::int64_t queued) {
    const bool unknown = jint(result, "unknown_count") > 0;
    result["resumable"] = false;
    result["queued_count"] = queued;
    result["queued"] = queued > 0;
    result["cancelled"] = !queued && !unknown;
    result["event"] = unknown ? "custom_etf_traded" : queued ? "custom_etf_queued" : "custom_etf_cancelled";
}

void cancel_receipt(Json& result, const std::string& reason) {
    result["aborted_reason"] = reason;
    std::int64_t cancelled = 0, queued = 0, skipped = 0;
    for (auto& leg : result.at("legs")) {
        const auto st = jstr(leg, "compensation_status");
        const bool submitted = leg.contains("order") && leg.at("order").is_object();
        if (!submitted && (st == "queued" || st == "resting_limit" || st == "processing")) {
            ++queued;
            continue;
        }
        if (!submitted && st == "failed") {
            ++skipped;
            continue;
        }
        if (!submitted) {
            leg["status"] = "cancelled";
            leg["message"] = "已取消續送，未送出委託";
        }
        if (leg.at("status") == "cancelled" || leg.at("status") == "expired") ++cancelled;
    }
    result["cancelled_count"] = cancelled;
    result["skipped_count"] = skipped;
    retirement_flags(result, queued);
    put_working_quantities(result);
}

// Re-read submitted children while holding the ledger lock. There must be no
// quote fetch here, even if a crash left only the pre-dispatch plan.
static void retire_receipt(EngineContext& ctx, const std::string& etf_id, const std::string& key,
                           const std::string& reason, const std::string& basket = {}) {
    auto data = storage::get_idempotency_result(ctx.db(), key);
    if (!data || jstr(*data, "etf_id") != etf_id ||
        (jstr(*data, "kind") != "custom_etf_trade" && jstr(*data, "kind") != "custom_etf_trade_plan")) return;
    auto& result = (*data)["result"];
    if (result.is_null()) result = Json::object();
    if (jstr(result, "etf_basket_id") != basket) return;
    const auto plan = data->contains("planned_legs") ? data->at("planned_legs") : result.value("legs", Json::array());
    Json legs = Json::array();
    Counts counts;
    if (!basket.empty()) {
        Json live = Json::array();
        queued_legs(ctx, etf_id, basket, result, legs, live, counts);
        result["compensations"] = std::move(live);
    } else for (auto leg : plan) {
        std::optional<storage::OrderRecord> order;
        if (leg.contains("split"))
            order = ctx.db().find_order_by_idempotency_key(planned_key(leg, key));
        else if (leg.contains("order") && leg.at("order").is_object())
            order = ctx.db().get_order_by_id(jstr(leg.at("order"), "id"));
        if (order) {
            if (order->bot_id != etf_id || order->leg_type != storage::LegType::CustomEtf) throw ConflictError("籃子委託歸屬不符");
            legs.push_back(leg_from_order(*order, classify(*order, counts), sub_leg_of(*order)));
        } else {
            for (const auto* field : {"reserve_raw", "limit_raw", "held_before", "leg_index", "split"}) leg.erase(field);
            leg["order"] = nullptr;
            leg["fill_price"] = nullptr;
            legs.push_back(std::move(leg));
            ++counts.skipped;
        }
    }
    result["etf_id"] = etf_id;
    result["action"] = jstr(*data, "action");
    result["legs"] = std::move(legs);
    result["planned_count"] = result.at("legs").size();
    result["broker_cash_usd"] = money_json(ctx.pools().broker_cash_usd);
    put_counts(result, counts);
    if (!result.contains("ticker")) result["ticker"] = etf_id;
    const auto marker = ctx.db().get_kv("etf_resume:" + etf_id);
    result["etf"]["has_pending_resume"] = marker && *marker != key;
    result["etf"]["has_unclear_orders"] = has_unclear_orders(ctx, etf_id, reserved_orders(ctx, etf_id));
    result["message"] = format_basket_message(ctx, jstr(result, "ticker"), jint(result, "planned_count"),
                                              counts.unknown, counts.skipped + (basket.empty() ? 0 : counts.cancelled), reason);
    cancel_receipt(result, reason);
    // Adding keys to ordered_json may relocate its child values.
    const auto queued_count = jint(result, "queued_count");
    const auto cancelled_count = jint(result, "cancelled_count");
    const auto skipped_count = jint(result, "skipped_count");
    const auto event = jstr(result, "event");
    const bool cancelled = result.at("cancelled").get<bool>();
    (*data)["kind"] = "custom_etf_trade";
    (*data)["cancelled"] = cancelled;
    (*data)["resumable"] = false;
    (*data)["queued_count"] = queued_count;
    (*data)["cancelled_count"] = cancelled_count;
    (*data)["skipped_count"] = skipped_count;
    (*data)["event"] = event;
    (*data)["resume_from"] = plan.size();
    (*data)["waiting"] = nullptr;
    storage::save_idempotency_result(ctx.db(), key, *data, ctx.now_iso());
}

void cancel_rebalance_buys(EngineContext& ctx, const storage::QueuedCompensationOrder& sale, core::CompStatus terminal) {
    if (!sale.etf_basket_id || sale.etf_basket_id->empty() || !sale.bot_id ||
        sale.source != storage::CompSource::CustomEtf || sale.action != core::Action::Sell ||
        sale.etf_trade_action != storage::EtfTradeAction::Rebalance) return;
    const auto& basket = *sale.etf_basket_id;
    ctx.db().atomic([&] {
        for (auto c : ctx.db().list_compensation_orders_by_basket(basket)) {
            const auto prior = c.status;
            if ((prior != core::CompStatus::Queued && prior != core::CompStatus::RestingLimit) ||
                c.bot_id != sale.bot_id || c.action != core::Action::Buy ||
                c.source != sale.source || c.etf_trade_action != sale.etf_trade_action || find_existing_comp_order(ctx, c.id)) continue;
            if (prior == core::CompStatus::RestingLimit) comp_transition(c, core::CompStatus::Queued);
            comp_transition(c, terminal);
            c.resolution_note = "同籃子再平衡賣單未成交，取消後續買進";
            c.resolved_at = ctx.now_iso();
            c.next_retry_at.reset();
            c.cash_deferred = false;
            c.wait_code = "reconciled";
            if (!ctx.db().update_compensation_order_if_status(c, prior))
                throw ConflictError("補償單狀態已變更，請重新核對");
        }
        const auto key = ctx.db().get_kv("etf_basket_key:" + basket).value_or(basket);
        retire_receipt(ctx, *sale.bot_id, key, "rebalance_sell_failed", basket);
        const auto marker = "etf_resume:" + *sale.bot_id;
        if (ctx.db().get_kv(marker) == key) ctx.db().delete_kv(marker);
    });
}

// Called on a terminal broker report, including reports arriving between
// queue passes. Only the originating basket may lose its resume cursor.
bool stop_failed_rebalance(EngineContext& ctx, const storage::OrderRecord& o) {
    if (!o.bot_id || o.leg_type != storage::LegType::CustomEtf || o.action != core::Action::Sell ||
        o.filled_quantity != Shares{} || !core::is_terminal(o.status)) return false;
    if (!ctx.profile().paper && ctx.db().get_kv("review_closed:" + o.id) &&
        !confirmed_basket_leg(ctx, o)) return false;
    if (o.comp_id) {
        const auto sale = ctx.db().get_compensation_order(*o.comp_id);
        if (!sale || sale->source != storage::CompSource::CustomEtf || sale->bot_id != o.bot_id ||
            sale->symbol != o.symbol || sale->action != o.action || !sale->etf_trade_action ||
            !failed_rebalance_sale(storage::enum_name(*sale->etf_trade_action), o)) return false;
        cancel_rebalance_buys(ctx, *sale, o.user_cancel_requested ? core::CompStatus::CancelledUser : core::CompStatus::ExpiredUnfilled);
        return true;
    }
    const auto marker = "etf_resume:" + *o.bot_id;
    const auto key = ctx.db().get_kv(marker);
    if (!key || !o.idempotency_key || !o.idempotency_key->starts_with(*key + "|etf|")) return false;
    const auto data = storage::get_idempotency_result(ctx.db(), *key);
    if (!data || !failed_rebalance_sale(jstr(*data, "action"), o)) return false;
    ctx.db().atomic([&] {
        retire_receipt(ctx, *o.bot_id, *key, "rebalance_sell_failed");
        ctx.db().delete_kv(marker);
    });
    return true;
}

// Called inside the same ledger transaction as the cancellation decision.
// Do not erase the receipt: reusing the old key must still replay prior legs.
bool retire_pending_resume(EngineContext& ctx, const std::string& etf_id) {
    const auto marker = "etf_resume:" + etf_id;
    const auto key = ctx.db().get_kv(marker);
    if (!key) return false;
    const auto plan = storage::get_idempotency_result(ctx.db(), *key);
    for (const auto& o : reserved_orders(ctx, etf_id)) {
        // A dispatched, uncertain child remains reserved and under broker
        // reconciliation. Retiring its own unsent siblings cannot cancel it.
        if (plan && jstr(*plan, "etf_id") == etf_id &&
            (o.status == core::OrderStatus::Unknown || jstr(*plan, "waiting") == o.id)) continue;
        if ((o.status != core::OrderStatus::Submitted && o.status != core::OrderStatus::PartiallyFilled) ||
            o.user_cancel_requested || o.cancel_attempts || outstanding_evidence(ctx, o))
            throw ConflictError("前一筆籃子仍在核對中，請先確認原委託，勿重複送單。");
    }
    retire_receipt(ctx, etf_id, *key, "cancelled");
    ctx.db().delete_kv(marker);
    return true;
}

bool confirmed_working_leg(EngineContext& ctx, const storage::OrderRecord& o) {
    if ((o.status != core::OrderStatus::Submitted && o.status != core::OrderStatus::PartiallyFilled) ||
        o.broker_order_id.empty() || outstanding_evidence(ctx, o)) return false;
    const auto proof = Json::array({o.broker_order_id, o.filled_quantity.count()}).dump();
    return ctx.db().get_kv("etf_working:" + o.id) == proof;
}

bool confirmed_basket_leg(EngineContext& ctx, const storage::OrderRecord& o) {
    if (o.manually_filled || o.manual_fill_reversed ||
        o.broker_order_id.empty() || o.broker_order_id.starts_with("MANUAL-") ||
        outstanding_evidence(ctx, o) || !booked_fills_match(o, ctx.db().list_order_fills(o.id))) return false;
    if (o.status == core::OrderStatus::Cancelled && !o.tentative_fill_price && o.filled_quantity == Shares{} &&
        ctx.db().get_kv("broker_verified_unfilled_cancel:" + o.id) == o.broker_order_id) return true;
    if (o.user_cancel_requested || o.cancel_attempts) return false;
    if (core::is_terminal(o.status)) {
        return !o.tentative_fill_price && !ctx.db().get_kv("review_closed:" + o.id) &&
               o.status != core::OrderStatus::Expired &&
               (o.status != core::OrderStatus::Filled || o.filled_quantity == o.quantity);
    }
    return confirmed_working_leg(ctx, o);
}

std::size_t resume_basket(EngineContext& ctx, OrderGateway& gw, const std::string& etf_id, const std::string& key,
                          const TradeRequest* retry) {
    const std::string marker = "etf_resume:" + etf_id;
    if (key.empty() || ctx.db().get_kv(marker) != key) return 0;
    const auto stop = [&](const std::string& reason = "cancelled") -> std::size_t {
        ctx.db().atomic([&] {
            if (ctx.db().get_kv(marker) != key) return;
            retire_receipt(ctx, etf_id, key, reason);
            ctx.db().delete_kv(marker);
        });
        ctx.touch();
        return 0;
    };
    auto cache = storage::get_idempotency_result(ctx.db(), key);
    if (!cache || (cache->value("kind", "") != "custom_etf_trade" && cache->value("kind", "") != "custom_etf_trade_plan") ||
        cache->value("etf_id", "") != etf_id)
        return stop();
    if (retry && cache->value("request_digest", "") != basket_request_digest(*retry))
        throw ConflictError("本次交易條件與原籃子不同，未續送。請重新整理並核對原委託。");
    auto& data = *cache;
    for (const auto& o : ctx.db().find_orders_by_idempotency_prefix(key + "|etf|"))
        if (o.bot_id == etf_id && stop_failed_rebalance(ctx, o)) return 0;
    const auto& legs = data.at("planned_legs");
    const auto first = data.at("resume_from").get<std::size_t>();
    const auto settings = ctx.settings();
    const auto session = ctx.session(&settings);
    if (ctx.kill().latched() || ctx.kill().is_active(settings.kill_switch) || !session.can_execute_rth_now ||
        data.at("session_date") != session.et_date_str || !legs.is_array() || first == 0 || first >= legs.size())
        return stop();
    if (!ctx.recovery_complete() || !ctx.broker().is_healthy() || ctx.must_queue_for_rth(session, settings)) return 0;
    const auto etf = get_etf(ctx, etf_id);
    const std::string tif = data.at("tif").get<std::string>();
    if (!etf || basket_fingerprint(ctx, *etf, legs, settings, tif) != jstr(data, "fingerprint")) return stop();
    const auto time_in_force = storage::enum_from<storage::TifType>(tif);
    if (!time_in_force || normalize_tif_for_market(ctx.market(), *time_in_force) != *time_in_force) return stop();
    if (!active_comps(ctx, etf_id).empty()) return 0;
    const auto prefix = key + "|etf|";
    for (const auto& other : reserved_orders(ctx, etf_id))
        if (!other.idempotency_key || !other.idempotency_key->starts_with(prefix)) return 0;

    std::map<std::string, std::int64_t> expected;
    std::size_t next = legs.size();
    bool waiting = !data.at("waiting").is_null();
    for (std::size_t i = 0; i < legs.size(); ++i) {
        const auto& leg = legs[i];
        const auto sym = jstr(leg, "symbol");
        auto& held = expected.try_emplace(sym, jint(leg, "held_before")).first->second;
        const auto existing = ctx.db().find_order_by_idempotency_key(planned_key(leg, key));
        if (!existing) {
            if (i < first) return stop();
            next = std::min(next, i);
            continue;
        }
        const auto& o = *existing;
        if (next != legs.size() || o.bot_id != etf_id || o.leg_type != storage::LegType::CustomEtf ||
            o.symbol != sym || core::to_string(o.action) != jstr(leg, "action") ||
            o.quantity.count() != jint(leg, "quantity") || o.limit_price.raw() != jint(leg, "limit_raw") ||
            o.tif != *time_in_force || o.user_cancel_requested || o.cancel_attempts || o.manual_fill_reversed ||
            o.manually_filled || o.status == core::OrderStatus::Expired) return stop();
        if (o.status == core::OrderStatus::Unknown || o.status == core::OrderStatus::PendingSubmit ||
            o.status == core::OrderStatus::CancelPending || o.status == core::OrderStatus::NeedsReview ||
            ctx.db().get_kv("identity_conflict:" + o.id) ||
            ctx.db().get_kv("unverified_cancel:" + o.id)) return 0;
        if (!confirmed_basket_leg(ctx, o)) return 0;
        if (data.at("waiting") == o.id) waiting = false;
        held = core::checked_add(held, o.action == core::Action::Buy ? o.filled_quantity.count() : -o.filled_quantity.count());
    }
    if (waiting || next == legs.size()) return stop();
    for (const auto& [sym, qty] : expected) {
        const auto* member = find_constituent(*etf, sym);
        if (!member || member->shares.count() != qty) return stop();
    }

    const auto quotes = fetch_quotes(ctx, constituent_symbols(*etf));
    std::size_t sent = 0;
    for (; next < legs.size(); ++next) {
        if (ctx.kill().latched() || ctx.kill().is_active() ||
            basket_fingerprint(ctx, *etf, legs, ctx.settings(), tif) != jstr(data, "fingerprint")) {
            stop();
            return sent;
        }
        if (!ctx.broker().is_healthy()) break;
        const auto& leg = legs[next];
        SubmitIntent intent;
        auto& row = intent.draft;
        row.symbol = jstr(leg, "symbol");
        const auto quote = quotes.find(row.symbol);
        row.action = jstr(leg, "action") == "BUY" ? core::Action::Buy : core::Action::Sell;
        const bool tradable = quote != quotes.end() && (ctx.profile().tw() && session.is_preopen_auction
            ? *time_in_force == storage::TifType::Rod && tw_preopen_lmt_reference(ctx, row.symbol, quote->second, session)
            : quote_tradable(ctx, quote->second, true) && us_trigger_grade(ctx, quote->second, session));
        row.quantity = Shares::of(jint(leg, "quantity"));
        row.limit_price = Px::from_raw(jint(leg, "limit_raw"));
        row.order_type = storage::OrderKind::Lmt;
        row.tif = *time_in_force;
        row.bot_id = etf_id;
        row.bot_name = owner_name(*etf);
        row.leg_type = storage::LegType::CustomEtf;
        row.leg_index = jint(leg, "leg_index");
        row.idempotency_key = planned_key(leg, key);
        row.note = owner_name(*etf) + " | 已核對先前委託，續送原計畫";
        intent.origin = OrderOrigin::Compensation;
        intent.lock_leg = false;
        if (!tradable || (row.action == core::Action::Sell &&
            free_sell_shares(ctx, require_etf(ctx, etf_id), row.symbol) < row.quantity)) {
            if (failed_rebalance_sale(jstr(data, "action"), row, true)) stop("rebalance_sell_failed");
            return sent;
        }
        if (ctx.db().find_order_by_idempotency_key(*row.idempotency_key)) break;
        if (row.action == core::Action::Buy && ctx.profile().tw() && leg.contains("reserve_raw") &&
            buy_cash_reserve_net(ctx, row.quantity, row.limit_price, row.symbol, {}, settings).raw() != jint(leg, "reserve_raw"))
            return stop();
        // The normal gateway rechecks cash, reservations, trading hours and the kill latch before every RPC.
        const auto outcome = gw.submit(std::move(intent));
        record_paper_working_leg(ctx, outcome);
        if (outcome.kind == SubmitKind::Blocked) {
            if (failed_rebalance_sale(jstr(data, "action"), outcome.order, true)) {
                stop("rebalance_sell_failed");
                return sent;
            }
            // This child has no broker order. Preserve the exact cursor even on crash recovery.
            if (data.at("resume_from") == next && data.at("waiting").is_null()) break;
            data["resume_from"] = next;
            data["waiting"] = nullptr;
            storage::save_idempotency_result(ctx.db(), key, data, ctx.now_iso());
            break;
        }
        ++sent;
        if (failed_rebalance_sale(jstr(data, "action"), outcome.order)) {
            stop_failed_rebalance(ctx, outcome.order);
            return sent;
        }
        data["kind"] = "custom_etf_trade";
        data["resume_from"] = next + 1;
        const bool unclear = outcome.kind == SubmitKind::Unknown || outcome.order.status == core::OrderStatus::NeedsReview ||
                             !confirmed_basket_leg(ctx, outcome.order);
        data["waiting"] = unclear ? Json(outcome.order.id) : Json(nullptr);
        const bool done = next + 1 == legs.size();
        const auto existing = ctx.db().find_orders_by_idempotency_prefix(prefix);
        // Keep the durable receipt and the next unattempted index in the same commit.
        const std::string reason = done ? "" : (unclear ? "unknown_order" : "resume_pending");
        auto receipt = build_trade_replay(ctx, *etf, existing, data.at("action").get<std::string>(),
                                          reason, legs, Json::array(), true, &quotes, false);
        receipt.erase("idempotent_replay");
        receipt["event"] = "custom_etf_traded";
        receipt["etf"]["has_pending_resume"] = !done;
        data["result"] = std::move(receipt);
        ctx.db().atomic([&] {
            storage::save_idempotency_result(ctx.db(), key, data, ctx.now_iso());
            if (done) ctx.db().delete_kv(marker);
        });
        if (unclear || outcome.order.user_cancel_requested) break;
    }
    if (sent) ctx.emit_and_notify(make_event("custom_etf_traded", data.at("result")));
    return sent;
}

std::size_t resume_pending_baskets(EngineContext& ctx, OrderGateway& gw) {
    std::size_t sent = 0;
    const std::string prefix = "etf_resume:";
    for (const auto& [marker, key] : ctx.db().list_kv_prefix(prefix)) {
        try { sent += resume_basket(ctx, gw, marker.substr(prefix.size()), key); }
        catch (const std::exception&) {
            log_event(core::LogLevel::Warn, "etf_resume_deferred", {});
        }
    }
    return sent;
}

std::string format_basket_message(EngineContext& ctx, const std::string& ticker, std::int64_t planned, std::int64_t unknown, std::int64_t skipped,
                                  const std::string& aborted_reason) {
    std::vector<std::string> parts;
    if (unknown > 0) {
        parts.push_back("自組 ETF " + ticker + " 有 " + std::to_string(unknown) + " 筆成分股委託狀態不明，請先檢查" + std::string(ctx.profile().broker_check_hint()) +
                        "，切勿重複送單");
    }
    const std::string ccy(ctx.profile().ccy_zh());
    const std::map<std::string, std::string> zh{{"kill_switch", "緊急急停啟動"},
                                                {"timeout", "HTTP 請求逾時"},
                                                {"broker_unhealthy", "券商連線異常"},
                                                {"unknown_order", "遇到狀態不明委託"},
                                               {"resume_pending", "等待續送條件確認"},
                                                {"cancelled", "取消剩餘續送計畫"},
                                                {"rebalance_sell_failed", "再平衡賣單零成交終止"},
                                                {"insufficient_cash", "交割圈存不足"},
                                                {"balance_unavailable", "券商即時" + ccy + "餘額暫無法驗證"},
                                                {"cash_mismatch", "券商實盤" + ccy + "低於本機帳本（防違約鎖定）"}};
    if (!aborted_reason.empty()) {
        const auto it = zh.find(aborted_reason);
        parts.push_back("籃子原計畫 " + std::to_string(planned) + " 檔，因「" + (it == zh.end() ? aborted_reason : it->second) + "」中途已中止，尚有 " +
                        std::to_string(skipped) + " 檔未送出");
    } else if (skipped > 0) {
        parts.push_back("籃子原計畫 " + std::to_string(planned) + " 檔，其中 " + std::to_string(skipped) + " 檔未送出（略過）");
    }
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) out += (i > 0 ? "；" : "") + parts[i];
    return out;
}

Json build_trade_replay(EngineContext& ctx, const storage::CustomEtf& etf, const std::vector<storage::OrderRecord>& orders, const std::string& action,
                        std::string aborted_reason, const Json& planned_meta, const Json& cached_legs, bool is_completed, const QuoteMap* quotes, bool reject_empty) {
    Counts n;
    Json legs = Json::array();
    std::map<Key, bool> recorded;
    std::map<std::pair<std::string, std::string>, std::int64_t> seen_pairs, cached_pairs, plan_pairs;
    std::map<Key, Json> cached;
    if (cached_legs.is_array()) {
        for (const auto& cm : cached_legs) {
            const auto pair = std::make_pair(upper_strip(jstr(cm, "symbol")), upper_strip(jstr(cm, "action")));
            std::int64_t sub = cm.contains("sub_leg_idx") && cm["sub_leg_idx"].is_number_integer() ? cm["sub_leg_idx"].get<std::int64_t>() : cached_pairs[pair]++;
            cached[{pair.first, pair.second, sub}] = cm;
        }
    }
    for (const auto& o : orders) {
        const auto pair = std::make_pair(upper_strip(o.symbol), std::string(core::to_string(o.action)));
        const std::int64_t sub = sub_leg_of(o).value_or(seen_pairs[pair]);
        seen_pairs[pair] = std::max(seen_pairs[pair], sub + 1);
        recorded[{pair.first, pair.second, sub}] = true;
        legs.push_back(leg_from_order(o, classify(o, n), sub));
    }
    if (planned_meta.is_array()) {
        // P1-2 / P2-10: re-attach every planned leg (incl. a missing TW sub-leg) that never produced an order
        const std::string default_skip = aborted_reason.empty() ? "skipped_unattempted" : "skipped_" + aborted_reason;
        for (const auto& pm : planned_meta) {
            const auto pair = std::make_pair(upper_strip(jstr(pm, "symbol")), upper_strip(jstr(pm, "action")));
            std::int64_t sub = pm.contains("sub_leg_idx") && pm["sub_leg_idx"].is_number_integer() ? pm["sub_leg_idx"].get<std::int64_t>() : plan_pairs[pair]++;
            const Key k{pair.first, pair.second, sub};
            if (recorded.count(k) != 0) continue;
            ++n.skipped;
            const auto ci = cached.find(k);
            const std::string orig = ci == cached.end() ? "" : jstr(ci->second, "status");
            Json l = Json::object();
            l["symbol"] = pair.first;
            l["action"] = pair.second;
            l["sub_leg_idx"] = sub;
            l["quantity"] = jint(pm, "quantity");
            l["limit_price"] = pm.contains("limit_price") ? pm["limit_price"] : Json(0);
            l["fill_price"] = nullptr;
            l["status"] = orig.rfind("skipped_", 0) == 0 ? orig : default_skip;
            l["order"] = nullptr;
            const std::string msg = ci == cached.end() ? "" : jstr(ci->second, "message");
            l["message"] = msg.empty() ? "原籃子已中止或未送出此成分股" : msg;
            legs.push_back(std::move(l));
        }
    }
    if (reject_empty && !orders.empty() && n.filled == 0 && n.submitted == 0 && n.unknown == 0 && n.partial_cancelled == 0 && n.partial == 0 && n.rejected > 0) {
        throw EngineError("先前同識別碼的自組 ETF 委託皆已遭券商拒單，請調整條件後以新單重試");
    }
    const std::int64_t planned = std::max<std::int64_t>(planned_meta.is_array() ? static_cast<std::int64_t>(planned_meta.size()) : 0,
                                                        static_cast<std::int64_t>(legs.size()));
    if (aborted_reason.empty() && n.skipped > 0 && !is_completed) aborted_reason = "interrupted";  // R2 P3-3
    Json j = Json::object();
    j["etf_id"] = etf.id;
    j["ticker"] = etf.ticker;
    j["action"] = action;
    j["legs"] = std::move(legs);
    j["planned_count"] = planned;
    put_counts(j, n);
    j["message"] = format_basket_message(ctx, etf.ticker, planned, n.unknown, n.skipped, aborted_reason);
    j["aborted_reason"] = aborted_reason;
    j["broker_cash_usd"] = money_json(ctx.pools().broker_cash_usd);
    j["etf"] = enrich_custom_etf(ctx, get_etf(ctx, etf.id).value_or(etf), quotes);
    j["idempotent_replay"] = true;
    return j;
}

Json build_queued_replay(EngineContext& ctx, const storage::CustomEtf& etf, const Json& cached_result, const QuoteMap* quotes) {
    const std::string action = jstr(cached_result, "action").empty() ? "BUY" : jstr(cached_result, "action");
    const std::string basket_id = jstr(cached_result, "etf_basket_id");
    const std::string sched = jstr(cached_result, "scheduled_open_tw");
    Counts n;
    Json legs = Json::array();
    Json live = Json::array();
    queued_legs(ctx, etf.id, basket_id, cached_result, legs, live, n);
    const auto planned = static_cast<std::int64_t>(legs.size());
    const std::string aborted = n.unknown > 0 ? "unknown_order"
                                : (n.skipped > 0 && n.queued == 0 && n.filled == 0 && n.submitted == 0 && n.partial == 0) ? "failed"
                                                                                                        : "";
    const std::string next_open = ctx.profile().tw() ? "下次台股開盤" : "下次美股開盤";
    std::string msg;
    if (n.queued == planned && planned > 0) {
        msg = "重送回放：自組 ETF " + etf.ticker + " 原預約籃子（共 " + std::to_string(n.queued) + " 檔）仍在開盤補償佇列中，預計於 " + (sched.empty() ? next_open : sched) +
              " 執行。";
    } else if (n.queued == 0 && n.filled == 0 && n.submitted == 0 && n.partial == 0 && n.unknown == 0 && n.partial_cancelled == 0) {
        msg = "重送回放：自組 ETF " + etf.ticker + " 原預約籃子已無有效預約單（取消 " + std::to_string(n.cancelled) + "｜拒單 " + std::to_string(n.rejected) +
              "｜失敗/中止 " + std::to_string(n.skipped) + "），目前不會於開盤執行；如需下單請建立新單。";
    } else {
        msg = "重送回放：自組 ETF " + etf.ticker + " 原預約籃子目前狀態 — 待開盤/待機 " + std::to_string(n.queued) + "｜成交 " + std::to_string(n.filled) + "｜已送出 " +
              std::to_string(n.submitted) + "｜部分成交仍掛單 " + std::to_string(n.partial) + "｜不明 " + std::to_string(n.unknown) + "｜取消 " + std::to_string(n.cancelled) + "｜拒單 " +
              std::to_string(n.rejected) + "｜失敗/中止 " + std::to_string(n.skipped) + "。";
    }
    Json j = Json::object();
    j["etf_id"] = etf.id;
    j["ticker"] = etf.ticker;
    j["action"] = action;
    j["queued"] = n.queued > 0;
    j["queued_count"] = n.queued;
    j["etf_basket_id"] = basket_id.empty() ? Json(nullptr) : Json(basket_id);
    j["scheduled_open_tw"] = sched.empty() ? Json(nullptr) : Json(sched);
    j["compensations"] = std::move(live);
    j["legs"] = std::move(legs);
    j["planned_count"] = planned;
    put_counts(j, n);
    const auto& comps = j.at("compensations");
    if (std::any_of(comps.begin(), comps.end(), [](const auto& c) { return jstr(c, "status") == "cancelled_user"; }))
        retirement_flags(j, n.queued);
    j["message"] = msg;
    j["aborted_reason"] = aborted;
    j["broker_cash_usd"] = money_json(ctx.pools().broker_cash_usd);
    j["etf"] = enrich_custom_etf(ctx, get_etf(ctx, etf.id).value_or(etf), quotes);
    j["idempotent_replay"] = true;
    return j;
}

}  // namespace gt::engine::etf
