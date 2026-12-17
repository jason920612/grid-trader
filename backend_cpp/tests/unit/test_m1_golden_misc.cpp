// M1 golden parity, part 3: rejection classifier, Shioaji status / exception mapping, corporate actions and the
// cryptography (secrets file envelopes, PIN hashes, device session tokens) - all bit-exact against Python.
#include "doctest_include.hpp"

#include "core/crypto.hpp"
#include "core/text.hpp"
#include "golden_support.hpp"
#include "market/corporate_actions.hpp"
#include "market/reject_classifier.hpp"
#include "market/status_map.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

using namespace gt;
using namespace gt::golden;
namespace crypto = gt::core::crypto;

namespace {
crypto::Bytes hex(const Json& v) { return crypto::hex_decode(str(v)).value(); }
std::string text_of(const crypto::Bytes& b) { return std::string(b.begin(), b.end()); }
}  // namespace

TEST_SUITE("golden.reject_status") {
    TEST_CASE("reject classifier, delays, labels, Shioaji status / balance / exception mapping") {
        const Json& g = load("reject_status.json");
        std::int64_t n = 0;
        for (const auto& v : g["classify"]) {
            CAPTURE(v.dump());
            CHECK(core::to_string(market::classify_rejection(str(v["message"]), str(v["code"]))) == str(v["category"]));
            ++n;
        }
        for (const auto& v : g["table"]) {
            const auto c = core::parse_enum<core::RejectCategory>(str(v["category"])).value();
            CHECK(market::is_counting_rejection(c) == flag(v["counting"]));
            CHECK(market::non_counting_retry_delay_sec(c, core::Action::Buy) == i64(v["buy_delay"]));
            CHECK(market::non_counting_retry_delay_sec(c, core::Action::Sell) == i64(v["sell_delay"]));
            CHECK(market::reject_label_zh(c, core::Market::TW) == str(v["label_tw"]));
            CHECK(market::reject_label_zh(c, core::Market::US) == str(v["label_us"]));
            ++n;
        }
        for (const auto& v : g["statuses"]) {
            CAPTURE(v.dump());
            const auto st = market::map_shioaji_status(str(v["raw"]), core::Shares::of(i64(v["filled"])),
                                                       core::Shares::of(i64(v["ordered"])));
            // R17 H07 and R18 P1-05 require fresh evidence for these legacy zero-fill fixtures.
            const auto raw = str(v["raw"]);
            if (i64(v["filled"]) == 0 && (raw == "PendingSubmit" || raw.empty() || raw == "weird" ||
                                           raw == "PartFilled" || raw == "Status.PartFilled")) {
                CHECK(st == core::OrderStatus::Unknown);
            } else {
                CHECK(core::to_string(st) == str(v["mapped"]));
            }
            CHECK(market::is_inactive_status(str(v["raw"])) == flag(v["inactive"]));
            ++n;
        }
        for (const auto& v : g["balances"]) {
            CAPTURE(v.dump());
            std::optional<std::string> raw;
            if (!v["status"].is_null()) raw = str(v["status"]);
            const auto [ok, s] = market::balance_fetch_ok(raw ? std::optional<std::string_view>(*raw) : std::nullopt);
            CHECK(ok == flag(v["ok"]));
            CHECK(s == str(v["raw"]));
            ++n;
        }
        for (const auto& v : g["exceptions"]) {
            CAPTURE(v.dump());
            const auto names = v["mro"].get<std::vector<std::string>>();
            std::optional<std::int64_t> sc;
            std::optional<std::int64_t> hs;
            if (!v["status_code"].is_null()) sc = i64(v["status_code"]);
            if (!v["http_status"].is_null()) hs = i64(v["http_status"]);
            CHECK(market::to_string(market::classify_place_order_exception(names, sc, hs)) == str(v["kind"]));
            ++n;
        }
        Stats::vectors += n;
        MESSAGE("reject/status vectors: " << n);
    }
}

