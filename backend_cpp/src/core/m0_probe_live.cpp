// GridTrader route C - M0 runtime probes: live HTTPS (libcurl + Mbed TLS + zlib), process statistics and
// dependency versions (split out of m0_selfcheck.cpp to keep every source file under the 800-line limit).
#include "core/m0_internal.hpp"
#include "core/m0_selfcheck.hpp"
#include "core/version.hpp"

#include <algorithm>
#include <charconv>
#include <exception>
#include <fstream>
#include <memory>
#include <string>
#include <system_error>

#include <asio/version.hpp>
#include <curl/curl.h>
#include <llhttp.h>
#include <mbedtls/ssl.h>
#include <mbedtls/version.h>
#include <sqlite3.h>
#include <zlib.h>

#if defined(_WIN32)
#include <psapi.h>
#include <tlhelp32.h>
#endif

namespace gt::m0 {
using namespace detail;
namespace {

// ------------------------------------------------------------------------------------------------- curl
struct TransferCtx {
    CURL* easy{nullptr};
    std::string body;
    std::string content_encoding;
    std::string tls_version;
    std::string tls_cipher;
    bool tls_captured{false};
    bool overflow{false};
    static constexpr std::size_t kMaxBody = 16U * 1024U * 1024U;
};

std::size_t write_cb(char* ptr, std::size_t size, std::size_t nmemb, void* userdata) {
    auto* ctx = static_cast<TransferCtx*>(userdata);
    const std::size_t n = size * nmemb;
    if (ctx->body.size() + n > TransferCtx::kMaxBody) {
        ctx->overflow = true;
        return 0;  // aborts the transfer (CURLE_WRITE_ERROR)
    }
    ctx->body.append(ptr, n);
    return n;
}

std::size_t header_cb(char* buffer, std::size_t size, std::size_t nitems, void* userdata) {
    auto* ctx = static_cast<TransferCtx*>(userdata);
    const std::size_t n = size * nitems;
    if (!ctx->tls_captured) {
        // The TLS session is established once the first response header arrives; the connection is alive here.
        ctx->tls_captured = true;
        curl_tlssessioninfo* info = nullptr;
        if (curl_easy_getinfo(ctx->easy, CURLINFO_TLS_SSL_PTR, &info) == CURLE_OK && info != nullptr &&
            info->backend == CURLSSLBACKEND_MBEDTLS && info->internals != nullptr) {
            const auto* ssl = static_cast<const mbedtls_ssl_context*>(info->internals);
            if (const char* v = mbedtls_ssl_get_version(ssl)) ctx->tls_version = v;
            if (const char* cs = mbedtls_ssl_get_ciphersuite(ssl)) ctx->tls_cipher = cs;
        }
    }
    const std::string_view line(buffer, n);
    constexpr std::string_view kContentEncoding = "content-encoding:";
    if (line.size() > kContentEncoding.size() && iequals(line.substr(0, kContentEncoding.size()), kContentEncoding)) {
        ctx->content_encoding = std::string(trim(line.substr(kContentEncoding.size())));
    }
    return n;
}

struct EasyCloser {
    void operator()(CURL* h) const noexcept { curl_easy_cleanup(h); }
};
struct SlistCloser {
    void operator()(curl_slist* s) const noexcept { curl_slist_free_all(s); }
};

Status validate_content(ContentCheck check, const std::string& body) {
    switch (check) {
        case ContentCheck::kNone:
            return std::string("TLS handshake + HTTP response OK");
        case ContentCheck::kYahooChart: {
            auto j = nlohmann::json::parse(body, nullptr, false);
            if (j.is_discarded()) return fail("body is not JSON");
            const auto& result = j["chart"]["result"];
            if (!result.is_array() || result.empty()) return fail("chart.result missing/empty");
            const auto& meta = result[0]["meta"];
            if (!meta.is_object() || meta.value("symbol", std::string()) != "2330.TW") return fail("meta.symbol != 2330.TW");
            const auto& price = meta["regularMarketPrice"];
            if (!price.is_number()) return fail("meta.regularMarketPrice missing");
            return cat("symbol=2330.TW regularMarketPrice=", price.dump());
        }
        case ContentCheck::kTwseMis: {
            auto j = nlohmann::json::parse(body, nullptr, false);
            if (j.is_discarded()) return fail("body is not JSON");
            if (j.value("rtcode", std::string()) != "0000") return fail("rtcode != 0000");
            const auto& rows = j["msgArray"];
            if (!rows.is_array() || rows.empty()) return fail("msgArray missing/empty");
            if (rows[0].value("c", std::string()) != "2330") return fail("msgArray[0].c != 2330");
            return cat("rtcode=0000 c=2330 z(last)=", rows[0].value("z", std::string("?")),
                       " y(ref)=", rows[0].value("y", std::string("?")));
        }
        case ContentCheck::kJsonArray: {
            auto j = nlohmann::json::parse(body, nullptr, false);
            if (j.is_discarded() || !j.is_array()) return fail("body is not a JSON array");
            return cat("JSON array records=", j.size());
        }
    }
    return fail("unknown content check");
}

}  // namespace

// ========================================================================================================
// Live HTTPS
// ========================================================================================================
CurlGlobal::CurlGlobal() : ok_(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK) {}
CurlGlobal::~CurlGlobal() {
    if (ok_) curl_global_cleanup();
}

std::string default_ca_bundle_path() {
#if defined(__linux__)
    for (const char* candidate : {"/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt"}) {
        std::error_code ec;
        if (fs::is_regular_file(candidate, ec)) return candidate;
    }
#endif
    return {};
}

std::vector<HttpsTarget> default_https_targets() {
    return {
        {"yahoo_chart", "https://query1.finance.yahoo.com/v8/finance/chart/2330.TW?range=5d&interval=1d", {200},
         ContentCheck::kYahooChart},
        {"twse_mis", "https://mis.twse.com.tw/stock/api/getStockInfo.jsp?ex_ch=tse_2330.tw&json=1&delay=0", {200},
         ContentCheck::kTwseMis},
        {"tpex_exright", "https://www.tpex.org.tw/openapi/v1/tpex_exright_prepost", {200}, ContentCheck::kJsonArray},
        {"telegram_api", "https://api.telegram.org/", {200, 302, 404}, ContentCheck::kNone},
    };
}

HttpsResult probe_https(const HttpsTarget& target, const LiveHttpOptions& options) {
    HttpsResult result;
    result.name = target.name;
    result.url = target.url;
    std::unique_ptr<CURL, EasyCloser> easy(curl_easy_init());
    if (!easy) {
        result.error = "curl_easy_init failed";
        return result;
    }
    CURL* h = easy.get();
    TransferCtx ctx;
    ctx.easy = h;
    std::unique_ptr<curl_slist, SlistCloser> headers(curl_slist_append(nullptr, "Accept: application/json, */*;q=0.5"));
    char errbuf[CURL_ERROR_SIZE] = {};

    curl_easy_setopt(h, CURLOPT_URL, target.url.c_str());
    curl_easy_setopt(h, CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT_MS, options.connect_timeout_ms);
    curl_easy_setopt(h, CURLOPT_TIMEOUT_MS, options.total_timeout_ms);
    curl_easy_setopt(h, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(h, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(h, CURLOPT_SSLVERSION, static_cast<long>(CURL_SSLVERSION_TLSv1_2));
    curl_easy_setopt(h, CURLOPT_HTTP_VERSION, static_cast<long>(CURL_HTTP_VERSION_1_1));
    if (!options.ca_bundle.empty()) curl_easy_setopt(h, CURLOPT_CAINFO, options.ca_bundle.c_str());
    curl_easy_setopt(h, CURLOPT_ACCEPT_ENCODING, "");  // every built-in decoder (gzip/deflate via gt_zlib)
    curl_easy_setopt(h, CURLOPT_USERAGENT, "Mozilla/5.0 (compatible; GridTrader-M0-Probe/0.0.1)");
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, headers.get());
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, &write_cb);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, &header_cb);
    curl_easy_setopt(h, CURLOPT_HEADERDATA, &ctx);
    curl_easy_setopt(h, CURLOPT_ERRORBUFFER, errbuf);

