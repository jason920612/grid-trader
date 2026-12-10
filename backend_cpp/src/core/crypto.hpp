// GridTrader route C - cryptography on the vendored Mbed TLS 3.6.8, byte-compatible with the Python backend:
//
//   PIN hash        "pbkdf2_sha256$<salt hex(16 B)>$<dk hex(32 B)>", PBKDF2-HMAC-SHA256, 120'000 iterations
//                   (backend/main.py _hash_pin / _verify_pin_value)
//   session token   "{exp}.{nonce}.{hex(HMAC-SHA256(key, "{binding}|{exp}.{nonce}"))}", 30-day TTL, bound to the
//                   current PIN hash so a PIN change revokes every session (_issue/_verify_device_session)
//   secrets file    base64("v1" || nonce(16) || tag(32) || ct), ct = pt XOR HMAC-SHA256-CTR(enc_key, nonce||ctr64be),
//                   tag = HMAC-SHA256(mac_key, "v1"||nonce||ct), enc/mac keys = HMAC(master, "gridtrader-secrets-
//                   {enc,mac}-v1"); master = SHA-256(GRIDTRADER_MASTER_KEY) or urlsafe-b64 .gridtrader_secret.key
//                   (backend/secrets_store.py:127-167, 198-212)
//
// Secrets are never logged; comparisons of MACs / hashes are constant time.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <tl/expected.hpp>

namespace gt::core::crypto {

using Bytes = std::vector<std::uint8_t>;
using Digest = std::array<std::uint8_t, 32>;
using ByteView = std::span<const std::uint8_t>;

ByteView bytes_of(std::string_view s) noexcept;

// Secret hygiene (red-team P2-3): mbedtls_platform_zeroize (never optimised away).  Containers are wiped over
// their current size; a std::string's SSO / spare capacity is best effort.
void secure_zero(void* data, std::size_t size) noexcept;
template <class C>
void secure_zero(C& c) noexcept {
    if (!c.empty()) secure_zero(static_cast<void*>(c.data()), c.size() * sizeof(*c.data()));
}
// RAII guard: wipes the referenced buffer when the scope ends, on every path (return or exception).
template <class C>
class WipeOnExit {
public:
    explicit WipeOnExit(C& c) noexcept : c_(c) {}
    ~WipeOnExit() { secure_zero(c_); }
    WipeOnExit(const WipeOnExit&) = delete;
    WipeOnExit& operator=(const WipeOnExit&) = delete;

private:
    C& c_;
};

Digest sha256(ByteView data);
// SHA-1: ONLY for the RFC 6455 Sec-WebSocket-Accept handshake value (not a security primitive there).
std::array<std::uint8_t, 20> sha1_for_websocket(ByteView data);
Digest hmac_sha256(ByteView key, ByteView message);
bool ct_equal(ByteView a, ByteView b) noexcept;  // constant time; different lengths compare unequal
// Cryptographically secure random bytes (Mbed TLS CTR_DRBG seeded from the OS entropy source).  Throws
// std::runtime_error if the RNG cannot be seeded.
Bytes random_bytes(std::size_t n);
Bytes pbkdf2_sha256(ByteView password, ByteView salt, std::uint32_t iterations, std::size_t length);

std::string hex_encode(ByteView data);                                   // lowercase
tl::expected<Bytes, std::string> hex_decode(std::string_view hex);       // strict, case-insensitive
std::string base64_encode(ByteView data);                                // RFC 4648 with '=' padding
tl::expected<Bytes, std::string> base64_decode(std::string_view text);   // strict, padding required
std::string urlsafe_base64_encode(ByteView data, bool pad = true);      // '-' '_' alphabet
tl::expected<Bytes, std::string> urlsafe_base64_decode(std::string_view text);  // padding optional

// ---------------------------------------------------------------------------------------------- PIN hash
inline constexpr std::uint32_t kPinIterations = 120'000;
inline constexpr std::string_view kPinHashPrefix = "pbkdf2_sha256$";
std::string hash_pin(std::string_view pin);                               // random 16-byte salt
std::string hash_pin_with_salt(std::string_view pin, ByteView salt);
// _verify_pin_value semantics: candidate and stored values are str.strip()ped; a pbkdf2 hash is checked in constant
// time; else a legacy plaintext PIN is compared in constant time; with neither configured the PIN is disabled
// (true).  Hardening vs Python (fail CLOSED where Python falls through to the legacy / "no PIN" branch and may
// accept anything): ANY non-empty stored hash that is not a well-formed "pbkdf2_sha256$<salt>$<dk>" — an unknown
// scheme prefix (red-team P2-2) or a malformed pbkdf2 value — rejects every candidate.
bool verify_pin(std::string_view stored_hash, std::string_view legacy_pin, std::string_view candidate);

// ---------------------------------------------------------------------------------------------- session token
inline constexpr std::int64_t kSessionTtlSeconds = 30LL * 86'400;
// (access_pin_hash or access_pin or "").strip()
std::string session_binding(std::string_view access_pin_hash, std::string_view access_pin);
std::optional<std::string> issue_session_token(ByteView signing_key, std::string_view binding, std::int64_t now_s,
                                               ByteView nonce_bytes);
std::optional<std::string> issue_session_token(ByteView signing_key, std::string_view binding, std::int64_t now_s);
bool verify_session_token(ByteView signing_key, std::string_view binding, std::string_view token, std::int64_t now_s);

// ---------------------------------------------------------------------------------------------- secrets file
struct SubKeys {
    Digest enc;
    Digest mac;
};
SubKeys derive_subkeys(ByteView master_key);
Bytes keystream(ByteView enc_key, ByteView nonce, std::size_t length);
// Production overloads: a fresh 16-byte CSPRNG nonce per call (red-team P2-3: a nonce can never be reused).
Bytes encrypt_secrets_blob(ByteView master_key, ByteView plaintext);
std::string encode_secrets_file(ByteView master_key, ByteView plaintext);
// Deterministic overloads for golden vectors / tests ONLY (the caller owns nonce uniqueness).
Bytes encrypt_secrets_blob(ByteView master_key, ByteView plaintext, ByteView nonce16);
std::string encode_secrets_file(ByteView master_key, ByteView plaintext, ByteView nonce16);
tl::expected<Bytes, std::string> decrypt_secrets_blob(ByteView master_key, ByteView blob);
tl::expected<Bytes, std::string> decode_secrets_file(ByteView master_key, std::string_view file_text);
// Verify the envelope framing and HMAC-SHA256 tag WITHOUT deriving enc_key or decrypting any secret plaintext.
bool verify_secrets_file_mac(ByteView master_key, std::string_view file_text);
// GRIDTRADER_MASTER_KEY: stripped; empty / absent -> nullopt; else SHA-256(utf8).
std::optional<Digest> master_key_from_env(std::optional<std::string_view> env_value);
// .gridtrader_secret.key text: stripped urlsafe base64 of exactly 32 bytes.
tl::expected<Bytes, std::string> master_key_from_key_file(std::string_view file_text);

}  // namespace gt::core::crypto
