// GridTrader route C - M4-A session close-out & vanished orders (see close_out.hpp).
#include "engine/close_out.hpp"
#include "engine/working_evidence.hpp"

#include "core/civil_time.hpp"
#include "engine/bot_legs.hpp"
#include "engine/cash_gate.hpp"
#include "engine/intents.hpp"
#include "engine/manual_orders.hpp"
#include "engine/order_updates.hpp"
#include "engine/tentative_price.hpp"
#include "engine/typhoon.hpp"
#include "market/session_tw.hpp"
#include "market/session_us.hpp"

namespace gt::engine {
namespace {

using core::OrderStatus;

bool working(OrderStatus s) {
    return s == OrderStatus::Submitted || s == OrderStatus::PartiallyFilled || s == OrderStatus::CancelPending;
}

std::int64_t close_utc_ms(EngineContext& ctx, const core::CivilDate& d) {
    return ctx.market() == core::Market::TW ? market::tw_market_close_utc_ms(d) : market::us_market_close_utc_ms(d);
}

// M5-Fix P1-B: the vanished row belongs to a protective exit that keeps running (the bot's Tier 3 is still `exiting`).
bool exit_kept_running(EngineContext& ctx, const storage::OrderRecord& o) {
    if (!stale_exit_review_row(ctx, o)) return false;
    auto bot = ctx.db().get_bot(*o.bot_id);
    if (!bot || bot->custom_etf_id) return false;
    const auto* t3 = find_tier(*bot, 3);
    return t3 != nullptr && t3->exit_active && t3->status == core::TierStatus::Exiting;
}

std::string kept_exit_reason(const AccountProfile& prof) {
    if (prof.tw()) {
        return "；此為第 3 段移動停利出場單：機器人維持「出場中」，今日改以券商昨日庫存（yd）核實仍持有的股數續行保護性出場"
               "（08:30 續掛／盤中追價），絕不重複賣出可能已成交的股數；無法核實時暫停送單並另行通知，請盡速核對成交明細後人工結案";
    }
    return "；此為第 3 段移動停利出場單：機器人維持「出場中」，但無法向券商核實前一日委託是否已成交，為避免重複賣出，"
           "保護性出場暫停送出新單，請盡速核對庫存與成交明細後人工結案（結案後自動續行）";
}

bool trade_matches_order_day(EngineContext& ctx, const storage::OrderRecord& o, const broker::BrokerTradeStatus& st) {
    if (st.identity_conflict) return true;
    // R12-03: require affirmative proven exchange day + symbol/action/qty before post-close expiry or vanish suppression!
    return broker_trade_affirmatively_owns_order(ctx, o, st, !ctx.profile().paper);
}

bool has_order_in_multi(EngineContext& ctx, const storage::OrderRecord& o,
                        const std::map<std::string, std::vector<broker::BrokerTradeStatus>>& updates_multi) {
    if (o.broker_order_id.empty()) return false;
    const auto it = updates_multi.find(o.broker_order_id);
    if (it == updates_multi.end()) return false;
    for (const auto& st : it->second) {
        if (trade_matches_order_day(ctx, o, st)) return true;
    }
    return false;
}

}  // namespace

std::optional<core::CivilDate> order_session_date(EngineContext& ctx, const storage::OrderRecord& o) {
    const std::string raw = o.effective_et_date.value_or(o.submitted_et_date.value_or(""));
    if (!raw.empty()) {
        if (auto d = core::parse_iso_date(raw.substr(0, 10))) return d;
    }
    const auto created = core::parse_iso8601_utc_ms(o.created_at, core::NaiveTz::Utc);
    if (!created) return std::nullopt;
    return ctx.market() == core::Market::TW ? core::to_taipei(*created).local.date : core::to_new_york(*created).local.date;
}

bool stale_exit_review_row(EngineContext& ctx, const storage::OrderRecord& o) {
    if (o.status != OrderStatus::NeedsReview || o.action != core::Action::Sell || o.leg_type != storage::LegType::TpTier ||
        o.leg_index != 3 || !o.bot_id || o.bot_id->empty() || !is_day_tif(o.tif)) {
        return false;
    }
    const auto sd = order_session_date(ctx, o);
    if (!sd) return false;
    const std::int64_t now = ctx.now_ms();
    return *sd < (ctx.market() == core::Market::TW ? core::to_taipei(now).local.date : core::to_new_york(now).local.date);
}

bool order_session_closed(EngineContext& ctx, const storage::OrderRecord& o) {
    if (!is_day_tif(o.tif)) return false;
    const auto sd = order_session_date(ctx, o);
    const auto created = core::parse_iso8601_utc_ms(o.created_at, core::NaiveTz::Utc);
    if (!sd || !created) return false;
    const std::int64_t close = close_utc_ms(ctx, *sd);
    return *created < close && ctx.now_ms() >= close + kSessionCloseGraceMs;
}

EngineEvent expire_order_after_close(EngineContext& ctx, storage::OrderRecord& o, const std::string& broker_note) {
    const AccountProfile& prof = ctx.profile();
    const bool was_cp = o.status == OrderStatus::CancelPending;
    const bool kill_on = ctx.kill().latched() || ctx.kill().is_active(ctx.settings().kill_switch);
    // V-P1-05: match intents.cpp:395-397 so comp-pprot-* (next-day T+0 protection comps) are recognized as pprot orders.
    const bool is_pprot = (o.idempotency_key && o.idempotency_key->rfind("pprot:", 0) == 0) ||
                          (o.comp_id && o.comp_id->rfind("comp-pprot-", 0) == 0) ||
                          (o.bot_name && *o.bot_name == "持倉止盈止損");
    const bool internal_cp = was_cp && !o.user_cancel_requested &&
                             (o.closure_cancel_date.has_value() || o.mkt_reprice_requested || is_pprot);
    const bool suppress_roll = o.user_cancel_requested || was_cp || kill_on;
    const std::int64_t rem = remaining(o).count();
    const std::string tif(storage::enum_name(o.tif));
    const std::string filled = std::to_string(o.filled_quantity.count()) + "/" + std::to_string(o.quantity.count());
    std::optional<EngineEvent> roll;
    ctx.db().atomic([&] {
        set_status(o, OrderStatus::Expired);
        // V-P1-03 + V-04: persist user_cancel_requested on user/kill/non-internal cancel, NEVER faking user cancel
        // on engine-internal SL chase / OCO / typhoon / mkt_open_reprice CancelPending orders.
        if (o.user_cancel_requested || kill_on || (was_cp && !internal_cp)) {
            o.user_cancel_requested = true;
        }
        if (suppress_roll) o.mkt_reprice_requested = false;
        o.updated_at = ctx.now_iso();
        o.next_cancel_retry_at.reset();
        o.note += " | " + std::string(prof.market_zh()) + "收盤後券商仍列為未成交，" + tif + " 當日單已自然失效，由引擎本機結案（已成交 " +
                  filled + " 股，未成交 " + std::to_string(rem) + " 股解除鎖定）" + (broker_note.empty() ? "" : "｜" + broker_note);
        ctx.db().save_order(o, !suppress_roll);
        revert_bot_leg_after_cancel(ctx, o);
        if (!suppress_roll) roll = settle_session_expiry(ctx, o, kill_on);
    });
    ctx.touch();
    ctx.balance().erase(o.id);
    invalidate_live_balance_cache(ctx);
    ctx.vanish_seen().erase(o.id);
    Json p = Json::object();
    p["order"] = order_json(o);
    p["reason"] = tif + " 當日委託收盤自然失效（已成交 " + filled + " 股），" +
                  (suppress_roll ? "委託已撤單或處於帳號急停狀態，意圖就此結束、不續掛"
                                 : (prof.tw() ? "未成交意圖次一交易日 08:30 自動續掛"
                                              : "未成交意圖保留，次一交易日開盤後依條件自動重新送單"));
    if (roll) {
        emit_rolled_event(ctx, roll);
        const Json& rp = roll->payload;
        p["intent_rolled"] = rp.contains("compensation") ? rp["compensation"] : (rp.contains("item") ? rp["item"] : Json());
    }
    EngineEvent ev = make_event("order_expired", std::move(p));
    ctx.emit(ev);
    return ev;
}

std::vector<EngineEvent> run_session_closeout(EngineContext& ctx) {
    std::vector<EngineEvent> evs;
    if (ctx.profile().paper || !ctx.broker().is_healthy()) return evs;
    std::vector<storage::OrderRecord> cands;
    for (auto& o : ctx.db().list_open_orders_safe().valid) {
        if (!working(o.status) || o.broker_order_id.empty() || !order_session_closed(ctx, o)) continue;
        // C5: never auto-expire or roll an order quarantined by unverified cancel or identity contradiction!
        if (ctx.db().get_kv("unverified_cancel:" + o.id).has_value()) continue;
        // M4-B typhoon guard: a day whose open is unconfirmed / an observed closure never expires (no intent day used)
        if (const auto sd = order_session_date(ctx, o); sd && closeout_paused_for(ctx, *sd)) continue;
        cands.push_back(std::move(o));
    }
    if (cands.empty()) return evs;
    std::map<std::string, std::vector<broker::BrokerTradeStatus>> fresh_multi;
    try {
        std::vector<std::string> ids;
        for (const auto& o : cands) ids.push_back(o.broker_order_id);
        fresh_multi = ctx.broker().sync_open_orders_multi(ids, true);
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Error, "closeout_sync_failed", {{"error", std::string(e.what())}});
        return evs;
    }
    if (!ctx.broker().is_healthy()) return evs;
    for (const auto& o : cands) {
        const auto it = fresh_multi.find(o.broker_order_id);
        if (it == fresh_multi.end() || it->second.empty()) continue;
        const broker::BrokerTradeStatus* matched = nullptr;
        int match_cnt = 0;
        for (const auto& cand_st : it->second) {
            if (trade_matches_order_day(ctx, o, cand_st)) {
                matched = &cand_st;
                ++match_cnt;
            }
        }
        if (matched == nullptr) continue;  // vanished on this order's session day: never expire from another day's recycled ID
        if (match_cnt > 1) {
            broker::BrokerTradeStatus amb = *matched;
            amb.identity_conflict = true;
            amb.status = broker::TradeStatus::Unknown;
            try {
                if (auto ev = process_single_order_update(ctx, amb)) evs.push_back(*ev);
            } catch (const std::exception& e) {
                log_event(core::LogLevel::Error, "closeout_settlement_failed", {{"order_id", o.id}, {"error", std::string(e.what())}});
            }
            continue;
        }
        try {
            if (auto ev = process_single_order_update(ctx, *matched)) evs.push_back(*ev);
        } catch (const std::exception& e) {
            log_event(core::LogLevel::Error, "closeout_settlement_failed", {{"order_id", o.id}, {"error", std::string(e.what())}});
            continue;
        }
        auto cur = ctx.db().get_order_by_id(o.id);
        if (!cur || !working(cur->status)) continue;
        if (is_affirmatively_working_trade(*matched) && matched->filled_qty == cur->filled_quantity &&
            broker_trade_affirmatively_owns_order(ctx, *cur, *matched, true) &&
            !outstanding_evidence(ctx, *cur)) {
            evs.push_back(expire_order_after_close(ctx, *cur, matched->message));
        } else {
            // V-P1-10: NEVER expire or roll an Unknown / Inactive-pending order after close — fail closed to NeedsReview!
            ctx.db().atomic([&] {
                set_status(*cur, OrderStatus::NeedsReview);
                cur->updated_at = ctx.now_iso();
                cur->next_cancel_retry_at.reset();
                cur->note += " | 收盤寬限期後券商狀態仍未明（" +
                             (matched->message.empty() ? std::string("Inactive/Unknown") : matched->message) +
                             "），為防重複下單已轉入人工核對（不自動結案或展期）";
                ctx.db().save_order(*cur);
                set_bot_leg_status(ctx, *cur, LegStatus::Unknown, cur->id);
            });
            ctx.touch();
            Json np = Json::object();
            np["order"] = order_json(*cur);
            np["reason"] = "收盤後委託狀態仍為未明（Inactive/Unknown），已保持鎖定轉入人工核對，請至" +
                           std::string(ctx.profile().broker_check_hint()) + "確認最終成交結果";
            EngineEvent nev = make_event("order_needs_review", std::move(np));
            ctx.emit_and_notify(nev);
            evs.push_back(std::move(nev));
        }
    }
    return evs;
}

