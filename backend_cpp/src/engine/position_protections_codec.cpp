// GridTrader route C - Manual position protection plan codec, validation, and kv_store CRUD
// (see position_protections.hpp).
#include "engine/position_protections.hpp"
#include "engine/position_protections_internal.hpp"

#include "core/text.hpp"
#include "engine/bot_rules.hpp"
#include "engine/corp_action_check.hpp"
#include "engine/order_guards.hpp"
#include "engine/spot_orders.hpp"
#include "storage/codec_common.hpp"

#include <algorithm>
#include <set>

namespace gt::engine {
namespace {

namespace codec = storage::codec;

constexpr std::size_t kMaxTerminalHistory = 10;

std::string kv_key_for(const std::string& symbol) {
    return std::string(kPositionProtectionKvPrefix) + symbol;
}

Json ratio_json(Ratio r) { return codec::raw_to_json(r.raw(), Ratio::kDecimals); }

std::optional<Px> opt_px(const Json& obj, const char* key) {
    if (!obj.is_object() || !obj.contains(key) || obj[key].is_null()) return std::nullopt;
    const auto raw = codec::number_to_raw(obj[key], Px::kDecimals, {}, key);
    return Px::from_raw(raw);
}

std::optional<Ratio> opt_ratio(const Json& obj, const char* key) {
    if (!obj.is_object() || !obj.contains(key) || obj[key].is_null()) return std::nullopt;
    const auto raw = codec::number_to_raw(obj[key], Ratio::kDecimals, {}, key);
    return Ratio::from_raw(raw);
}

bool read_i64(const Json& o, const char* k, std::int64_t& out, bool non_neg = true) {
    if (!o.contains(k) || o[k].is_null()) return true;
    if (!o[k].is_number_integer()) return false;
    const std::int64_t v = o[k].get<std::int64_t>();
    if (non_neg && v < 0) return false;
    out = v;
    return true;
}

bool read_bool(const Json& o, const char* k, bool& out) {
    if (!o.contains(k) || o[k].is_null()) return true;
    if (!o[k].is_boolean()) return false;
    out = o[k].get<bool>();
    return true;
}

bool read_str(const Json& o, const char* k, std::string& out) {
    if (!o.contains(k) || o[k].is_null()) return true;
    if (!o[k].is_string()) return false;
    out = o[k].get<std::string>();
    return true;
}

bool read_opt_str(const Json& o, const char* k, std::optional<std::string>& out) {
    if (!o.contains(k) || o[k].is_null()) { out.reset(); return true; }
    if (!o[k].is_string()) return false;
    const std::string s = o[k].get<std::string>();
    out = s.empty() ? std::nullopt : std::optional<std::string>(s);
    return true;
}

std::string default_label(ProtectionKind k, std::size_t idx) {
    switch (k) {
        case ProtectionKind::TakeProfit: return "TP" + std::to_string(idx);
        case ProtectionKind::StopLoss: return "SL" + std::to_string(idx);
        case ProtectionKind::TrailingProfit: return "移動止盈 #" + std::to_string(idx);
        case ProtectionKind::TrailingStop: return "移動止損 #" + std::to_string(idx);
    }
    return "RULE" + std::to_string(idx);
}

ProtectionExecType default_exec_for(ProtectionKind k) noexcept {
    switch (k) {
        case ProtectionKind::TakeProfit:
        case ProtectionKind::TrailingProfit: return ProtectionExecType::ProtectiveLmt;
        case ProtectionKind::StopLoss:
        case ProtectionKind::TrailingStop: return ProtectionExecType::Market;
    }
    return ProtectionExecType::ProtectiveLmt;
}

Ratio default_slippage_for(ProtectionKind k) noexcept {
    switch (k) {
        case ProtectionKind::TakeProfit:
        case ProtectionKind::TrailingProfit: return Ratio::from_raw(50'000'000);   // 0.50 %
        case ProtectionKind::StopLoss:
        case ProtectionKind::TrailingStop: return Ratio::from_raw(100'000'000);   // 1.00 %
    }
    return Ratio::from_raw(50'000'000);
}

void persist_plan(EngineContext& ctx, const PositionProtectionPlan& plan) {
    if (plan.rules.empty()) {
        ctx.db().delete_kv(kv_key_for(plan.symbol));
    } else {
        ctx.db().set_kv(kv_key_for(plan.symbol), codec::dump_json(encode_protection_plan(plan)), ctx.now_iso());
    }
}

}  // namespace

std::string_view to_string(ProtectionKind k) noexcept {
    switch (k) {
        case ProtectionKind::TakeProfit: return "take_profit";
        case ProtectionKind::StopLoss: return "stop_loss";
        case ProtectionKind::TrailingProfit: return "trailing_profit";
        case ProtectionKind::TrailingStop: return "trailing_stop";
    }
    return "take_profit";
}

std::string_view to_string(ProtectionQtyMode m) noexcept {
    switch (m) {
        case ProtectionQtyMode::Percent: return "percent";
        case ProtectionQtyMode::Shares: return "shares";
    }
    return "percent";
}

std::string_view to_string(ProtectionExecType e) noexcept {
    switch (e) {
        case ProtectionExecType::ProtectiveLmt: return "protective_lmt";
        case ProtectionExecType::Market: return "market";
    }
    return "protective_lmt";
}

std::string_view to_string(ProtectionStatus s) noexcept {
    switch (s) {
        case ProtectionStatus::Active: return "active";
        case ProtectionStatus::Triggered: return "triggered";
        case ProtectionStatus::Filled: return "filled";
        case ProtectionStatus::Cancelled: return "cancelled";
        case ProtectionStatus::Failed: return "failed";
    }
    return "active";
}

std::optional<ProtectionKind> parse_protection_kind(std::string_view s) noexcept {
    if (s == "take_profit") return ProtectionKind::TakeProfit;
    if (s == "stop_loss") return ProtectionKind::StopLoss;
    if (s == "trailing_profit") return ProtectionKind::TrailingProfit;
    if (s == "trailing_stop") return ProtectionKind::TrailingStop;
    return std::nullopt;
}

std::optional<ProtectionQtyMode> parse_protection_qty_mode(std::string_view s) noexcept {
    if (s == "percent") return ProtectionQtyMode::Percent;
    if (s == "shares") return ProtectionQtyMode::Shares;
    return std::nullopt;
}

std::optional<ProtectionExecType> parse_protection_exec_type(std::string_view s) noexcept {
    if (s == "protective_lmt") return ProtectionExecType::ProtectiveLmt;
    if (s == "market") return ProtectionExecType::Market;
    return std::nullopt;
}

std::optional<ProtectionStatus> parse_protection_status(std::string_view s) noexcept {
    if (s == "active") return ProtectionStatus::Active;
    if (s == "triggered") return ProtectionStatus::Triggered;
    if (s == "filled") return ProtectionStatus::Filled;
    if (s == "cancelled") return ProtectionStatus::Cancelled;
    if (s == "failed") return ProtectionStatus::Failed;
    return std::nullopt;
}

bool is_tp_side(ProtectionKind k) noexcept {
    switch (k) {
        case ProtectionKind::TakeProfit:
        case ProtectionKind::TrailingProfit: return true;
        case ProtectionKind::StopLoss:
        case ProtectionKind::TrailingStop: return false;
    }
    return true;
}

Json encode_protection_rule(const PositionProtectionRule& r) {
    Json j = Json::object();
    j["id"] = r.id;
    j["kind"] = std::string(to_string(r.kind));
    j["label"] = r.label;
    j["trigger_price"] = r.trigger_price.is_positive() ? px_json(r.trigger_price) : Json(nullptr);
    j["activation_price"] = r.activation_price.is_positive() ? px_json(r.activation_price) : Json(nullptr);
    j["trailing_pct"] = r.trailing_pct.is_positive() ? ratio_json(r.trailing_pct) : Json(nullptr);
    j["trailing_armed"] = r.trailing_armed;
    j["high_water_mark"] = r.high_water_mark.is_positive() ? px_json(r.high_water_mark) : Json(nullptr);
    j["qty_mode"] = std::string(to_string(r.qty_mode));
    j["qty_pct"] = r.qty_pct.is_positive() ? ratio_json(r.qty_pct) : Json(nullptr);
    j["qty_shares"] = r.qty_shares.is_positive() ? Json(r.qty_shares.count()) : Json(nullptr);
    j["exec_type"] = std::string(to_string(r.exec_type));
    j["slippage_pct"] = ratio_json(r.slippage_pct);
    j["status"] = std::string(to_string(r.status));
    j["trigger_attempt"] = r.trigger_attempt;
    j["linked_order_ids"] = r.linked_order_ids;
    j["linked_comp_id"] = r.linked_comp_id ? Json(*r.linked_comp_id) : Json(nullptr);
    j["target_shares"] = r.target_shares.count();
    j["prior_filled_shares"] = r.prior_filled_shares.count();
    j["prior_filled_value"] = money_json(r.prior_filled_value);
    j["filled_shares"] = r.filled_shares.count();
    j["avg_fill_price"] = (r.avg_fill_price && r.avg_fill_price->is_positive()) ? px_json(*r.avg_fill_price) : Json(nullptr);
    j["triggered_price"] = (r.triggered_price && r.triggered_price->is_positive()) ? px_json(*r.triggered_price) : Json(nullptr);
    j["triggered_at"] = r.triggered_at ? Json(*r.triggered_at) : Json(nullptr);
    j["completed_at"] = r.completed_at ? Json(*r.completed_at) : Json(nullptr);
    j["next_retry_at"] = r.next_retry_at ? Json(*r.next_retry_at) : Json(nullptr);
    j["consecutive_rejects"] = r.consecutive_rejects;
    j["chase_reprice_pending"] = r.chase_reprice_pending;
    j["chase_reprice_count"] = r.chase_reprice_count;
    j["plan_generation"] = r.plan_generation;
    j["last_error"] = r.last_error;
    j["created_at"] = r.created_at;
    j["updated_at"] = r.updated_at;
    return j;
}

Json encode_protection_plan(const PositionProtectionPlan& p) {
    Json j = Json::object();
    j["symbol"] = p.symbol;
    j["base_shares"] = p.base_shares.count();
    j["base_avg_cost"] = px_json(p.base_avg_cost);
    j["plan_generation"] = p.plan_generation;
    Json arr = Json::array();
    for (const auto& r : p.rules) arr.push_back(encode_protection_rule(r));
    j["rules"] = std::move(arr);
    j["updated_at"] = p.updated_at;
    return j;
}

std::optional<PositionProtectionPlan> decode_protection_plan(const Json& j) {
    try {
        if (!j.is_object() || !j.contains("symbol") || !j["symbol"].is_string()) return std::nullopt;
        PositionProtectionPlan p;
        p.symbol = std::string(core::text::py_strip(core::text::ascii_upper(j["symbol"].get<std::string>())));
        if (p.symbol.empty()) return std::nullopt;
        std::int64_t base_sh = 0;
        if (!read_i64(j, "base_shares", base_sh) || !read_i64(j, "plan_generation", p.plan_generation) ||
            !read_str(j, "updated_at", p.updated_at)) {
            return std::nullopt;
        }
        p.base_shares = Shares::of(base_sh);
        if (const auto px = opt_px(j, "base_avg_cost")) p.base_avg_cost = *px;
        if (j.contains("rules")) {
            if (!j["rules"].is_array()) return std::nullopt;
            // P1-24 + V-P1-19: strict schema validation; NEVER drop a corrupt rule or throw uncaught type_error.
            for (const auto& item : j["rules"]) {
                if (!item.is_object()) return std::nullopt;
                std::string ks, qs = "percent", es = "protective_lmt", ss = "active";
                if (!read_str(item, "kind", ks) || !read_str(item, "qty_mode", qs) || !read_str(item, "exec_type", es) ||
                    !read_str(item, "status", ss)) {
                    return std::nullopt;
                }
                const auto kind = parse_protection_kind(ks);
                const auto qmode = parse_protection_qty_mode(qs);
                const auto exec = parse_protection_exec_type(es);
                const auto status = parse_protection_status(ss);
                if (!kind || !qmode || !exec || !status) return std::nullopt;
                PositionProtectionRule r;
                if (!read_str(item, "id", r.id) || r.id.empty() || !read_str(item, "label", r.label)) return std::nullopt;
                r.kind = *kind;
                r.qty_mode = *qmode;
                r.exec_type = *exec;
                r.status = *status;
                if (const auto tp = opt_px(item, "trigger_price")) r.trigger_price = *tp;
                if (const auto ap = opt_px(item, "activation_price")) r.activation_price = *ap;
                if (const auto tr = opt_ratio(item, "trailing_pct")) r.trailing_pct = *tr;
                if (const auto hw = opt_px(item, "high_water_mark")) r.high_water_mark = *hw;
                if (const auto qp = opt_ratio(item, "qty_pct")) r.qty_pct = *qp;
                if (const auto sl = opt_ratio(item, "slippage_pct")) r.slippage_pct = *sl;
                if (const auto af = opt_px(item, "avg_fill_price")) r.avg_fill_price = *af;
                if (const auto tgp = opt_px(item, "triggered_price")) r.triggered_price = *tgp;
                std::int64_t qsh = 0, tsh = 0, pfsh = 0, fsh = 0;
                if (!read_bool(item, "trailing_armed", r.trailing_armed) || !read_i64(item, "qty_shares", qsh) ||
                    !read_i64(item, "trigger_attempt", r.trigger_attempt) || !read_i64(item, "target_shares", tsh) ||
                    !read_i64(item, "prior_filled_shares", pfsh) || !read_i64(item, "filled_shares", fsh) ||
                    !read_i64(item, "consecutive_rejects", r.consecutive_rejects) ||
                    !read_bool(item, "chase_reprice_pending", r.chase_reprice_pending) ||
                    !read_i64(item, "chase_reprice_count", r.chase_reprice_count) ||
                    !read_i64(item, "plan_generation", r.plan_generation) ||
                    !read_opt_str(item, "linked_comp_id", r.linked_comp_id) ||
                    !read_opt_str(item, "triggered_at", r.triggered_at) ||
                    !read_opt_str(item, "completed_at", r.completed_at) ||
                    !read_opt_str(item, "next_retry_at", r.next_retry_at) || !read_str(item, "last_error", r.last_error) ||
                    !read_str(item, "created_at", r.created_at) || !read_str(item, "updated_at", r.updated_at)) {
                    return std::nullopt;
                }
                if (r.qty_mode == ProtectionQtyMode::Shares && qsh <= 0) return std::nullopt;
                if (r.qty_mode == ProtectionQtyMode::Percent && !r.qty_pct.is_positive()) return std::nullopt;
                r.qty_shares = Shares::of(qsh);
                r.target_shares = Shares::of(tsh);
                r.prior_filled_shares = Shares::of(pfsh);
                r.filled_shares = Shares::of(fsh);
                if (item.contains("linked_order_ids") && !item["linked_order_ids"].is_null()) {
                    if (!item["linked_order_ids"].is_array()) return std::nullopt;
                    for (const auto& oid : item["linked_order_ids"]) {
                        if (!oid.is_string() || oid.get<std::string>().empty()) return std::nullopt;
                        r.linked_order_ids.push_back(oid.get<std::string>());
                    }
                }
                if (item.contains("prior_filled_value") && !item["prior_filled_value"].is_null()) {
                    if (!item["prior_filled_value"].is_number()) return std::nullopt;
                    r.prior_filled_value = Money::from_raw(codec::number_to_raw(item["prior_filled_value"], Money::kDecimals, {}, "prior_filled_value"));
                }
                p.rules.push_back(std::move(r));
            }
        }
        return p;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

static std::optional<PositionProtectionPlan> read_protection_row(const std::string& key, const std::string& raw) {
    try {
        const Json parsed = Json::parse(raw, nullptr, false);
        if (!parsed.is_discarded()) {
            if (auto p = decode_protection_plan(parsed)) return p;
        }
        log_event(core::LogLevel::Error, "corrupt_protection_plan_row",
                  {{"key", key}, {"error", parsed.is_discarded() ? "invalid JSON" : "corrupt plan or rule field"}});
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Error, "corrupt_protection_plan_row", {{"key", key}, {"error", std::string(e.what())}});
    }
    return std::nullopt;
}

std::vector<PositionProtectionPlan> list_position_protections(EngineContext& ctx) {
    std::vector<PositionProtectionPlan> out;
    for (const auto& [k, v] : ctx.db().list_kv_prefix(std::string(kPositionProtectionKvPrefix))) {
        if (auto p = read_protection_row(k, v)) out.push_back(std::move(*p));
    }
    return out;
}

std::vector<storage::CorruptRow> list_corrupt_position_protections(EngineContext& ctx) {
    std::vector<storage::CorruptRow> bad;
    const std::size_t pfx_len = kPositionProtectionKvPrefix.size();
    for (const auto& [k, v] : ctx.db().list_kv_prefix(std::string(kPositionProtectionKvPrefix))) {
        const std::string sym = k.size() > pfx_len ? k.substr(pfx_len) : k;
        try {
            const Json parsed = Json::parse(v, nullptr, false);
            if (parsed.is_discarded()) {
                bad.push_back({"kv_store", k, sym, "corrupt", "pos_prot JSON parse failed"});
                continue;
            }
            if (!decode_protection_plan(parsed)) {
                bad.push_back({"kv_store", k, sym, "corrupt", "pos_prot plan or rule schema invalid"});
            }
        } catch (const std::exception& e) {
            bad.push_back({"kv_store", k, sym, "corrupt", std::string("pos_prot decode error: ") + e.what()});
        }
    }
    return bad;
}

std::optional<PositionProtectionPlan> get_position_protection(EngineContext& ctx, const std::string& symbol) {
    const std::string sym = std::string(core::text::py_strip(core::text::ascii_upper(symbol)));
    if (sym.empty()) return std::nullopt;
    const std::string key = kv_key_for(sym);
    const auto raw = ctx.db().get_kv(key);
    return raw ? read_protection_row(key, *raw) : std::nullopt;
}

// Legacy rows are single rules, keyed by either symbol or rule ID. Read them
// only for reversal checks, without turning retired plans into live triggers.
Shares reversal_protection_commitment(EngineContext& ctx, const std::string& sym,
    const std::map<std::string, std::pair<std::string, Shares>>& by_order, const std::map<std::string, Shares>& by_comp) {
    Shares total;
    const auto invalid = [] { throw EngineError("無法核對賣出保護規則或股數，未沖銷。"); };
    std::vector<Json> rules;
    if (const auto plan = get_position_protection(ctx, sym)) {
        for (const auto& rule : plan->rules)
            if (rule.status == ProtectionStatus::Triggered) rules.push_back(encode_protection_rule(rule));
    } else if (ctx.db().get_kv(kv_key_for(sym))) invalid();
    for (const auto& [key, raw] : ctx.db().list_kv_prefix("spot_protection:")) {
        const auto r = Json::parse(raw, nullptr, false);
        if (!r.is_object()) invalid();
        if (key != "spot_protection:" + sym && (!r.contains("symbol") || r["symbol"] != sym)) continue;
        if ((r.contains("symbol") && r["symbol"] != sym) || !r.contains("status") || !r["status"].is_string()) invalid();
        const auto status = core::text::py_strip(r["status"].get_ref<const std::string&>());
        if (status.empty()) invalid();
        if (core::text::ascii_lower(status) == "triggered") rules.push_back(r);
    }
    for (const auto& r : rules) {
        const auto target = r.value("target_shares", r.value("quantity", r.value("shares", Json{})));
        const auto filled = r.value("filled_shares", Json(0));
        if (!target.is_number_integer() || target.get<std::int64_t>() <= 0 ||
            !filled.is_number_integer() || filled.get<std::int64_t>() < 0) invalid();
        auto ids = r.value("linked_order_ids", Json::array());
        if (!ids.is_array()) invalid();
        if (r.contains("order_id") && !r["order_id"].is_null()) ids.push_back(r["order_id"]);
        std::set<std::string> seen;
        Shares covered;
        for (const auto& id : ids) {
            if (!id.is_string()) invalid();
            const auto it = by_order.find(id.get_ref<const std::string&>());
            if (it != by_order.end() && seen.insert(it->second.first).second) covered = covered + it->second.second;
        }
        for (const char* field : {"comp_id", "linked_comp_id"}) {
            if (!r.contains(field) || r[field].is_null()) continue;
            if (!r[field].is_string()) invalid();
            const auto it = by_comp.find(r[field].get_ref<const std::string&>());
            if (it != by_comp.end()) covered = max_shares(covered, it->second);
        }
        const Shares left = Shares::of(target.get<std::int64_t>()) - Shares::of(filled.get<std::int64_t>());
        if (left > covered) total = total + (left - covered);
    }
    return total;
}

std::vector<std::string> active_protection_symbols(EngineContext& ctx) {
    std::vector<std::string> syms;
    for (const auto& p : list_position_protections(ctx)) {
        const bool needs_watch = std::any_of(p.rules.begin(), p.rules.end(), [](const PositionProtectionRule& r) {
            if (r.status == ProtectionStatus::Active) return true;
            return r.status == ProtectionStatus::Triggered && !is_tp_side(r.kind) && !r.linked_order_ids.empty() &&
                   r.chase_reprice_count < 3;
        });
        if (needs_watch) syms.push_back(p.symbol);
    }
    return syms;
}

PositionProtectionPlan save_position_protection_plan(EngineContext& ctx, const std::string& symbol, const Json& body) {
    const std::string sym = validate_symbol_for_market(ctx.market(), symbol);
    if (!body.is_object() || !body.contains("rules") || !body["rules"].is_array()) {
        throw EngineError("請求格式錯誤：必須提供 rules 陣列");
    }
    const bool allow_immediate = body.value("allow_immediate_trigger", false);
    const bool clear_history = body.value("clear_history", false);

    // Reconcile any existing triggered rules first so completed/cancelled orders do not block edits.
    (void)reconcile_position_protections(ctx, sym);
    const auto raw_existing = ctx.db().get_kv(kv_key_for(sym));
    const auto existing = get_position_protection(ctx, sym);
    if (raw_existing && !existing) {
        throw EngineError(sym + " 既有止盈止損保護計畫資料列損毀，已禁止自動覆寫以防原止損規則遺失；請先人工核對並明確刪除後再重建");
    }
    const auto pos = ctx.db().get_manual_position(sym);
    const Shares held = pos ? pos->shares : Shares{};
    const Px avg_cost = pos ? pos->avg_cost : Px{};
    const std::string now = ctx.now_iso();

    // Audit R2 P1: optimistic-concurrency check prevents a stale modal from silently deleting a rule that re-armed.
    if (body.contains("expected_updated_at")) {
        const std::string cur_rev = existing ? existing->updated_at : std::string();
        if (body["expected_updated_at"].is_string()) {
            const std::string exp = body["expected_updated_at"].get<std::string>();
            if (cur_rev != exp) {
                throw ConflictError("止盈止損計畫在編輯期間已於背景更新（可能有規則已觸發或重新待命），已為您保留最新狀態，請重新確認後再儲存");
            }
        } else if (body["expected_updated_at"].is_null()) {
            if (!cur_rev.empty()) {
                throw ConflictError("止盈止損計畫已於背景建立或更新，請重新整理後再儲存");
            }
        }
    }

    // Preserve in-flight Triggered rules unconditionally so live working broker orders are never orphaned.
    std::vector<PositionProtectionRule> kept_triggered;
    std::vector<PositionProtectionRule> kept_history;
    std::map<std::string, PositionProtectionRule> existing_active_by_id;
    std::set<std::string> terminal_ids;
    if (existing) {
        for (const auto& r : existing->rules) {
            if (r.status == ProtectionStatus::Triggered) {
                kept_triggered.push_back(r);
            } else if (r.status == ProtectionStatus::Active) {
                existing_active_by_id[r.id] = r;
            } else {
                terminal_ids.insert(r.id);
                if (!clear_history) kept_history.push_back(r);
            }
        }
    }

    const Json& in_rules = body["rules"];
    // Audit R2 P1: when caller supplies removed_ids, refuse silently dropping an existing Active rule not explicitly removed.
    if (body.contains("removed_ids") && body["removed_ids"].is_array() && !existing_active_by_id.empty()) {
        std::set<std::string> removed_set;
        for (const auto& rid : body["removed_ids"]) {
            if (rid.is_string() && !rid.get<std::string>().empty()) removed_set.insert(rid.get<std::string>());
        }
        std::set<std::string> submitted_ids;
        for (const auto& item : in_rules) {
            if (item.is_object() && item.contains("id") && item["id"].is_string()) {
                submitted_ids.insert(std::string(core::text::py_strip(item["id"].get<std::string>())));
            }
        }
        for (const auto& [eid, prev_r] : existing_active_by_id) {
            if (submitted_ids.count(eid) == 0 && removed_set.count(eid) == 0) {
                throw ConflictError("規則「" + prev_r.label + "」已於背景重新待命，未明確移除不可覆蓋，請先重新整理確認後再儲存");
            }
        }
    }
    if (in_rules.size() + kept_triggered.size() > kMaxProtectionRulesPerSymbol) {
        throw EngineError("單一標的最多設定 " + std::to_string(kMaxProtectionRulesPerSymbol) + " 筆止盈止損規則");
    }
    if (!in_rules.empty() && !held.is_positive()) {
        throw EngineError("目前未持有 " + sym + " 手動現股持倉，無法新增止盈止損規則");
    }

    // Audit P2-4: only use trigger-grade RTH quotes to seed/ratchet trailing HWM or validate immediate triggers.
    const storage::AppSettings settings = ctx.settings();
    const market::MarketSessionInfo session = ctx.session(&settings);
    const bool tw = ctx.market() == core::Market::TW;
    Px rth_ref_price;
    Px display_ref_price;
    if (const auto q = safe_quote(ctx, sym); q && q->price.is_positive()) {
        if (ctx.profile().paper || !q->is_stale) display_ref_price = q->price;
        const bool strict_ok = quote_tradable(ctx, *q, session.is_rth) &&
                               (tw || ctx.profile().paper || us_rth_trigger_ok(ctx, *q, session));
        if (strict_ok) rth_ref_price = q->price;
    }
    const Px ref_price = rth_ref_price.is_positive() ? rth_ref_price : display_ref_price;
    const Px init_hwm = rth_ref_price.is_positive() ? rth_ref_price : avg_cost;

    const Ratio kMinTrail = Ratio::from_raw(10'000'000);   // 0.10 %
    const Ratio kMaxTrail = Ratio::from_raw(5'000'000'000); // 50.00 %
    const Ratio kMaxSlip = Ratio::from_raw(1'000'000'000);  // 10.00 %
    const Ratio k100Pct = Ratio::from_units(100);

    std::vector<PositionProtectionRule> new_active;
    std::set<std::string> used_ids;
    for (const auto& r : kept_triggered) used_ids.insert(r.id);

    std::size_t tp_idx = 0, sl_idx = 0;
    for (const auto& item : in_rules) {
        if (!item.is_object()) throw EngineError("規則項目必須為 JSON 物件");
        const auto kind = parse_protection_kind(item.value("kind", std::string()));
        if (!kind) throw EngineError("無效的規則類型 kind（支援 take_profit / stop_loss / trailing_profit / trailing_stop）");

        const std::string req_id = std::string(core::text::py_strip(item.value("id", std::string())));
        // Audit P2-6: refuse resurrecting a rule that already filled / cancelled / failed while the modal was open.
        if (!req_id.empty() && terminal_ids.count(req_id) != 0) {
            throw EngineError("規則 " + req_id + " 已成交或結案，請重新整理止盈止損視窗後再儲存");
        }
        // If caller echoed back an existing Triggered rule, skip duplicating it (already in kept_triggered).
        if (!req_id.empty() && used_ids.count(req_id) != 0) {
            const bool is_trig = std::any_of(kept_triggered.begin(), kept_triggered.end(),
                                             [&](const PositionProtectionRule& x) { return x.id == req_id; });
            if (is_trig) continue;
        }

        PositionProtectionRule r;
        r.kind = *kind;
        r.status = ProtectionStatus::Active;
        if (!req_id.empty() && existing_active_by_id.count(req_id) != 0 && used_ids.count(req_id) == 0) {
            const auto& prev = existing_active_by_id[req_id];
            r.id = req_id;
            r.created_at = prev.created_at;
            // Audit P2-1: advance attempt counter on edit so replay_legs never collides with earlier dead attempts.
            r.trigger_attempt = prev.trigger_attempt + 1;
            r.consecutive_rejects = prev.consecutive_rejects;
        } else {
            r.id = new_id("ppr-", 8);
            r.created_at = now;
        }
        used_ids.insert(r.id);
        r.updated_at = now;

        const std::size_t side_num = is_tp_side(*kind) ? ++tp_idx : ++sl_idx;
        const std::string raw_label = std::string(core::text::py_strip(item.value("label", std::string())));
        r.label = raw_label.empty() ? default_label(*kind, side_num) : raw_label.substr(0, 48);

        const auto qmode = parse_protection_qty_mode(item.value("qty_mode", std::string("percent")));
        if (!qmode) throw EngineError("無效的數量模式 qty_mode（支援 percent / shares）");
        r.qty_mode = *qmode;
        if (r.qty_mode == ProtectionQtyMode::Percent) {
            std::optional<Ratio> qp;
            try {
                qp = opt_ratio(item, "qty_pct");
            } catch (const std::exception& e) {
                throw EngineError(std::string("qty_pct 數值無效：") + e.what());
            }
            if (!qp || !qp->is_positive() || *qp > k100Pct) {
                throw EngineError("賣出比例 qty_pct 必須介於 0%（不含）至 100% 之間");
            }
            r.qty_pct = core::round_to(*qp, 2, core::Round::HalfEven);
        } else {
            if (!item.contains("qty_shares") || !item["qty_shares"].is_number_integer()) {
                throw EngineError("指定股數模式必須提供整數 qty_shares");
            }
            r.qty_shares = Shares::of(item["qty_shares"].get<std::int64_t>());
            if (!r.qty_shares.is_positive()) throw EngineError("賣出股數 qty_shares 必須大於 0");
        }
        // Audit R2 P2-5 + V-P1-11: keep partial-fill carry-over AND any open next-day linked_comp_id on an active rule.
        if (const auto pit = existing_active_by_id.find(r.id); pit != existing_active_by_id.end()) {
            const auto& prev = pit->second;
            const bool same_qty = prev.qty_mode == r.qty_mode && prev.qty_pct == r.qty_pct && prev.qty_shares == r.qty_shares;
            if (prev.prior_filled_shares.is_positive()) {
                r.prior_filled_shares = prev.prior_filled_shares;
                r.prior_filled_value = prev.prior_filled_value;
                r.filled_shares = prev.filled_shares;
                r.avg_fill_price = prev.avg_fill_price;
                if (same_qty) r.target_shares = prev.target_shares;
            }
            if (prev.linked_comp_id && !prev.linked_comp_id->empty() && prev.kind == r.kind && same_qty) {
                r.linked_comp_id = prev.linked_comp_id;
                if (prev.target_shares.is_positive()) r.target_shares = prev.target_shares;
            }
        }

        if (item.contains("exec_type") && item["exec_type"].is_string()) {
            const auto exec = parse_protection_exec_type(item["exec_type"].get<std::string>());
            if (!exec) throw EngineError("無效的委託方式 exec_type（支援 protective_lmt / market）");
            r.exec_type = *exec;
        } else {
            r.exec_type = default_exec_for(*kind);
        }

        try {
            if (const auto sl = opt_ratio(item, "slippage_pct")) {
                if (sl->is_negative() || *sl > kMaxSlip) throw EngineError("滑點保護 slippage_pct 必須介於 0% 至 10% 之間");
                r.slippage_pct = core::round_to(*sl, 2, core::Round::HalfEven);
            } else {
                r.slippage_pct = default_slippage_for(*kind);
            }
        } catch (const EngineError&) {
            throw;
        } catch (const std::exception& e) {
            throw EngineError(std::string("slippage_pct 數值無效：") + e.what());
        }

        const std::string cur(ctx.profile().cur());
        if (*kind == ProtectionKind::TakeProfit || *kind == ProtectionKind::StopLoss) {
            std::optional<Px> tp;
            try {
                tp = opt_px(item, "trigger_price");
            } catch (const std::exception& e) {
                throw EngineError(std::string("trigger_price 數值無效：") + e.what());
            }
            if (!tp || !tp->is_positive()) throw EngineError("固定止盈／止損規則必須填入大於 0 的觸發價");
            r.trigger_price = round_market_price(ctx, *tp, sym,
                                                 *kind == ProtectionKind::TakeProfit ? core::Round::Ceil : core::Round::Floor,
                                                 false, std::nullopt);
            if (!r.trigger_price.is_positive()) throw EngineError("觸發價經最小跳動單位對齊後無效");
            if (!allow_immediate && ref_price.is_positive()) {
                if (*kind == ProtectionKind::TakeProfit && r.trigger_price <= ref_price) {
                    throw EngineError(r.label + " 止盈觸發價 " + cur + fmt2(r.trigger_price) + " 低於或等於目前現價 " + cur +
                                      fmt2(ref_price) + "，將立即觸發賣出；請調高觸發價或明確勾選允許立即觸發");
                }
                if (*kind == ProtectionKind::StopLoss && r.trigger_price >= ref_price) {
                    throw EngineError(r.label + " 止損觸發價 " + cur + fmt2(r.trigger_price) + " 高於或等於目前現價 " + cur +
                                      fmt2(ref_price) + "，將立即觸發賣出；請調低觸發價或明確勾選允許立即觸發");
                }
            }
        } else {
            std::optional<Ratio> tr;
            try {
                tr = opt_ratio(item, "trailing_pct");
            } catch (const std::exception& e) {
                throw EngineError(std::string("trailing_pct 數值無效：") + e.what());
            }
            if (!tr || *tr < kMinTrail || *tr > kMaxTrail) {
                throw EngineError("移動回撤比例 trailing_pct 必須介於 0.1% 至 50% 之間");
            }
            r.trailing_pct = core::round_to(*tr, 2, core::Round::HalfEven);
            if (*kind == ProtectionKind::TrailingProfit) {
                std::optional<Px> act;
                try {
                    act = opt_px(item, "activation_price");
                } catch (const std::exception& e) {
                    throw EngineError(std::string("activation_price 數值無效：") + e.what());
                }
                if (act && act->is_positive()) {
                    r.activation_price = round_market_price(ctx, *act, sym, core::Round::Ceil, false, std::nullopt);
                }
                // Preserve existing armed HWM; only ratchet with a verified RTH print (Audit P2-4).
                if (const auto it = existing_active_by_id.find(r.id);
                    it != existing_active_by_id.end() && it->second.kind == ProtectionKind::TrailingProfit &&
                    it->second.trailing_armed && it->second.high_water_mark.is_positive() &&
                    (!r.activation_price.is_positive() || it->second.high_water_mark >= r.activation_price)) {
                    r.trailing_armed = true;
                    r.high_water_mark = rth_ref_price.is_positive()
                                            ? core::max_of(it->second.high_water_mark, rth_ref_price)
                                            : it->second.high_water_mark;
                } else if (!r.activation_price.is_positive()) {
                    r.trailing_armed = true;
                    r.high_water_mark = init_hwm;
                }
                if (r.trailing_armed && r.high_water_mark.is_positive()) {
                    r.trigger_price = round_market_price(ctx, scale_pct(r.high_water_mark, r.trailing_pct, false, core::Round::Floor),
                                                         sym, core::Round::Floor, false, std::nullopt);
                }
            } else {  // TrailingStop: immediately armed from verified RTH price (or preserved HWM / avg cost off-hours)
                r.trailing_armed = true;
                r.high_water_mark = init_hwm;
                if (const auto it = existing_active_by_id.find(r.id);
                    it != existing_active_by_id.end() && it->second.kind == ProtectionKind::TrailingStop &&
                    it->second.high_water_mark.is_positive()) {
                    r.high_water_mark = rth_ref_price.is_positive()
                                            ? core::max_of(it->second.high_water_mark, rth_ref_price)
                                            : it->second.high_water_mark;
                }
                if (r.high_water_mark.is_positive()) {
                    r.trigger_price = round_market_price(ctx, scale_pct(r.high_water_mark, r.trailing_pct, false, core::Round::Floor),
                                                         sym, core::Round::Floor, false, std::nullopt);
                }
            }
            if (!allow_immediate && r.trailing_armed && r.trigger_price.is_positive() && ref_price.is_positive() &&
                r.trigger_price >= ref_price) {
                throw EngineError(r.label + " 移動觸發線 " + cur + fmt2(r.trigger_price) + " 高於或等於目前現價 " + cur +
                                  fmt2(ref_price) + "，將立即觸發賣出；請調大回撤比例或勾選允許立即觸發");
            }
        }
        new_active.push_back(std::move(r));
    }

    // Validate per-side cumulative allocation <= 100% (or <= held shares) across Active + Triggered rules.
    const auto validate_side = [&](bool tp_side, const char* side_zh) {
        Ratio pct_sum;
        Shares sh_sum;
        bool has_pct = false;
        bool has_sh = false;
        const auto accum = [&](const PositionProtectionRule& r) {
            if (is_tp_side(r.kind) != tp_side) return;
            if (r.qty_mode == ProtectionQtyMode::Percent) {
                has_pct = true;
                pct_sum += r.qty_pct;
            } else {
                has_sh = true;
                sh_sum = sh_sum + r.qty_shares;
            }
        };
        for (const auto& r : kept_triggered) accum(r);
        for (const auto& r : new_active) accum(r);
        if (has_pct && pct_sum > k100Pct) {
            throw EngineError(std::string(side_zh) + "合計賣出比例不可超過 100%（目前合計 " +
                              codec::raw_to_json(pct_sum.raw(), Ratio::kDecimals).dump() + "%）");
        }
        if (has_sh && held.is_positive() && sh_sum > held) {
            throw EngineError(std::string(side_zh) + "合計指定股數不可超過目前持倉（欲設 " + std::to_string(sh_sum.count()) +
                              " 股，持有 " + std::to_string(held.count()) + " 股）");
        }
        if (has_pct && has_sh && held.is_positive()) {
            const std::int64_t pct_sh =
                core::mul_div_or_throw(held.count(), pct_sum.raw(), 100 * Ratio::kScale, core::Round::Floor);
            if (sh_sum.count() + pct_sh > held.count()) {
                throw EngineError(std::string(side_zh) + "比例與股數合計賣出量超過目前持倉股數（" + std::to_string(held.count()) + " 股）");
            }
        }
    };
    validate_side(true, "止盈側");
    validate_side(false, "止損側");

    if (kept_history.size() > kMaxTerminalHistory) {
        kept_history.erase(kept_history.begin(), kept_history.end() - static_cast<std::ptrdiff_t>(kMaxTerminalHistory));
    }

    // Audit R2 P2-5: keep existing base_shares while active/triggered rules remain unless caller explicitly rebases.
    const bool rebase = body.value("rebase", false);
    const bool keep_base = !rebase && existing && existing->base_shares.is_positive() &&
                           (!existing_active_by_id.empty() || !kept_triggered.empty());
    PositionProtectionPlan plan;
    plan.symbol = sym;
    plan.base_shares = keep_base ? existing->base_shares : (held.is_positive() ? held : (existing ? existing->base_shares : Shares{}));
    plan.base_avg_cost = keep_base && existing->base_avg_cost.is_positive()
                             ? existing->base_avg_cost
                             : (avg_cost.is_positive() ? avg_cost : (existing ? existing->base_avg_cost : Px{}));
    // P1-1: bump generation whenever opening a fresh plan or rebasing so prior-round Filled rules never inflate new sells.
    plan.plan_generation = keep_base ? existing->plan_generation : ((existing ? existing->plan_generation : 0) + 1);
    plan.updated_at = now;
    for (auto& r : new_active) { r.plan_generation = plan.plan_generation; plan.rules.push_back(std::move(r)); }
    for (auto& r : kept_triggered) { if (!keep_base) r.plan_generation = plan.plan_generation; plan.rules.push_back(std::move(r)); }
    for (auto& r : kept_history) plan.rules.push_back(std::move(r));

    // V-P1-11: cancel any open comp-pprot-* rows not owned by kept Active/Triggered rules before saving.
    pprot_detail::cancel_unowned_comps(ctx, sym, plan.rules);

    ctx.db().atomic([&] { persist_plan(ctx, plan); });
    clear_corp_action_exit_freeze(ctx, prot_exit_freeze_key(sym));  // V-P1-08: operator reviewed & updated rules -> lift freeze
    ctx.touch();
    Json ev = encode_protection_plan(plan);
    ev["action"] = "save";
    ctx.emit(make_event("position_protections_updated", std::move(ev)));
    return plan;
}

}  // namespace gt::engine
