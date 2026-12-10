// GridTrader route C - M0 self-checks and runtime probes (see m0_selfcheck.hpp).
#include "core/m0_selfcheck.hpp"

#include "core/m0_internal.hpp"
#include "core/version.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <exception>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <sstream>
#include <system_error>
#include <thread>

#include <asio/bind_executor.hpp>
#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>
#include <asio/strand.hpp>
#include <asio/version.hpp>

#include <curl/curl.h>
#include <llhttp.h>
extern "C" {
#include <mbedtls/constant_time.h>  // this public header lacks its own extern "C" guard
}
#include <mbedtls/md.h>
#include <mbedtls/pkcs5.h>
#include <mbedtls/ssl.h>
#include <mbedtls/version.h>
#include <sqlite3.h>
#include <zlib.h>

#if defined(_WIN32)
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#else
#include <unistd.h>
#endif

namespace gt::m0 {
using namespace detail;
namespace {

// ------------------------------------------------------------------------------------------------- llhttp
struct ParseCtx {
    std::vector<HttpRequest> done;
    HttpRequest current;
    std::string field;
    std::string value;
};

ParseCtx& ctx_of(llhttp_t* p) { return *static_cast<ParseCtx*>(p->data); }

int on_message_begin(llhttp_t* p) {
    auto& c = ctx_of(p);
    c.current = HttpRequest{};
    c.field.clear();
    c.value.clear();
    return 0;
}
int on_method(llhttp_t* p, const char* at, std::size_t n) {
    ctx_of(p).current.method.append(at, n);
    return 0;
}
int on_url(llhttp_t* p, const char* at, std::size_t n) {
    ctx_of(p).current.url.append(at, n);
    return 0;
}
int on_header_field(llhttp_t* p, const char* at, std::size_t n) {
    ctx_of(p).field.append(at, n);
    return 0;
}
int on_header_value(llhttp_t* p, const char* at, std::size_t n) {
    ctx_of(p).value.append(at, n);
    return 0;
}
int on_header_value_complete(llhttp_t* p) {
    auto& c = ctx_of(p);
    c.current.headers.emplace_back(std::move(c.field), std::move(c.value));
    c.field.clear();
    c.value.clear();
    return 0;
}
int on_headers_complete(llhttp_t* p) {
    auto& c = ctx_of(p);
    c.current.http_major = static_cast<int>(llhttp_get_http_major(p));
    c.current.http_minor = static_cast<int>(llhttp_get_http_minor(p));
    c.current.keep_alive = llhttp_should_keep_alive(p) != 0;
    return 0;
}
int on_body(llhttp_t* p, const char* at, std::size_t n) {
    ctx_of(p).current.body.append(at, n);
    return 0;
}
int on_message_complete(llhttp_t* p) {
    auto& c = ctx_of(p);
    c.done.push_back(std::move(c.current));
    c.current = HttpRequest{};
    return 0;
}

}  // namespace

// ========================================================================================================
// Bytes / hex / crypto
// ========================================================================================================
std::span<const std::uint8_t> as_bytes(std::string_view text) noexcept {
    return {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()};
}

std::string to_hex(std::span<const std::uint8_t> bytes) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const std::uint8_t b : bytes) {
        out.push_back(kDigits[(b >> 4) & 0x0F]);
        out.push_back(kDigits[b & 0x0F]);
    }
    return out;
}

tl::expected<std::vector<std::uint8_t>, std::string> from_hex(std::string_view hex) {
    if (hex.size() % 2 != 0) return fail("odd number of hex digits");
    std::vector<std::uint8_t> out;
    out.reserve(hex.size() / 2);
    for (std::size_t i = 0; i < hex.size(); i += 2) {
        const int hi = hex_value(hex[i]);
        const int lo = hex_value(hex[i + 1]);
        if (hi < 0 || lo < 0) return fail(cat("invalid hex digit at offset ", (hi < 0 ? i : i + 1)));
        out.push_back(static_cast<std::uint8_t>((hi << 4) | lo));
    }
    return out;
}

