// GridTrader route C - libcurl HTTP/1.1 client for standalone Shioaji 1.8.1 daemon (see native_http_client.hpp).
#include "broker/native/native_http_client.hpp"

#include "core/crypto.hpp"
#include "core/text.hpp"
#include "market/feeds/feed_json_parse.hpp"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>

#include <curl/curl.h>

#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace gt::broker::native {
namespace {

struct CurlInit {
    CurlInit() { ok = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK; }
    ~CurlInit() {
        if (ok) curl_global_cleanup();
    }
    CurlInit(const CurlInit&) = delete;
    CurlInit& operator=(const CurlInit&) = delete;
    bool ok{false};
};

bool ensure_curl() {
    static CurlInit init;
    return init.ok;
}

struct EasyGuard {
    void operator()(CURL* h) const noexcept { curl_easy_cleanup(h); }
};
struct SlistGuard {
    void operator()(curl_slist* s) const noexcept { curl_slist_free_all(s); }
};

struct BodySink {
    std::string body;
    std::size_t cap{0};
    bool overflow{false};
};

struct HeaderSink {
    std::string instance_id;
    int instance_header_count{0};
    std::string content_type;
};

bool iequals_prefix(std::string_view line, std::string_view prefix) noexcept {
    if (line.size() < prefix.size()) return false;
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        char a = line[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (a != prefix[i]) return false;
    }
    return true;
}

std::string_view trim_hdr_val(std::string_view val) noexcept {
    while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.remove_prefix(1);
    while (!val.empty() && (val.back() == '\r' || val.back() == '\n' || val.back() == ' ' || val.back() == '\t')) {
        val.remove_suffix(1);
    }
    return val;
}

std::size_t header_callback(char* ptr, std::size_t size, std::size_t nmemb, void* user) {
    const std::size_t total = size * nmemb;
    auto* sink = static_cast<HeaderSink*>(user);
    const std::string_view line(ptr, total);
    // Reset on every HTTP status line so only the FINAL response header block is retained (P1-05).
    if (iequals_prefix(line, "http/")) {
        sink->instance_id.clear();
        sink->instance_header_count = 0;
        sink->content_type.clear();
        return total;
    }
    constexpr std::string_view kInstHdr = "x-shioaji-instance:";
    constexpr std::string_view kCtHdr = "content-type:";
    if (iequals_prefix(line, kInstHdr)) {
        const std::string_view val = trim_hdr_val(line.substr(kInstHdr.size()));
        ++sink->instance_header_count;
        if (!val.empty() && val.size() <= 128) {
            if (sink->instance_header_count == 1) sink->instance_id.assign(val);
            else if (sink->instance_id != val) sink->instance_id.clear();  // conflicting duplicate headers
        } else {
            sink->instance_id.clear();
        }
    } else if (iequals_prefix(line, kCtHdr)) {
        const std::string_view val = trim_hdr_val(line.substr(kCtHdr.size()));
        if (val.size() <= 128) sink->content_type = core::text::ascii_lower(val);
    }
    return total;
}

std::size_t write_callback(char* ptr, std::size_t size, std::size_t nmemb, void* user) {
    const std::size_t total = size * nmemb;
    auto* sink = static_cast<BodySink*>(user);
    if (sink->body.size() + total > sink->cap) {
        sink->overflow = true;
        return 0;
    }
    sink->body.append(ptr, total);
    return total;
}

struct ProgressCtx {
    const std::atomic<bool>* cancel{nullptr};
    const std::atomic<bool>* kill{nullptr};
    bool has_post_body{false};
    bool header_tx_started{false};
    bool body_tx_started{false};
};

struct PostBodyReader {
    const std::string* body{nullptr};
    std::size_t pos{0};
    ProgressCtx* pctx{nullptr};
};

std::size_t read_post_body_callback(char* dst, std::size_t size, std::size_t nmemb, void* user) {
    auto* r = static_cast<PostBodyReader*>(user);
    if (r == nullptr || r->body == nullptr) return CURL_READFUNC_ABORT;
    // R7-20: final kill-switch check right before supplying POST request body bytes!
    if (r->pctx != nullptr && r->pctx->kill != nullptr &&
        r->pctx->kill->load(std::memory_order_acquire)) {
        return CURL_READFUNC_ABORT;
    }
    const std::size_t avail = r->body->size() - r->pos;
    if (avail == 0) return 0;
    const std::size_t n = std::min(avail, size * nmemb);
    std::memcpy(dst, r->body->data() + r->pos, n);
    r->pos += n;
    if (r->pctx != nullptr) r->pctx->body_tx_started = true;
    return n;
}

int debug_tx_callback(CURL*, curl_infotype type, char*, std::size_t size, void* userptr) {
    auto* pctx = static_cast<ProgressCtx*>(userptr);
    if (pctx != nullptr && size > 0) {
        if (type == CURLINFO_HEADER_OUT) pctx->header_tx_started = true;
        else if (type == CURLINFO_DATA_OUT) pctx->body_tx_started = true;
    }
    return 0;  // silence all verbose stderr output while accurately tracking exact HTTP header/body wire-TX boundary
}

int progress_callback(void* userdata, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    const auto* pctx = static_cast<const ProgressCtx*>(userdata);
    if (pctx == nullptr) return 0;
    if (pctx->cancel != nullptr && pctx->cancel->load(std::memory_order_acquire)) return 1;
    // H04 + R7-20: abort stalled connect/TLS or pre-body phase if Kill Switch fires before payload bytes start!
    const bool payload_started = pctx->has_post_body ? pctx->body_tx_started : pctx->header_tx_started;
    if (pctx->kill != nullptr && !payload_started && pctx->kill->load(std::memory_order_acquire)) return 1;
    return 0;
}

// Strict pre-connect refusal codes ONLY (P2-01: OOM/FAILED_INIT are NOT treated as proven unsent post-perform).
bool is_proven_pre_connect_code(CURLcode rc) noexcept {
    return rc == CURLE_COULDNT_CONNECT || rc == CURLE_COULDNT_RESOLVE_HOST || rc == CURLE_URL_MALFORMAT;
}

bool contains_ci(std::string_view haystack, std::string_view needle) {
    const std::string h = core::text::ascii_lower(haystack);
    const std::string n = core::text::ascii_lower(needle);
    return h.find(n) != std::string::npos;
}

struct ParsedHttpErr {
    bool valid_json{false};
    bool has_envelope{false};  // P0-06: non-empty message/error or error_code (empty `{}` cannot prove unsent!)
    std::string full_message;  // untruncated for exact marker classification (P0-06)
    std::string clipped_msg;   // bounded sanitized text for diagnostics
    std::string error_code;
};

bool append_slist_checked(curl_slist*& list, const char* header) noexcept {
    curl_slist* next = curl_slist_append(list, header);
    if (next == nullptr) return false;
    list = next;
    return true;
}

ParsedHttpErr extract_http_error_body(std::string_view body) {
    ParsedHttpErr out;
    if (body.empty()) return out;
    const auto parsed = parse_native_json(body);
    if (!parsed || !parsed->is_object()) {
        out.full_message.assign(body);
        out.clipped_msg = "non-JSON error response";  // P1-12: never propagate raw unparsed HTTP body
        return out;
    }
    out.valid_json = true;
    if (const auto it = parsed->find("message"); it != parsed->end() && it->is_string()) {
        out.full_message = it->get<std::string>();
    } else if (const auto it2 = parsed->find("error"); it2 != parsed->end() && it2->is_string()) {
        out.full_message = it2->get<std::string>();
    }
    if (const auto det = parsed->find("details"); det != parsed->end() && det->is_object()) {
        if (const auto ec = det->find("error_code"); ec != det->end() && ec->is_string()) {
            out.error_code = ec->get<std::string>();
        }
    }
    if (out.error_code.empty()) {
        if (const auto ec = parsed->find("error_code"); ec != parsed->end() && ec->is_string()) {
            out.error_code = ec->get<std::string>();
        }
    }
    out.has_envelope = !core::text::py_strip(out.full_message).empty() || !core::text::py_strip(out.error_code).empty();
    out.clipped_msg = std::string(
        core::text::truncate_utf8_code_points(core::text::sanitize_utf8(redact_url_diagnostics(out.full_message)), 200));
    return out;
}

RpcError make_outcome_unknown(const std::string& method, int status_code, std::string message, bool timed_out,
                              bool transport_err) {
    RpcError e;
    e.code = timed_out ? -32005 : -32000;
    e.message = std::move(message);
    e.method = method;
    e.timeout = timed_out;
    e.transport = transport_err;
    e.data = FeedJson::object();
    if (status_code > 0) e.data["status_code"] = status_code;
    e.data["exc_type"] = "OrderOutcomeUnknownError";
    e.data["exc_mro"] = FeedJson::array({"OrderOutcomeUnknownError"});
    e.data["outcome_unknown"] = true;
    e.data["retryable"] = false;
    return e;
}

template <class T>
bool setopt_ok(CURL* h, CURLoption opt, T val) noexcept {
    return curl_easy_setopt(h, opt, val) == CURLE_OK;
}

}  // namespace

