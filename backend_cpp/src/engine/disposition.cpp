// GridTrader route C - M4-B Taiwan disposition stocks (see disposition.hpp).
#include "engine/disposition.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "engine/bot_rules.hpp"
#include "engine/order_cancel.hpp"
#include "engine/reservations.hpp"
#include "engine/t1_lock.hpp"

#include <random>

namespace gt::engine {
namespace {

const std::string& current_process_boot_id() {
    static const std::string kBoot = []() {
        std::random_device rd;
        const std::uint64_t a = (static_cast<std::uint64_t>(rd()) << 32) ^ rd();
        const std::uint64_t b = (static_cast<std::uint64_t>(rd()) << 32) ^ rd();
        char buf[33];
        std::snprintf(buf, sizeof(buf), "%016llx%016llx", static_cast<unsigned long long>(a),
                      static_cast<unsigned long long>(b));
        return std::string(buf);
    }();
    return kBoot;
}

struct BuyNeedSplit {
    Shares waiting_need;        // NOT yet represented in committed_buys_today
    Shares working_single_max;  // already counted in committed_buys_today, still checked against single-order lot cap
};

BuyNeedSplit next_buy_need_split(const storage::BotConfig& bot) {
    BuyNeedSplit out;
    if (bot.strategy_type == storage::StrategyType::ClassicGrid && bot.classic_grid) {
        if (!bot.buy_paused && !bot.classic_grid->exit_active) {
            out.waiting_need = bot.classic_grid->per_grid_shares;
        }
        return out;
    }
    for (const auto& tr : bot.tranches) {
        // M04: use remaining unfilled shares (planned - filled) so partially filled tranches never overstate buy need!
        const Shares rem = max_shares(tr.planned_shares - tr.filled_shares, Shares{});
        if (!rem.is_positive()) continue;
        if (tr.status == core::TrancheStatus::Waiting) {
            out.waiting_need = max_shares(out.waiting_need, rem);
        } else if (tr.status == core::TrancheStatus::Submitted) {
            out.working_single_max = max_shares(out.working_single_max, rem);
        }
    }
    return out;
}

std::int64_t start_of_tw_day_ms(EngineContext& ctx) {
    const auto local = core::to_taipei(ctx.now_ms()).local;
    return core::from_taipei(core::CivilDateTime{local.date, core::CivilTime{}});
}

std::optional<Shares> committed_buys_today_checked(EngineContext& ctx, const std::string& symbol_in) {
    const std::string symbol = core::text::ascii_upper(symbol_in);
    Shares committed;
    try {
        for (const auto& o : ctx.db().list_reserved_orders()) {
            if (core::text::ascii_upper(o.symbol) == symbol && o.action == core::Action::Buy) committed = committed + remaining(o);
        }
        for (const auto& r : ctx.db().list_fills_since(core::format_iso_utc(start_of_tw_day_ms(ctx)), std::string("BUY"))) {
            if (core::text::ascii_upper(r.symbol) == symbol) committed = committed + r.qty;
        }
        return committed;
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Error, "committed_buys_today_read_failed", {{"symbol", symbol}, {"error", e.what()}});
        return std::nullopt;
    }
}

// H24: distinguish Prepared (pre-RPC crash -> provably unsent on restart), Dispatched (RPC entered), and UnknownOutcome.
enum class PendingReservePhase : std::uint8_t { Prepared = 0, Dispatched = 1, UnknownOutcome = 2 };

std::string_view phase_str(PendingReservePhase ph) noexcept {
    switch (ph) {
        case PendingReservePhase::Prepared: return "prepared";
        case PendingReservePhase::Dispatched: return "dispatched";
        case PendingReservePhase::UnknownOutcome: return "unknown";
    }
    return "unknown";
}

PendingReservePhase parse_phase(std::string_view s) noexcept {
    if (s == "prepared") return PendingReservePhase::Prepared;
    if (s == "dispatched") return PendingReservePhase::Dispatched;
    return PendingReservePhase::UnknownOutcome;
}

struct PendingReserve {
    Shares baseline;
    Shares delta;
    std::int64_t dispatched_ms{0};
    std::optional<std::int64_t> prior_rejected_count;
    std::optional<std::int64_t> prior_accepted_count;
    PendingReservePhase phase{PendingReservePhase::UnknownOutcome};
    std::string boot_id;
};

struct DispReservedState {
    bool ok{true};
    std::map<std::string, Shares> reserved;
    std::map<std::string, PendingReserve> pending;
};

bool parse_share_map(const Json& obj, std::map<std::string, Shares>& out) {
    if (!obj.is_object()) return false;
    for (auto e = obj.begin(); e != obj.end(); ++e) {
        if (!e.value().is_number_integer() && !e.value().is_number_unsigned()) return false;
        const std::int64_t v = e.value().get<std::int64_t>();
        if (v < 0) return false;
        out[core::text::ascii_upper(e.key())] = Shares::of(v);
    }
    return true;
}

bool parse_pending_map(const Json& obj, const std::map<std::string, Shares>& reserved,
                       std::map<std::string, PendingReserve>& out) {
    if (!obj.is_object()) return false;
    for (auto e = obj.begin(); e != obj.end(); ++e) {
        const std::string sym = core::text::ascii_upper(e.key());
        if (e.value().is_number_integer() || e.value().is_number_unsigned()) {
            const std::int64_t v = e.value().get<std::int64_t>();
            if (v <= 0) return false;
            const auto rit = reserved.find(sym);
            out[sym] = PendingReserve{rit != reserved.end() ? rit->second : Shares{}, Shares::of(v), 0, std::nullopt,
                                      std::nullopt, PendingReservePhase::UnknownOutcome, {}};
            continue;
        }
        if (!e.value().is_object()) return false;
        const auto& o = e.value();
        if (!o.contains("delta") || (!o["delta"].is_number_integer() && !o["delta"].is_number_unsigned())) return false;
        const std::int64_t delta = o["delta"].get<std::int64_t>();
        const std::int64_t base = o.value("baseline", std::int64_t{0});
        const std::int64_t ts = o.value("dispatched_ms", std::int64_t{0});
        if (delta <= 0 || base < 0 || ts < 0) return false;
        PendingReserve pr{Shares::of(base), Shares::of(delta), ts, std::nullopt, std::nullopt,
                          parse_phase(o.value("phase", std::string("unknown"))), o.value("boot_id", std::string())};
        if (o.contains("prior_rejected_count") && (o["prior_rejected_count"].is_number_integer() || o["prior_rejected_count"].is_number_unsigned())) {
            const std::int64_t v = o["prior_rejected_count"].get<std::int64_t>();
            if (v >= 0) pr.prior_rejected_count = v;
        }
        if (o.contains("prior_accepted_count") && (o["prior_accepted_count"].is_number_integer() || o["prior_accepted_count"].is_number_unsigned())) {
            const std::int64_t v = o["prior_accepted_count"].get<std::int64_t>();
            if (v >= 0) pr.prior_accepted_count = v;
        }
        out[sym] = pr;
    }
    return true;
}

DispReservedState load_disp_reserved_state(EngineContext& ctx) {
    DispReservedState st;
    std::optional<std::string> raw;
    try {
        raw = ctx.db().get_kv(kDispReservedKv);
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Error, "disposition_reserve_read_failed", {{"error", std::string(e.what())}});
        st.ok = false;
        return st;
    }
    if (!raw || raw->empty()) return st;
    const Json j = Json::parse(*raw, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        st.ok = false;
        return st;
    }
    if (j.value("date", std::string()) != tw_today(ctx)) return st;
    if (const auto it = j.find("symbols"); it != j.end() && !parse_share_map(*it, st.reserved)) {
        st.ok = false;
        return st;
    }
    if (const auto pit = j.find("pending"); pit != j.end() && !parse_pending_map(*pit, st.reserved, st.pending)) {
        st.ok = false;
        return st;
    }
    return st;
}

