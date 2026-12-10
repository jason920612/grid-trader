// GridTrader route C - M4-B grid-bot lifecycle (strategy_engine.py create_bot / update_bot / toggle_bot_pause /
// _pause_bot_resources / _halt_bot_buys / _withdraw_bot_staged_orders / delete_bot / _attempt_safe_bot_auto_recovery /
// recover_on_startup, plus the C++ close-out and archive commands).
//
//   create     symbol validated for the account market; plan from the Calculator port (compute_tranche_plan with
//              the account's effective buy fee rate, untradable plans refused, Tier 1-3 take-profit schedule); a
//              broker account refuses a placeholder / override / stale quote or a non-live 52W high; idempotent per
//              key (kind "bot"); an immediate first tranche fires through handle_buy_trigger (TW: rests at 08:30,
//              US: re-placed daily at its cap until filled).
//   update     structural grid params (anchor / budget / drops / reference high) are refused while any order or
//              in-flight leg exists; TP params while any TP order / intent exists; TP2 > TP1 always; pause / resume
//              first so a reload never wipes a patch; sell-only toggles halt every buy immediately.
//   pause      staged legs withdrawn (software stages released, live stages cancelled), every working order of the
//              bot cancelled (broker-confirmed), queued intents cancelled, Tier 3 reprice flags cleared.
//   resume     clears the pause, back-offs, user holds and the Tier 3 reprice state; the status is re-derived.
//   close      pause + cancel everything, then (optional) sell every FREE share: limit at the user's price or a
//              protective marketable limit (US: quote - max(slippage, 0.5 %); TW: odd-lot best bid / reference - 1 %,
//              floored at limit-down) - never an unprotected market order; through OrderGateway (manual_bot leg).
//              A custom-ETF bot (M4-Fix-2 P1-23) sells every free constituent share as one manual_bot basket
//              (etf_bot_exit.hpp); a single limit price is refused, off-hours / an unpriceable basket refuses BEFORE
//              anything is paused.
//   delete     refused while any working / unknown / needs_review order remains or shares are held (unless they are
//              transferred to the manual position with their cost basis - an ETF bot per constituent, in the same
//              transaction as the delete); archive = delete + an immutable record.
//   recover    startup: legacy semi-auto signals expired, healed bots re-saved; auto_reject_cooldown bots resume only
//              after the cooldown with a healthy broker, a tradable quote and no unclear order.
#pragma once

#include "engine/bot_eval_buy.hpp"

#include <optional>
#include <string>
#include <vector>

namespace gt::engine {

struct CreateBotRequest {
    std::string symbol;
    std::string name;
    storage::StrategyType strategy_type{storage::StrategyType::WideGrid};
    storage::AnchorMode anchor_mode{storage::AnchorMode::DeepDip};
    Money budget_usd;
    std::vector<Ratio> tranche_weights{Ratio::from_units(25), Ratio::from_units(31), Ratio::from_units(44)};
    std::vector<Ratio> buy_drops_pct{Ratio::from_units(0), Ratio::from_units(10), Ratio::from_units(20)};
    Ratio tp1_pct = Ratio::from_units(18);
    Ratio tp2_pct = Ratio::from_units(30);
    Ratio trailing_stop_pct = Ratio::from_units(9);
    Ratio skim_ratio_pct = Ratio::from_units(70);
    Ratio slippage_limit_pct = Ratio::from_raw(30'000'000);  // 0.3
    std::optional<Px> reference_high;
    bool immediate_first_tranche{false};
    std::string idempotency_key;
    std::optional<std::string> custom_etf_id;  // M4-C1: a custom-ETF basket bot (etf::create_etf_bot)
};

struct CreateBotResult {
    storage::BotConfig bot;
    bool idempotent_replay{false};
    LegRun first_tranche;
};

struct UpdateBotRequest {
    std::optional<std::string> name;
    std::optional<storage::AnchorMode> anchor_mode;
    std::optional<Money> budget_usd;
    std::optional<std::vector<Ratio>> buy_drops_pct;
    std::optional<Ratio> tp1_pct;
    std::optional<Ratio> tp2_pct;
    std::optional<Ratio> trailing_stop_pct;
    std::optional<Ratio> skim_ratio_pct;
    std::optional<Ratio> slippage_limit_pct;
    std::optional<Px> reference_high;
    std::optional<bool> buy_paused;
    std::optional<bool> paused;
};

enum class CloseMode : std::uint8_t { CancelOnly, ProtectiveSell, LimitSell };

struct CloseBotRequest {
    CloseMode mode{CloseMode::CancelOnly};
    std::optional<Px> limit_price;  // LimitSell
    std::string reason;
};

struct CloseBotResult {
    std::int64_t cancelled{0};
    std::int64_t cancel_pending{0};
    std::int64_t failed{0};
    LegRun sell;
    Json etf_basket;  // M4-Fix-2 P1-23: the etf_bot_basket_sent payload of a custom-ETF bot's sell-all (null otherwise)
    std::vector<EngineEvent> events;
    [[nodiscard]] Json to_json() const;
};

CreateBotResult create_bot(EngineContext& ctx, OrderGateway& gw, const CreateBotRequest& req);
std::optional<storage::BotConfig> update_bot(EngineContext& ctx, const std::string& bot_id, const UpdateBotRequest& req);
// toggle_bot_pause: nullopt flips; an explicit pause upgrades an auto cooldown into a permanent user pause.
std::optional<storage::BotConfig> set_bot_paused(EngineContext& ctx, const std::string& bot_id, std::optional<bool> paused);
storage::BotConfig halt_bot_buys(EngineContext& ctx, const std::string& bot_id, const std::string& reason);
std::vector<EngineEvent> pause_bot_resources(EngineContext& ctx, const std::string& bot_id, const std::string& reason);
std::vector<EngineEvent> withdraw_bot_staged_orders(EngineContext& ctx, const std::string& bot_id, const std::string& reason,
                                                    std::optional<core::Action> side = std::nullopt);
CloseBotResult close_bot(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id, const CloseBotRequest& req);
bool delete_bot(EngineContext& ctx, const std::string& bot_id, bool transfer_shares_to_manual);
// delete + an immutable JSON record in kv `archived_bots` (config, cycles, realized / skimmed PnL, fees).
Json archive_bot(EngineContext& ctx, const std::string& bot_id, bool transfer_shares_to_manual);
Json list_archived_bots(EngineContext& ctx);
std::optional<EngineEvent> attempt_bot_auto_recovery(EngineContext& ctx, const std::string& bot_id);
std::vector<EngineEvent> recover_bots_on_startup(EngineContext& ctx);

}  // namespace gt::engine
