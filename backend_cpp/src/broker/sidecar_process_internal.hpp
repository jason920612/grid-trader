// GridTrader route C - shared helpers of the platform sidecar spawners (internal).
#pragma once

#include "broker/sidecar_process.hpp"

#include <string>
#include <vector>

#include <tl/expected.hpp>

namespace gt::broker::detail {

// argv[0] = python; transport_flag "--tcp" (Windows) or "--unix" with the socket path in transport_value.
std::vector<std::string> sidecar_argv(const SidecarConfig& cfg, const std::string& transport_flag,
                                      const std::string& transport_value);
tl::expected<SidecarEndpoint, std::string> parse_ready_line(const std::string& line, const std::string& token,
                                                             SidecarTier tier);

}  // namespace gt::broker::detail