TEST_SUITE("golden.corporate_actions") {
    TEST_CASE("TWSE TWT48U_ALL + TPEx ex-right schedules, merge, classify") {
        const Json& g = load("corporate_actions.json");
        std::int64_t n = 0;
        std::vector<std::optional<market::ExRightsSchedule>> parsed;
        for (const auto& v : g["parsed"]) {
            CAPTURE(v["payload"].dump());
            const auto s = market::parse_ex_rights_schedule(v["payload"]);
            REQUIRE(s.size() == v["schedule"].size());
            for (auto it = v["schedule"].begin(); it != v["schedule"].end(); ++it) {
                REQUIRE(s.count(it.key()) == 1U);
                CHECK(s.at(it.key()).date == str(it.value()["date"]));
                CHECK(s.at(it.key()).kind == str(it.value()["kind"]));
            }
            parsed.push_back(s);
            ++n;
        }
        const auto merged = market::merge_ex_rights_schedules({parsed[0], parsed[1], std::nullopt});
        REQUIRE(merged.has_value());
        CHECK(merged->size() == g["merged"].size());
        for (auto it = g["merged"].begin(); it != g["merged"].end(); ++it) {
            CHECK(merged->at(it.key()) == market::ExRightsRecord{str(it.value()["date"]), str(it.value()["kind"])});
        }
        CHECK(g["merge_all_none"].is_null());
        CHECK_FALSE(market::merge_ex_rights_schedules({std::nullopt, std::nullopt}).has_value());
        n += 2;
        for (const auto& v : g["classify"]) {
            CAPTURE(v.dump());
            const auto kind = market::classify_corporate_action(str(v["symbol"]), str(v["date"]),
                                                                v.contains("no_schedule") ? std::nullopt : merged);
            CHECK(core::to_string(kind) == str(v["kind"]));
            ++n;
        }
        Stats::vectors += n;
        MESSAGE("corporate action vectors: " << n);
    }
}

