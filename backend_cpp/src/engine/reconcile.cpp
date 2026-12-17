// GridTrader route C - M4-A position & cash reconciliation (see reconcile.hpp).
#include "engine/reconcile.hpp"

#include "core/text.hpp"
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"
#include "engine/position_protections.hpp"
#include "engine/reservations.hpp"
#include "engine/settlement_fallback.hpp"

namespace gt::engine {

Json reconcile_positions_unrecorded(EngineContext& ctx) {
    const storage::AppSettings s = ctx.settings();
    const AccountProfile& prof = ctx.profile();
    const std::string now = ctx.now_iso();
    const auto open_safe = ctx.db().list_open_orders_safe();
    const auto review_safe = ctx.db().list_needs_review_orders_safe();
    const auto bots_safe = ctx.db().list_bots_safe();
    const auto manual_safe = ctx.db().list_manual_positions_safe();
    const auto etfs_safe = ctx.db().list_custom_etfs_safe();
    const auto comps_safe = ctx.db().list_compensation_orders_safe();
    const auto prot_corrupt = list_corrupt_position_protections(ctx);
    const auto& open_orders = open_safe.valid;
    const auto& needs_review = review_safe.valid;
    const std::size_t corrupt_total = open_safe.corrupt.size() + review_safe.corrupt.size() + bots_safe.corrupt.size() +
                                      manual_safe.corrupt.size() + etfs_safe.corrupt.size() + comps_safe.corrupt.size() +
                                      prot_corrupt.size();
    // V-14: NEVER silently drop corrupt ledger rows or report "matched" / run auto_sync_broker_cash on corrupt books!
    if (corrupt_total > 0) {
        const std::string msg = "⚠️ 本機帳本偵測到 " + std::to_string(corrupt_total) + " 筆損毀紀錄，已阻斷自動資金對齊並標記對帳異常，請人工檢查資料庫";
        CashReport cash;
        cash.status = "unverified";
        cash.json = Json::object();
        cash.json["status"] = "unverified";
        cash.json["message"] = msg;
        ctx.last_cash_report() = cash;
        Json out{{"positions_verified", false}};
        out["last_sync_at"] = now;
        out["open_orders_count"] = open_orders.size();
        out["needs_review_count"] = needs_review.size();
        out["corrupt_rows_count"] = corrupt_total;
        if (!prot_corrupt.empty()) out["corrupt_protections_count"] = prot_corrupt.size();
        out["status"] = "mismatch";
        out["mismatches"] = Json::array();
        out["cash"] = cash.json;
        out["message"] = msg;
        ctx.emit(make_event("account_mismatch", out));
        return out;
    }
    // V-P1-18 + P2-02: when a non-paper broker is disconnected/degraded OR startup recovery is incomplete, refuse to
    // read balance or run auto_sync_broker_cash so unbooked late fills can NEVER be double-booked!
    if (!prof.paper && (!ctx.broker().is_healthy() || !ctx.recovery_complete())) {
        const std::string msg = !ctx.recovery_complete()
                                    ? "啟動復原尚未完成，暫停庫存與資金對帳（待復原完成後自動重對）"
                                    : "券商連線異常或委託同步降級，暫停庫存與資金對帳（待恢復健康同步後自動重對）";
        CashReport cash;
        cash.status = "unavailable";
        cash.json = Json::object();
        cash.json["status"] = "unavailable";
        cash.json["message"] = msg;
        ctx.last_cash_report() = cash;
        Json out{{"positions_verified", false}};
        out["last_sync_at"] = now;
        out["open_orders_count"] = open_orders.size();
        out["status"] = "unavailable";
        out["mismatches"] = Json::array();
        out["cash"] = cash.json;
        out["message"] = msg;
        return out;
    }
    std::optional<std::vector<broker::BrokerPosition>> positions;
    try {
        positions = ctx.broker().list_positions();
    } catch (const std::exception&) {
        positions.reset();
    }
    PositionMatchResult pos_res;
    if (positions) {
        pos_res = compute_position_mismatches(bots_safe.valid, manual_safe.valid, etfs_safe.valid, *positions);
    }
    const std::optional<bool> prefetched_pos_ok = positions ? std::optional<bool>(pos_res.mismatches.empty()) : std::optional<bool>(false);
    CashReport cash = build_cash_report(ctx, s, open_orders.size(), needs_review.size(), prefetched_pos_ok, pos_res.checked);
    Json out{{"positions_verified", false}};
    out["last_sync_at"] = now;
    out["open_orders_count"] = open_orders.size();
    out["positions_verified"] = positions.has_value();
    if (!positions && !cash.supported && (prof.paper || !ctx.broker().supports_live_balance_check())) {
        const std::string st = prof.paper ? "paper_simulated" : "unavailable";
        const std::string msg = prof.paper ? "模擬盤本機撮合，免外部券商對帳"
                                           : "暫時查不到券商庫存與餘額。帳款維持原狀，系統會自動重查，請確認券商連線。";
        cash.status = st;
        cash.json["status"] = st;
        cash.json["message"] = msg;
        ctx.last_cash_report() = cash;
        out["status"] = st;
        out["mismatches"] = Json::array();
        out["cash"] = cash.json;
        out["message"] = msg;
        return out;
    }
    const Json& mismatches = pos_res.mismatches;
    const std::size_t checked = pos_res.checked;
    const bool cash_mismatch = cash.status == "mismatch";
    const bool using_fallback = cash.json.value("settlement_fallback", false);
    const bool pending = !prof.paper && !positions;
    const bool overall = !mismatches.empty() || cash_mismatch || !needs_review.empty();
    std::vector<std::string> parts;
    if (!needs_review.empty()) parts.push_back("待人工核對跨日委託 " + std::to_string(needs_review.size()) + " 筆");
    if (!mismatches.empty()) {
        parts.push_back("庫存不符 " + std::to_string(mismatches.size()) + " 檔");
    } else if (pending) {
        parts.push_back("庫存待券商確認（系統將自動重查）");
    } else if (positions) {
        parts.push_back("庫存一致（" + std::to_string(checked) + " 檔）");
    }
    if (cash_mismatch) {
        parts.push_back("交割戶資金差額 " + signed2(cash.adjusted_diff.value_or(cash.diff)) + " " + std::string(prof.currency()) +
                        (using_fallback ? "（帳本＋餘額補償）" : ""));
    } else if (cash.status == "unverified") {
        parts.push_back(std::string(prof.settle_label()) + " 未交割明細暫無法確認（待恢復後重對帳）");
    } else if (cash.supported) {
        const Money eff = cash.local_expected + cash.diff;
        parts.push_back(std::string("資金") + (cash.status == "synced" ? "已自動對齊" : "一致") + "（" + std::string(prof.cur()) +
                        fmt2(eff) + (using_fallback ? "｜帳本＋餘額補償" : "") + "）");
    }
    std::string summary;
    for (std::size_t i = 0; i < parts.size(); ++i) summary += (i == 0 ? "" : "｜") + parts[i];
    const bool unverified = pending || cash.status == "unverified" ||
                            (!prof.paper && ctx.broker().supports_live_balance_check() && !cash.supported);
    out["status"] = overall ? "mismatch" : unverified ? "unverified" : "matched";
    out["needs_review_count"] = needs_review.size();
    out["mismatches"] = mismatches;
    out["cash"] = cash.json;
    out["message"] = std::string(overall ? "券商對帳有差異，請核對成交與餘額。" : (unverified ? "對帳尚未完成。" : "券商對帳一致。")) +
                     summary;
    if (overall) ctx.emit(make_event("account_mismatch", out));
    if (ctx.cash_block().has_any() && cash.supported && cash.status != "unverified") check_cash_block_recovery_after_pool_change(ctx);
    return out;
}

// M4-C2: the last report is kept for GET /api/dashboard (strategy_engine._last_reconciliation).
static Json publish_reconciliation(EngineContext& ctx, Json r) {
    auto& prev = ctx.runtime().last_reconciliation;
    if (!ctx.profile().paper) {
        if (r.value("positions_verified", false)) r["last_verified_at"] = r.at("last_sync_at");
        else if (prev.is_object() && prev.contains("last_verified_at")) r["last_verified_at"] = prev.at("last_verified_at");
        else if (prev.is_object() && prev.value("positions_verified", false) && prev.contains("last_sync_at"))
            r["last_verified_at"] = prev.at("last_sync_at");
    }
    prev = r;
    ctx.touch();
    return r;
}

Json invalidate_reconciliation(EngineContext& ctx, const std::string& message) {
    ctx.runtime().last_reconcile_mono.reset();
    return publish_reconciliation(ctx, Json{{"last_sync_at", ctx.now_iso()}, {"status", "unavailable"},
        {"positions_verified", false}, {"mismatches", Json::array()}, {"message", message}});
}

Json reconcile_positions(EngineContext& ctx) {
    Json r;
    try {
        r = reconcile_positions_unrecorded(ctx);
    } catch (const std::exception&) {
        r = Json{{"status", "unavailable"}, {"positions_verified", false}, {"last_sync_at", ctx.now_iso()},
                 {"mismatches", Json::array()}, {"message", "庫存與資金對帳尚未完成，請重新同步。"}};
    }
    return publish_reconciliation(ctx, std::move(r));
}

}  // namespace gt::engine