bool constant_time_equal(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b) noexcept {
    if (a.size() != b.size()) return false;
    if (a.empty()) return true;
    return mbedtls_ct_memcmp(a.data(), b.data(), a.size()) == 0;
}

tl::expected<Sha256Digest, std::string> sha256(std::span<const std::uint8_t> data) {
    Sha256Digest out{};
    const int rc = mbedtls_md(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), data.data(), data.size(), out.data());
    if (rc != 0) return fail(mbed_error("mbedtls_md(SHA256)", rc));
    return out;
}

tl::expected<Sha256Digest, std::string> hmac_sha256(std::span<const std::uint8_t> key,
                                                    std::span<const std::uint8_t> message) {
    Sha256Digest out{};
    const int rc = mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), key.data(), key.size(),
                                   message.data(), message.size(), out.data());
    if (rc != 0) return fail(mbed_error("mbedtls_md_hmac(SHA256)", rc));
    return out;
}

tl::expected<Sha256Digest, std::string> hmac_sha256_chunked(std::span<const std::uint8_t> key,
                                                            std::span<const std::uint8_t> message,
                                                            std::size_t chunk) {
    if (chunk == 0) return fail("chunk size must be > 0");
    mbedtls_md_context_t ctx;
    mbedtls_md_init(&ctx);
    struct Guard {
        mbedtls_md_context_t* c;
        ~Guard() { mbedtls_md_free(c); }
    } guard{&ctx};
    int rc = mbedtls_md_setup(&ctx, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 1);
    if (rc != 0) return fail(mbed_error("mbedtls_md_setup", rc));
    rc = mbedtls_md_hmac_starts(&ctx, key.data(), key.size());
    if (rc != 0) return fail(mbed_error("mbedtls_md_hmac_starts", rc));
    for (std::size_t off = 0; off < message.size(); off += chunk) {
        const std::size_t n = std::min(chunk, message.size() - off);
        rc = mbedtls_md_hmac_update(&ctx, message.data() + off, n);
        if (rc != 0) return fail(mbed_error("mbedtls_md_hmac_update", rc));
    }
    Sha256Digest out{};
    rc = mbedtls_md_hmac_finish(&ctx, out.data());
    if (rc != 0) return fail(mbed_error("mbedtls_md_hmac_finish", rc));
    return out;
}

tl::expected<std::vector<std::uint8_t>, std::string> pbkdf2_sha256(std::span<const std::uint8_t> password,
                                                                   std::span<const std::uint8_t> salt,
                                                                   std::uint32_t iterations,
                                                                   std::size_t derived_key_len) {
    if (iterations == 0) return fail("PBKDF2 iteration count must be >= 1");
    if (derived_key_len == 0 || derived_key_len > 1024) return fail("PBKDF2 derived key length must be 1..1024");
    std::vector<std::uint8_t> out(derived_key_len);
    const int rc = mbedtls_pkcs5_pbkdf2_hmac_ext(MBEDTLS_MD_SHA256, password.data(), password.size(), salt.data(),
                                                 salt.size(), static_cast<unsigned int>(iterations),
                                                 static_cast<std::uint32_t>(derived_key_len), out.data());
    if (rc != 0) return fail(mbed_error("mbedtls_pkcs5_pbkdf2_hmac_ext", rc));
    return out;
}

