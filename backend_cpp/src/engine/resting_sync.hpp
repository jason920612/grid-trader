#pragma once

#include "core/civil_time.hpp"
#include "engine/cash_sync.hpp"

namespace gt::engine {

inline void keep_fallback_cache(EngineContext& ctx, const broker::BrokerAccountBalance& bal) {
    auto& c = ctx.balance();
    c.verified.reset();
    c.unverified = bal;
    c.settlement_fallback_active = true;
    c.fail_until_mono_ms = ctx.mono_ms() + 10'000;
}

inline Json base_report(EngineContext& ctx, const storage::AccountPools& p, Money reserved, Money tol) {
    return Json{{"currency", std::string(ctx.profile().currency())},
                {"local_broker_cash_usd", money_json(r2(p.broker_cash_usd))},
                {"local_skimmed_pool_usd", money_json(r2(p.skimmed_cash_pool_usd))},
                {"local_expected_broker_usd", money_json(r2(p.broker_cash_usd + p.skimmed_cash_pool_usd))},
                {"local_reserved_buy_usd", money_json(reserved)},
                {"effective_broker_cash_usd", nullptr},
                {"tolerance_usd", money_json(tol)},
                {"auto_synced", false}};
}

inline std::optional<std::string> blocking_bot_legs(const std::vector<storage::BotConfig>& bots, RestingSyncPolicy pol) {
    for (const auto& b : bots) {
        for (const auto& tr : b.tranches) {
            if (tr.status == core::TrancheStatus::Staged || tr.status == core::TrancheStatus::CancelPending ||
                tr.status == core::TrancheStatus::Unknown || (!pol.allow_safe_buy && tr.status == core::TrancheStatus::Submitted))
                return "機器人 " + b.name + " 尚有在途分批委託，禁止此時覆寫交割戶餘額";
        }
        for (const auto& tp : b.tp_tiers) {
            if (tp.status == core::TierStatus::Staged || tp.status == core::TierStatus::CancelPending ||
                tp.status == core::TierStatus::Unknown || (!pol.allow_safe_sell && tp.status == core::TierStatus::Submitted))
                return "機器人 " + b.name + " 尚有在途停利委託，禁止此時覆寫交割戶餘額";
        }
    }
    return std::nullopt;
}

// Manual sync preserves only the actual, unabsorbed commission on active settlement dates.
Money tw_manual_sync_net(EngineContext& ctx, const broker::BrokerAccountBalance& bal, Money payable,
                         Money receivable, bool confirm_t0);

// A successful fallback is evidence for this probe only. It must never promote
// the broker payload to a verified settlement or bypass the post-snapshot lock.
inline RestingSyncPolicy resting_sync_policy(EngineContext& ctx, const broker::BrokerAccountBalance& bal,
                                             bool fallback_allowed) {
    if (ctx.profile().paper || ctx.profile().simulated_cash || !bal.total_cash) return {};
    if (tw_resting_sync_allowed(ctx, bal)) return {true, true};
    if (!bal.buy_settlements_prefunded) return {};
    const bool settlement_ok = bal.settlement_verified || (!bal.settlement_payload_malformed && fallback_allowed);
    if (!settlement_ok) return {true, false};
    if (!bal.settlement_verified) {
        if (ctx.market() != core::Market::US) return {true, false};
        for (const auto& o : ctx.db().list_open_orders_safe().valid) {
            if (o.action == core::Action::Buy &&
                (o.status != core::OrderStatus::Submitted || o.filled_quantity.count() != 0 ||
                 ctx.db().get_kv("pending_ack:" + o.id).has_value())) return {true, false};
        }
    }
    for (const auto& r : ctx.db().list_recent_order_fills(core::format_iso_utc(ctx.now_ms() - 90'000))) {
        if (r.action == "BUY") return {true, false};
    }
    return {true, true};
}

}  // namespace gt::engine