bool persist_disp_kv(EngineContext& ctx, const std::map<std::string, Shares>& m,
                     const std::map<std::string, PendingReserve>& pending = {}) {
    Json j = Json::object();
    j["date"] = tw_today(ctx);
    Json syms = Json::object();
    for (const auto& [k, v] : m) syms[k] = v.count();
    j["symbols"] = std::move(syms);
    if (!pending.empty()) {
        Json p = Json::object();
        for (const auto& [k, v] : pending) {
            Json row = Json{{"baseline", v.baseline.count()}, {"delta", v.delta.count()},
                            {"dispatched_ms", v.dispatched_ms}, {"phase", std::string(phase_str(v.phase))}};
            if (!v.boot_id.empty()) row["boot_id"] = v.boot_id;
            if (v.prior_rejected_count) row["prior_rejected_count"] = *v.prior_rejected_count;
            if (v.prior_accepted_count) row["prior_accepted_count"] = *v.prior_accepted_count;
            p[k] = std::move(row);
        }
        j["pending"] = std::move(p);
    }
    try {
        ctx.db().set_kv(kDispReservedKv, j.dump(), ctx.now_iso());
        return true;
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Error, "disposition_reserve_persist_failed", {{"error", std::string(e.what())}});
        return false;
    }
}

struct DetailCounts {
    std::int64_t rejected{0};
    std::int64_t accepted{0};
};