// ========================================================================================================
// Fixed-point decimal
// ========================================================================================================
tl::expected<std::int64_t, std::string> parse_decimal_e4(std::string_view text) {
    if (text.empty()) return fail("empty decimal string");
    std::size_t i = 0;
    bool negative = false;
    if (text[0] == '-' || text[0] == '+') {
        negative = text[0] == '-';
        i = 1;
    }
    const std::size_t int_begin = i;
    while (i < text.size() && is_digit(text[i])) ++i;
    const std::string_view int_digits = text.substr(int_begin, i - int_begin);
    if (int_digits.empty()) return fail(cat("decimal '", text, "': missing integer digits"));
    std::string_view frac_digits;
    if (i < text.size()) {
        if (text[i] != '.') return fail(cat("decimal '", text, "': unexpected character '", text[i], "'"));
        ++i;
        const std::size_t frac_begin = i;
        while (i < text.size() && is_digit(text[i])) ++i;
        if (i != text.size()) return fail(cat("decimal '", text, "': unexpected character '", text[i], "'"));
        frac_digits = text.substr(frac_begin, i - frac_begin);
        if (frac_digits.empty()) return fail(cat("decimal '", text, "': missing fractional digits"));
    }
    for (std::size_t k = 4; k < frac_digits.size(); ++k) {
        if (frac_digits[k] != '0') return fail(cat("decimal '", text, "': more than 4 significant fractional digits"));
    }
    constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
    std::int64_t int_part = 0;
    for (const char c : int_digits) {
        const int d = c - '0';
        if (int_part > (kMax - d) / 10) return fail(cat("decimal '", text, "': overflow"));
        int_part = int_part * 10 + d;
    }
    if (int_part > kMax / kDecimalScale) return fail(cat("decimal '", text, "': overflow"));
    std::int64_t frac_part = 0;
    for (std::size_t k = 0; k < 4; ++k) {
        frac_part = frac_part * 10 + (k < frac_digits.size() ? frac_digits[k] - '0' : 0);
    }
    std::int64_t value = int_part * kDecimalScale;
    if (value > kMax - frac_part) return fail(cat("decimal '", text, "': overflow"));
    value += frac_part;
    return negative ? -value : value;
}

std::string format_decimal_e4(std::int64_t value_e4) {
    const bool negative = value_e4 < 0;
    const std::uint64_t magnitude =
        negative ? (~static_cast<std::uint64_t>(value_e4) + 1U) : static_cast<std::uint64_t>(value_e4);
    const std::uint64_t scale = static_cast<std::uint64_t>(kDecimalScale);
    std::string out = negative ? "-" : "";
    out += std::to_string(magnitude / scale);
    const std::uint64_t frac = magnitude % scale;
    if (frac != 0) {
        std::string f = std::to_string(frac);
        f.insert(0, 4 - f.size(), '0');
        while (!f.empty() && f.back() == '0') f.pop_back();
        out += '.';
        out += f;
    }
    return out;
}

bool json_contains_float(const nlohmann::json& j) {
    if (j.is_number_float()) return true;
    if (j.is_structured()) {
        for (const auto& element : j) {
            if (json_contains_float(element)) return true;
        }
    }
    return false;
}

// ========================================================================================================
// llhttp
// ========================================================================================================
tl::expected<std::vector<HttpRequest>, std::string> parse_http_requests(std::string_view raw, std::size_t chunk_size) {
    llhttp_settings_t settings;
    llhttp_settings_init(&settings);
    settings.on_message_begin = &on_message_begin;
    settings.on_method = &on_method;
    settings.on_url = &on_url;
    settings.on_header_field = &on_header_field;
    settings.on_header_value = &on_header_value;
    settings.on_header_value_complete = &on_header_value_complete;
    settings.on_headers_complete = &on_headers_complete;
    settings.on_body = &on_body;
    settings.on_message_complete = &on_message_complete;

    ParseCtx ctx;
    llhttp_t parser;
    llhttp_init(&parser, HTTP_REQUEST, &settings);
    parser.data = &ctx;

    const std::size_t step = chunk_size == 0 ? std::max<std::size_t>(raw.size(), 1) : chunk_size;
    for (std::size_t off = 0; off < raw.size(); off += step) {
        const std::string_view piece = raw.substr(off, step);
        const llhttp_errno_t err = llhttp_execute(&parser, piece.data(), piece.size());
        if (err != HPE_OK) {
            const char* reason = llhttp_get_error_reason(&parser);
            return fail(cat(llhttp_errno_name(err), ": ", reason != nullptr ? reason : "?"));
        }
    }
    const llhttp_errno_t fin = llhttp_finish(&parser);
    if (fin != HPE_OK) {
        const char* reason = llhttp_get_error_reason(&parser);
        return fail(cat("incomplete request at EOF: ", llhttp_errno_name(fin), ": ", reason != nullptr ? reason : "?"));
    }
    return std::move(ctx.done);
}