std::string redact_url_diagnostics(std::string_view raw) {
    std::string out(raw);
    for (const std::string_view key : {"person_id=", "api_key=", "secret_key=", "ca_passwd=", "Bearer "}) {
        std::size_t pos = 0;
        while ((pos = out.find(key, pos)) != std::string::npos) {
            const std::size_t vstart = pos + key.size();
            std::size_t vend = vstart;
            while (vend < out.size() && out[vend] != '&' && out[vend] != ' ' && out[vend] != '\r' && out[vend] != '\n' &&
                   out[vend] != '"' && out[vend] != '\'') {
                ++vend;
            }
            out.replace(vstart, vend - vstart, "[REDACTED]");
            pos = vstart + 10;
        }
    }
    return out;
}

// Strict numeric IPv4 loopback only: http://127.0.0.1:<port> (P1-11: no DNS/localhost ambiguity).
bool is_loopback_http_url(std::string_view url) noexcept {
    constexpr std::string_view kPrefix = "http://127.0.0.1:";
    if (!iequals_prefix(url, kPrefix)) return false;
    const std::string_view rest = url.substr(kPrefix.size());
    const std::size_t slash = rest.find('/');
    const std::string_view port_sv = slash == std::string_view::npos ? rest : rest.substr(0, slash);
    if (port_sv.empty() || port_sv.size() > 5) return false;
    unsigned int port = 0;
    for (const char c : port_sv) {
        if (c < '0' || c > '9') return false;
        port = port * 10U + static_cast<unsigned int>(c - '0');
    }
    return port >= 1U && port <= 65535U;
}