    const CURLcode rc = curl_easy_perform(h);
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &result.http_status);
    curl_off_t namelookup = 0, connect = 0, appconnect = 0, starttransfer = 0, total = 0, downloaded = 0;
    curl_easy_getinfo(h, CURLINFO_NAMELOOKUP_TIME_T, &namelookup);
    curl_easy_getinfo(h, CURLINFO_CONNECT_TIME_T, &connect);
    curl_easy_getinfo(h, CURLINFO_APPCONNECT_TIME_T, &appconnect);
    curl_easy_getinfo(h, CURLINFO_STARTTRANSFER_TIME_T, &starttransfer);
    curl_easy_getinfo(h, CURLINFO_TOTAL_TIME_T, &total);
    curl_easy_getinfo(h, CURLINFO_SIZE_DOWNLOAD_T, &downloaded);
    result.dns_us = static_cast<std::int64_t>(namelookup);
    result.connect_us = static_cast<std::int64_t>(connect - namelookup);
    result.tls_us = static_cast<std::int64_t>(appconnect > connect ? appconnect - connect : 0);
    result.first_byte_us = static_cast<std::int64_t>(starttransfer);
    result.total_us = static_cast<std::int64_t>(total);
    result.wire_bytes = static_cast<std::int64_t>(downloaded);
    result.body_bytes = static_cast<std::int64_t>(ctx.body.size());
    result.content_encoding = ctx.content_encoding;
    result.tls_version = ctx.tls_version;
    result.tls_cipher = ctx.tls_cipher;

    if (rc != CURLE_OK) {
        result.error = cat(curl_easy_strerror(rc), errbuf[0] != '\0' ? std::string(": ") + errbuf : std::string(),
                           ctx.overflow ? " (body too large)" : "");
        return result;
    }
    if (std::find(target.accepted_status.begin(), target.accepted_status.end(), result.http_status) ==
        target.accepted_status.end()) {
        result.error = cat("unexpected HTTP status ", result.http_status);
        return result;
    }
    Status content = fail("not validated");
    try {
        content = validate_content(target.content, ctx.body);
    } catch (const std::exception& e) {
        content = fail(cat("unexpected JSON shape: ", e.what()));
    }
    if (!content) {
        result.error = "content check failed: " + content.error();
        return result;
    }
    result.detail = *content;
    result.ok = true;
    return result;
}

