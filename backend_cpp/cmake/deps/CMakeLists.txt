# Vendored third-party dependencies (pinned in third_party/VERSIONS.json), exposed as gt_* targets:
#
#   gt_zlib      STATIC     zlib 1.3.1           (own target list: upstream CMake would rename zconf.h in-tree)
#   gt_sqlite3   STATIC     SQLite 3.54.1 amalgamation (THREADSAFE=1, FTS5, JSON1, FOREIGN_KEYS default on)
#   gt_llhttp    STATIC     llhttp 9.2.1
#   gt_asio      STATIC     standalone Asio 1.30.2 (ASIO_SEPARATE_COMPILATION: asio/impl/src.hpp compiled once)
#   gt_doctest   STATIC     doctest 2.4.11 (test runner main compiled once)
#   gt_mbedtls   INTERFACE  -> mbedtls / mbedx509 / mbedcrypto static libraries (Mbed TLS 3.6.8 LTS)
#   gt_curl      INTERFACE  -> libcurl_static (curl 8.23.0, HTTP/HTTPS only, mbedTLS + gt_zlib)
#   gt_json      INTERFACE  nlohmann/json 3.11.3 (header-only)
#   gt_expected  INTERFACE  tl::expected 1.1.0 (header-only)
#
# This directory scope deliberately does NOT get the strict first-party warning flags.
# Nothing here reads or writes inside third_party/ (all build outputs go to the binary dir).

set(GT_TP "${PROJECT_SOURCE_DIR}/third_party")

macro(gt_pin name value type)
  set(${name} "${value}" CACHE ${type} "Pinned by GridTrader cmake/deps" FORCE)
endmacro()

# ---------------------------------------------------------------------------------------------------------
# zlib 1.3.1
# ---------------------------------------------------------------------------------------------------------
add_library(gt_zlib STATIC
  ${GT_TP}/zlib/adler32.c  ${GT_TP}/zlib/compress.c ${GT_TP}/zlib/crc32.c   ${GT_TP}/zlib/deflate.c
  ${GT_TP}/zlib/gzclose.c  ${GT_TP}/zlib/gzlib.c    ${GT_TP}/zlib/gzread.c  ${GT_TP}/zlib/gzwrite.c
  ${GT_TP}/zlib/infback.c  ${GT_TP}/zlib/inffast.c  ${GT_TP}/zlib/inflate.c ${GT_TP}/zlib/inftrees.c
  ${GT_TP}/zlib/trees.c    ${GT_TP}/zlib/uncompr.c  ${GT_TP}/zlib/zutil.c)
target_include_directories(gt_zlib SYSTEM PUBLIC ${GT_TP}/zlib)
if(MSVC)
  target_compile_definitions(gt_zlib PRIVATE _CRT_SECURE_NO_DEPRECATE _CRT_NONSTDC_NO_DEPRECATE)
else()
  # zconf.h: pull in <unistd.h>/<stdarg.h> (what upstream ./configure would enable on POSIX).
  target_compile_definitions(gt_zlib PUBLIC HAVE_UNISTD_H HAVE_STDARG_H)
endif()

# ---------------------------------------------------------------------------------------------------------
# SQLite 3.54.1 amalgamation
# ---------------------------------------------------------------------------------------------------------
add_library(gt_sqlite3 STATIC ${GT_TP}/sqlite3/sqlite3.c)
target_include_directories(gt_sqlite3 SYSTEM PUBLIC ${GT_TP}/sqlite3)
target_compile_definitions(gt_sqlite3 PRIVATE
  SQLITE_THREADSAFE=1
  SQLITE_ENABLE_FTS5
  SQLITE_ENABLE_JSON1
  SQLITE_DEFAULT_FOREIGN_KEYS=1
  # hardening / recommended options (https://sqlite.org/compile.html#recommended_compile_time_options)
  SQLITE_DQS=0
  SQLITE_OMIT_LOAD_EXTENSION
  SQLITE_DEFAULT_WAL_SYNCHRONOUS=1
  SQLITE_LIKE_DOESNT_MATCH_BLOBS
  SQLITE_USE_ALLOCA)
