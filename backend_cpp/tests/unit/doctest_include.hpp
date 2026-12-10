// doctest with the clang diagnostics it trips under -Wpedantic silenced locally (test TUs only).
#pragma once

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-W#warnings"  // doctest 2.4.11 includes <ciso646> (removed in C++20) on clang
#endif
#include <doctest/doctest.h>
#if defined(__clang__)
#pragma clang diagnostic pop
#endif
// clang >= 22 -Wpedantic reports __COUNTER__ (doctest's unique names) as a "C2y extension".
#if defined(__clang__) && defined(__has_warning)
#if __has_warning("-Wc2y-extensions")
#pragma clang diagnostic ignored "-Wc2y-extensions"
#endif
#endif