// M03: count ONLY dated rows with valid ts_utc_ms BEFORE capturing post-baseline dispatched_ms!
std::optional<DetailCounts> snapshot_detail_counts(EngineContext& ctx, const std::string& sym, Shares shares) {
    std::optional<std::vector<broker::ReserveStockDetailItem>> details;
    try {
        details = ctx.broker().list_reserve_details();
    } catch (const std::exception&) {
        return std::nullopt;
    }
    if (!details) return std::nullopt;
    DetailCounts c;
    for (const auto& d : *details) {
        if (core::text::ascii_upper(d.symbol) != sym || d.shares != shares) continue;
        if (!d.ts_utc_ms) continue;  // M03: undated details never enter rejection baseline/evidence
        if (d.status) ++c.accepted;
        else ++c.rejected;
    }
    return c;
}

bool detail_has_post_dispatch_accept(const std::vector<broker::ReserveStockDetailItem>& details, const std::string& sym,
                                     const PendingReserve& pr) {
    std::int64_t cur_acc_all = 0;
    for (const auto& d : details) {
        if (core::text::ascii_upper(d.symbol) != sym || d.shares != pr.delta || !d.ts_utc_ms) continue;
        if (d.status) {
            ++cur_acc_all;
            if (pr.dispatched_ms > 0 && *d.ts_utc_ms >= pr.dispatched_ms) return true;
        }
    }
    return pr.prior_accepted_count && cur_acc_all > *pr.prior_accepted_count;
}

bool detail_confirms_rejection_from(const std::vector<broker::ReserveStockDetailItem>& details, const std::string& sym,
                                    const PendingReserve& pr) {
    // M03 + R7-27: evaluate on a single snapshot — require BOTH valid timestamp >= exact pr.dispatched_ms AND
    // zero post-dispatch acceptances AND (when baseline exists) strict dated-rejection count increase!
    if (pr.dispatched_ms <= 0) return false;
    if (detail_has_post_dispatch_accept(details, sym, pr)) return false;
    std::int64_t cur_rej_all = 0;
    bool saw_post_dispatch_rej = false;
    for (const auto& d : details) {
        if (core::text::ascii_upper(d.symbol) != sym || d.shares != pr.delta || !d.ts_utc_ms) continue;
        if (!d.status) {
            ++cur_rej_all;
            if (*d.ts_utc_ms >= pr.dispatched_ms) saw_post_dispatch_rej = true;
        }
    }
    if (!saw_post_dispatch_rej) return false;
    if (pr.prior_rejected_count) return cur_rej_all > *pr.prior_rejected_count;
    return true;
}

