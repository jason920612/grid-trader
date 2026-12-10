// GridTrader route C - crypto primitives and encodings on Mbed TLS 3.6.8 (see crypto.hpp).
#include "core/crypto.hpp"

#include <algorithm>
#include <memory>
#include <mutex>
#include <stdexcept>

extern "C" {
#include <mbedtls/constant_time.h>  // this public header lacks its own extern "C" guard
}
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/md.h>
#include <mbedtls/pkcs5.h>
#include <mbedtls/platform_util.h>

namespace gt::core::crypto {
namespace {

constexpr std::string_view kStdAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
constexpr std::string_view kUrlAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

void check_rc(int rc, const char* what) {
    if (rc != 0) throw std::runtime_error(std::string(what) + " failed (mbedtls error " + std::to_string(rc) + ")");
}

const mbedtls_md_info_t* sha256_info() {
    const mbedtls_md_info_t* info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (info == nullptr) throw std::runtime_error("SHA-256 not available in this Mbed TLS build");
    return info;
}

int b64_value(char c, std::string_view alphabet) noexcept {
    const auto pos = alphabet.find(c);
    return pos == std::string_view::npos ? -1 : static_cast<int>(pos);
}

std::string b64_encode(ByteView data, std::string_view alphabet, bool pad) {
    std::string out;
    out.reserve((data.size() + 2) / 3 * 4);
    std::size_t i = 0;
    for (; i + 3 <= data.size(); i += 3) {
        const std::uint32_t v = (std::uint32_t{data[i]} << 16) | (std::uint32_t{data[i + 1]} << 8) | data[i + 2];
        for (int s = 18; s >= 0; s -= 6) out.push_back(alphabet[(v >> s) & 0x3FU]);
    }
    const std::size_t rest = data.size() - i;
    if (rest != 0) {
        std::uint32_t v = std::uint32_t{data[i]} << 16;
        if (rest == 2) v |= std::uint32_t{data[i + 1]} << 8;
        out.push_back(alphabet[(v >> 18) & 0x3FU]);
        out.push_back(alphabet[(v >> 12) & 0x3FU]);
        if (rest == 2) out.push_back(alphabet[(v >> 6) & 0x3FU]);
        if (pad) out.append(rest == 1 ? "==" : "=");
    }
    return out;
}

tl::expected<Bytes, std::string> b64_decode(std::string_view text, std::string_view alphabet, bool padding_required) {
    std::size_t pad = 0;
    while (!text.empty() && text.back() == '=' && pad < 2) {
        text.remove_suffix(1);
        ++pad;
    }
    const std::size_t total = text.size() + pad;
    if (padding_required ? (total % 4 != 0) : (pad != 0 && total % 4 != 0)) {
        return tl::make_unexpected(std::string("base64: incorrect padding"));
    }
    if (text.size() % 4 == 1) return tl::make_unexpected(std::string("base64: truncated input"));
    Bytes out;
    out.reserve(text.size() * 3 / 4);
    std::uint32_t acc = 0;
    int bits = 0;
    for (const char c : text) {
        const int v = b64_value(c, alphabet);
        if (v < 0) return tl::make_unexpected(std::string("base64: invalid character"));
        acc = (acc << 6) | static_cast<std::uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<std::uint8_t>((acc >> bits) & 0xFFU));
        }
    }
    // Like Python's binascii, non-zero leftover bits of the final quantum are ignored.
    return out;
}

struct Rng {
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context drbg;
    std::mutex mutex;
    Rng() {
        mbedtls_entropy_init(&entropy);
        mbedtls_ctr_drbg_init(&drbg);
        static constexpr unsigned char kPers[] = "gridtrader-core-rng";
        const int rc = mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &entropy, kPers, sizeof(kPers) - 1);
        if (rc != 0) {
            mbedtls_ctr_drbg_free(&drbg);
            mbedtls_entropy_free(&entropy);
            check_rc(rc, "mbedtls_ctr_drbg_seed");
        }
    }
    ~Rng() {
        mbedtls_ctr_drbg_free(&drbg);
        mbedtls_entropy_free(&entropy);
    }
    Rng(const Rng&) = delete;
    Rng& operator=(const Rng&) = delete;
};

