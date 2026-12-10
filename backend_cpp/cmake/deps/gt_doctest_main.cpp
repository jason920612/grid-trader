// doctest runner: the implementation + main() are compiled once into gt_doctest; test TUs only include the header.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-W#warnings"  // doctest 2.4.11 includes <ciso646> (removed in C++20) on clang
#endif
#include <doctest/doctest.h>
#if defined(__clang__)
#pragma clang diagnostic pop
#endif
