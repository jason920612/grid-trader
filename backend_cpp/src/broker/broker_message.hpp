#pragma once

#include "core/text.hpp"

namespace gt::broker {

// RPC exceptions can contain unstructured English diagnostics. Preserve the
// translated message, without changing protocol status values (e.g. reserve info).
inline std::string broker_error_message(std::string_view raw, bool retry = true) {
    auto message = core::text::user_facing_broker_error(raw, retry);
    if (message.empty()) return {};
    for (const char c : message) {
        if (static_cast<unsigned char>(c) >= 0x80U) return message;
    }
    return retry ? "券商暫時回應異常，系統將自動重試" : "券商暫時回應異常";
}

}  // namespace gt::broker
