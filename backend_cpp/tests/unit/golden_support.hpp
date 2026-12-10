// Golden-vector test support: loads tests/golden/*.json (generated from the real Python backend by
// tools/parity/gen_golden.py) and converts the decimal strings into fixed-point values.
#pragma once

#include "core/civil_time.hpp"
#include "core/enums.hpp"
#include "core/fixed.hpp"

#include <atomic>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace gt::golden {

using Json = nlohmann::ordered_json;

// Parsed once per process (insertion order preserved like Python dicts).
const Json& load(std::string_view file_name);

core::Px px(const Json& v);        // decimal string -> Px (exact)
core::Money money(const Json& v);  // decimal string -> Money (exact)
core::Ratio ratio(const Json& v);  // decimal string -> Ratio (exact)
std::optional<core::Px> opt_px(const Json& v);
core::CivilDate date(const Json& v);  // "YYYY-MM-DD"
core::Action action(const Json& v);   // "BUY" / "SELL"
std::string str(const Json& v);
std::int64_t i64(const Json& v);
bool flag(const Json& v);

// Process-wide counters reported by every golden test case.
struct Stats {
    static std::atomic<std::int64_t> vectors;
    static std::atomic<std::int64_t> known_differences;
};

}  // namespace gt::golden
