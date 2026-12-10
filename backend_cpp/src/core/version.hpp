// GridTrader route C - build / version identity.
#pragma once

#include <string_view>
#include <version>

namespace gt::core {

inline constexpr int kVersionMajor = 0;
inline constexpr int kVersionMinor = 1;
inline constexpr int kVersionPatch = 0;
inline constexpr std::string_view kVersion = "0.1.0";
inline constexpr std::string_view kMilestone = "M1";
inline constexpr std::string_view kProductName = "GridTrader C++ backend (route C)";

// NDJSON JSON-RPC 2.0 contract spoken with broker_sidecar/{sidecar,fake_sidecar}.py (broker_sidecar/protocol.md).
inline constexpr std::string_view kSidecarProtocolVersion = "1.0";

#if defined(GT_CMAKE_VERSION_MAJOR) && defined(GT_CMAKE_VERSION_MINOR) && defined(GT_CMAKE_VERSION_PATCH)
static_assert(GT_CMAKE_VERSION_MAJOR == kVersionMajor && GT_CMAKE_VERSION_MINOR == kVersionMinor &&
                  GT_CMAKE_VERSION_PATCH == kVersionPatch,
              "src/core/version.hpp is out of sync with project(VERSION ...) in CMakeLists.txt");
#endif

#define GT_STRINGIFY_IMPL(x) #x
#define GT_STRINGIFY(x) GT_STRINGIFY_IMPL(x)

constexpr std::string_view compiler() noexcept {
#if defined(__clang__)
    return "clang " __clang_version__;
#elif defined(_MSC_VER)
    return "MSVC " GT_STRINGIFY(_MSC_FULL_VER);
#elif defined(__GNUC__)
    return "gcc " __VERSION__;
#else
    return "unknown-compiler";
#endif
}

constexpr std::string_view standard_library() noexcept {
#if defined(_LIBCPP_VERSION)
    return "libc++ " GT_STRINGIFY(_LIBCPP_VERSION);
#elif defined(__GLIBCXX__)
    return "libstdc++ " GT_STRINGIFY(__GLIBCXX__);
#elif defined(_MSVC_STL_VERSION)
    return "MSVC STL " GT_STRINGIFY(_MSVC_STL_VERSION);
#else
    return "unknown-stdlib";
#endif
}

constexpr std::string_view platform() noexcept {
#if defined(_WIN32)
    return "windows-x86_64";
#elif defined(__linux__) && defined(__x86_64__)
    return "linux-x86_64";
#elif defined(__linux__)
    return "linux";
#else
    return "unknown-platform";
#endif
}

constexpr std::string_view build_flavor() noexcept {
#if defined(__SANITIZE_ADDRESS__)
    return "asan";
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
    return "asan";
#elif defined(NDEBUG)
    return "release";
#else
    return "debug";
#endif
#elif defined(NDEBUG)
    return "release";
#else
    return "debug";
#endif
}

}  // namespace gt::core
