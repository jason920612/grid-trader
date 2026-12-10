// GridTrader route C - M4-B Taiwan corporate-action guard (p1_intents.py _record_tw_closes / _close_quote_is_final /
// _ex_rights_schedule / _check_tw_corporate_actions / _effective_corporate_action_kind / _apply_ex_dividend /
// _pause_for_corporate_action / _buy_pause_for_unknown_corporate_action, Phase 19 A4 + red-team P1-2 / P2-3).
//
//   close       from 13:35 Taipei (the 13:30 closing call auction is final; a print stamped before 13:30 is never taken
//               until 14:30) every bot symbol's official close is recorded in kv `tw_close:{symbol}`; a newer close the
//               same day overwrites.
//   check       each trading morning 08:00-13:30, ONCE per symbol per day (kv `tw_corporate_action_checked`): today's
//               contract reference vs the recorded close of the PREVIOUS trading day.  Equal within one tick = a normal
//               day.  No trustworthy previous close = never guess.  M5-Fix P1-D: a close missed at 13:35 (backend
//               down) falls back to the broker's daily K-bar of exactly that day (raw close); with no close from any
//               source, or with a FAILED schedule fetch behind an unexplained gap, the symbol is NOT marked checked and
//               is retried on the next cycle (K-bars are cached ~600 s, the schedule retries after 10 minutes).
//   freeze      M5-Fix P1-D: an unexplained gap (unknown kind) on a held symbol, besides the buy pause, freezes the
//               Tier-3 Armed -> Exiting edge of its bots for today (kv `corp_action_exit_freeze:{SYMBOL}` = date) with
//               a Telegram warning per holding bot; handled once a day (kv `corp_action_unknown_handled`), lifted by
//               the user's buy resume or by a later confirmed cash-dividend scaling of the symbol.
//   atomic      M5-Fix P2-15: a cash-dividend scaling (plain bots of a symbol / one ETF bot's NAV lines) and its
//               "already scaled today" markers (kv `corp_action_scaled`, + the symbol's checked marker when nobody
//               else owns it) commit in ONE transaction without broker I/O; events go out after the commit, so a
//               failure anywhere is retried and never scales a bot twice.  Each symbol / ETF bot is isolated.
//   schedule    TWSE TWT48U_ALL (listed) + TPEx tpex_exright_prepost (OTC, bond ETFs) merged (M3 feeds), fetched once per
//               day; a failed fetch is retried after 10 minutes, never cached for the day.
//   decision    ratio = reference / previous close.  A reference ABOVE the close, or an unannounced cut of more than 20 %,
//               is a share-count change whatever the schedule says.
//                 confirmed pure cash dividend ("息")  -> every price line scaled by the ratio on the TW tick ladder
//                                                       (unfilled triggers DOWN, TP1 / TP2 UP, Tier 3 DOWN, anchors /
//                                                       highs nearest), the TP price basis (avg cost) scaled, the
//                                                       accounting cost basis untouched;
//                 unknown / unannounced change          -> buy-only pause (exits keep protecting the position);
//                 rights / split / capital reduction    -> the bot is paused (orders cancelled) for the user to confirm.
//   ETF bots    (audit P1-11) a custom-ETF bot's constituents (held rows + its definition) are checked and recorded too:
//               any share-count change on one -> the whole bot paused (baskets halted); any unannounced change -> buy
//               pause; only pure cash dividends -> unfired triggers / highs / anchor / Tier 3 x the exact NAV ratio
//               sum(w ref / base) / sum(w close / base) at cents (no ratio computable -> buy pause).
#pragma once

#include "engine/engine_context.hpp"

#include <optional>
#include <string>
#include <vector>

namespace gt::engine {

inline constexpr const char* kCorpCheckedKv = "tw_corporate_action_checked";
// M5-Fix P1-D: kv `corp_action_exit_freeze:{SYMBOL}` = the Taipei date (YYYY-MM-DD) on which an unexplained reference
// gap froze the Tier-3 Armed -> Exiting transition of every bot on SYMBOL (an unscaled trailing high would sell an
// ex-dividend open).  Expires with the day; an explicit user buy resume (update_bot buy_paused=false) lifts it at once.
inline constexpr const char* kCorpExitFreezeKvPrefix = "corp_action_exit_freeze:";
// V-P1-08 + V-P1-07: owner- and bot-scoped freeze keys so resuming one bot never unfreezes another uncalibrated bot!
inline std::string prot_exit_freeze_key(const std::string& symbol) { return "pprot:" + symbol; }
inline std::string etf_exit_freeze_key(const std::string& symbol) { return "etf:" + symbol; }
inline std::string bot_exit_freeze_key(const std::string& bot_id) { return "bot:" + bot_id; }
// Deletes the freeze of `symbol` (no-op when absent).  Never throws (a DB error is logged).
void clear_corp_action_exit_freeze(EngineContext& ctx, const std::string& symbol);
// M5-Fix P1-D: sets today's freeze of `symbol` (TW only).
void set_corp_action_exit_freeze(EngineContext& ctx, const std::string& symbol);
// M5-Fix P1-D + P1-2: true while today's freeze or pending-verify lock is active (Fail-Closed on DB read error).
bool corp_action_exit_frozen(EngineContext& ctx, const std::string& symbol);
// P1-2: true when today's TW corporate-action check lacked ref/close and has not yet verified `symbol`.
bool corp_action_unverified_today(EngineContext& ctx, const std::string& symbol);
// V-P1-07: per-bot freeze / lift / query (isolates multi-bot same-symbol setups while preserving legacy symbol keys).
void set_bot_corp_action_exit_freeze(EngineContext& ctx, const storage::BotConfig& bot);
void clear_bot_corp_action_exit_freeze(EngineContext& ctx, const storage::BotConfig& bot);
bool is_bot_corp_action_exit_frozen(EngineContext& ctx, const storage::BotConfig& bot);

void record_tw_closes(EngineContext& ctx, const market::MarketSessionInfo& session);
std::optional<Px> recorded_tw_close(EngineContext& ctx, const std::string& symbol, const std::string& date_iso);
const std::optional<market::ExRightsSchedule>& ex_rights_schedule(EngineContext& ctx, const std::string& today_iso);
std::vector<EngineEvent> check_tw_corporate_actions(EngineContext& ctx);
// _effective_corporate_action_kind on the exact ratio reference / close.
core::CorpActionKind effective_corporate_action_kind(core::CorpActionKind kind, Px reference, Px close);

EngineEvent apply_ex_dividend(EngineContext& ctx, storage::BotConfig& bot, Px reference, Px close);
// subject: replaces "<symbol> 今日參考價 ... 不符" (a custom-ETF bot names its constituents).
EngineEvent pause_for_corporate_action(EngineContext& ctx, const std::string& bot_id, Px reference, Px close,
                                       const std::string& subject = {});
EngineEvent buy_pause_for_unknown_corporate_action(EngineContext& ctx, const std::string& bot_id, Px reference, Px close);

}  // namespace gt::engine