std::optional<CancelResult> closeout_on_cancel_request(EngineContext& ctx, const storage::OrderRecord& rec) {
    if (ctx.profile().paper || rec.broker_order_id.empty() || !working(rec.status) || !order_session_closed(ctx, rec)) {
        return std::nullopt;
    }
    CancelResult r;
    r.events = run_session_closeout(ctx);
    const auto after = ctx.db().get_order_by_id(rec.id);
    if (!after) return std::nullopt;
    if (after->status == OrderStatus::Expired || after->status == OrderStatus::Cancelled) {
        r.confirmed = true;
        return r;
    }
    if (after->status == OrderStatus::Filled || after->status == OrderStatus::Rejected) {
        return r;
    }
    // V-P1-08: if closeout skipped this order (e.g. typhoon closeout_paused_for or transient broker sync error) and it
    // is still working, return nullopt so request_cancel_impl falls through to standard CancelPending + retry tracking!
    if (working(after->status)) return std::nullopt;
    r.pending = true;
    return r;
}

std::optional<EngineEvent> detect_intraday_vanish(EngineContext& ctx, storage::OrderRecord& o, bool present, bool same_session) {
    auto& seen = ctx.vanish_seen();
    if (present || !same_session || o.broker_order_id.empty() || !working(o.status)) {
        seen.erase(o.id);
        return std::nullopt;
    }
    const std::int64_t now_m = ctx.mono_ms();
    auto it = seen.find(o.id);
    if (it == seen.end()) it = seen.emplace(o.id, std::make_pair(now_m, 0)).first;
    it->second.second += 1;
    const int cnt = it->second.second;
    if (cnt < kIntradayVanishMinPolls || now_m - it->second.first < kIntradayVanishMinMs) return std::nullopt;
    seen.erase(it);
    ctx.db().atomic([&] {
        set_status(o, OrderStatus::NeedsReview);
        o.updated_at = ctx.now_iso();
        o.note += " | 盤中券商委託清單異常消失（連續 " + std::to_string(cnt) + " 次健康輪詢皆查無此單），轉待人工核對";
        ctx.db().save_order(o);
        set_bot_leg_status(ctx, o, LegStatus::Unknown);
    });
    ctx.touch();
    Json p = Json::object();
    p["order"] = order_json(o);
    p["reason"] = "盤中委託於券商清單異常消失，已鎖定批次待核對庫存與成交明細";
    EngineEvent ev = make_event("order_needs_review", std::move(p));
    ctx.emit_and_notify(ev);
    ev.payload["_notified"] = true;
    return ev;
}