bool detail_confirms_rejection(EngineContext& ctx, const std::string& sym, const PendingReserve& pr) {
    std::optional<std::vector<broker::ReserveStockDetailItem>> details;
    try {
        details = ctx.broker().list_reserve_details();
    } catch (const std::exception&) {
        return false;
    }
    return details && detail_confirms_rejection_from(*details, sym, pr);
}

}  // namespace

std::optional<broker::DispositionInfo> disposition_info(EngineContext& ctx, const std::string& symbol) {
    if (ctx.market() != core::Market::TW) return std::nullopt;
    std::optional<broker::DispositionInfo> info;
    try {
        info = ctx.broker().get_disposition_info(symbol);
    } catch (const std::exception&) {
        if (!ctx.profile().paper) {
            broker::DispositionInfo unk;
            unk.status_unknown = true;
            return unk;
        }
        return std::nullopt;
    }
    if (info && (info->active() || info->status_unknown)) return info;
    return std::nullopt;
}

bool disposition_blocks_buy(EngineContext& ctx, const std::string& symbol, Shares quantity) {
    const auto info = disposition_info(ctx, symbol);
    if (!info) return false;
    // P1-20: fail closed on unknown live disposition status AND honor prepay_ratio > 0 even if level == 0,
    // plus cumulative daily buy threshold (max_lots_total_orders).
    if (info->status_unknown) return true;
    if (!info->active()) return false;
    const Shares q = max_shares(quantity, Shares::of(1));
    const auto committed = committed_buys_today_checked(ctx, symbol);
    if (!committed) return true;  // P2-12: fail closed on DB read failure instead of understating daily buys
    // H11: separate single-order lot check from cumulative daily lot check!
    return info->needs_prepay_with_daily(q, *committed + q);
}