namespace {
struct HmacVector {
    const char* name;
    std::string key;
    std::string data;
    const char* mac_hex;
};
struct PbkdfVector {
    const char* name;
    std::string password;
    std::string salt;
    std::uint32_t iterations;
    std::size_t length;
    const char* dk_hex;
};

std::vector<HmacVector> hmac_vectors() {
    return {
        {"rfc4231-1", std::string(20, '\x0b'), "Hi There",
         "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7"},
        {"rfc4231-2", "Jefe", "what do ya want for nothing?",
         "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"},
        {"rfc4231-3", std::string(20, '\xaa'), std::string(50, '\xdd'),
         "773ea91e36800e46854db8ebd09181a72959098b3ef8c122d9635514ced565fe"},
        {"rfc4231-6", std::string(131, '\xaa'), "Test Using Larger Than Block-Size Key - Hash Key First",
         "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54"},
        {"rfc4231-7", std::string(131, '\xaa'),
         "This is a test using a larger than block-size key and a larger than block-size data. The key needs to "
         "be hashed before being used by the HMAC algorithm.",
         "9b09ffa71b942fcb27635fbcd5b0e944bfdc63644f0713938a7f51535c3a35e2"},
    };
}

std::vector<PbkdfVector> pbkdf2_vectors() {
    return {
        {"password/salt/1", "password", "salt", 1, 32,
         "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b"},
        {"password/salt/2", "password", "salt", 2, 32,
         "ae4d0c95af6b46d32d0adff928f06dd02a303f8ef3c251dfd6e2d85a95474c43"},
        {"password/salt/4096", "password", "salt", 4096, 32,
         "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a"},
        {"long/4096/40", "passwordPASSWORDpassword", "saltSALTsaltSALTsaltSALTsaltSALTsalt", 4096, 40,
         "348c89dbcbd32b2f32d814b8116e84cf2b17347ebc1800181c4e2a1fb8dd53e1c635518c7dac47e9"},
        {"rfc7914-1", "passwd", "salt", 1, 64,
         "55ac046e56e3089fec1691c22544b605f94185216dde0465e68b9d57c20dacbc49ca9cccf179b645991664b39d77ef317c71b845b1e30bd509112041d3a19783"},
        {"rfc7914-2", "Password", "NaCl", 80000, 64,
         "4ddcd8f60b98be21830cee5ef22701f9641a4418d04c0414aeff08876b34ab56a1d425a1225833549adb841b51c9b3176a272bdebba1d078478f62b397f33c8d"},
    };
}
}  // namespace

Status check_sha256_hmac() {
    auto abc = sha256(as_bytes("abc"));
    if (!abc) return fail(abc.error());
    if (to_hex(*abc) != "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") {
        return fail("SHA-256('abc') mismatch: " + to_hex(*abc));
    }
    int count = 0;
    for (const auto& v : hmac_vectors()) {
        auto mac = hmac_sha256(as_bytes(v.key), as_bytes(v.data));
        if (!mac) return fail(mac.error());
        auto expected = from_hex(v.mac_hex);
        if (!expected) return fail(expected.error());
        if (!constant_time_equal(*mac, *expected)) return fail(cat("HMAC-SHA256 ", v.name, " mismatch: ", to_hex(*mac)));
        auto chunked = hmac_sha256_chunked(as_bytes(v.key), as_bytes(v.data), 7);
        if (!chunked) return fail(chunked.error());
        if (*chunked != *mac) return fail(cat("HMAC-SHA256 ", v.name, " incremental != one-shot"));
        ++count;
    }
    // Negative control: a single flipped key bit must change the MAC.
    std::string key = "Jefe";
    key[0] = static_cast<char>(key[0] ^ 0x01);
    auto tampered = hmac_sha256(as_bytes(key), as_bytes("what do ya want for nothing?"));
    if (!tampered) return fail(tampered.error());
    if (to_hex(*tampered) == "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843") {
        return fail("HMAC unchanged after key bit flip");
    }
    return cat("SHA-256 FIPS 180-2 'abc' ok; HMAC-SHA256 RFC 4231 vectors ", count, "/", count,
               " (one-shot == incremental, ct-compare); tamper detected");
}