std::optional<std::string> verify_uds_permissions(const std::string& uds_path) {
    if (uds_path.empty()) return std::string("UDS path is empty");
#if !defined(_WIN32)
    const std::filesystem::path sock_p(uds_path);
    const std::filesystem::path dir_p = sock_p.parent_path();
    if (dir_p.empty()) return std::string("UDS parent directory missing");
    struct stat dir_st {};
    if (::lstat(dir_p.c_str(), &dir_st) != 0) return "UDS parent directory not found";
    if (!S_ISDIR(dir_st.st_mode)) return "UDS parent is not a directory";
    if (dir_st.st_uid != ::getuid()) return "UDS parent directory owner mismatch";
    if ((dir_st.st_mode & 0777) != 0700) return "UDS parent directory must be mode 0700";

    struct stat st {};
    if (::lstat(uds_path.c_str(), &st) != 0) return "UDS socket not found";
    if (!S_ISSOCK(st.st_mode)) return "UDS path is not a Unix domain socket";
    if (st.st_uid != ::getuid()) return "UDS socket owner mismatch";
    if ((st.st_mode & 0777) != 0600) return "UDS socket must be exact mode 0600";
    return std::nullopt;
#else
    return std::string("UDS transport is not used on Windows");
#endif
}

NativeHttpResponse perform_native_http(const NativeEndpoint& ep, const NativeHttpRequest& req) {
    NativeHttpResponse out;
    if (req.cancel_flag != nullptr && req.cancel_flag->load(std::memory_order_acquire)) {
        out.transport_error = true;
        out.dispatched = false;
        out.error = "request cancelled before dispatch";
        return out;
    }
    if (req.kill_flag != nullptr && req.kill_flag->load(std::memory_order_acquire)) {
        out.kill_aborted = true;
        out.transport_error = true;
        out.dispatched = false;
        out.error = "全域急停（Kill Switch）已啟動，已於送出前攔截";
        return out;
    }
    if (ep.use_uds) {
        if (const auto err = verify_uds_permissions(ep.uds_path)) {
            out.transport_error = true;
            out.dispatched = false;
            out.error = *err;
            return out;
        }
    } else if (!is_loopback_http_url(ep.base_url)) {
        out.transport_error = true;
        out.dispatched = false;
        out.error = "refused non-loopback native Shioaji endpoint";
        return out;
    }
    if (req.path.empty() || req.path.front() != '/') {
        out.transport_error = true;
        out.dispatched = false;
        out.error = "invalid request path";
        return out;
    }
    if (!ensure_curl()) {
        out.transport_error = true;
        out.dispatched = false;
        out.error = "curl_global_init failed";
        return out;
    }
    std::unique_ptr<CURL, EasyGuard> easy(curl_easy_init());
    if (!easy) {
        out.transport_error = true;
        out.dispatched = false;
        out.error = "curl_easy_init failed";
        return out;
    }
    CURL* h = easy.get();
    const std::string base = ep.use_uds ? std::string("http://localhost") : ep.base_url;
    const std::string full_url = base + req.path;

    curl_slist* raw_hdrs = nullptr;
    bool hdrs_ok = append_slist_checked(raw_hdrs, "Accept: application/json");
    if (hdrs_ok && req.method == "POST") hdrs_ok = append_slist_checked(raw_hdrs, "Content-Type: application/json");
    std::string auth_line;
    const core::crypto::WipeOnExit<std::string> wipe_auth(auth_line);
    if (hdrs_ok && req.require_auth && !ep.auth_header.empty()) {
        auth_line = "Authorization: " + ep.auth_header;
        hdrs_ok = append_slist_checked(raw_hdrs, auth_line.c_str());
    }
    if (hdrs_ok) hdrs_ok = append_slist_checked(raw_hdrs, "Expect:");
    const std::unique_ptr<curl_slist, SlistGuard> headers(raw_hdrs);
    if (!hdrs_ok || !headers) {
        out.transport_error = true;
        out.dispatched = false;
        out.error = "failed to build HTTP header list";
        return out;
    }

    BodySink body_sink;
    body_sink.cap = req.max_body_bytes;
    HeaderSink hdr_sink;
    char errbuf[CURL_ERROR_SIZE] = {};
    const long total_ms = static_cast<long>(std::max(req.timeout_ms, 100));
    const long conn_ms = static_cast<long>(std::min(std::max(req.connect_timeout_ms, 100), req.timeout_ms));

    bool opt_ok = true;
    opt_ok = opt_ok && setopt_ok(h, CURLOPT_URL, full_url.c_str());
    if (ep.use_uds) opt_ok = opt_ok && setopt_ok(h, CURLOPT_UNIX_SOCKET_PATH, ep.uds_path.c_str());
    opt_ok = opt_ok && setopt_ok(h, CURLOPT_PROTOCOLS_STR, "http");
    opt_ok = opt_ok && setopt_ok(h, CURLOPT_FOLLOWLOCATION, 0L);
    opt_ok = opt_ok && setopt_ok(h, CURLOPT_PROXY, "");
    opt_ok = opt_ok && setopt_ok(h, CURLOPT_NOPROXY, "*");
    opt_ok = opt_ok && setopt_ok(h, CURLOPT_NOSIGNAL, 1L);
    opt_ok = opt_ok && setopt_ok(h, CURLOPT_HTTP_VERSION, static_cast<long>(CURL_HTTP_VERSION_1_1));
    opt_ok = opt_ok && setopt_ok(h, CURLOPT_CONNECTTIMEOUT_MS, conn_ms);
    opt_ok = opt_ok && setopt_ok(h, CURLOPT_TIMEOUT_MS, total_ms);
    opt_ok = opt_ok && setopt_ok(h, CURLOPT_HTTPHEADER, headers.get());
    ProgressCtx pctx{req.cancel_flag, req.kill_flag, req.method == "POST" && !req.body.empty(), false, false};
    PostBodyReader post_reader{&req.body, 0, &pctx};
    if (req.method == "POST") {
        opt_ok = opt_ok && setopt_ok(h, CURLOPT_POST, 1L);
        opt_ok = opt_ok && setopt_ok(h, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(req.body.size()));
        if (!req.body.empty()) {
            opt_ok = opt_ok && setopt_ok(h, CURLOPT_READFUNCTION, &read_post_body_callback);
            opt_ok = opt_ok && setopt_ok(h, CURLOPT_READDATA, &post_reader);
        } else {
            opt_ok = opt_ok && setopt_ok(h, CURLOPT_POSTFIELDS, "");
        }
    }
    opt_ok = opt_ok && setopt_ok(h, CURLOPT_WRITEFUNCTION, &write_callback);
    opt_ok = opt_ok && setopt_ok(h, CURLOPT_WRITEDATA, &body_sink);
    opt_ok = opt_ok && setopt_ok(h, CURLOPT_HEADERFUNCTION, &header_callback);
    opt_ok = opt_ok && setopt_ok(h, CURLOPT_HEADERDATA, &hdr_sink);
    opt_ok = opt_ok && setopt_ok(h, CURLOPT_ERRORBUFFER, errbuf);
    if (req.cancel_flag != nullptr || req.kill_flag != nullptr) {
        opt_ok = opt_ok && setopt_ok(h, CURLOPT_NOPROGRESS, 0L);
        opt_ok = opt_ok && setopt_ok(h, CURLOPT_XFERINFOFUNCTION, &progress_callback);
        opt_ok = opt_ok && setopt_ok(h, CURLOPT_XFERINFODATA, &pctx);
    }
    // P1-01 + H04: pre-connect socket check + silent debug wire-TX tracker aborts stalled connect/TLS before 1st byte!
    if (req.kill_flag != nullptr) {
        opt_ok = opt_ok && setopt_ok(h, CURLOPT_VERBOSE, 1L);
        opt_ok = opt_ok && setopt_ok(h, CURLOPT_DEBUGFUNCTION, &debug_tx_callback);
        opt_ok = opt_ok && setopt_ok(h, CURLOPT_DEBUGDATA, &pctx);
        const auto sockopt_cb = +[](void* clientp, curl_socket_t /*curlfd*/, curlsocktype /*purpose*/) -> int {
            const auto* kf = static_cast<const std::atomic<bool>*>(clientp);
            return (kf != nullptr && kf->load(std::memory_order_acquire)) ? CURL_SOCKOPT_ERROR : CURL_SOCKOPT_OK;
        };
        opt_ok = opt_ok && setopt_ok(h, CURLOPT_SOCKOPTFUNCTION, sockopt_cb);
        opt_ok = opt_ok && setopt_ok(h, CURLOPT_SOCKOPTDATA, const_cast<std::atomic<bool>*>(req.kill_flag));
    }
    if (!opt_ok) {
        out.transport_error = true;
        out.dispatched = false;
        out.error = "failed to configure mandatory libcurl security/transport option";
        return out;
    }
    if (req.kill_flag != nullptr && req.kill_flag->load(std::memory_order_acquire)) {
        out.kill_aborted = true;
        out.transport_error = true;
        out.dispatched = false;
        out.error = "全域急停（Kill Switch）已啟動，已於送出前攔截";
        return out;
    }

    const CURLcode rc = curl_easy_perform(h);
    long status = 0;
    long req_bytes = 0;
    curl_off_t uploaded = 0;
    const bool got_status = (curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status) == CURLE_OK);
    const bool got_req = (curl_easy_getinfo(h, CURLINFO_REQUEST_SIZE, &req_bytes) == CURLE_OK);
    const bool got_up = (curl_easy_getinfo(h, CURLINFO_SIZE_UPLOAD_T, &uploaded) == CURLE_OK);

    out.http_status = got_status ? static_cast<int>(status) : 0;
    out.instance_id = std::move(hdr_sink.instance_id);
    out.instance_header_count = hdr_sink.instance_header_count;
    out.content_type = std::move(hdr_sink.content_type);

    // P2-01: require ALL three counters collected AND equal to 0 AND pre-connect refusal before declaring unsent.
    const bool proven_zero_wire = got_status && got_req && got_up && status == 0 && req_bytes == 0 && uploaded == 0;

    if (body_sink.overflow) {
        out.body_overflow = true;
        out.transport_error = true;
        out.dispatched = true;
        out.error = "native Shioaji HTTP response exceeded max body cap";
        return out;
    }
    if (rc != CURLE_OK) {
        out.timed_out = (rc == CURLE_OPERATION_TIMEDOUT);
        out.transport_error = !out.timed_out;
        const bool any_tx = pctx.header_tx_started || pctx.body_tx_started;
        const bool sockopt_kill =
            proven_zero_wire && !any_tx && req.kill_flag != nullptr &&
            req.kill_flag->load(std::memory_order_acquire) &&
            (rc == CURLE_COULDNT_CONNECT || rc == CURLE_ABORTED_BY_CALLBACK);
        if (sockopt_kill) {
            out.kill_aborted = true;
            out.dispatched = false;
            out.error = "全域急停（Kill Switch）已啟動，已於送出前攔截";
            return out;
        }
        out.dispatched = !(proven_zero_wire && is_proven_pre_connect_code(rc));
        out.error = redact_url_diagnostics(errbuf[0] != '\0' ? std::string(errbuf) : std::string(curl_easy_strerror(rc)));
        return out;
    }
    out.transport_ok = true;
    out.dispatched = true;
    out.body = std::move(body_sink.body);
    return out;
}