std::vector<EngineEvent> detect_vanished_orders(EngineContext& ctx, const std::map<std::string, broker::BrokerTradeStatus>& updates) {
    std::map<std::string, std::vector<broker::BrokerTradeStatus>> multi;
    for (const auto& [k, v] : updates) multi[k].push_back(v);
    return detect_vanished_orders_multi(ctx, multi);
}

std::vector<EngineEvent> detect_vanished_orders_multi(
    EngineContext& ctx, const std::map<std::string, std::vector<broker::BrokerTradeStatus>>& updates_multi) {
    std::vector<EngineEvent> evs;
    if (ctx.profile().paper || !ctx.broker().is_healthy()) return evs;
    const AccountProfile& prof = ctx.profile();
    const std::string cur_et = ctx.session().et_date_str;
    for (auto& o : ctx.db().list_open_orders_safe().valid) {
        if (!is_day_tif(o.tif)) continue;
        const bool present = has_order_in_multi(ctx, o, updates_multi);
        std::string ord_et = o.effective_et_date.value_or(o.submitted_et_date.value_or(""));
        if (auto ev = detect_intraday_vanish(ctx, o, present, !ord_et.empty() && ord_et == cur_et)) {
            evs.push_back(*ev);
            continue;
        }
        if (present) continue;
        if (ord_et.empty()) {
            if (const auto d = order_session_date(ctx, o)) ord_et = core::to_iso(*d);
        }
        if (ord_et.empty() || cur_et.empty() || !(cur_et > ord_et)) continue;
        const std::string tif(storage::enum_name(o.tif));
        bool exit_kept = false;
        ctx.db().atomic([&] {
            set_status(o, OrderStatus::NeedsReview);
            o.updated_at = ctx.now_iso();
            o.note += " | " + tif + " 委託已跨" + std::string(prof.trading_day_zh()) + "(" + ord_et + "→" + cur_et + ")且券商查無紀錄，轉待人工核對";
            ctx.db().save_order(o);
            set_bot_leg_status(ctx, o, LegStatus::Unknown);  // M5-Fix P1-B: an active Tier-3 exit stays `exiting`
            exit_kept = exit_kept_running(ctx, o);
            if (exit_kept) {
                o.note += "（第 3 段移動停利出場單：機器人維持「出場中」，本筆待人工核對）";
                ctx.db().save_order(o);
            }
        });
        ctx.touch();
        Json p = Json::object();
        p["order"] = order_json(o);
        p["reason"] = tif + " 單跨" + std::string(prof.trading_day_zh()) + "(" + ord_et + "→" + cur_et +
                      ")後券商查無紀錄，已鎖定批次待核對庫存與成交明細" + (exit_kept ? kept_exit_reason(prof) : std::string());
        evs.push_back(make_event("order_needs_review", std::move(p)));
        ctx.emit_and_notify(evs.back());  // V-P1-11: every vanished NeedsReview order must alert Telegram
        evs.back().payload["_notified"] = true;
    }
    // 3b) P1-03: prior-day filled orders still carrying a tentative price that vanished after 06:00 rollover MUST NOT
    // silently finalize provisional accounting by absence — keep tentative_fill_price=true and alert operator once!
    const std::string cutoff = core::format_iso_utc(ctx.now_ms() - 5 * core::kMsPerDay);
    for (auto& o : ctx.db().list_orders_needing_sync_safe(cutoff).valid) {
        if (!o.tentative_fill_price || o.status != OrderStatus::Filled) continue;
        if (has_order_in_multi(ctx, o, updates_multi)) continue;
        const auto d = order_session_date(ctx, o);
        const std::string ord_et = d ? core::to_iso(*d) : "";
        if (ord_et.empty() || cur_et.empty() || !(cur_et > ord_et)) continue;
        if (o.note.find("待核對實際成交均價") != std::string::npos) continue;  // alert once only
        o.updated_at = ctx.now_iso();
        o.note += " | 跨" + std::string(prof.trading_day_zh()) + "(" + ord_et + "→" + cur_et +
                  ")且券商未再列示成交明細，維持暫列成交價待核對實際成交均價（不自動結案）";
        ctx.db().save_order(o);
        Json p = Json::object();
        p["order"] = order_json(o);
        p["reason"] = "委託 " + o.symbol + " (" + (o.broker_order_id.empty() ? o.id : o.broker_order_id) +
                      ") 跨日後券商未再提供成交明細，為確保帳務精準已保留暫列成交價 " + std::string(prof.cur()) +
                      fmt4(o.fill_price.value_or(o.limit_price)) + "，請對照對帳單確認";
        evs.push_back(make_event("order_needs_review", std::move(p)));
        ctx.emit_and_notify(evs.back());
        evs.back().payload["_notified"] = true;
    }
    return evs;
}

}  // namespace gt::engine
