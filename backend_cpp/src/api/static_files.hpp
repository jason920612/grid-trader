// GridTrader route C - frontend/dist serving (backend/main.py "Static PWA Serving"):
//   /assets/<file>   exact file under dist/assets, else 404 (StaticFiles mount: never an SPA fallback)
//   /<path>          an existing regular file under dist, else dist/index.html (SPA fallback)
// Path safety: the request path is percent-decoded once by the HTTP layer; any NUL, backslash, drive letter / colon,
// absolute form or ".." segment is refused, and the resolved canonical path (symlinks followed) must stay inside
// the canonical dist root.  Unknown /api/* paths never reach this module.
#pragma once

#include "api/http_server.hpp"

#include <filesystem>
#include <optional>

namespace gt::api {

class StaticFiles {
public:
    explicit StaticFiles(std::optional<std::filesystem::path> dist_root);
    [[nodiscard]] bool enabled() const noexcept { return root_.has_value(); }
    HttpResponse serve(const HttpRequest& req) const;
    // The file a request path maps to (nullopt = unsafe or missing); exposed for tests.
    [[nodiscard]] std::optional<std::filesystem::path> resolve(std::string_view url_path) const;

private:
    std::optional<std::filesystem::path> root_;
};

std::string_view mime_type_for(const std::filesystem::path& p);

}  // namespace gt::api
