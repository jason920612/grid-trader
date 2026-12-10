// GridTrader route C - M4-C1 custom-ETF trade receipts / idempotent replay (see etf_replay.hpp).
#include "engine/etf/etf_replay.hpp"

#include "core/text.hpp"
#include "engine/etf/etf_rebase.hpp"
#include "storage/codec_comp.hpp"

#include <map>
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
    std::int64_t filled{0}, submitted{0}, unknown{0}, rejected{0}, cancelled{0}, partial_cancelled{0}, skipped{0}, queued{0};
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
        case core::OrderStatus::Submitted:
        case core::OrderStatus::PartiallyFilled:
        case core::OrderStatus::CancelPending:
        case core::OrderStatus::Expired: ++n.submitted; return std::string(core::to_string(o.status));
    }
    return "submitted";
}

void put_counts(Json& j, const Counts& n) {
    j["filled_count"] = n.filled;
    j["submitted_count"] = n.submitted;
    j["unknown_count"] = n.unknown;
    j["rejected_count"] = n.rejected;
    j["cancelled_count"] = n.cancelled;
    j["partial_cancelled_count"] = n.partial_cancelled;
    j["skipped_count"] = n.skipped;
    j["unknown"] = n.unknown > 0;
}

}  // namespace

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
                        std::string aborted_reason, const Json& planned_meta, const Json& cached_legs, bool is_completed, const QuoteMap* quotes) {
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
    if (!orders.empty() && n.filled == 0 && n.submitted == 0 && n.unknown == 0 && n.partial_cancelled == 0 && n.rejected > 0) {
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
    const Json saved = cached_result.contains("legs") && cached_result["legs"].is_array() ? cached_result["legs"] : Json::array();
    for (const auto& lg : saved) {
        const std::string sym = upper_strip(jstr(lg, "symbol"));
        const std::string act = jstr(lg, "action").empty() ? "BUY" : upper_strip(jstr(lg, "action"));
        const std::string comp_id = jstr(lg, "compensation_id");
        std::optional<storage::QueuedCompensationOrder> comp;
        if (!comp_id.empty()) {
            try {
                comp = ctx.db().get_compensation_order(comp_id);
            } catch (const std::exception&) {
                comp.reset();
            }
        }
        const auto comp_orders = comp_id.empty() ? std::vector<storage::OrderRecord>{} : ctx.db().find_orders_by_comp_id(comp_id);
        if (comp) live.push_back(storage::codec::encode_comp(*comp));
        if (!comp_orders.empty()) {
            for (const auto& o : comp_orders) {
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
    const auto planned = static_cast<std::int64_t>(legs.size());
    const std::string aborted = n.unknown > 0 ? "unknown_order"
                                : (n.skipped > 0 && n.queued == 0 && n.filled == 0 && n.submitted == 0) ? "failed"
                                                                                                        : "";
    const std::string next_open = ctx.profile().tw() ? "下次台股開盤" : "下次美股開盤";
    std::string msg;
    if (n.queued == planned && planned > 0) {
        msg = "重送回放：自組 ETF " + etf.ticker + " 原預約籃子（共 " + std::to_string(n.queued) + " 檔）仍在開盤補償佇列中，預計於 " + (sched.empty() ? next_open : sched) +
              " 執行。";
    } else if (n.queued == 0 && n.filled == 0 && n.submitted == 0 && n.unknown == 0 && n.partial_cancelled == 0) {
        msg = "重送回放：自組 ETF " + etf.ticker + " 原預約籃子已無有效預約單（取消 " + std::to_string(n.cancelled) + "｜拒單 " + std::to_string(n.rejected) +
              "｜失敗/中止 " + std::to_string(n.skipped) + "），目前不會於開盤執行；如需下單請建立新單。";
    } else {
        msg = "重送回放：自組 ETF " + etf.ticker + " 原預約籃子目前狀態 — 待開盤/待機 " + std::to_string(n.queued) + "｜成交 " + std::to_string(n.filled) + "｜已送出 " +
              std::to_string(n.submitted) + "｜不明 " + std::to_string(n.unknown) + "｜取消 " + std::to_string(n.cancelled) + "｜拒單 " +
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
    j["message"] = msg;
    j["aborted_reason"] = aborted;
    j["broker_cash_usd"] = money_json(ctx.pools().broker_cash_usd);
    j["etf"] = enrich_custom_etf(ctx, get_etf(ctx, etf.id).value_or(etf), quotes);
    j["idempotent_replay"] = true;
    return j;
}

}  // namespace gt::engine::etf