Rng& rng() {
    static Rng instance;  // thread-safe initialisation; use is serialised by Rng::mutex
    return instance;
}

}  // namespace

ByteView bytes_of(std::string_view s) noexcept { return {reinterpret_cast<const std::uint8_t*>(s.data()), s.size()}; }

void secure_zero(void* data, std::size_t size) noexcept {
    if (data != nullptr && size != 0) mbedtls_platform_zeroize(data, size);
}

Digest sha256(ByteView data) {
    Digest out{};
    check_rc(mbedtls_md(sha256_info(), data.data(), data.size(), out.data()), "SHA-256");
    return out;
}

std::array<std::uint8_t, 20> sha1_for_websocket(ByteView data) {
    const mbedtls_md_info_t* info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA1);
    if (info == nullptr) throw std::runtime_error("SHA-1 not available in this Mbed TLS build");
    std::array<std::uint8_t, 20> out{};
    check_rc(mbedtls_md(info, data.data(), data.size(), out.data()), "SHA-1");
    return out;
}

Digest hmac_sha256(ByteView key, ByteView message) {
    Digest out{};
    check_rc(mbedtls_md_hmac(sha256_info(), key.data(), key.size(), message.data(), message.size(), out.data()),
             "HMAC-SHA256");
    return out;
}

bool ct_equal(ByteView a, ByteView b) noexcept {
    if (a.size() != b.size()) return false;
    if (a.empty()) return true;
    return mbedtls_ct_memcmp(a.data(), b.data(), a.size()) == 0;
}

Bytes random_bytes(std::size_t n) {
    Bytes out(n);
    Rng& r = rng();
    const std::lock_guard<std::mutex> lock(r.mutex);
    std::size_t off = 0;
    while (off < n) {
        const std::size_t chunk = std::min<std::size_t>(n - off, MBEDTLS_CTR_DRBG_MAX_REQUEST);
        check_rc(mbedtls_ctr_drbg_random(&r.drbg, out.data() + off, chunk), "mbedtls_ctr_drbg_random");
        off += chunk;
    }
    return out;
}

Bytes pbkdf2_sha256(ByteView password, ByteView salt, std::uint32_t iterations, std::size_t length) {
    if (iterations == 0 || length == 0 || length > 1024) throw std::invalid_argument("pbkdf2_sha256: bad parameters");
    Bytes out(length);
    const int rc = mbedtls_pkcs5_pbkdf2_hmac_ext(MBEDTLS_MD_SHA256, password.data(), password.size(), salt.data(),
                                                 salt.size(), iterations, static_cast<std::uint32_t>(length), out.data());
    if (rc != 0) secure_zero(out);  // never leave a partial key behind
    check_rc(rc, "PBKDF2-HMAC-SHA256");
    return out;
}

std::string hex_encode(ByteView data) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out;
    out.reserve(data.size() * 2);
    for (const std::uint8_t b : data) {
        out.push_back(kDigits[(b >> 4) & 0x0F]);
        out.push_back(kDigits[b & 0x0F]);
    }
    return out;
}

tl::expected<Bytes, std::string> hex_decode(std::string_view hex) {
    if (hex.size() % 2 != 0) return tl::make_unexpected(std::string("hex: odd number of digits"));
    auto value = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    Bytes out;
    out.reserve(hex.size() / 2);
    for (std::size_t i = 0; i < hex.size(); i += 2) {
        const int hi = value(hex[i]);
        const int lo = value(hex[i + 1]);
        if (hi < 0 || lo < 0) return tl::make_unexpected(std::string("hex: invalid digit"));
        out.push_back(static_cast<std::uint8_t>((hi << 4) | lo));
    }
    return out;
}

std::string base64_encode(ByteView data) { return b64_encode(data, kStdAlphabet, true); }
tl::expected<Bytes, std::string> base64_decode(std::string_view text) { return b64_decode(text, kStdAlphabet, true); }
std::string urlsafe_base64_encode(ByteView data, bool pad) { return b64_encode(data, kUrlAlphabet, pad); }
tl::expected<Bytes, std::string> urlsafe_base64_decode(std::string_view text) {
    return b64_decode(text, kUrlAlphabet, false);
}

}  // namespace gt::core::crypto