tl::expected<FeedJson, std::string> parse_native_json(std::string_view body) {
    try {
        return feeds::parse_feed_json(body);
    } catch (const std::exception& ex) {
        return tl::unexpected(std::string(ex.what()));
    }
}

std::optional<std::int64_t> strict_json_int64(const FeedJson& v) noexcept {
    if (v.is_boolean() || v.is_null()) return std::nullopt;
    if (v.is_number_unsigned()) {
        const auto u = v.get<std::uint64_t>();
        if (u > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) return std::nullopt;
        return static_cast<std::int64_t>(u);
    }
    if (v.is_number_integer()) return v.get<std::int64_t>();
    if (v.is_string()) {
        const std::string& s = v.get_ref<const std::string&>();
        if (s.empty() || s.size() > 21) return std::nullopt;
        std::int64_t val = 0;
        const char* first = s.data();
        const char* last = s.data() + s.size();
        const auto res = std::from_chars(first, last, val);
        if (res.ec != std::errc() || res.ptr != last) return std::nullopt;
        return val;
    }
    return std::nullopt;
}

RpcError make_unsent_error(const std::string& rpc_method, int code, std::string message, std::string exc_type,
                           int status_code) {
    RpcError e;
    e.code = code;
    e.message = redact_url_diagnostics(message);
    e.method = rpc_method;
    e.data = FeedJson::object();
    e.data["outcome_unknown"] = false;
    if (rpc_method == "order.cancel") e.data["cancel_dispatched"] = false;
    e.data["retryable"] = false;
    if (status_code > 0) e.data["status_code"] = status_code;
    if (!exc_type.empty()) {
        e.data["exc_type"] = exc_type;
        e.data["exc_mro"] = FeedJson::array({exc_type});
    }
    return e;
}