Status check_pbkdf2() {
    int count = 0;
    for (const auto& v : pbkdf2_vectors()) {
        auto dk = pbkdf2_sha256(as_bytes(v.password), as_bytes(v.salt), v.iterations, v.length);
        if (!dk) return fail(dk.error());
        if (to_hex(*dk) != v.dk_hex) return fail(cat("PBKDF2-HMAC-SHA256 ", v.name, " mismatch: ", to_hex(*dk)));
        ++count;
    }
    if (pbkdf2_sha256(as_bytes("p"), as_bytes("s"), 0, 32)) return fail("PBKDF2 accepted 0 iterations");
    return cat("PBKDF2-HMAC-SHA256 vectors ", count, "/", count, " (incl. RFC 7914 c=80000 dkLen=64)");
}

Status check_asio_strand_timer() {
    asio::io_context io;
    auto strand = asio::make_strand(io);
    constexpr int kHandlers = 2000;
    constexpr int kThreads = 4;
    std::atomic<int> in_flight{0};
    std::atomic<int> max_in_flight{0};
    std::atomic<int> plain_posts{0};
    std::vector<int> order;  // touched only from inside the strand
    order.reserve(kHandlers);

    for (int i = 0; i < kHandlers; ++i) {
        asio::post(strand, [&, i] {
            const int now = in_flight.fetch_add(1) + 1;
            int prev = max_in_flight.load();
            while (now > prev && !max_in_flight.compare_exchange_weak(prev, now)) {
            }
            order.push_back(i);
            in_flight.fetch_sub(1);
        });
        asio::post(io, [&plain_posts] { plain_posts.fetch_add(1); });
    }

    const auto t0 = Clock::now();
    Clock::time_point fired{};
    std::error_code timer_ec = asio::error::would_block;  // sentinel: handler never ran
    asio::steady_timer timer(io);
    timer.expires_after(std::chrono::milliseconds(25));
    timer.async_wait(asio::bind_executor(strand, [&](const std::error_code& ec) {
        timer_ec = ec;
        fired = Clock::now();
    }));

    std::error_code cancelled_ec;
    bool cancelled_ran = false;
    asio::steady_timer long_timer(io);
    long_timer.expires_after(std::chrono::hours(1));
    long_timer.async_wait([&](const std::error_code& ec) {
        cancelled_ec = ec;
        cancelled_ran = true;
    });
    asio::post(io, [&long_timer] { long_timer.cancel(); });

    std::vector<std::thread> pool;
    pool.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) pool.emplace_back([&io] { io.run(); });
    for (auto& th : pool) th.join();

    if (max_in_flight.load() != 1) return fail(cat("strand ran handlers concurrently (max in flight ", max_in_flight.load(), ")"));
    if (static_cast<int>(order.size()) != kHandlers) return fail(cat("strand ran ", order.size(), "/", kHandlers, " handlers"));
    for (int i = 0; i < kHandlers; ++i) {
        if (order[static_cast<std::size_t>(i)] != i) return fail(cat("strand FIFO order broken at index ", i));
    }
    if (plain_posts.load() != kHandlers) return fail("not every io_context post ran");
    if (timer_ec) return fail(cat("steady_timer completed with error: ", timer_ec.message()));
    const auto waited_us = std::chrono::duration_cast<std::chrono::microseconds>(fired - t0).count();
    if (waited_us < 25'000) return fail(cat("steady_timer fired early after ", waited_us, " us"));
    if (!cancelled_ran || cancelled_ec != asio::error::operation_aborted) {
        return fail("cancelled steady_timer did not complete with operation_aborted");
    }
    return cat("io_context x", kThreads, " threads; strand ", kHandlers,
               " handlers serialized (max in-flight 1) FIFO; steady_timer 25ms fired after ", format_us(waited_us),
               "; cancel -> operation_aborted");
}

