#pragma once

#include "engine/bot_lifecycle.hpp"
#include "engine/cash_gate.hpp"
#include "engine/corp_action_check.hpp"

#include <map>

namespace gt::engine::corp_recovery {

// M5-Fix P1-D: the broker's daily K-bar close of EXACTLY `prev_d` (the last bar before today; a bar of any other date is
// refused).  Raw exchange closes: the Yahoo parser reads `indicators.quote.close` (split- but never dividend-adjusted;
// `adjclose` is never parsed); synthetic / unavailable series are refused.
inline std::optional<Px> kbar_close(EngineContext& ctx, const std::string& sym, const std::string& prev_d) {
    feeds::KbarsResult r;
    try {
        r = ctx.broker().get_kbars_with_source(sym, 10, false, false, {});
    } catch (const std::exception&) {
        return std::nullopt;
    }
    if (r.source == feeds::KbarSource::Simulated || r.source == feeds::KbarSource::Unavailable) return std::nullopt;
    for (auto it = r.bars.rbegin(); it != r.bars.rend(); ++it) {
        const std::string d = it->time.substr(0, 10);
        if (d > prev_d) continue;  // today's bar
        if (d != prev_d || !it->close.is_positive()) return std::nullopt;
        return r2(it->close);
    }
    return std::nullopt;
}

using CloseMemo = std::map<std::string, std::optional<Px>>;

// The previous trading day's close: the 13:35 record, else (M5-Fix P1-D) that day's K-bar; memoised per check.
inline std::optional<Px> previous_close(EngineContext& ctx, const std::string& sym, const std::string& prev_d, CloseMemo& memo) {
    if (const auto it = memo.find(sym); it != memo.end()) return it->second;
    std::optional<Px> c = recorded_tw_close(ctx, sym, prev_d);
    if (!c) c = kbar_close(ctx, sym, prev_d);
    memo[sym] = c;
    return c;
}

inline void hold_buys(EngineContext& ctx, storage::BotConfig& bot, const std::string& note) {
    if (!bot.buy_paused) {
        bot = halt_bot_buys(ctx, bot.id, note + "，暫停買進待確認");
        bot.buy_pause_reason = "corporate_action";
        bot.corporate_action_note = note;
        ctx.db().save_bot(bot, ctx.now_iso());
        notify_local_buy_reservation_released(ctx);
    }
    if (bot.total_shares.is_positive()) set_bot_corp_action_exit_freeze(ctx, bot);
    ctx.touch();
}

// Called in the scaling transaction. Publish the recovery only after commit.
inline void recover(EngineContext& ctx, storage::BotConfig& bot, std::vector<EngineEvent>& events) {
    if (bot.buy_paused && bot.buy_pause_reason == "corporate_action") {
        bot.buy_paused = false;
        bot.buy_pause_reason.reset();
        bot.corporate_action_note.clear();
        ctx.db().save_bot(bot, ctx.now_iso());
        events.push_back(make_event("corporate_action_buy_resumed",
            Json{{"bot_id", bot.id}, {"bot_name", bot.name}, {"symbol", bot.symbol},
                 {"reason", "已確認純現金股利並完成價位換算，自動解除除息買進暫停"}}));
    }
    clear_bot_corp_action_exit_freeze(ctx, bot);
    if (is_bot_corp_action_exit_frozen(ctx, bot)) throw EngineError("除息出場凍結解除失敗，將重新核對");
}

}  // namespace gt::engine::corp_recovery
