// M0 smoke tests (doctest).  Expected values come from independent sources (RFCs, verified against
// Python/OpenSSL), and every primitive also has a negative case so a broken implementation cannot pass.
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-W#warnings"  // doctest 2.4.11 includes <ciso646> (removed in C++20) on clang
#endif
#include <doctest/doctest.h>
#if defined(__clang__)
#pragma clang diagnostic pop
#endif
// clang >= 22 -Wpedantic reports __COUNTER__ (used by doctest's TEST_CASE/TEST_SUITE macros to make unique
// names) as a "C2y extension".  Only this test TU expands doctest macros; first-party code stays fully pedantic.
#if defined(__clang__) && defined(__has_warning)
#if __has_warning("-Wc2y-extensions")
#pragma clang diagnostic ignored "-Wc2y-extensions"
#endif
#endif

#include "core/m0_selfcheck.hpp"
#include "core/version.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>
#include <asio/strand.hpp>
#include <curl/curl.h>
#include <mbedtls/build_info.h>
#include <sqlite3.h>
#include <zlib.h>

using namespace gt::m0;

namespace {
std::string hex_of(const tl::expected<Sha256Digest, std::string>& d) { return d ? to_hex(*d) : "error: " + d.error(); }
std::string hex_of(const tl::expected<std::vector<std::uint8_t>, std::string>& d) {
    return d ? to_hex(*d) : "error: " + d.error();
}
}  // namespace

TEST_SUITE("version") {
    TEST_CASE("version constants are consistent") {
        CHECK(gt::core::kVersion == "0.1.0");
        CHECK(gt::core::kMilestone == "M1");
        CHECK(gt::core::kSidecarProtocolVersion == "1.0");
        CHECK_FALSE(gt::core::compiler().empty());
        const auto deps = dependency_versions();
        CHECK(deps.size() >= 10U);
        bool saw_sqlite = false;
        bool saw_mbedtls = false;
        for (const auto& [name, ver] : deps) {
            if (name == "sqlite") {
                saw_sqlite = true;
                CHECK(ver == "3.54.1");
            }
            if (name == "zlib") {
                CHECK(ver == "1.3.1");
            }
            if (name == "llhttp") {
                CHECK(ver == "9.2.1");
            }
            if (name == "asio") {
                CHECK(ver == "1.30.2");
            }
            if (name == "mbedtls") {
                // Pinned in third_party/VERSIONS.json, cross-checked against the headers at configure time.
                CHECK(ver == std::string("Mbed TLS ") + GT_EXPECTED_MBEDTLS_VERSION);
                saw_mbedtls = true;
            }
        }
        CHECK(saw_sqlite);
        CHECK(saw_mbedtls);
        CHECK(std::string(MBEDTLS_VERSION_STRING) == GT_EXPECTED_MBEDTLS_VERSION);
        CHECK(std::string(GT_EXPECTED_MBEDTLS_VERSION) == "3.6.8");
    }
}

TEST_SUITE("hex") {
    TEST_CASE("round trip and rejection") {
        const std::vector<std::uint8_t> bytes = {0x00, 0x0f, 0xa5, 0xff};
        CHECK(to_hex(bytes) == "000fa5ff");
        auto back = from_hex("000FA5ff");
        REQUIRE(back);
        CHECK(*back == bytes);
        CHECK_FALSE(from_hex("abc"));
        CHECK_FALSE(from_hex("zz"));
        CHECK(from_hex("")->empty());
    }
    TEST_CASE("constant time equality") {
        const std::vector<std::uint8_t> a = {1, 2, 3};
        const std::vector<std::uint8_t> b = {1, 2, 3};
        const std::vector<std::uint8_t> c = {1, 2, 4};
        const std::vector<std::uint8_t> d = {1, 2};
        CHECK(constant_time_equal(a, b));
        CHECK_FALSE(constant_time_equal(a, c));
        CHECK_FALSE(constant_time_equal(a, d));
    }
}