Status check_llhttp() {
    constexpr std::string_view kRequest =
        "GET /api/v1/grid/status?symbol=2330.TW&verbose=1 HTTP/1.1\r\n"
        "Host: 127.0.0.1:8080\r\n"
        "User-Agent: GridTrader-M0/0.0.1\r\n"
        "Accept: application/json\r\n"
        "Accept-Encoding: gzip, deflate\r\n"
        "Connection: keep-alive\r\n"
        "X-Request-Id: 9f1c2d3e\r\n"
        "\r\n";
    auto whole = parse_http_requests(kRequest);
    if (!whole) return fail(whole.error());
    if (whole->size() != 1) return fail(cat("expected 1 request, parsed ", whole->size()));
    const HttpRequest& r = whole->front();
    if (r.method != "GET" || r.url != "/api/v1/grid/status?symbol=2330.TW&verbose=1") return fail("method/url mismatch");
    if (r.headers.size() != 6 || r.headers[0].first != "Host" || r.headers[0].second != "127.0.0.1:8080") {
        return fail("header parsing mismatch");
    }
    if (!r.keep_alive || r.http_major != 1 || r.http_minor != 1) return fail("HTTP/1.1 keep-alive not detected");
    auto bytewise = parse_http_requests(kRequest, 1);
    if (!bytewise || bytewise->size() != 1 || bytewise->front().headers != r.headers || bytewise->front().url != r.url) {
        return fail("byte-by-byte parse differs from single-buffer parse");
    }
    auto smuggle = parse_http_requests(
        "POST /x HTTP/1.1\r\nHost: a\r\nContent-Length: 4\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n");
    if (smuggle) return fail("Content-Length + Transfer-Encoding request was accepted (smuggling vector)");
    return cat("GET parsed (", r.headers.size(), " headers, keep-alive), 1-byte fragmentation identical, CL+TE rejected (",
               smuggle.error().substr(0, smuggle.error().find(':')), ")");
}

Status check_json() {
    constexpr std::string_view kLine =
        R"({"jsonrpc":"2.0","id":7,"method":"order.place","params":{"session_id":"ab12","code":"2330",)"
        R"("action":"Buy","price":"612.50","quantity":2,"recv_ns":1733472000123456789}})";
    const auto j = nlohmann::json::parse(kLine, nullptr, false);
    if (j.is_discarded()) return fail("valid NDJSON-RPC line rejected");
    if (j.at("jsonrpc").get<std::string>() != "2.0" || j.at("id").get<std::int64_t>() != 7 ||
        j.at("method").get<std::string>() != "order.place") {
        return fail("JSON-RPC envelope mismatch");
    }
    const auto& params = j.at("params");
    if (!params.at("price").is_string()) return fail("decimal price must stay a JSON string");
    auto price = parse_decimal_e4(params.at("price").get<std::string>());
    if (!price || *price != 6'125'000) return fail("price '612.50' did not parse to 6125000 e-4");
    if (params.at("recv_ns").get<std::uint64_t>() != 1733472000123456789ULL) return fail("ns timestamp not exact");
    const auto big = nlohmann::json::parse("9007199254740993");
    if (!big.is_number_integer() || big.get<std::int64_t>() != 9007199254740993LL) return fail("2^53+1 lost precision");
    if (json_contains_float(j)) return fail("float detector false positive");
    if (!json_contains_float(nlohmann::json::parse(R"({"a":[1,{"p":612.5}]})"))) return fail("float detector missed 612.5");

    const nlohmann::json response = {{"jsonrpc", "2.0"},
                                     {"id", 7},
                                     {"result", {{"order_id", "A1"}, {"status", "PendingSubmit"}}}};
    const std::string dumped = response.dump();
    if (dumped != R"({"id":7,"jsonrpc":"2.0","result":{"order_id":"A1","status":"PendingSubmit"}})") {
        return fail("unexpected serialization: " + dumped);
    }
    const nlohmann::json name = {{"name", "\xe5\x8f\xb0\xe7\xa9\x8d\xe9\x9b\xbb"}};  // UTF-8 for TSMC's name
    const std::string ascii = name.dump(-1, ' ', true);
    // Plain literal with escaped backslashes: MSVC rewrites \uXXXX even inside raw string literals.
    if (ascii != "{\"name\":\"\\u53f0\\u7a4d\\u96fb\"}" || nlohmann::json::parse(ascii) != name) {
        return fail("UTF-8 <-> \\u escape round trip failed: " + ascii);
    }
    if (!nlohmann::json::parse(R"({"a":)", nullptr, false).is_discarded()) return fail("truncated JSON accepted");
    return std::string("NDJSON-RPC envelope ok; decimal-as-string 612.50 -> 6125000e-4; uint64 ns + 2^53+1 exact; "
                       "float detector ok; sorted dump ok; UTF-8/\\u round trip ok; truncated line rejected");
}

