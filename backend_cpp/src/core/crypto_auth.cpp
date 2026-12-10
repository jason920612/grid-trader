// GridTrader route C - PIN hashes, device session tokens and the encrypted secrets file, byte-compatible with
// backend/main.py and backend/secrets_store.py (see crypto.hpp).
//
// Secret hygiene (red-team P2-3): every derived sub-key, keystream block, PBKDF2 output, hex digest of a PIN and
// HMAC input that embeds the PIN binding is wiped with mbedtls_platform_zeroize before its scope ends (RAII
// WipeOnExit, so exception paths are covered too).  Values RETURNED to the caller (a decrypted plaintext, a
// master key) are the caller's to wipe.
#include "core/crypto.hpp"
#include "core/text.hpp"

#include <charconv>
#include <initializer_list>
#include <stdexcept>

namespace gt::core::crypto {
namespace {

constexpr std::string_view kEnvelopeVersion = "v1";
constexpr std::size_t kNonceLen = 16;
constexpr std::size_t kTagLen = 32;

Bytes concat(std::initializer_list<ByteView> parts) {
    Bytes out;
    std::size_t n = 0;
    for (const auto p : parts) n += p.size();
    out.reserve(n);
    for (const auto p : parts) out.insert(out.end(), p.begin(), p.end());
    return out;
}

std::string session_signature(ByteView key, std::string_view binding, std::string_view payload) {
    std::string msg;  // embeds the PIN binding (the stored hash): wiped on exit
    WipeOnExit<std::string> wipe_msg(msg);
    msg.reserve(binding.size() + 1 + payload.size());
    msg.append(binding).append("|").append(payload);
    Digest mac = hmac_sha256(key, bytes_of(msg));
    WipeOnExit<Digest> wipe_mac(mac);
    return hex_encode(mac);
}

}  // namespace

// ---------------------------------------------------------------------------------------------- PIN hash
std::string hash_pin_with_salt(std::string_view pin, ByteView salt) {
    Bytes dk = pbkdf2_sha256(bytes_of(pin), salt, kPinIterations, 32);
    WipeOnExit<Bytes> wipe_dk(dk);
    std::string out(kPinHashPrefix);
    out += hex_encode(salt);
    out += '$';
    out += hex_encode(dk);
    return out;
}

std::string hash_pin(std::string_view pin) { return hash_pin_with_salt(pin, random_bytes(16)); }

bool verify_pin(std::string_view stored_hash, std::string_view legacy_pin, std::string_view candidate) {
    const std::string_view cand = text::py_strip(candidate);
    const std::string_view stored = text::py_strip(stored_hash);
    if (!stored.empty()) {
        // red-team P2-2: a configured hash with an unrecognised scheme prefix fails CLOSED (Python would fall
        // through to the legacy PIN or to "no PIN" and accept any candidate).
        if (stored.substr(0, kPinHashPrefix.size()) != kPinHashPrefix) return false;
        const std::string_view rest = stored.substr(kPinHashPrefix.size());
        const auto dollar = rest.find('$');
        if (dollar == std::string_view::npos || rest.find('$', dollar + 1) != std::string_view::npos) {
            return false;  // malformed pbkdf2 value: fail closed
        }
        const auto salt = hex_decode(rest.substr(0, dollar));
        if (!salt) return false;
        const std::string_view expected_hex = rest.substr(dollar + 1);
        Bytes dk = pbkdf2_sha256(bytes_of(cand), *salt, kPinIterations, 32);
        WipeOnExit<Bytes> wipe_dk(dk);
        std::string got_hex = hex_encode(dk);
        WipeOnExit<std::string> wipe_hex(got_hex);
        return ct_equal(bytes_of(got_hex), bytes_of(expected_hex));
    }
    const std::string_view legacy = text::py_strip(legacy_pin);
    if (!legacy.empty()) return ct_equal(bytes_of(cand), bytes_of(legacy));
    return true;  // no PIN configured
}

// ---------------------------------------------------------------------------------------------- session token
std::string session_binding(std::string_view access_pin_hash, std::string_view access_pin) {
    // Python: (settings.access_pin_hash or settings.access_pin or "").strip()  -- `or` tests emptiness BEFORE strip
    return std::string(text::py_strip(!access_pin_hash.empty() ? access_pin_hash : access_pin));
}

std::optional<std::string> issue_session_token(ByteView signing_key, std::string_view binding, std::int64_t now_s,
                                               ByteView nonce_bytes) {
    if (binding.empty()) return std::nullopt;
    const std::string payload =
        std::to_string(now_s + kSessionTtlSeconds) + "." + urlsafe_base64_encode(nonce_bytes, false);
    return payload + "." + session_signature(signing_key, binding, payload);
}

std::optional<std::string> issue_session_token(ByteView signing_key, std::string_view binding, std::int64_t now_s) {
    return issue_session_token(signing_key, binding, now_s, random_bytes(16));  // secrets.token_urlsafe(16)
}

bool verify_session_token(ByteView signing_key, std::string_view binding, std::string_view token, std::int64_t now_s) {
    const std::string_view tok = text::py_strip(token);
    if (tok.empty() || binding.empty()) return false;
    const auto d1 = tok.find('.');
    if (d1 == std::string_view::npos) return false;
    const auto d2 = tok.find('.', d1 + 1);
    if (d2 == std::string_view::npos || tok.find('.', d2 + 1) != std::string_view::npos) return false;
    const std::string_view exp_s = tok.substr(0, d1);
    const std::string_view nonce = tok.substr(d1 + 1, d2 - d1 - 1);
    const std::string_view sig = tok.substr(d2 + 1);
    if (nonce.empty() || sig.empty() || exp_s.empty()) return false;
    std::int64_t exp = 0;
    const char* first = exp_s.data();
    if (exp_s.front() == '+') ++first;  // Python int() accepts a leading '+'
    const auto [ptr, ec] = std::from_chars(first, exp_s.data() + exp_s.size(), exp);
    if (ec != std::errc() || ptr != exp_s.data() + exp_s.size() || first == exp_s.data() + exp_s.size()) return false;
    if (exp <= now_s || (now_s >= 0 && (exp - now_s) > (kSessionTtlSeconds + 60))) return false;
    const std::string payload = std::string(exp_s) + "." + std::string(nonce);
    const std::string expected = session_signature(signing_key, binding, payload);
    return ct_equal(bytes_of(sig), bytes_of(expected));
}

// ---------------------------------------------------------------------------------------------- secrets file
SubKeys derive_subkeys(ByteView master_key) {
    return SubKeys{hmac_sha256(master_key, bytes_of("gridtrader-secrets-enc-v1")),
                   hmac_sha256(master_key, bytes_of("gridtrader-secrets-mac-v1"))};
}

Bytes keystream(ByteView enc_key, ByteView nonce, std::size_t length) {
    Bytes out;
    out.reserve(length + 32);
    Bytes block_input(nonce.begin(), nonce.end());
    block_input.resize(nonce.size() + 8);
    for (std::uint64_t counter = 0; out.size() < length; ++counter) {
        for (std::size_t k = 0; k < 8; ++k) {
            block_input[nonce.size() + k] = static_cast<std::uint8_t>((counter >> (56 - 8 * k)) & 0xFFU);
        }
        Digest block = hmac_sha256(enc_key, block_input);
        WipeOnExit<Digest> wipe_block(block);
        out.insert(out.end(), block.begin(), block.end());
    }
    // Wipe the surplus of the last block before shrinking (resize() would leave it in the spare capacity).
    if (out.size() > length) secure_zero(out.data() + length, out.size() - length);
    out.resize(length);
    return out;
}

Bytes encrypt_secrets_blob(ByteView master_key, ByteView plaintext, ByteView nonce16) {
    if (nonce16.size() != kNonceLen) throw std::invalid_argument("secrets envelope nonce must be 16 bytes");
    SubKeys keys = derive_subkeys(master_key);
    WipeOnExit<Digest> wipe_enc(keys.enc);
    WipeOnExit<Digest> wipe_mac(keys.mac);
    Bytes ct = keystream(keys.enc, nonce16, plaintext.size());  // keystream, XORed in place into ciphertext below
    for (std::size_t i = 0; i < ct.size(); ++i) ct[i] = static_cast<std::uint8_t>(ct[i] ^ plaintext[i]);
    const Digest tag = hmac_sha256(keys.mac, concat({bytes_of(kEnvelopeVersion), nonce16, ct}));
    return concat({bytes_of(kEnvelopeVersion), nonce16, tag, ct});
}

Bytes encrypt_secrets_blob(ByteView master_key, ByteView plaintext) {
    const Bytes nonce = random_bytes(kNonceLen);
    return encrypt_secrets_blob(master_key, plaintext, nonce);
}

tl::expected<Bytes, std::string> decrypt_secrets_blob(ByteView master_key, ByteView blob) {
    if (blob.size() < 2 + kNonceLen + kTagLen || blob[0] != 'v' || blob[1] != '1') {
        return tl::make_unexpected(std::string("Invalid encrypted secrets envelope"));
    }
    SubKeys keys = derive_subkeys(master_key);
    WipeOnExit<Digest> wipe_enc(keys.enc);
    WipeOnExit<Digest> wipe_mac(keys.mac);
    const ByteView nonce = blob.subspan(2, kNonceLen);
    const ByteView tag = blob.subspan(2 + kNonceLen, kTagLen);
    const ByteView ct = blob.subspan(2 + kNonceLen + kTagLen);
    const Digest expected = hmac_sha256(keys.mac, concat({bytes_of(kEnvelopeVersion), nonce, ct}));
    if (!ct_equal(tag, expected)) return tl::make_unexpected(std::string("Secrets integrity check (HMAC) failed"));
    Bytes pt = keystream(keys.enc, nonce, ct.size());  // keystream, XORed in place into the plaintext (returned)
    for (std::size_t i = 0; i < pt.size(); ++i) pt[i] = static_cast<std::uint8_t>(pt[i] ^ ct[i]);
    return pt;
}

std::string encode_secrets_file(ByteView master_key, ByteView plaintext, ByteView nonce16) {
    return base64_encode(encrypt_secrets_blob(master_key, plaintext, nonce16));
}

std::string encode_secrets_file(ByteView master_key, ByteView plaintext) {
    return base64_encode(encrypt_secrets_blob(master_key, plaintext));
}

tl::expected<Bytes, std::string> decode_secrets_file(ByteView master_key, std::string_view file_text) {
    const auto blob = base64_decode(text::py_strip(file_text));
    if (!blob) return tl::make_unexpected(blob.error());
    return decrypt_secrets_blob(master_key, *blob);
}

bool verify_secrets_file_mac(ByteView master_key, std::string_view file_text) {
    const auto blob = base64_decode(text::py_strip(file_text));
    if (!blob || blob->size() < 2 + kNonceLen + kTagLen || (*blob)[0] != 'v' || (*blob)[1] != '1') return false;
    Digest mac_key = hmac_sha256(master_key, bytes_of("gridtrader-secrets-mac-v1"));
    WipeOnExit<Digest> wipe_mac(mac_key);
    const ByteView view(*blob);
    const ByteView nonce = view.subspan(2, kNonceLen);
    const ByteView tag = view.subspan(2 + kNonceLen, kTagLen);
    const ByteView ct = view.subspan(2 + kNonceLen + kTagLen);
    const Digest expected = hmac_sha256(mac_key, concat({bytes_of(kEnvelopeVersion), nonce, ct}));
    return ct_equal(tag, expected);
}

std::optional<Digest> master_key_from_env(std::optional<std::string_view> env_value) {
    if (!env_value) return std::nullopt;
    const std::string_view v = text::py_strip(*env_value);
    if (v.empty()) return std::nullopt;
    return sha256(bytes_of(v));
}

tl::expected<Bytes, std::string> master_key_from_key_file(std::string_view file_text) {
    auto key = urlsafe_base64_decode(text::py_strip(file_text));
    if (!key) return tl::make_unexpected("secret key file: " + key.error());
    if (key->size() != 32) {
        secure_zero(*key);
        return tl::make_unexpected(std::string("secret key file: key must be 32 bytes"));
    }
    return key;
}

}  // namespace gt::core::crypto