TEST_SUITE("crypto") {
    TEST_CASE("SHA-256 FIPS 180-2 vectors") {
        CHECK(hex_of(sha256(as_bytes("abc"))) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
        CHECK(hex_of(sha256(as_bytes(""))) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    }
    TEST_CASE("HMAC-SHA256 RFC 4231") {
        CHECK(hex_of(hmac_sha256(as_bytes(std::string(20, '\x0b')), as_bytes("Hi There"))) ==
              "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");
        CHECK(hex_of(hmac_sha256(as_bytes("Jefe"), as_bytes("what do ya want for nothing?"))) ==
              "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
        CHECK(hex_of(hmac_sha256(as_bytes(std::string(131, '\xaa')),
                                 as_bytes("Test Using Larger Than Block-Size Key - Hash Key First"))) ==
              "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
        // Negative control: wrong key must not reproduce the vector.
        CHECK(hex_of(hmac_sha256(as_bytes("Jeff"), as_bytes("what do ya want for nothing?"))) !=
              "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
    }
    TEST_CASE("HMAC incremental equals one-shot for every chunk size") {
        const std::string key = "grid-trader-webhook-secret";
        std::string msg;
        for (int i = 0; i < 300; ++i) msg += static_cast<char>('a' + i % 26);
        const auto one_shot = hmac_sha256(as_bytes(key), as_bytes(msg));
        REQUIRE(one_shot);
        for (std::size_t chunk : {std::size_t{1}, std::size_t{7}, std::size_t{64}, std::size_t{299}, std::size_t{1000}}) {
            const auto inc = hmac_sha256_chunked(as_bytes(key), as_bytes(msg), chunk);
            REQUIRE(inc);
            CHECK(*inc == *one_shot);
        }
        CHECK_FALSE(hmac_sha256_chunked(as_bytes(key), as_bytes(msg), 0));
    }
    TEST_CASE("PBKDF2-HMAC-SHA256 vectors") {
        CHECK(hex_of(pbkdf2_sha256(as_bytes("password"), as_bytes("salt"), 1, 32)) ==
              "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b");
        CHECK(hex_of(pbkdf2_sha256(as_bytes("password"), as_bytes("salt"), 4096, 32)) ==
              "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a");
        CHECK(hex_of(pbkdf2_sha256(as_bytes("passwd"), as_bytes("salt"), 1, 64)) ==
              "55ac046e56e3089fec1691c22544b605f94185216dde0465e68b9d57c20dacbc49ca9cccf179b645991664b39d77ef317c71b845b1e30bd509112041d3a19783");
        CHECK(hex_of(pbkdf2_sha256(as_bytes("password"), as_bytes("salt"), 2, 32)) !=
              "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b");
        CHECK_FALSE(pbkdf2_sha256(as_bytes("password"), as_bytes("salt"), 0, 32));
        CHECK_FALSE(pbkdf2_sha256(as_bytes("password"), as_bytes("salt"), 1, 0));
    }
}

TEST_SUITE("decimal") {
    TEST_CASE("parse_decimal_e4 accepts exact decimals") {
        CHECK(parse_decimal_e4("612.5").value() == 6'125'000);
        CHECK(parse_decimal_e4("612.50").value() == 6'125'000);
        CHECK(parse_decimal_e4("0.0001").value() == 1);
        CHECK(parse_decimal_e4("-1.25").value() == -12'500);
        CHECK(parse_decimal_e4("+7").value() == 70'000);
        CHECK(parse_decimal_e4("1.500000").value() == 15'000);
        CHECK(parse_decimal_e4("922337203685477.5807").value() == INT64_MAX);
    }
    TEST_CASE("parse_decimal_e4 rejects lossy or malformed input") {
        for (const char* bad : {"", "-", ".5", "1.", "1e3", " 1", "1 ", "1,000", "0.00001", "abc", "1.2.3",
                                "922337203685477.5808", "99999999999999999999"}) {
            CAPTURE(bad);
            CHECK_FALSE(parse_decimal_e4(bad));
        }
    }
    TEST_CASE("format_decimal_e4 is the exact inverse") {
        CHECK(format_decimal_e4(6'125'000) == "612.5");
        CHECK(format_decimal_e4(1) == "0.0001");
        CHECK(format_decimal_e4(-12'500) == "-1.25");
        CHECK(format_decimal_e4(0) == "0");
        for (const char* s : {"612.5", "0.0001", "-1.25", "1085", "33.05"}) {
            CAPTURE(s);
            CHECK(format_decimal_e4(parse_decimal_e4(s).value()) == s);
        }
    }
}

TEST_SUITE("json+expected") {
    TEST_CASE("float detector") {
        CHECK_FALSE(json_contains_float(nlohmann::json::parse(R"({"price":"612.5","qty":2,"ts":1733472000123456789})")));
        CHECK(json_contains_float(nlohmann::json::parse(R"({"nested":[{"price":612.5}]})")));
    }
    TEST_CASE("self-checks pass") {
        const auto j = check_json();
        CHECK_MESSAGE(j.has_value(), (j ? *j : j.error()));
        const auto e = check_expected();
        CHECK_MESSAGE(e.has_value(), (e ? *e : e.error()));
    }
}

TEST_SUITE("llhttp") {
    const std::string kGet =
        "GET /api/v1/grid/status?symbol=2330.TW HTTP/1.1\r\nHost: 127.0.0.1:8080\r\nAccept: application/json\r\n"
        "Connection: keep-alive\r\n\r\n";
    TEST_CASE("GET request, whole and fragmented") {
        for (std::size_t chunk : {std::size_t{0}, std::size_t{1}, std::size_t{3}, std::size_t{17}}) {
            CAPTURE(chunk);
            auto r = parse_http_requests(kGet, chunk);
            REQUIRE_MESSAGE(r.has_value(), (r ? "" : r.error()));
            REQUIRE(r->size() == 1U);
            CHECK(r->front().method == "GET");
            CHECK(r->front().url == "/api/v1/grid/status?symbol=2330.TW");
            REQUIRE(r->front().headers.size() == 3U);
            CHECK(r->front().headers[1].first == "Accept");
            CHECK(r->front().headers[1].second == "application/json");
            CHECK(r->front().keep_alive);
        }
    }
    TEST_CASE("POST body and pipelining") {
        const std::string post =
            "POST /api/v1/orders HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\nContent-Length: 17\r\n\r\n"
            "{\"price\":\"612.5\"}";
        auto r = parse_http_requests(post + kGet, 5);
        REQUIRE_MESSAGE(r.has_value(), (r ? "" : r.error()));
        REQUIRE(r->size() == 2U);
        CHECK(r->at(0).method == "POST");
        CHECK(r->at(0).body == "{\"price\":\"612.5\"}");
        CHECK(r->at(1).method == "GET");
    }
    TEST_CASE("malformed / hostile requests are rejected") {
        CHECK_FALSE(parse_http_requests("GXT / HTTP/1.1\r\n\r\n"));
        CHECK_FALSE(parse_http_requests("GET / HTTP/1.1\r\nContent-Length: abc\r\n\r\n"));
        CHECK_FALSE(parse_http_requests(
            "POST /x HTTP/1.1\r\nHost: a\r\nContent-Length: 4\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n"));
        CHECK_FALSE(parse_http_requests("GET / HTTP/1.1\r\nHost: a\r\n"));  // truncated at EOF
        auto closed = parse_http_requests("GET / HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n");
        REQUIRE(closed);
        CHECK_FALSE(closed->front().keep_alive);
    }
}

TEST_SUITE("sqlite") {
    TEST_CASE("compile options") {
        CHECK(sqlite3_threadsafe() == 1);
        CHECK(sqlite3_compileoption_used("ENABLE_FTS5") == 1);
        CHECK(sqlite3_compileoption_used("OMIT_LOAD_EXTENSION") == 1);
        // DEFAULT_FOREIGN_KEYS is not listed by sqlite3_compileoption_used(): verify the behaviour instead.
        sqlite3* raw = nullptr;
        REQUIRE(sqlite3_open(":memory:", &raw) == SQLITE_OK);
        std::unique_ptr<sqlite3, int (*)(sqlite3*)> db(raw, &sqlite3_close);
        sqlite3_stmt* stmt = nullptr;
        REQUIRE(sqlite3_prepare_v2(db.get(), "PRAGMA foreign_keys;", -1, &stmt, nullptr) == SQLITE_OK);
        std::unique_ptr<sqlite3_stmt, int (*)(sqlite3_stmt*)> guard(stmt, &sqlite3_finalize);
        REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);
        CHECK(sqlite3_column_int(stmt, 0) == 1);
    }
    TEST_CASE("WAL self-check (BEGIN IMMEDIATE, snapshot, FK, JSON1, FTS5)") {
        const auto r = check_sqlite_wal({});
        CHECK_MESSAGE(r.has_value(), (r ? *r : r.error()));
    }
    TEST_CASE("double-quoted string literals are rejected (SQLITE_DQS=0)") {
        sqlite3* raw = nullptr;
        REQUIRE(sqlite3_open(":memory:", &raw) == SQLITE_OK);
        std::unique_ptr<sqlite3, int (*)(sqlite3*)> db(raw, &sqlite3_close);
        CHECK(sqlite3_exec(db.get(), "SELECT 'single';", nullptr, nullptr, nullptr) == SQLITE_OK);
        CHECK(sqlite3_exec(db.get(), "SELECT \"no_such_column\";", nullptr, nullptr, nullptr) == SQLITE_ERROR);
    }
}

TEST_SUITE("asio") {
    TEST_CASE("strand + timer self-check") {
        const auto r = check_asio_strand_timer();
        CHECK_MESSAGE(r.has_value(), (r ? *r : r.error()));
    }
    TEST_CASE("timer ordering on a strand") {
        asio::io_context io;
        auto strand = asio::make_strand(io);
        std::vector<int> fired;
        asio::steady_timer late(strand), early(strand);
        late.expires_after(std::chrono::milliseconds(30));
        early.expires_after(std::chrono::milliseconds(5));
        late.async_wait([&](const std::error_code& ec) { if (!ec) { fired.push_back(30); } });
        early.async_wait([&](const std::error_code& ec) { if (!ec) { fired.push_back(5); } });
        std::thread a([&io] { io.run(); });
        std::thread b([&io] { io.run(); });
        a.join();
        b.join();
        CHECK(fired == std::vector<int>{5, 30});
    }
}

TEST_SUITE("zlib+curl") {
    TEST_CASE("zlib self-check and vectors") {
        const auto r = check_zlib();
        CHECK_MESSAGE(r.has_value(), (r ? *r : r.error()));
        CHECK(crc32(0L, reinterpret_cast<const Bytef*>("a"), 1U) == 0xE8B7BE43UL);
    }
    TEST_CASE("libcurl is HTTP-only, mbedTLS, vendored zlib") {
        const auto r = check_curl_build();
        CHECK_MESSAGE(r.has_value(), (r ? *r : r.error()));
        const curl_version_info_data* info = curl_version_info(CURLVERSION_NOW);
        REQUIRE(info != nullptr);
        CHECK(std::string(info->version) == "8.23.0");
    }
}

TEST_SUITE("probe") {
    TEST_CASE("full self-test suite passes") {
        const auto results = run_self_test(SelfTestOptions{});
        CHECK(results.size() == 9U);
        for (const auto& r : results) {
            CAPTURE(r.name);
            CHECK_MESSAGE(r.ok, r.detail);
        }
    }
    TEST_CASE("process stats") {
        const auto ps = read_process_stats();
#if defined(__linux__) || defined(_WIN32)
        CHECK(ps.available);
        CHECK(ps.rss_kb > 0);
        CHECK(ps.threads >= 1);
#endif
        CHECK(format_us(1'234'567) == "1234.567 ms");
        CHECK(format_us(5) == "0.005 ms");
    }
    TEST_CASE("live targets are the 4 required endpoints") {
        const auto t = default_https_targets();
        REQUIRE(t.size() == 4U);
        CHECK(t[0].url.find("query1.finance.yahoo.com/v8/finance/chart/2330.TW") != std::string::npos);
        CHECK(t[1].url.find("mis.twse.com.tw/stock/api/getStockInfo.jsp") != std::string::npos);
        CHECK(t[2].url == "https://www.tpex.org.tw/openapi/v1/tpex_exright_prepost");
        CHECK(t[3].url == "https://api.telegram.org/");
        CHECK(t[3].accepted_status == std::vector<long>{200, 302, 404});
    }
}