TEST_SUITE("golden.crypto") {
    TEST_CASE("secrets file envelopes, master keys, SecretsStore round trip (backend/secrets_store.py)") {
        const Json& g = load("crypto.json");
        std::int64_t n = 0;
        for (const auto& v : g["envelopes"]) {
            CAPTURE(v.dump());
            const crypto::Bytes master = hex(v["master_hex"]);
            if (str(v["master_kind"]) == "env") {
                const auto m = crypto::master_key_from_env(str(v["env"])).value();
                CHECK(crypto::Bytes(m.begin(), m.end()) == master);
            } else {
                CHECK(crypto::master_key_from_key_file(str(v["key_file"])).value() == master);
            }
            const std::string pt = str(v["plaintext"]);
            CHECK(crypto::encode_secrets_file(master, crypto::bytes_of(pt), hex(v["nonce_hex"])) == str(v["file_text"]));
            CHECK(text_of(crypto::decode_secrets_file(master, str(v["file_text"])).value()) == pt);
            ++n;
        }
        const Json& rt = g["store_roundtrip"];
        const auto master = crypto::master_key_from_key_file(str(rt["key_file"])).value();
        const std::string pt = text_of(crypto::decode_secrets_file(master, str(rt["enc_file"])).value());
        CHECK(pt == str(rt["plaintext"]));
        CHECK(pt.find(str(rt["loaded_api_key"])) != std::string::npos);
        const Json& sk = g["subkeys"];
        const auto keys = crypto::derive_subkeys(hex(sk["master_hex"]));
        CHECK(crypto::hex_encode(keys.enc) == str(sk["enc_hex"]));
        CHECK(crypto::hex_encode(keys.mac) == str(sk["mac_hex"]));
        crypto::Bytes nonce;
        for (std::uint8_t i = 0; i < 16; ++i) nonce.push_back(i);
        CHECK(crypto::hex_encode(crypto::keystream(keys.enc, nonce, 100)) == str(sk["keystream_hex"]));
        n += 4;
        Stats::vectors += n;
        MESSAGE("secrets vectors: " << n);
    }

    TEST_CASE("PIN hashes and device session tokens (backend/main.py auth functions)") {
        const Json& g = load("crypto.json");
        std::int64_t n = 0;
        std::int64_t hardening = 0;
        for (const auto& p : g["pins"]) {
            const std::string h = str(p["hash"]);
            const auto salt = crypto::hex_decode(h.substr(14, 32)).value();
            CHECK(crypto::hash_pin_with_salt(str(p["pin"]), salt) == h);
            for (const auto& c : p["checks"]) {
                CAPTURE(c.dump());
                CHECK(crypto::verify_pin(h, "", str(c["candidate"])) == flag(c["ok"]));
                ++n;
            }
            ++n;
        }
        for (const auto& v : g["pin_weird"]) {
            CAPTURE(v.dump());
            const std::string stored = str(v["stored"]);
            const bool got = crypto::verify_pin(stored, str(v["legacy"]), str(v["candidate"]));
            const std::string_view s = core::text::py_strip(stored);
            const bool unknown_scheme = !s.empty() && s.rfind("pbkdf2_sha256$", 0) != 0;  // red-team P2-2
            const bool malformed_pbkdf2 = s.rfind("pbkdf2_sha256$", 0) == 0 && std::count(s.begin(), s.end(), '$') != 2;
            if (unknown_scheme || malformed_pbkdf2) {
                CHECK_FALSE(got);  // documented hardening: fail closed where Python falls through
                if (flag(v["ok"])) ++hardening;
            } else {
                CHECK(got == flag(v["ok"]));
            }
            ++n;
        }
        const auto key = hex(g["signing_key_hex"]);
        for (const auto& t : g["tokens"]) {
            CAPTURE(t.dump());
            const std::string binding = crypto::session_binding(str(t["pin_hash"]), str(t["pin"]));
            CHECK(binding == str(t["binding"]));
            const std::int64_t now = i64(t["now_s"]);
            if (t["token"].is_null()) {
                CHECK_FALSE(crypto::issue_session_token(key, binding, now, crypto::Bytes(16, 0)).has_value());
            } else {
                const std::string tok = str(t["token"]);
                const auto d1 = tok.find('.');
                const auto d2 = tok.find('.', d1 + 1);
                const auto nonce = crypto::urlsafe_base64_decode(tok.substr(d1 + 1, d2 - d1 - 1)).value();
                CHECK(crypto::issue_session_token(key, binding, now, nonce).value() == tok);
                for (const auto& c : t["checks"]) {
                    const std::string b = c.contains("binding") ? str(c["binding"]) : binding;
                    CAPTURE(str(c["name"]));
                    CHECK(crypto::verify_session_token(key, b, str(c["token"]), now) == flag(c["ok"]));
                    ++n;
                }
            }
            ++n;
        }
        const Json& e = g["expiry"];
        CHECK(crypto::verify_session_token(key, str(e["binding"]), str(e["token"]), i64(e["now_expired"])) ==
              flag(e["ok_expired"]));
        CHECK(crypto::verify_session_token(key, str(e["binding"]), str(e["token"]), i64(e["now_live"])) ==
              flag(e["ok_live"]));
        n += 2;
        Stats::vectors += n;
        MESSAGE("auth vectors: " << n << " (intentional fail-closed hardening cases: " << hardening << ")");
    }
}

TEST_SUITE("golden.fixed_parse") {
    TEST_CASE("red-team P1-4: parse_scaled == Python Decimal.quantize for long digit strings and float reprs") {
        const Json& g = load("fixed_parse.json");
        std::int64_t n = 0;
        for (const auto& c : g["cases"]) {
            const std::string text = str(c[0]);
            const auto decimals = static_cast<int>(i64(c[1]));
            std::optional<core::Round> mode;
            if (!c[2].is_null()) {
                const std::string m = str(c[2]);
                mode = m == "floor" ? core::Round::Floor
                       : m == "ceil" ? core::Round::Ceil
                       : m == "half_even" ? core::Round::HalfEven
                                          : core::Round::HalfUp;
            }
            const std::string want = str(c[3]);
            const auto got = core::parse_scaled(text, decimals, mode);
            CAPTURE(c.dump());
            if (want == "overflow") {
                REQUIRE_FALSE(got.has_value());
                CHECK(got.error() == core::FixedError::Overflow);
            } else if (want == "too_many_decimals") {
                REQUIRE_FALSE(got.has_value());
                CHECK(got.error() == core::FixedError::TooManyDecimals);
            } else {
                REQUIRE(got.has_value());
                CHECK(std::to_string(*got) == want);
            }
            ++n;
        }
        CHECK(n > 10'000);
        Stats::vectors += n;
        MESSAGE("fixed_parse vectors: " << n);
    }
}
