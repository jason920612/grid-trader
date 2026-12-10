// GridTrader route C - BotConfig / TrancheState / TakeProfitTierState / ETFBasketLeg <-> Pydantic JSON.
//
// Decoding applies the model validators exactly like BotConfig.model_validate_json:
//   * execution_mode "semi_auto" -> "full_auto" (pre-Phase-13 rows)
//   * legs locked in "pending_approval" unlock: tranche -> waiting; tier -> armed (tier 3 of a trailing-armed bot)
//     else waiting
//   * status "paused" <-> is_paused kept in sync
//   * budget_usd > 0 (Field(gt=0)); the quantised value must stay > 0 (fail closed instead of writing 0).
// Encoding emits every field in Python declaration order (model_dump_json shape).
#pragma once

#include "storage/codec_common.hpp"
#include "storage/domain_models.hpp"

#include <string>
#include <string_view>

namespace gt::storage::codec {

BotConfig decode_bot(const Json& j);
Json encode_bot(const BotConfig& b);
BotConfig bot_from_text(std::string_view text);
std::string bot_to_text(const BotConfig& b);

TrancheState decode_tranche(const Json& j, const std::string& ctx);
Json encode_tranche(const TrancheState& t);
TakeProfitTierState decode_tier(const Json& j, const std::string& ctx);
Json encode_tier(const TakeProfitTierState& t);
EtfBasketLeg decode_basket_leg(const Json& j, const std::string& ctx);
Json encode_basket_leg(const EtfBasketLeg& l);

}  // namespace gt::storage::codec
