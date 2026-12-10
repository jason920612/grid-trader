// GridTrader route C - CustomETF / CustomETFConstituent / BotETFConstituent <-> Pydantic JSON.
//
//   CustomETFConstituent  symbol (models._validate_symbol), target_weight_pct Field(ge=0.01, le=100) then
//                         round(float, 2) re-checked in [0.01, 100]; shares >= 0, avg_cost >= 0, total_cost_basis >= 0
//   BotETFConstituent     same, but target_weight_pct Field(ge=0, le=100) then round(float, 2) (0 % allowed)
//   CustomETF             ticker validated, slippage_limit_pct in [0, 5], base_nav > 0; dict fields preserved
#pragma once

#include "storage/codec_common.hpp"
#include "storage/domain_models.hpp"

#include <string>
#include <string_view>

namespace gt::storage::codec {

enum class ConstituentKind : std::uint8_t { CustomEtf, Bot };

EtfConstituent decode_constituent(const Json& j, ConstituentKind kind, const std::string& ctx);
Json encode_constituent(const EtfConstituent& c);

CustomEtf decode_custom_etf(const Json& j);
Json encode_custom_etf(const CustomEtf& e);
CustomEtf custom_etf_from_text(std::string_view text);
std::string custom_etf_to_text(const CustomEtf& e);

}  // namespace gt::storage::codec