std::int64_t exit_reprice_cooldown_ms(EngineContext& ctx, const std::string& symbol) {
    const auto info = disposition_info(ctx, symbol);
    if (info && info->match_interval_min > 0) return core::checked_mul(info->match_interval_min, 60'000);
    return kExitRepriceCooldownMs;
}

std::map<std::string, Shares> load_disp_reserved(EngineContext& ctx) { return load_disp_reserved_state(ctx).reserved; }

void save_disp_reserved(EngineContext& ctx, const std::map<std::string, Shares>& m) { (void)persist_disp_kv(ctx, m); }

ReserveResult ensure_disposition_sell_reserve(EngineContext& ctx, const std::string& symbol, Shares quantity) {
    ReserveResult r;
    // P1-06: never issue broker reserve_stock() RPCs while Kill Switch is active.
    if (ctx.kill().latched() || ctx.kill().is_active(ctx.settings().kill_switch)) {
        r.ok = false;
        r.message = "全域急停（Kill Switch）已啟動，禁止執行處置股圈券";
        return r;
    }
    const auto info = disposition_info(ctx, symbol);
    if (!info) return r;
    // P1-20: never bypass stock reservation when live disposition status is unknown!
    if (info->status_unknown) {
        r.ok = false;
        r.message = "台股標的處置狀態暫時無法確認（券商資訊查詢異常），為防誤觸預收券規定已暫停新賣單，待連線恢復後自動重試";
        return r;
    }
    const std::string sym = core::text::ascii_upper(symbol);
    const auto sold_opt = committed_sells_today_checked(ctx, sym);
    if (!sold_opt) {
        r.ok = false;
        r.message = "當日賣出紀錄讀取失敗，為避免低估處置股圈券量已暫停送出";
        return r;
    }
    const Shares sold_and_working = *sold_opt;
    // H11: check single-order qty against single-order cap, cumulative qty against daily cap separately!
    const bool needs_prep = info->needs_prepay_with_daily(quantity, sold_and_working + quantity);
    if (!needs_prep) return r;
    auto st = load_disp_reserved_state(ctx);
    if (!st.ok) {
        r.ok = false;
        r.message = "處置股預收券本機紀錄讀取失敗或毀損，已中止送出以避免重複圈券";
        return r;
    }
    // P1-03 + P0-09 + C7 + H24 (Rule 6): reconcile pending[sym] against authoritative broker stock.reserve_summary!
    // Auto-clear Prepared markers from a prior boot (crashed before RPC dispatch); never blind-retry Dispatched/Unknown!
    if (const auto pit = st.pending.find(sym); pit != st.pending.end()) {
        const PendingReserve pr = pit->second;
        if (pr.phase == PendingReservePhase::Prepared && !pr.boot_id.empty() &&
            pr.boot_id != current_process_boot_id()) {
            st.pending.erase(sym);
            if (!persist_disp_kv(ctx, st.reserved, st.pending)) {
                r.ok = false;
                r.message = "處置股預收券清理未派送準備紀錄失敗，已暫停送出";
                return r;
            }
        } else {
            std::optional<std::map<std::string, Shares>> broker_res;
            try {
                broker_res = ctx.broker().list_reserved_stocks();
            } catch (const std::exception&) {
                broker_res.reset();
            }
            if (!broker_res) {
                r.ok = false;
                r.message = "先前送出之處置股預收券結果尚未獲券商確認，為避免重複圈券已暫停本次賣出，待券商圈券查詢恢復後自動核對";
                return r;
            }
            const auto bit = broker_res->find(sym);
            const Shares bval = bit != broker_res->end() ? bit->second : Shares{};
            st.reserved[sym] = max_shares(st.reserved[sym], bval);
            const Shares expected = pr.baseline + pr.delta;
            if (bval >= expected) {
                st.pending.erase(sym);
                if (!persist_disp_kv(ctx, st.reserved, st.pending)) {
                    r.ok = false;
                    r.message = "處置股預收券核對後寫入本機紀錄失敗，已暫停送出以避免重複圈券";
                    return r;
                }
            } else if (detail_confirms_rejection(ctx, sym, pr)) {
                st.pending.erase(sym);
                if (!persist_disp_kv(ctx, st.reserved, st.pending)) {
                    r.ok = false;
                    r.message = "處置股預收券核對後寫入本機紀錄失敗，已暫停送出以避免重複圈券";
                    return r;
                }
            } else if (bval >= sold_and_working + quantity) {
                // H24: broker already confirmed enough reserved shares for THIS sell -> allow exit without extra reserve!
                (void)persist_disp_kv(ctx, st.reserved, st.pending);
                return r;
            } else {
                (void)persist_disp_kv(ctx, st.reserved, st.pending);
                r.ok = false;
                r.message = "先前送出之處置股預收券尚待券商確認（目前查詢已圈 " + fmt_qty(bval) + " 股，預期至少 " +
                            fmt_qty(expected) +
                            " 股）；系統將於券商入帳或回報拒絕時自動解除，若您已在券商端確認未成立，可執行圈券待確認核對解除。";
                return r;
            }
        }
    }
    const Shares have = st.reserved.count(sym) != 0 ? st.reserved[sym] : Shares{};
    const Shares need = sold_and_working + quantity - have;
    if (!need.is_positive()) return r;
    // P1-01 + P1-03 (Rule 6): re-check Kill Switch and broker health BEFORE persisting pending[sym].
    if (ctx.kill().latched() || ctx.kill().is_active(ctx.settings().kill_switch)) {
        r.ok = false;
        r.message = "全域急停（Kill Switch）已啟動，圈券尚未送出";
        return r;
    }
    if (!ctx.broker().is_healthy()) {
        r.ok = false;
        r.message = "圈券尚未送出，系統將在連線恢復後自動重試";
        return r;
    }
    // H24 + M03: 1) persist Prepared BEFORE baseline query, 2) snapshot detail baseline, 3) capture disp_ms AFTER
    // baseline, 4) persist Dispatched immediately before RPC!
    const std::string& boot = current_process_boot_id();
    st.pending[sym] = PendingReserve{have, need, 0, std::nullopt, std::nullopt, PendingReservePhase::Prepared, boot};
    if (!persist_disp_kv(ctx, st.reserved, st.pending)) {
        r.ok = false;
        r.message = "處置股預收券準備紀錄寫入失敗，已中止送出以避免重複圈券";
        return r;
    }
    const auto prior_counts = snapshot_detail_counts(ctx, sym, need);
    // Re-check Kill Switch & broker health after baseline query before transitioning to Dispatched!
    if (ctx.kill().latched() || ctx.kill().is_active(ctx.settings().kill_switch)) {
        st.pending.erase(sym);
        (void)persist_disp_kv(ctx, st.reserved, st.pending);
        r.ok = false;
        r.message = "全域急停（Kill Switch）已啟動，圈券尚未送出";
        return r;
    }
    if (!ctx.broker().is_healthy()) {
        st.pending.erase(sym);
        (void)persist_disp_kv(ctx, st.reserved, st.pending);
        r.ok = false;
        r.message = "圈券尚未送出，系統將在連線恢復後自動重試";
        return r;
    }
    const std::int64_t disp_ms = ctx.now_ms();
    st.pending[sym] = PendingReserve{have, need, disp_ms,
                                     prior_counts ? std::optional<std::int64_t>(prior_counts->rejected) : std::nullopt,
                                     prior_counts ? std::optional<std::int64_t>(prior_counts->accepted) : std::nullopt,
                                     PendingReservePhase::Dispatched, boot};
    if (!persist_disp_kv(ctx, st.reserved, st.pending)) {
        r.ok = false;
        r.message = "處置股預收券前寫入本機紀錄失敗，已中止送出以避免重複圈券";
        return r;
    }
    broker::ReserveStockOutcome res;
    bool threw = false;
    try {
        res = ctx.broker().reserve_stock_checked(sym, need);
    } catch (const std::exception& e) {
        threw = true;
        res = {broker::ReserveOutcomeKind::OutcomeUnknown,
               std::string("券商正在確認圈券結果，為避免重複圈券，賣單暫時等待")};
        log_event(core::LogLevel::Warn, "disposition_reserve_exception", {{"symbol", sym}, {"error", e.what()}});
    }
    if (!res.accepted()) {
        // P0-09 + P1-03 + H24: keep pending[sym] (as UnknownOutcome) ONLY on thrown or structured OutcomeUnknown!
        if (!threw && !res.outcome_unknown()) {
            st.pending.erase(sym);
            (void)persist_disp_kv(ctx, st.reserved, st.pending);
        } else {
            st.pending[sym].phase = PendingReservePhase::UnknownOutcome;
            (void)persist_disp_kv(ctx, st.reserved, st.pending);
        }
        r.ok = false;
        r.message = res.message.empty() ? "券商未接受圈券，請確認可用庫存及券商限制" : res.message;
        return r;
    }
    st.reserved[sym] = have + need;
    st.pending.erase(sym);
    if (!persist_disp_kv(ctx, st.reserved, st.pending)) {
        r.ok = false;
        r.message = "處置股預收券已回報成功但本機帳本寫入失敗，已鎖定待下輪自動對帳防重複圈券";
        return r;
    }
    r.reserved_now = need;
    r.message = res.message.empty() ? "處置股已預收券 " + fmt_qty(need) + " 股" : res.message;
    return r;
}

DispPendingReconcileResult reconcile_disposition_pending_reserve(EngineContext& ctx, const std::string& symbol,
                                                                 bool confirm_not_reserved) {
    DispPendingReconcileResult out;
    const std::string sym = core::text::ascii_upper(symbol);
    auto st = load_disp_reserved_state(ctx);
    if (!st.ok) {
        out.status = "error";
        out.message = "處置股預收券本機紀錄讀取失敗或毀損，請先修復資料庫";
        return out;
    }
    const auto pit = st.pending.find(sym);
    if (pit == st.pending.end()) {
        out.resolved = true;
        out.status = "none";
        out.message = sym + " 目前沒有待確認的處置股圈券鎖定";
        return out;
    }
    out.had_pending = true;
    const PendingReserve pr = pit->second;
    if (pr.phase == PendingReservePhase::Prepared && !pr.boot_id.empty() && pr.boot_id != current_process_boot_id()) {
        st.pending.erase(sym);
        if (persist_disp_kv(ctx, st.reserved, st.pending)) {
            out.resolved = true;
            out.status = "cleared_prepared";
            out.message = sym + " 未派送之重啟前準備紀錄已安全清除，賣出已解除鎖定";
        } else {
            out.status = "error";
            out.message = "清除準備紀錄時寫入失敗";
        }
        return out;
    }
    std::optional<std::map<std::string, Shares>> broker_res;
    std::optional<std::vector<broker::ReserveStockDetailItem>> details;
    try {
        broker_res = ctx.broker().list_reserved_stocks();
        details = ctx.broker().list_reserve_details();
    } catch (const std::exception&) {
        broker_res.reset();
    }
    if (!broker_res) {
        out.status = "broker_unavailable";
        out.message = "無法向券商查詢目前圈券彙總，請待連線恢復後再試";
        return out;
    }
    const auto bit = broker_res->find(sym);
    const Shares bval = bit != broker_res->end() ? bit->second : Shares{};
    out.broker_reserved = bval;
    st.reserved[sym] = max_shares(st.reserved[sym], bval);
    const Shares expected = pr.baseline + pr.delta;
    if (bval >= expected) {
        st.pending.erase(sym);
        out.resolved = persist_disp_kv(ctx, st.reserved, st.pending);
        out.status = out.resolved ? "confirmed" : "error";
        out.message = out.resolved ? (sym + " 券商已確認圈券 " + fmt_qty(bval) + " 股，待確認鎖定已自動解除")
                                   : "圈券確認後寫入失敗";
        return out;
    }
    // R7-27: evaluate accept AND reject on ONE SINGLE list_reserve_details() snapshot to avoid contradictory views!
    if (details && detail_confirms_rejection_from(*details, sym, pr)) {
        st.pending.erase(sym);
        out.resolved = persist_disp_kv(ctx, st.reserved, st.pending);
        out.status = out.resolved ? "rejected" : "error";
        out.message = out.resolved ? (sym + " 券商明細已確認原圈券請求未成立，鎖定已自動解除")
                                   : "寫入失敗";
        return out;
    }
    if (confirm_not_reserved) {
        if (!details) {
            out.status = "broker_unavailable";
            out.message = "解除鎖定前須成功查詢券商圈券明細以防重複圈券，目前明細查詢失敗，請稍後重試";
            return out;
        }
        if (detail_has_post_dispatch_accept(*details, sym, pr)) {
            out.status = "still_pending";
            out.message = "券商圈券明細顯示已有新的成功圈券紀錄，無法以未成立方式解除，請稍候彙總同步";
            return out;
        }
        st.pending.erase(sym);
        out.resolved = persist_disp_kv(ctx, st.reserved, st.pending);
        out.status = out.resolved ? "cleared_operator" : "error";
        out.message = out.resolved ? (sym + " 已依券商即時查詢與人工核對解除圈券待確認鎖定（目前券商已圈 " + fmt_qty(bval) + " 股）")
                                   : "解除鎖定時寫入失敗";
        if (out.resolved) {
            ctx.emit_and_notify(make_event("disposition_pending_cleared",
                                           Json{{"symbol", sym}, {"broker_reserved", bval.count()},
                                                {"reason", out.message}}));
        }
        return out;
    }
    (void)persist_disp_kv(ctx, st.reserved, st.pending);
    out.status = "still_pending";
    out.message = sym + " 尚未在券商看到對應入帳或拒絕明細（目前券商已圈 " + fmt_qty(bval) + " 股，預期至少 " +
                  fmt_qty(expected) + " 股）；系統將持續自動同步，若已於券商 App 確認原圈券未成立，可手動點選「確認未圈券並解除鎖定」";
    return out;
}

std::optional<EngineEvent> sync_bot_disposition_hold(EngineContext& ctx, storage::BotConfig& bot, bool blocked) {
    if (blocked == bot.disposition_buy_hold) return std::nullopt;
    const auto info = disposition_info(ctx, bot.symbol);
    if (blocked && info && info->status_unknown) return std::nullopt;  // P2-23: never latch hold on transient unknown
    bot.disposition_buy_hold = blocked;
    ctx.db().save_bot(bot, ctx.now_iso());
    ctx.touch();
    const std::string lvl = (info && !info->status_unknown && info->level > 0)
                                ? "（第 " + std::to_string(info->level) + " 級處置，撮合間隔 " +
                                      std::to_string(info->match_interval_min) + " 分）"
                                : "";
    Json p = Json::object();
    p["bot_id"] = bot.id;
    p["bot_name"] = bot.name;
    p["symbol"] = bot.symbol;
    p["reason"] = blocked ? bot.symbol + " 進入處置" + lvl + "需預收款，已暫停買進（買進意圖完整保留、停利與移動停利照常），解除處置後自動恢復"
                          : bot.symbol + " 已解除處置／不需預收款，自動恢復買進";
    EngineEvent ev = make_event(blocked ? "disposition_buy_hold" : "disposition_buy_resumed", std::move(p));
    ctx.emit_and_notify(ev);
    return ev;
}

std::vector<EngineEvent> sync_disposition_holds(EngineContext& ctx) {
    std::vector<EngineEvent> evs;
    if (ctx.market() != core::Market::TW) return evs;
    // P1-06: never pull orders or mutate disposition holds while Kill Switch is active.
    if (ctx.kill().latched() || ctx.kill().is_active(ctx.settings().kill_switch)) return evs;
    for (auto bot : ctx.db().list_bots_safe().valid) {
        if (bot.custom_etf_id) continue;
        const BuyNeedSplit split = next_buy_need_split(bot);
        const Shares single_q = max_shares(split.waiting_need, split.working_single_max);
        const auto info = disposition_info(ctx, bot.symbol);
        if (info && info->status_unknown) continue;  // transient unknown blocks new buys at admission without flipping bot state
        const auto committed = committed_buys_today_checked(ctx, bot.symbol);
        if (!committed) continue;  // P2-12: transient DB read failure never flips bot hold state or undercounts
        // H11 + P2-10: do NOT double-count working Submitted tranches (already inside *committed!) into daily total!
        const bool blocked = single_q.is_positive() && info && info->active() &&
                             info->needs_prepay_with_daily(single_q, *committed + split.waiting_need);
        if (blocked == bot.disposition_buy_hold) continue;
        if (blocked) {
            // exit-only: pull every working BUY of the bot first (the tranches re-rest once the disposition ends)
            for (const auto& o : ctx.db().list_open_orders_safe().valid) {
                if (o.bot_id.value_or("") != bot.id || o.action != core::Action::Buy || o.broker_order_id.empty()) continue;
                if (o.status != core::OrderStatus::Submitted && o.status != core::OrderStatus::PartiallyFilled) continue;
                auto c = request_cancel_order(ctx, o.id, bot.symbol + " 列為需預收款處置股：撤銷尚未成交的機器人買單（只賣不買，意圖保留）");
                evs.insert(evs.end(), c.events.begin(), c.events.end());
            }
            if (auto fresh = ctx.db().get_bot(bot.id)) bot = *fresh;
        }
        if (auto ev = sync_bot_disposition_hold(ctx, bot, blocked)) evs.push_back(*ev);
    }
    return evs;
}

}  // namespace gt::engine
