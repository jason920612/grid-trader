// GridTrader route C - idempotent request results, shared with the Python backend through the ledger kv_store:
//   key "idem:{stripped key}" -> json.dumps(payload, ensure_ascii=False)   (database.py get/save_idempotency_result)
// A blank key is ignored; an unreadable or non-object value reads as "no result".  Keys must match
// main.py _IDEM_KEY_RE (8-128 of [A-Za-z0-9._:-]) to be accepted from HTTP; is_valid_idempotency_key() checks it.
#pragma once

#include "storage/codec_common.hpp"
#include "storage/ledger_db.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace gt::storage {

bool is_valid_idempotency_key(std::string_view key) noexcept;
std::string idempotency_kv_key(std::string_view key);  // "idem:" + strip(key)
std::optional<codec::Json> get_idempotency_result(LedgerDb& ledger, std::string_view key);
void save_idempotency_result(LedgerDb& ledger, std::string_view key, const codec::Json& payload,
                             const std::string& now_iso);

}  // namespace gt::storage