Status check_expected() {
    auto on_tick = [](std::int64_t v) -> tl::expected<std::int64_t, std::string> {
        if (v % 500 != 0) return tl::make_unexpected(std::string("price not on 0.05 tick"));
        return v;
    };
    auto chained = parse_decimal_e4("612.50").and_then(on_tick).map([](std::int64_t v) { return format_decimal_e4(v); });
    if (!chained || *chained != "612.5") return fail("and_then/map chain failed");
    auto off_tick = parse_decimal_e4("612.51").and_then(on_tick);
    if (off_tick || off_tick.error() != "price not on 0.05 tick") return fail("and_then did not propagate the error");
    auto rejected = parse_decimal_e4("1e3").map([](std::int64_t v) { return v * 2; });
    if (rejected) return fail("exponent notation accepted");
    auto recovered = parse_decimal_e4("abc").or_else(
        [](const std::string&) -> tl::expected<std::int64_t, std::string> { return 0; });
    if (!recovered || *recovered != 0) return fail("or_else recovery failed");
    auto mapped = parse_decimal_e4("").map_error([](const std::string& e) { return e.size(); });
    if (mapped || mapped.error() == 0) return fail("map_error failed");
    const tl::expected<void, std::string> unit{};
    if (!unit) return fail("expected<void> default must hold a value");
    return std::string("and_then/map/or_else/map_error/expected<void> ok; '612.50' -> 6125000 -> '612.5'");
}

