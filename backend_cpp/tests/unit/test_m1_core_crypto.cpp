// M1 crypto unit tests: published vectors (FIPS 180-2, RFC 4231, RFC 6070-style PBKDF2, RFC 4648) plus
// round-trip / tamper / expiry properties.  Byte-for-byte Python parity lives in test_m1_golden_misc.cpp.
#include "doctest_include.hpp"

#include "core/crypto.hpp"

#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace gt::core::crypto;

namespace {
std::string hex(const Digest& d) { return hex_encode(d); }
std::string text_of(const Bytes& b) { return std::string(b.begin(), b.end()); }
}  // namespace

TEST_SUITE("crypto.primitives") {
    TEST_CASE("SHA-256 / HMAC / PBKDF2 published vectors") {
        CHECK(hex(sha256(bytes_of("abc"))) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
        CHECK(hex(hmac_sha256(bytes_of("Jefe"), bytes_of("what do ya want for nothing?"))) ==
              "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
        CHECK(hex_encode(pbkdf2_sha256(bytes_of("password"), bytes_of("salt"), 4096, 32)) ==
              "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a");
        CHECK_THROWS(pbkdf2_sha256(bytes_of("p"), bytes_of("s"), 0, 32));
    }
    TEST_CASE("constant-time equality") {
        CHECK(ct_equal(bytes_of("abc"), bytes_of("abc")));
        CHECK_FALSE(ct_equal(bytes_of("abc"), bytes_of("abd")));
        CHECK_FALSE(ct_equal(bytes_of("abc"), bytes_of("ab")));
        CHECK(ct_equal(bytes_of(""), bytes_of("")));
    }
    TEST_CASE("RFC 4648 base64 / base64url / hex") {
        const char* plain[] = {"", "f", "fo", "foo", "foob", "fooba", "foobar"};
        const char* enc[] = {"", "Zg==", "Zm8=", "Zm9v", "Zm9vYg==", "Zm9vYmE=", "Zm9vYmFy"};
        for (int i = 0; i < 7; ++i) {
            CAPTURE(i);
            CHECK(base64_encode(bytes_of(plain[i])) == enc[i]);
            CHECK(text_of(base64_decode(enc[i]).value()) == plain[i]);
        }
        const Bytes raw = {0xFB, 0xFF, 0xBF};
        CHECK(base64_encode(raw) == "+/+/");
        CHECK(urlsafe_base64_encode(raw) == "-_-_");
        CHECK(urlsafe_base64_decode("-_-_").value() == raw);
        CHECK(urlsafe_base64_encode(bytes_of("f"), false) == "Zg");
        CHECK(text_of(urlsafe_base64_decode("Zg").value()) == "f");
        CHECK(text_of(urlsafe_base64_decode("Zg==").value()) == "f");
        for (const char* bad : {"Zg", "Z", "Zm9v!", "Zg===", "Zm 9v"}) {
            CAPTURE(bad);
            CHECK_FALSE(base64_decode(bad));
        }
        CHECK(hex_encode(raw) == "fbffbf");
        CHECK(hex_decode("FBffBF").value() == raw);
        CHECK_FALSE(hex_decode("abc"));
        CHECK_FALSE(hex_decode("zz"));
    }
    TEST_CASE("random bytes: length, variety, thread safety") {
        CHECK(random_bytes(0).empty());
        CHECK(random_bytes(4096).size() == 4096U);
        std::set<Bytes> seen;
        for (int i = 0; i < 64; ++i) CHECK(seen.insert(random_bytes(16)).second);
        std::vector<std::thread> ts;
        std::vector<Bytes> out(8);
        for (std::size_t i = 0; i < out.size(); ++i) ts.emplace_back([&out, i] { out[i] = random_bytes(32); });
        for (auto& t : ts) t.join();
        CHECK(std::set<Bytes>(out.begin(), out.end()).size() == out.size());
    }
}

TEST_SUITE("crypto.auth") {
    TEST_CASE("PIN hash format and verification") {
        const Bytes salt(16, 0x11);
        const std::string h = hash_pin_with_salt("12345678", salt);
        CHECK(h.rfind("pbkdf2_sha256$11111111111111111111111111111111$", 0) == 0);
        CHECK(h.size() == std::string("pbkdf2_sha256$").size() + 32 + 1 + 64);
        CHECK(verify_pin(h, "", "12345678"));
        CHECK(verify_pin(h, "", " 12345678\xe3\x80\x80"));  // Python strip(): ASCII + U+3000
        CHECK_FALSE(verify_pin(h, "", "12345679"));
        CHECK_FALSE(verify_pin(h, "12345679", "12345679"));  // a hash always wins over a legacy PIN
        const std::string random_salted = hash_pin("12345678");
        CHECK(random_salted != h);
        CHECK(verify_pin(random_salted, "", "12345678"));
        CHECK(verify_pin("", "1234", "1234"));
        CHECK_FALSE(verify_pin("", "1234", "4321"));
        CHECK(verify_pin("", "", "anything"));  // no PIN configured
        CHECK_FALSE(verify_pin("pbkdf2_sha256$broken", "", "x"));  // malformed: fail closed (hardening)
        CHECK_FALSE(verify_pin("pbkdf2_sha256$zz$00", "", "x"));
        // red-team P2-2: ANY non-empty hash with an unrecognised scheme fails closed (Python would accept anything)
        for (const char* stored : {"not-a-hash", "argon2id$v=19$m=65536$abc$def", "PBKDF2_SHA256$aa$bb", "sha256$x",
                                   "  pbkdf2_sha1$aa$bb  ", "pbkdf2_sha256", "$"}) {
            CAPTURE(stored);
            CHECK_FALSE(verify_pin(stored, "", "anything"));
            CHECK_FALSE(verify_pin(stored, "1234", "1234"));  // the legacy PIN does not rescue an unknown hash
            CHECK_FALSE(verify_pin(stored, "", ""));
        }
        CHECK(verify_pin("   ", "", "anything"));  // whitespace-only == not configured (Python strip() parity)
        CHECK(verify_pin(" \t", "1234", "1234"));
    }
    TEST_CASE("red-team P2-3: secure_zero and RAII wipe") {
        Bytes b{1, 2, 3, 4};
        secure_zero(b);
        CHECK(b == Bytes(4, 0));
        std::string s = "secret-pin";
        {
            WipeOnExit<std::string> w(s);
        }
        CHECK(s == std::string(10, '\0'));
        Digest d{};
        d.fill(0xAB);
        try {
            WipeOnExit<Digest> w(d);
            throw std::runtime_error("boom");
        } catch (const std::runtime_error&) {
        }
        CHECK(d == Digest{});
        Bytes empty;
        secure_zero(empty);  // no-op, no crash
        CHECK(empty.empty());
    }
    TEST_CASE("session tokens: issue, verify, tamper, expiry, PIN change") {
        const Bytes key(32, 0x42);
        const Bytes nonce(16, 0x07);
        const std::string binding = session_binding("pbkdf2_sha256$aa$bb", "");
        CHECK(binding == "pbkdf2_sha256$aa$bb");
        CHECK(session_binding("  ", "x").empty());  // `or` checks emptiness before strip(), like Python
        CHECK(session_binding("", " legacy ") == "legacy");
        const auto tok = issue_session_token(key, binding, 1'000, nonce).value();
        CHECK(tok.rfind(std::to_string(1'000 + kSessionTtlSeconds) + ".BwcHBwcHBwcHBwcHBwcHBw.", 0) == 0);
        CHECK(verify_session_token(key, binding, tok, 1'000));
        CHECK(verify_session_token(key, binding, " " + tok + "\n", 1'000));
        CHECK(verify_session_token(key, binding, tok, 1'000 + kSessionTtlSeconds - 1));
        CHECK_FALSE(verify_session_token(key, binding, tok, 1'000 + kSessionTtlSeconds));
        CHECK_FALSE(verify_session_token(key, "pbkdf2_sha256$cc$dd", tok, 1'000));  // PIN changed
        CHECK_FALSE(verify_session_token(Bytes(32, 0x43), binding, tok, 1'000));
        std::string tampered = tok;
        tampered.back() = tampered.back() == '0' ? '1' : '0';
        CHECK_FALSE(verify_session_token(key, binding, tampered, 1'000));
        CHECK_FALSE(verify_session_token(key, binding, "1.2", 0));
        CHECK_FALSE(verify_session_token(key, binding, "abc.def.ghi", 0));
        CHECK_FALSE(issue_session_token(key, "", 0, nonce));
        const auto random_tok = issue_session_token(key, binding, 5).value();
        CHECK(verify_session_token(key, binding, random_tok, 5));
    }
    TEST_CASE("secrets envelope: round trip, tamper and key checks") {
        const auto master = master_key_from_env(std::string_view("  correct horse \xe3\x80\x80")).value();
        CHECK(master == sha256(bytes_of("correct horse")));
        CHECK_FALSE(master_key_from_env(std::string_view(" \t ")));
        CHECK_FALSE(master_key_from_env(std::nullopt));
        const Bytes nonce(16, 0x01);
        const std::string pt = "{\"shioaji_live:shioaji_api_key\": \"KEY-\xe6\xb8\xac\xe8\xa9\xa6\"}";
        const std::string file = encode_secrets_file(master, bytes_of(pt), nonce);
        const Bytes blob = base64_decode(file).value();
        REQUIRE(blob.size() == 2 + 16 + 32 + pt.size());
        CHECK((blob[0] == 'v' && blob[1] == '1'));
        CHECK(text_of(decode_secrets_file(master, file + "\n").value()) == pt);
        Bytes bad = blob;
        bad.back() ^= 0x01U;
        CHECK(decrypt_secrets_blob(master, bad).error() == "Secrets integrity check (HMAC) failed");
        CHECK_FALSE(decrypt_secrets_blob(sha256(bytes_of("wrong")), blob));
        CHECK_FALSE(decrypt_secrets_blob(master, Bytes(10, 0)));
        const Bytes ks100 = keystream(master, nonce, 100);
        CHECK(ks100.size() == 100U);
        CHECK(Bytes(ks100.begin(), ks100.begin() + 32) == keystream(master, nonce, 32));
        const std::string key_text = urlsafe_base64_encode(Bytes(32, 0xFE)) + "\n";
        CHECK(master_key_from_key_file(key_text).value() == Bytes(32, 0xFE));
        CHECK_FALSE(master_key_from_key_file(urlsafe_base64_encode(Bytes(16, 0xFE))));
        CHECK_THROWS(encrypt_secrets_blob(master, bytes_of(pt), Bytes(15, 0)));
    }
    TEST_CASE("red-team P2-3: production envelopes draw a fresh nonce every time") {
        const auto master = sha256(bytes_of("k"));
        const std::string pt = "{\"telegram_bot_token\": \"123:abc\"}";
        std::set<Bytes> nonces;
        for (int i = 0; i < 64; ++i) {
            const Bytes blob = encrypt_secrets_blob(master, bytes_of(pt));
            REQUIRE(blob.size() == 2 + 16 + 32 + pt.size());
            CHECK(nonces.insert(Bytes(blob.begin() + 2, blob.begin() + 18)).second);
            CHECK(text_of(decrypt_secrets_blob(master, blob).value()) == pt);
        }
        const std::string f1 = encode_secrets_file(master, bytes_of(pt));
        const std::string f2 = encode_secrets_file(master, bytes_of(pt));
        CHECK(f1 != f2);
        CHECK(text_of(decode_secrets_file(master, f1).value()) == pt);
        CHECK(text_of(decode_secrets_file(master, f2).value()) == pt);
    }
}