// ========================================================================================================
// Process / build introspection
// ========================================================================================================
ProcessStats read_process_stats() {
    ProcessStats stats;
#if defined(__linux__)
    std::ifstream in("/proc/self/status");
    if (!in) return stats;
    std::string line;
    auto parse_value = [](std::string_view rest) -> std::int64_t {
        rest = trim(rest);
        std::int64_t value = -1;
        std::from_chars(rest.data(), rest.data() + rest.size(), value);
        return value;
    };
    while (std::getline(in, line)) {
        const std::string_view sv(line);
        if (sv.starts_with("VmRSS:")) stats.rss_kb = parse_value(sv.substr(6));
        else if (sv.starts_with("VmHWM:")) stats.peak_rss_kb = parse_value(sv.substr(6));
        else if (sv.starts_with("Threads:")) stats.threads = parse_value(sv.substr(8));
    }
    stats.available = stats.rss_kb > 0 && stats.threads > 0;
    stats.source = "/proc/self/status";
#elif defined(_WIN32)
    PROCESS_MEMORY_COUNTERS pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)) != 0) {
        stats.rss_kb = static_cast<std::int64_t>(pmc.WorkingSetSize / 1024U);
        stats.peak_rss_kb = static_cast<std::int64_t>(pmc.PeakWorkingSetSize / 1024U);
    }
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te{};
        te.dwSize = sizeof(te);
        std::int64_t count = 0;
        const DWORD pid = GetCurrentProcessId();
        for (BOOL more = Thread32First(snap, &te); more != FALSE; more = Thread32Next(snap, &te)) {
            if (te.th32OwnerProcessID == pid) ++count;
        }
        CloseHandle(snap);
        stats.threads = count;
    }
    stats.available = stats.rss_kb > 0 && stats.threads > 0;
    stats.source = "win32 working set";
#endif
    return stats;
}

std::vector<std::pair<std::string, std::string>> dependency_versions() {
    std::vector<std::pair<std::string, std::string>> out;
    out.emplace_back("gridtrader", cat(core::kVersion, " (", core::kMilestone, ", sidecar protocol ",
                                       core::kSidecarProtocolVersion, ")"));
    out.emplace_back("build", cat(core::platform(), " ", core::build_flavor(), " | ", core::compiler(), " | ",
                                  core::standard_library()));
    out.emplace_back("sqlite", sqlite3_libversion());
    char mbed[64] = {};
    mbedtls_version_get_string_full(mbed);
    out.emplace_back("mbedtls", mbed);
    const curl_version_info_data* info = curl_version_info(CURLVERSION_NOW);
    out.emplace_back("curl", cat(info->version, " (", info->ssl_version != nullptr ? info->ssl_version : "no-ssl", ")"));
    out.emplace_back("zlib", zlibVersion());
    out.emplace_back("llhttp", cat(LLHTTP_VERSION_MAJOR, ".", LLHTTP_VERSION_MINOR, ".", LLHTTP_VERSION_PATCH));
    out.emplace_back("asio", cat(ASIO_VERSION / 100000, ".", ASIO_VERSION / 100 % 1000, ".", ASIO_VERSION % 100));
    out.emplace_back("nlohmann_json", cat(NLOHMANN_JSON_VERSION_MAJOR, ".", NLOHMANN_JSON_VERSION_MINOR, ".",
                                          NLOHMANN_JSON_VERSION_PATCH));
    out.emplace_back("tl_expected", cat(TL_EXPECTED_VERSION_MAJOR, ".", TL_EXPECTED_VERSION_MINOR, ".",
                                        TL_EXPECTED_VERSION_PATCH));
    return out;
}

std::string format_us(std::int64_t microseconds) {
    const bool negative = microseconds < 0;
    const std::int64_t mag = negative ? -microseconds : microseconds;
    std::string frac = std::to_string(mag % 1000);
    frac.insert(0, 3 - frac.size(), '0');
    return cat(negative ? "-" : "", mag / 1000, ".", frac, " ms");
}

}  // namespace gt::m0