Status check_zlib() {
    constexpr std::string_view kCheck = "123456789";
    const uLong crc = crc32(0L, reinterpret_cast<const Bytef*>(kCheck.data()), static_cast<uInt>(kCheck.size()));
    if (crc != 0xCBF43926UL) return fail("crc32('123456789') != 0xCBF43926");
    constexpr std::string_view kWiki = "Wikipedia";
    const uLong adler = adler32(adler32(0L, Z_NULL, 0), reinterpret_cast<const Bytef*>(kWiki.data()),
                                static_cast<uInt>(kWiki.size()));
    if (adler != 0x11E60398UL) return fail("adler32('Wikipedia') != 0x11E60398");

    std::string input;
    for (int i = 0; i < 200; ++i) {
        input += cat(R"({"jsonrpc":"2.0","method":"evt.tick","params":{"code":"2330","close":"612.5","volume":)", i, "}}\n");
    }
    z_stream zs{};
    if (deflateInit2(&zs, Z_BEST_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) return fail("deflateInit2");
    std::vector<Bytef> gz(deflateBound(&zs, static_cast<uLong>(input.size())));
    zs.next_in = reinterpret_cast<Bytef*>(input.data());
    zs.avail_in = static_cast<uInt>(input.size());
    zs.next_out = gz.data();
    zs.avail_out = static_cast<uInt>(gz.size());
    const int def_rc = deflate(&zs, Z_FINISH);
    const std::size_t gz_size = static_cast<std::size_t>(zs.total_out);
    deflateEnd(&zs);
    if (def_rc != Z_STREAM_END) return fail("gzip deflate did not finish");

    z_stream inf{};
    if (inflateInit2(&inf, 15 + 32) != Z_OK) return fail("inflateInit2");
    std::string output(input.size(), '\0');
    inf.next_in = gz.data();
    inf.avail_in = static_cast<uInt>(gz_size);
    inf.next_out = reinterpret_cast<Bytef*>(output.data());
    inf.avail_out = static_cast<uInt>(output.size());
    const int inf_rc = inflate(&inf, Z_FINISH);
    const std::size_t out_size = static_cast<std::size_t>(inf.total_out);
    inflateEnd(&inf);
    if (inf_rc != Z_STREAM_END || out_size != input.size() || output != input) return fail("gzip round trip mismatch");
    if (gz_size * 5 > input.size()) return fail("gzip compression ratio implausibly low");
    return cat("zlib ", zlibVersion(), ": crc32/adler32 vectors ok; gzip ", input.size(), " -> ", gz_size,
               " bytes -> round trip exact");
}

Status check_curl_build() {
    const curl_version_info_data* info = curl_version_info(CURLVERSION_NOW);
    if (info == nullptr) return fail("curl_version_info returned null");
    const std::string ssl = info->ssl_version != nullptr ? info->ssl_version : "";
    if (ssl.find("mbedTLS") == std::string::npos) return fail("libcurl TLS backend is not mbedTLS: '" + ssl + "'");
    if ((info->features & CURL_VERSION_SSL) == 0) return fail("libcurl built without SSL");
    if ((info->features & CURL_VERSION_LIBZ) == 0 || info->libz_version == nullptr) return fail("libcurl built without zlib");
    if (std::string_view(info->libz_version) != zlibVersion()) return fail("libcurl zlib is not the vendored gt_zlib");
    if (std::string_view(info->version) != LIBCURL_VERSION) return fail("libcurl header/library version mismatch");
    std::vector<std::string> protocols;
    for (const char* const* p = info->protocols; p != nullptr && *p != nullptr; ++p) protocols.emplace_back(*p);
    std::sort(protocols.begin(), protocols.end());
    if (protocols != std::vector<std::string>{"http", "https"}) {
        std::string list;
        for (const auto& p : protocols) list += p + " ";
        return fail("libcurl protocols are not HTTP-only: " + list);
    }
    if ((info->features & CURL_VERSION_HTTP2) != 0) return fail("unexpected HTTP/2 (nghttp2 is not vendored)");
    std::string list;
    for (const auto& p : protocols) list += (list.empty() ? "" : ",") + p;
    return cat("libcurl ", info->version, " ", ssl, " zlib/", info->libz_version, " protocols=", list,
               (info->features & CURL_VERSION_ASYNCHDNS) != 0 ? " async-dns" : "",
               (info->features & CURL_VERSION_THREADSAFE) != 0 ? " threadsafe-init" : "");
}

std::vector<CheckResult> run_self_test(const SelfTestOptions& options) {
    const std::vector<std::pair<std::string, std::function<Status()>>> checks = {
        {"sqlite_wal", [&options] { return check_sqlite_wal(options.work_dir); }},
        {"sha256_hmac", [] { return check_sha256_hmac(); }},
        {"pbkdf2_sha256", [] { return check_pbkdf2(); }},
        {"asio_strand_timer", [] { return check_asio_strand_timer(); }},
        {"llhttp_parse", [] { return check_llhttp(); }},
        {"nlohmann_json", [] { return check_json(); }},
        {"tl_expected", [] { return check_expected(); }},
        {"zlib", [] { return check_zlib(); }},
        {"curl_build", [] { return check_curl_build(); }},
    };
    std::vector<CheckResult> results;
    results.reserve(checks.size());
    for (const auto& [name, fn] : checks) {
        const auto t0 = Clock::now();
        Status status = fail("not run");
        try {
            status = fn();
        } catch (const std::exception& e) {
            status = fail(cat("exception: ", e.what()));
        }
        const std::int64_t us = micros_since(t0);
        results.push_back(CheckResult{name, status.has_value(), status ? *status : status.error(), us});
    }
    return results;
}

}  // namespace gt::m0
