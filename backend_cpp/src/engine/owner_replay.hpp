#pragma once

#include "engine/tentative_price.hpp"

namespace gt::engine {

void bind_execution_cycle(EngineContext& ctx, storage::OrderRecord& order, const std::string& execution_time);
void remember_cycle_close(EngineContext& ctx, const storage::BotConfig& bot, const std::string& fill_id);
void recover_buy_cycle(EngineContext& ctx, storage::BotConfig& bot, const storage::OrderRecord& order,
                       const std::string& fill_id, bool chronological);
void remember_opening_position(EngineContext& ctx, const storage::OrderRecord& order);
bool replay_spot(EngineContext& ctx, storage::OrderRecord& order, const std::string& inserted_id = {},
                 CorrectionCapture* correction = nullptr);
Money restore_spot_sales(EngineContext& ctx, const storage::OrderRecord& order, const Json& changes);
struct FillResult;
void replay_owner(EngineContext& ctx, storage::OrderRecord& order, const std::string& inserted_id,
                  FillResult* result = nullptr, std::int64_t ledger_start = 0);
Money apply_buy_replay_skim(EngineContext& ctx, storage::BotConfig& bot, storage::AccountPools& pools,
                            const BuyReplaySplit& split, CorrectionCapture* capture);
}  // namespace gt::engine
