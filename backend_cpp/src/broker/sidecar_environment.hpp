#pragma once

#include <string_view>

namespace gt::broker::detail {

// Inherit runtime paths and locale only. Python options and SDK logging are
// supplied by the launcher, never copied from the trading server.
template<class Char>
bool allowed_sidecar_variable(std::basic_string_view<Char> name) noexcept {
    constexpr std::string_view allowed[] = {
        "PATH", "HOME", "USERPROFILE", "SYSTEMROOT", "WINDIR", "SYSTEMDRIVE",
        "APPDATA", "LOCALAPPDATA", "PROGRAMDATA", "PROGRAMFILES", "PROGRAMFILES(X86)",
        "TEMP", "TMP", "TMPDIR", "LANG", "LC_ALL", "LC_CTYPE", "TZ", "VIRTUAL_ENV",
        "SSL_CERT_FILE", "SSL_CERT_DIR", "REQUESTS_CA_BUNDLE"
    };
    for (const auto key : allowed) {
        if (key.size() != name.size()) continue;
        std::size_t i = 0;
        for (; i < key.size(); ++i) {
            const auto c = name[i];
            if (c != key[i] && !(c >= 'a' && c <= 'z' && c - 'a' + 'A' == key[i])) break;
        }
        if (i == key.size()) return true;
    }
    return false;
}

}  // namespace gt::broker::detail
