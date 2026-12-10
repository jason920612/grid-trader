// GridTrader route C - frontend/dist serving (see static_files.hpp).
#include "api/static_files.hpp"

#include "core/text.hpp"
#include "storage/secrets_store.hpp"
#include "storage/sqlite.hpp"

namespace gt::api {
namespace {

constexpr std::uintmax_t kMaxFileBytes = 64ULL * 1024 * 1024;

bool inside(const std::filesystem::path& root, const std::filesystem::path& p) {
    auto r = root.begin();
    auto q = p.begin();
    for (; r != root.end(); ++r, ++q) {
        if (q == p.end() || *r != *q) return false;
    }
    return true;
}

HttpResponse file_response(const std::filesystem::path& p) {
    const auto bytes = storage::read_file(p);
    if (!bytes) return HttpResponse::detail(404, "Not Found");
    HttpResponse r;
    r.status = 200;
    r.body = *bytes;
    r.set("content-type", std::string(mime_type_for(p)));
    r.set("x-content-type-options", "nosniff");
    return r;
}

}  // namespace

std::string_view mime_type_for(const std::filesystem::path& p) {
    const std::string ext = core::text::ascii_lower(storage::utf8_path(p.extension()));
    if (ext == ".html" || ext == ".htm") return "text/html; charset=utf-8";
    if (ext == ".js" || ext == ".mjs") return "text/javascript; charset=utf-8";
    if (ext == ".css") return "text/css; charset=utf-8";
    if (ext == ".json" || ext == ".map") return "application/json";
    if (ext == ".webmanifest") return "application/manifest+json";
    if (ext == ".svg") return "image/svg+xml";
    if (ext == ".png") return "image/png";
    if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
    if (ext == ".gif") return "image/gif";
    if (ext == ".webp") return "image/webp";
    if (ext == ".ico") return "image/vnd.microsoft.icon";
    if (ext == ".woff") return "font/woff";
    if (ext == ".woff2") return "font/woff2";
    if (ext == ".ttf") return "font/ttf";
    if (ext == ".wasm") return "application/wasm";
    if (ext == ".txt") return "text/plain; charset=utf-8";
    return "application/octet-stream";
}

StaticFiles::StaticFiles(std::optional<std::filesystem::path> dist_root) {
    if (!dist_root) return;
    std::error_code ec;
    const auto canon = std::filesystem::canonical(*dist_root, ec);
    if (!ec && std::filesystem::is_directory(canon, ec)) root_ = canon;
}

std::optional<std::filesystem::path> StaticFiles::resolve(std::string_view url_path) const {
    if (!root_) return std::nullopt;
    std::string rel(url_path);
    while (!rel.empty() && rel.front() == '/') rel.erase(0, 1);
    if (rel.empty() || rel.find('\0') != std::string::npos || rel.find('\\') != std::string::npos ||
        rel.find(':') != std::string::npos) {
        return std::nullopt;
    }
    std::size_t start = 0;
    while (start <= rel.size()) {  // refuse "." / ".." segments outright (before any filesystem access)
        const auto slash = rel.find('/', start);
        const std::string_view seg = std::string_view(rel).substr(start, slash == std::string::npos ? std::string::npos : slash - start);
        if (seg == ".." || seg == ".") return std::nullopt;
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    const std::filesystem::path candidate = *root_ / storage::path_from_utf8(rel);
    if (candidate.is_absolute() && !inside(*root_, candidate)) return std::nullopt;
    std::error_code ec;
    const auto canon = std::filesystem::canonical(candidate, ec);
    if (ec || !inside(*root_, canon) || !std::filesystem::is_regular_file(canon, ec)) return std::nullopt;
    if (std::filesystem::file_size(canon, ec) > kMaxFileBytes || ec) return std::nullopt;
    return canon;
}

HttpResponse StaticFiles::serve(const HttpRequest& req) const {
    if (!root_) return HttpResponse::detail(404, "Not Found");
    if (req.method != "GET" && req.method != "HEAD") return HttpResponse::detail(405, "Method Not Allowed");
    const auto file = resolve(req.path);
    if (file) {
        return file_response(*file);  // HEAD: HttpServer drops the body, keeps its content-length (P2-28)
    }
    if (req.path == "/assets" || req.path.rfind("/assets/", 0) == 0) return HttpResponse::detail(404, "Not Found");
    return file_response(*root_ / "index.html");
}

}  // namespace gt::api
