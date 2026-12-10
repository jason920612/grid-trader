// GridTrader route C - idempotency results in kv_store (see idempotency.hpp).
#include "storage/idempotency.hpp"

#include "core/text.hpp"

namespace gt::storage {

bool is_valid_idempotency_key(std::string_view key) noexcept {
    if (key.size() < 8 || key.size() > 128) return false;
    // D02-P2-3 + CR-P1-09: block external HTTP X-Idempotency-Key from colliding with internal engine namespaces.
    if (key.rfind("pprot:", 0) == 0 || key.rfind("comp:", 0) == 0 || key.rfind("mkt-rp:", 0) == 0 ||
        key.rfind("idem:", 0) == 0 || key.rfind("#http#", 0) == 0 || key.rfind("bot:", 0) == 0 ||
        key.rfind("grid_extract:", 0) == 0 || key.rfind("grid_edit:", 0) == 0) {
        return false;
    }
    for (const char c : key) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' ||
                        c == '_' || c == ':' || c == '-';
        if (!ok) return false;
    }
    return true;
}

std::string idempotency_kv_key(std::string_view key) { return "idem:" + std::string(core::text::py_strip(key)); }

std::optional<codec::Json> get_idempotency_result(LedgerDb& ledger, std::string_view key) {
    if (core::text::py_strip(key).empty()) return std::nullopt;
    const auto raw = ledger.get_kv(idempotency_kv_key(key));
    if (!raw) return std::nullopt;
    // P1-25: an existing idem:<key> row that is empty or corrupt JSON MUST fail-closed (throw CodecError)
    // so retries can NEVER bypass idempotency protection and double-execute orders or withdrawals.
    if (raw->empty()) throw codec::CodecError("corrupt empty idempotency record for key");
    auto j = codec::Json::parse(*raw, nullptr, false);
    if (j.is_discarded() || !j.is_object()) throw codec::CodecError("corrupt non-object idempotency JSON for key");
    return j;
}

void save_idempotency_result(LedgerDb& ledger, std::string_view key, const codec::Json& payload,
                             const std::string& now_iso) {
    if (core::text::py_strip(key).empty()) return;
    ledger.set_kv(idempotency_kv_key(key), codec::python_json_dumps(payload), now_iso);
}

}  // namespace gt::storage
