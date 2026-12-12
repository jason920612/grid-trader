// GridTrader route C - M4-A position & cash reconciliation (see reconcile.hpp).
#include "engine/reconcile.hpp"

#include "core/text.hpp"
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"
#include "engine/position_protections.hpp"
#include "engine/reservations.hpp"

#include <map>
#include <set>

namespace gt::engine {
namespace {

const Ratio kShareEps = Ratio::from_raw(100);  // 1e-6 share

Json ratio_json(Ratio r) { return storage::codec::raw_to_json(r.raw(), Ratio::kDecimals); }

Ratio abs_ratio(Ratio r) { return r.is_negative() ? -r : r; }

}  // namespace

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
        Json out = Json::object();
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
        Json out = Json::object();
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
    CashReport cash = build_cash_report(ctx, s, open_orders.size(), needs_review.size());
    Json out = Json::object();
    out["last_sync_at"] = now;
    out["open_orders_count"] = open_orders.size();
    if (!positions && !cash.supported) {
        const std::string st = prof.paper ? "paper_simulated" : "unavailable";
        const std::string msg = prof.paper ? "模擬盤本機撮合，免外部券商對帳"
                                           : "尚未連線至券商 API 或目前帳戶未提供庫存／" + std::string(prof.currency()) + " 餘額查詢";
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
    Json mismatches = Json::array();
    std::size_t checked = 0;
    if (positions) {
        std::map<std::string, Shares> local;
        for (const auto& b : bots_safe.valid) {
            if (b.custom_etf_id) {
                for (const auto& c : b.etf_constituents) {
                    if (c.shares.is_positive()) local[c.symbol] = local[c.symbol] + c.shares;
                }
            } else if (b.total_shares.is_positive()) {
                local[b.symbol] = local[b.symbol] + b.total_shares;
            }
        }
        for (const auto& mp : manual_safe.valid) {
            if (mp.shares.is_positive()) local[mp.symbol] = local[mp.symbol] + mp.shares;
        }
        for (const auto& etf : etfs_safe.valid) {
            for (const auto& c : etf.constituents) {
                if (c.shares.is_positive()) local[c.symbol] = local[c.symbol] + c.shares;
            }
        }
        std::map<std::string, Ratio> broker_exact;
        std::map<std::string, std::optional<Shares>> yd;
        for (const auto& bp : *positions) {
            const std::string sym = core::text::ascii_upper(bp.symbol);
            broker_exact[sym] = broker_exact[sym] + Ratio::from_units(bp.quantity.count()) + bp.fractional_quantity;
            yd[sym] = bp.yd_quantity;
        }
        std::set<std::string> syms;
        for (const auto& [k, v] : local) syms.insert(k);
        for (const auto& [k, v] : broker_exact) syms.insert(k);
        checked = syms.size();
        for (const auto& sym : syms) {
            const Ratio loc = Ratio::from_units(local.count(sym) != 0 ? local[sym].count() : 0);
            const Ratio brk = broker_exact.count(sym) != 0 ? broker_exact[sym] : Ratio{};
            const Ratio diff = brk - loc;
            if (abs_ratio(diff) <= kShareEps) continue;
            const Ratio whole = Ratio::from_raw((brk.raw() / Ratio::kScale) * Ratio::kScale);
            const Ratio frac = brk - whole;
            Json item = Json::object();
            item["symbol"] = sym;
            item["local_shares"] = local.count(sym) != 0 ? local[sym].count() : 0;
            const bool has_frac = abs_ratio(frac) > kShareEps;
            if (has_frac) {
                item["broker_shares"] = ratio_json(core::round_to(brk, 6, core::Round::HalfEven));
                item["diff_shares"] = ratio_json(core::round_to(diff, 6, core::Round::HalfEven));
                item["fractional_remainder"] = ratio_json(core::round_to(frac, 6, core::Round::HalfEven));
            } else {
                item["broker_shares"] = brk.raw() / Ratio::kScale;
                item["diff_shares"] = diff.raw() / Ratio::kScale;
            }
            if (yd.count(sym) != 0 && yd[sym]) item["yd_quantity"] = yd[sym]->count();
            mismatches.push_back(std::move(item));
        }
    }
    const bool cash_mismatch = cash.status == "mismatch";
    const bool overall = !mismatches.empty() || cash_mismatch || !needs_review.empty();
    std::vector<std::string> parts;
    if (!needs_review.empty()) parts.push_back("待人工核對跨日委託 " + std::to_string(needs_review.size()) + " 筆");
    if (!mismatches.empty()) {
        parts.push_back("庫存不符 " + std::to_string(mismatches.size()) + " 檔");
    } else if (positions) {
        parts.push_back("庫存一致（" + std::to_string(checked) + " 檔）");
    }
    if (cash_mismatch) {
        parts.push_back("交割戶資金差額 " + signed2(cash.adjusted_diff.value_or(cash.diff)) + " " + std::string(prof.currency()));
    } else if (cash.status == "unverified") {
        parts.push_back(std::string(prof.settle_label()) + " 未交割明細暫無法確認（待恢復後重對帳）");
    } else if (cash.supported) {
        const Money eff = cash.local_expected + cash.diff;
        parts.push_back(std::string("資金") + (cash.status == "synced" ? "已自動對齊" : "一致") + "（" + std::string(prof.cur()) + fmt2(eff) + "）");
    }
    std::string summary;
    for (std::size_t i = 0; i < parts.size(); ++i) summary += (i == 0 ? "" : "｜") + parts[i];
    out["status"] = overall ? "mismatch" : "matched";
    out["needs_review_count"] = needs_review.size();
    out["mismatches"] = mismatches;
    out["cash"] = cash.json;
    out["message"] = std::string(overall ? "⚠️ 券商 API 對帳異常：" : (cash.status == "unverified" ? "券商 API 對帳（未交割明細暫無法確認）：" : "券商 API 對帳一致：")) +
                     summary;
    if (overall) ctx.emit(make_event("account_mismatch", out));
    if (ctx.cash_block().active && cash.supported && cash.status != "unverified") check_cash_block_recovery_after_pool_change(ctx);
    return out;
}

// M4-C2: the last report is kept for GET /api/dashboard (strategy_engine._last_reconciliation).
Json reconcile_positions(EngineContext& ctx) {
    Json r = reconcile_positions_unrecorded(ctx);
    ctx.runtime().last_reconciliation = r;
    return r;
}

}  // namespace gt::engine