RpcError map_native_http_error(const std::string& rpc_method, bool is_mutation, const NativeHttpResponse& resp,
                               std::string_view expected_instance_id) {
    // Authentication and delivery are independent. Even an incomplete response or a changed
    // daemon can signal expiry, but cannot prove that a dispatched mutation was rejected.
    const auto parsed = extract_http_error_body(resp.body);
    const auto body = core::text::ascii_lower(resp.body);
    const bool auth = resp.http_status == 401 || resp.http_status == 403 ||
        core::text::contains(body, "sessionnotestablished") || core::text::contains(body, "session not established") ||
        core::text::contains(body, "notconnected") || core::text::contains(body, "not connected") ||
        core::text::contains(body, "token is expired") || core::text::contains(body, "autherror") ||
        core::text::contains(body, "tokenerror");
    if (auth) {
        const auto msg = parsed.clipped_msg.empty() ? std::string("Shioaji session invalid") : parsed.clipped_msg;
        const int status = resp.http_status >= 400 ? resp.http_status : 401;
        const bool unknown = is_mutation && (resp.dispatched || resp.transport_ok);
        auto e = unknown ? make_outcome_unknown(rpc_method, status, msg, resp.timed_out, resp.transport_error)
                         : make_unsent_error(rpc_method, -32011, msg, "AuthError", status);
        e.data["session_invalid"] = true;
        e.data["exc_type"] = "AuthError";
        if (unknown) e.data["exc_mro"].push_back("AuthError");
        if (unknown && rpc_method == "order.cancel" && resp.dispatched) e.data["cancel_dispatched"] = true;
        return e;
    }
    const bool inst_ambiguous = resp.instance_header_count > 1;
    const bool inst_changed =
        !expected_instance_id.empty() && !resp.instance_id.empty() && resp.instance_id != expected_instance_id;
    const bool inst_missing =
        !expected_instance_id.empty() && resp.transport_ok && (resp.instance_id.empty() || inst_ambiguous);

    if (is_mutation && (inst_changed || inst_missing)) {
        return make_outcome_unknown(rpc_method, resp.http_status,
                                    inst_changed ? "Shioaji daemon instance changed during mutation (outcome unknown)"
                                                 : "Shioaji daemon X-Shioaji-Instance missing or ambiguous on mutation",
                                    false, inst_changed);
    }
    if (!resp.transport_ok) {
        if (is_mutation && resp.dispatched) {
            return make_outcome_unknown(rpc_method, resp.http_status,
                                        resp.timed_out ? "永豐 native HTTP 逾時（委託可能已送達，待對帳確認）"
                                                       : "永豐 native HTTP 連線中斷（委託可能已送達，待對帳確認）",
                                        resp.timed_out, resp.transport_error);
        }
        RpcError e = make_unsent_error(rpc_method, resp.timed_out ? -32005 : -32000,
                                       resp.error.empty() ? std::string("native HTTP transport error") : resp.error);
        e.timeout = resp.timed_out;
        e.transport = resp.transport_error;
        return e;
    }

    const std::string msg =
        !parsed.clipped_msg.empty() ? parsed.clipped_msg : ("HTTP " + std::to_string(resp.http_status) + " from Shioaji daemon");
    // P0-06: classify on FULL UNTRUNCATED body & error_code before clipping!
    const bool explicit_unknown = resp.http_status == 409 || contains_ci(parsed.error_code, "OrderOutcomeUnknown") ||
                                  contains_ci(parsed.full_message, "OrderOutcomeUnknown") ||
                                  contains_ci(resp.body, "OrderOutcomeUnknown");
    if (explicit_unknown) {
        return make_outcome_unknown(rpc_method, resp.http_status, msg, false, false);
    }
    const bool trusted_inst = expected_instance_id.empty() ||
                              (resp.instance_header_count == 1 && resp.instance_id == expected_instance_id);
    if (resp.http_status == 404) {
        // P0-06: a 404 from a dispatched mutation POST is unexpected -> never treat as contract-not-found / unsent!
        if (is_mutation) return make_outcome_unknown(rpc_method, 404, msg, false, false);
        const int code = (rpc_method == "order.cancel") ? -32021 : -32020;
        return make_unsent_error(rpc_method, code, msg, "NotFoundError", 404);
    }
    if (resp.http_status == 429) {
        if (is_mutation && (!trusted_inst || !parsed.valid_json || !parsed.has_envelope)) {
            return make_outcome_unknown(rpc_method, 429, msg, false, false);
        }
        return make_unsent_error(rpc_method, -32000, msg, "RateLimitError", 429);
    }
    if (resp.http_status == 400 || resp.http_status == 422) {
        // P0-06: malformed or empty `{}` HTTP 400/422 on mutation cannot prove unsent -> fail closed into Unknown!
        if (is_mutation && (!parsed.valid_json || !parsed.has_envelope || !trusted_inst)) {
            return make_outcome_unknown(rpc_method, resp.http_status, msg, false, false);
        }
        // P2-06: route CA/maintenance/rate-limit server errors through -32000/-32013 so classifier handles them!
        const std::string ec_low = core::text::ascii_lower(parsed.error_code);
        const bool is_ca_err = ec_low.find("ca") != std::string::npos || contains_ci(parsed.full_message, "ca expired");
        const bool is_runtime_err = is_ca_err || ec_low.find("maint") != std::string::npos ||
                                    ec_low.find("rate") != std::string::npos || ec_low.find("notconnected") != std::string::npos;
        const int rpc_code = is_ca_err ? -32013 : (is_runtime_err ? -32000 : -32602);
        return make_unsent_error(rpc_method, rpc_code, msg,
                                 parsed.error_code.empty() ? std::string("ValueError") : parsed.error_code,
                                 resp.http_status);
    }
    if (resp.http_status == 503) {
        if (is_mutation) return make_outcome_unknown(rpc_method, 503, msg, false, false);
        return make_unsent_error(rpc_method, -32000, msg, "SystemMaintenance", 503);
    }
    if (is_mutation) {
        return make_outcome_unknown(rpc_method, resp.http_status, msg, resp.http_status == 504, false);
    }
    RpcError e;
    e.code = resp.http_status == 504 ? -32005 : -32000;
    e.message = msg;
    e.method = rpc_method;
    e.timeout = (resp.http_status == 504);
    e.data = FeedJson::object();
    e.data["status_code"] = resp.http_status;
    e.data["outcome_unknown"] = false;
    if (!parsed.error_code.empty()) {
        e.data["exc_type"] = parsed.error_code;
        e.data["exc_mro"] = FeedJson::array({parsed.error_code});
    }
    return e;
}

std::string url_encode(std::string_view raw) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(raw.size() * 3);
    for (const char ch : raw) {
        const auto c = static_cast<unsigned char>(ch);
        const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
                                c == '_' || c == '.' || c == '~';
        if (unreserved) {
            out.push_back(ch);
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4U]);
            out.push_back(kHex[c & 0x0FU]);
        }
    }
    return out;
}

}  // namespace gt::broker::native