if(MSVC)
  target_compile_definitions(gt_sqlite3 PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
target_link_libraries(gt_sqlite3 PUBLIC Threads::Threads)
if(UNIX)
  target_link_libraries(gt_sqlite3 PUBLIC m)
endif()

# ---------------------------------------------------------------------------------------------------------
# llhttp 9.2.1
# ---------------------------------------------------------------------------------------------------------
add_library(gt_llhttp STATIC
  ${GT_TP}/llhttp/src/api.c
  ${GT_TP}/llhttp/src/http.c
  ${GT_TP}/llhttp/src/llhttp.c)
target_include_directories(gt_llhttp SYSTEM PUBLIC ${GT_TP}/llhttp/include)

# ---------------------------------------------------------------------------------------------------------
# Header-only libraries
# ---------------------------------------------------------------------------------------------------------
add_library(gt_json INTERFACE)
target_include_directories(gt_json SYSTEM INTERFACE ${GT_TP}/nlohmann/include)
target_compile_definitions(gt_json INTERFACE JSON_USE_IMPLICIT_CONVERSIONS=0)

add_library(gt_expected INTERFACE)
target_include_directories(gt_expected SYSTEM INTERFACE ${GT_TP}/tl_expected/include)

# ---------------------------------------------------------------------------------------------------------
# Standalone Asio 1.30.2 (separately compiled)
# ---------------------------------------------------------------------------------------------------------
add_library(gt_asio STATIC gt_asio_impl.cpp)
target_include_directories(gt_asio SYSTEM PUBLIC ${GT_TP}/asio/include)
target_compile_definitions(gt_asio PUBLIC ASIO_STANDALONE ASIO_SEPARATE_COMPILATION ASIO_NO_DEPRECATED)
if(WIN32)
  target_compile_definitions(gt_asio PUBLIC _WIN32_WINNT=0x0A00 WIN32_LEAN_AND_MEAN NOMINMAX)
  target_link_libraries(gt_asio PUBLIC ws2_32 mswsock)
endif()
target_link_libraries(gt_asio PUBLIC Threads::Threads)

# ---------------------------------------------------------------------------------------------------------
# doctest 2.4.11 (runner main lives in this static library)
# ---------------------------------------------------------------------------------------------------------
add_library(gt_doctest STATIC gt_doctest_main.cpp)
target_include_directories(gt_doctest SYSTEM PUBLIC ${GT_TP}/doctest/include)

# ---------------------------------------------------------------------------------------------------------
# Mbed TLS 3.6.8 LTS (CVE-2026-34875 + X.509 fixes).  The pinned version is read from third_party/VERSIONS.json
# and must equal MBEDTLS_VERSION_STRING of the vendored headers (configure fails otherwise); it is exported as
# GT_MBEDTLS_EXPECTED_VERSION so the smoke test asserts the linked library is exactly that release.
# ---------------------------------------------------------------------------------------------------------
file(READ "${GT_TP}/VERSIONS.json" _gt_versions_json)
string(JSON _gt_mbedtls_pin GET "${_gt_versions_json}" mbedtls version)
string(REGEX REPLACE "^mbedtls-" "" _gt_mbedtls_expected "${_gt_mbedtls_pin}")
file(STRINGS "${GT_TP}/mbedtls/include/mbedtls/build_info.h" _gt_mbedtls_line
  REGEX "^#define[ 	]+MBEDTLS_VERSION_STRING[ 	]+\"")
string(REGEX MATCH "\"([0-9.]+)\"" _gt_unused "${_gt_mbedtls_line}")
if(NOT CMAKE_MATCH_1 STREQUAL _gt_mbedtls_expected)
  message(FATAL_ERROR "Vendored Mbed TLS headers report '${CMAKE_MATCH_1}' but third_party/VERSIONS.json pins "
                      "'${_gt_mbedtls_expected}'")
endif()
set(GT_MBEDTLS_EXPECTED_VERSION "${_gt_mbedtls_expected}" PARENT_SCOPE)
message(STATUS "GridTrader: Mbed TLS ${_gt_mbedtls_expected} (pinned in third_party/VERSIONS.json)")
gt_pin(ENABLE_TESTING OFF BOOL)
gt_pin(ENABLE_PROGRAMS OFF BOOL)
gt_pin(USE_STATIC_MBEDTLS_LIBRARY ON BOOL)
gt_pin(USE_SHARED_MBEDTLS_LIBRARY OFF BOOL)
gt_pin(MBEDTLS_FATAL_WARNINGS OFF BOOL)
gt_pin(GEN_FILES OFF BOOL)
gt_pin(DISABLE_PACKAGE_CONFIG_AND_INSTALL ON BOOL)
# Appended to the default mbedtls_config.h by every TU that includes an Mbed TLS header (the define is PUBLIC
# on the mbed* targets).  Only the file name goes on the command line; its directory is added below.
gt_pin(MBEDTLS_USER_CONFIG_FILE "gt_mbedtls_user_config.h" FILEPATH)
if(NOT WIN32)
  gt_pin(LINK_WITH_PTHREAD ON BOOL)
endif()
set(GT_MBEDTLS_CONFIG_DIR "${PROJECT_SOURCE_DIR}/config")
# Directory-scoped: inherited by the mbedtls and curl subtrees added below (both compile Mbed TLS headers).
include_directories(BEFORE SYSTEM "${GT_MBEDTLS_CONFIG_DIR}")

# Upstream declares cmake_minimum_required(VERSION 3.5.1); silence CMake 4's "< 3.10" deprecation notice there only.
set(CMAKE_POLICY_VERSION_MINIMUM 3.10)
add_subdirectory(${GT_TP}/mbedtls ${CMAKE_CURRENT_BINARY_DIR}/mbedtls EXCLUDE_FROM_ALL)
unset(CMAKE_POLICY_VERSION_MINIMUM)
# clang >= 21: ssl_tls13_keys.c builds its TLS 1.3 HKDF labels as intentionally non-NUL-terminated char arrays
# (-Wunterminated-string-initialization).  Upstream idiom, not a bug: silence just that diagnostic there.
include(CheckCCompilerFlag)
check_c_compiler_flag(-Wno-unterminated-string-initialization GT_CC_HAS_WNO_UNTERMINATED_STRING_INIT)
if(GT_CC_HAS_WNO_UNTERMINATED_STRING_INIT AND NOT MSVC)
  foreach(_gt_mbed mbedtls mbedx509 mbedcrypto)
    target_compile_options(${_gt_mbed} PRIVATE -Wno-unterminated-string-initialization)
  endforeach()
endif()

add_library(gt_mbedtls INTERFACE)
target_link_libraries(gt_mbedtls INTERFACE mbedtls mbedx509 mbedcrypto)
target_include_directories(gt_mbedtls SYSTEM INTERFACE ${GT_TP}/mbedtls/include "${GT_MBEDTLS_CONFIG_DIR}")

# ---------------------------------------------------------------------------------------------------------
# curl 8.23.0 (libcurl only; HTTP + HTTPS; mbedTLS; zlib)
# ---------------------------------------------------------------------------------------------------------
# find_package(ZLIB) inside curl -> gt_zlib.  CMake >= 3.24 consults CMAKE_FIND_PACKAGE_REDIRECTS_DIR before
# any Find-module / system search, so the host zlib can never be picked up.
add_library(ZLIB::ZLIB ALIAS gt_zlib)
file(WRITE "${CMAKE_FIND_PACKAGE_REDIRECTS_DIR}/zlib-config.cmake"
"# Generated by GridTrader cmake/deps: redirect find_package(ZLIB) to the vendored gt_zlib target.
set(ZLIB_FOUND TRUE)
set(ZLIB_VERSION \"1.3.1\")
set(ZLIB_VERSION_STRING \"1.3.1\")
set(ZLIB_INCLUDE_DIR \"${GT_TP}/zlib\")
set(ZLIB_INCLUDE_DIRS \"${GT_TP}/zlib\")
set(ZLIB_LIBRARY ZLIB::ZLIB)
set(ZLIB_LIBRARIES ZLIB::ZLIB)
")
file(WRITE "${CMAKE_FIND_PACKAGE_REDIRECTS_DIR}/zlib-config-version.cmake"
"set(PACKAGE_VERSION \"1.3.1\")
set(PACKAGE_VERSION_COMPATIBLE TRUE)
if(PACKAGE_FIND_VERSION STREQUAL PACKAGE_VERSION)
  set(PACKAGE_VERSION_EXACT TRUE)
endif()
")

# curl's CMake/FindMbedTLS.cmake: pre-seeded inputs skip every pkg-config / find_library search and make
# CURL::mbedtls link our in-tree mbedtls/mbedx509/mbedcrypto targets.
gt_pin(MBEDTLS_INCLUDE_DIR "${GT_TP}/mbedtls/include" PATH)
gt_pin(MBEDTLS_LIBRARY mbedtls STRING)
gt_pin(MBEDX509_LIBRARY mbedx509 STRING)
gt_pin(MBEDCRYPTO_LIBRARY mbedcrypto STRING)
# DES (NTLM only) probe would try_compile against not-yet-built targets; NTLM is disabled anyway.
set(HAVE_MBEDTLS_DES_CRYPT_ECB 0 CACHE INTERNAL "Pinned by GridTrader cmake/deps")

gt_pin(BUILD_SHARED_LIBS OFF BOOL)
gt_pin(BUILD_STATIC_LIBS ON BOOL)
gt_pin(BUILD_CURL_EXE OFF BOOL)
gt_pin(BUILD_TESTING OFF BOOL)
gt_pin(BUILD_EXAMPLES OFF BOOL)
gt_pin(BUILD_LIBCURL_DOCS OFF BOOL)
gt_pin(BUILD_MISC_DOCS OFF BOOL)
gt_pin(ENABLE_CURL_MANUAL OFF BOOL)
gt_pin(CURL_DISABLE_INSTALL ON BOOL)
gt_pin(CURL_ENABLE_EXPORT_TARGET OFF BOOL)
gt_pin(PICKY_COMPILER OFF BOOL)
gt_pin(CURL_WERROR OFF BOOL)
gt_pin(CURL_USE_PKGCONFIG OFF BOOL)
gt_pin(CURL_USE_CMAKECONFIG OFF BOOL)
# curl 8.23 dropped the HTTP_ONLY switch: disable every non-HTTP(S) protocol explicitly.
foreach(_gt_proto DICT FILE FTP GOPHER IMAP IPFS LDAP LDAPS MQTT POP3 RTSP SMB SMTP TELNET TFTP WEBSOCKETS)
  gt_pin(CURL_DISABLE_${_gt_proto} ON BOOL)
endforeach()
# Perl is only used for curl's man pages; finding it would pull in docs/ (not part of the vendored tree).
gt_pin(CMAKE_DISABLE_FIND_PACKAGE_Perl ON BOOL)
gt_pin(CURL_ENABLE_SSL ON BOOL)
gt_pin(CURL_USE_MBEDTLS ON BOOL)
gt_pin(CURL_USE_OPENSSL OFF BOOL)
gt_pin(CURL_USE_SCHANNEL OFF BOOL)
gt_pin(CURL_USE_WOLFSSL OFF BOOL)
gt_pin(CURL_USE_GNUTLS OFF BOOL)
gt_pin(CURL_USE_RUSTLS OFF BOOL)
gt_pin(CURL_WINDOWS_SSPI OFF BOOL)
gt_pin(CURL_USE_LIBPSL OFF BOOL)
gt_pin(CURL_USE_LIBSSH2 OFF BOOL)
gt_pin(CURL_USE_LIBSSH OFF BOOL)
gt_pin(CURL_USE_WOLFSSH OFF BOOL)
gt_pin(CURL_USE_GSSAPI OFF BOOL)
gt_pin(CURL_USE_GSASL OFF BOOL)
gt_pin(CURL_USE_LIBUV OFF BOOL)
gt_pin(CURL_ZLIB ON STRING)
gt_pin(CURL_ZSTD OFF STRING)
gt_pin(CURL_BROTLI OFF STRING)
gt_pin(USE_LIBIDN2 OFF BOOL)
gt_pin(USE_WIN32_IDN OFF BOOL)
gt_pin(USE_NGHTTP2 OFF BOOL)
gt_pin(USE_NGTCP2 OFF BOOL)
gt_pin(USE_QUICHE OFF BOOL)
gt_pin(USE_MSH3 OFF BOOL)
gt_pin(USE_OPENSSL_QUIC OFF BOOL)
gt_pin(USE_LIBRTMP OFF BOOL)
gt_pin(ENABLE_ARES OFF BOOL)
gt_pin(CURL_DISABLE_NTLM ON BOOL)
# No CA path is compiled in: the application always passes CURLOPT_CAINFO explicitly.
gt_pin(CURL_CA_BUNDLE "none" STRING)
gt_pin(CURL_CA_PATH "none" STRING)
gt_pin(CURL_CA_FALLBACK OFF BOOL)

add_subdirectory(${GT_TP}/curl ${CMAKE_CURRENT_BINARY_DIR}/curl EXCLUDE_FROM_ALL)

if(MSVC AND TARGET libcurl_object)
  # curl forces /W4 on MSVC; lib/vtls/mbedtls.c:487 initialises a bool from a curl_bit bit-field (C4244,
  # value is 0/1 so nothing is lost).  Upstream code, not ours: silence just that diagnostic for libcurl.
  target_compile_options(libcurl_object PRIVATE /wd4244)
endif()

add_library(gt_curl INTERFACE)
target_link_libraries(gt_curl INTERFACE CURL::libcurl)
