// GridTrader route C - Python-semantics helpers over insertion-ordered JSON (nlohmann::ordered_json keeps the
// payload's key order, like a Python dict built by json.loads).  No binary floating point is ever named here:
// JSON floats are only inspected through their decimal text.
#pragma once

#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace gt::market::pyjson {

using Json = nlohmann::ordered_json;

// Python truthiness: null, false, 0, "", [], {} are falsy.
bool truthy(const Json& v) noexcept;
// Python str(v) for the shapes found in exchange payloads (str, int, float, bool -> "True"/"False", None -> "None";
// containers use their JSON text).
std::string py_str(const Json& v);
// Python `float(text) > 0` (accepts sign, digits with '_', '.', exponent, inf/infinity/nan; false when unparsable).
bool py_float_positive(std::string_view text) noexcept;
// d.get(key) or null.
const Json& get(const Json& object, std::string_view key) noexcept;

}  // namespace gt::market::pyjson
