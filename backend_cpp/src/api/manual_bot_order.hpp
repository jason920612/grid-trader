#pragma once

#include "api/app_context.hpp"
#include "core/text.hpp"
#include "engine/bot_eval_buy.hpp"
#include "engine/bot_rules.hpp"

namespace gt::api {

inline core::Px manual_bot_reference(engine::EngineContext& e, const std::string& symbol,
                                     core::Action action, const market::MarketSessionInfo& sess) {
    const auto q = e.broker().get_quote(symbol);
    if (e.profile().tw() && sess.is_preopen_auction) {
        if (const auto ref = engine::tw_preopen_lmt_reference(e, symbol, q, sess)) return *ref;
    } else {
        const bool ok = action == core::Action::Sell
            ? engine::quote_exit_tradable(e, q, sess) && engine::us_exit_trigger_grade(e, q, sess)
            : (engine::quote_tradable(e, q, true) && engine::us_trigger_grade(e, q, sess)) ||
              (sess.is_rth && engine::us_thin_rth_tradable(e, q, sess));
        if (ok) return q.price;
    }
    throw engine::EngineError("即時報價暫時無法取得、尚未開盤成交或標的暫停交易，" +
                              std::string(e.profile().strict_acct_zh()) + "禁止送單");
}

// A synchronous execution can follow the submission ACK before the gateway returns.
// The selected event alone owns its notification flag.
inline Json raw_leg_event(engine::EngineContext& e, const engine::LegRun& lr) {
    const auto* target = lr.orders.empty() ? nullptr : &lr.orders.back();
    std::string id = target ? target->id : std::string{};
    const engine::EngineEvent* submitted = nullptr;
    for (auto it = lr.events.rbegin(); it != lr.events.rend(); ++it) {
        const auto& p = it->payload;
        if (!p.is_object()) continue;
        const auto order = p.find("order");
        const bool has_order = order != p.end() && order->is_object();
        if (has_order) {
            const auto event_id = order->value("id", std::string{});
            if (!id.empty() && !event_id.empty() && event_id != id) continue;
            if (id.empty()) id = event_id;
        }
        const auto name = p.value("event", it->type);
        const bool review = name == "order_needs_review" || name == "order_unknown" || p.value("unknown", false);
        if (review) {
            Json result = p;
            result["event"] = name == "order_needs_review" ? name : "order_unknown";
            result["unknown"] = true;
            return result;
        }
        if (lr.unknown || !has_order) continue;
        if (name == "order_filled" || name == "order_partial_filled" ||
            name == "order_cancelled" || name == "order_rejected") {
            Json result = p;
            result["event"] = name;
            return result;
        }
        if (name == "order_submitted" && !submitted) submitted = &*it;
    }
    if (submitted) {
        Json result = submitted->payload;
        result["event"] = "order_submitted";
        return result;
    }
    Json result = lr.to_json();
    if (lr.unknown) {
        result["event"] = "order_unknown";
        if (target) result["order"] = engine::order_json(*target);
        if (!id.empty()) {
            if (auto latest = e.db().get_order_by_id(id)) result["order"] = engine::order_json(*latest);
        }
    }
    return result;
}

inline bool manual_bot_notification_due(const Json& result, bool replayed = false) {
    if (replayed || !result.is_object() || !result.contains("event") || result.value("idempotent_replay", false) ||
        result.value("_notified", false)) return false;
    const auto& event = result.at("event");
    return event != "broker_unhealthy_alert" && event != "broker_unhealthy_suppressed";
}

// strategy_engine._build_manual_idempotent_replay: the live status of the order the key created.
inline Json manual_replay(engine::EngineContext& e, const storage::OrderRecord& o) {
    std::string ev = "order_submitted";
    std::string msg;
    const std::string st(core::to_string(o.status));
    if (st == "filled") {
        ev = "order_filled";
    } else if (st == "unknown" || st == "pending_submit" || st == "needs_review") {
        ev = "order_unknown";
        msg = "委託結果不明（目前狀態：" + core::text::order_status_zh(st) + "，可能已送至券商但狀態未確認），請先檢查" +
              std::string(e.profile().broker_check_hint()) + "，切勿重複送單";
    } else if (st == "rejected") {
        ev = "order_rejected";
        msg = o.note.empty() ? std::string("先前同識別碼委託已遭券商拒單，請調整後以新單重試") : o.note;
    } else if (st == "cancelled") {
        ev = "order_cancelled";
        msg = o.note.empty() ? std::string("先前同識別碼委託已撤銷") : o.note;
    }
    Json p = Json::object();
    p["event"] = ev;
    p["order"] = engine::order_json(o);
    p["idempotent_replay"] = true;
    if (!msg.empty()) p["message"] = msg;
    return p;
}

inline void summarize_tw_split(Json& res, std::int64_t requested, std::int64_t sent, std::int64_t pending, bool unknown) {
    const auto today = res.value("today_queued_quantity", std::int64_t{});
    const auto failed = std::max<std::int64_t>(requested - sent - pending - today, 0);
    const bool partial = failed > 0 && (sent > 0 || res.contains("today_queued_quantity"));
    res["requested_quantity"] = requested;
    res["sent_quantity"] = sent;
    res["uncertain_quantity"] = pending;
    res["failed_quantity"] = failed;
    res["partial_failure"] = partial;
    res["unknown"] = unknown;
    const auto fmt = [](std::int64_t q) { return engine::fmt_qty(core::Shares::of(q)); };
    if (unknown) {
        res["event"] = "order_unknown";
        res["message"] = "台股拆單預計 " + fmt(requested) + " 股，已確認送出 " + fmt(sent) + " 股，另有 " + fmt(pending) +
                         " 股待核對。系統會繼續對帳，請先查看券商委託明細，勿重複送單。";
    } else if (partial) {
        res["message"] = "⚠️ 台股拆單部分送出（已送 " + fmt(sent) + "/" + fmt(requested) + " 股，尚有 " + fmt(failed) + " 股未送出）";
    } else if (today > 0) {
        res.erase("message");
    }
}

inline void refresh_today_split(Json& out) {
    if (!out.contains("today_queued_quantity") || !out.contains("requested_quantity")) return;
    summarize_tw_split(out, out.at("requested_quantity").get<std::int64_t>(), out.value("sent_quantity", std::int64_t{}),
                       out.value("uncertain_quantity", std::int64_t{}), out.value("unknown", false));
}

inline Json replay_tw_split_orders(engine::EngineContext& e, const std::vector<storage::OrderRecord>& legs, std::int64_t req_qty) {
    const storage::OrderRecord* uncertain = nullptr;
    std::int64_t sent_q = 0, total_leg_q = 0, uncertain_q = 0;
    Json split_orders = Json::array();
    for (const auto& o : legs) {
        total_leg_q += o.quantity.count();
        const auto filled = std::clamp<std::int64_t>(o.filled_quantity.count(), 0, o.quantity.count());
        if (o.status == core::OrderStatus::Unknown || o.status == core::OrderStatus::NeedsReview ||
            o.status == core::OrderStatus::PendingSubmit) {
            if (!uncertain) uncertain = &o;
            uncertain_q += o.quantity.count() - filled;
        }
        if (o.status == core::OrderStatus::Filled || o.status == core::OrderStatus::Submitted ||
            o.status == core::OrderStatus::PartiallyFilled || o.status == core::OrderStatus::CancelPending) {
            sent_q += o.quantity.count();
        } else {
            sent_q += filled;
        }
        split_orders.push_back(engine::order_json(o));
    }
    const std::int64_t eff_req = req_qty > 0 ? req_qty : total_leg_q;
    Json rep = manual_replay(e, uncertain ? *uncertain : legs.front());
    summarize_tw_split(rep, eff_req, sent_q, uncertain_q, uncertain != nullptr);
    rep["split_orders"] = std::move(split_orders);
    rep["split_legs_count"] = static_cast<std::int64_t>(legs.size());
    return rep;
}

}  // namespace gt::api
