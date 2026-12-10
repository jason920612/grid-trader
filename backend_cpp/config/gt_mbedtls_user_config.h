/*
 * GridTrader Mbed TLS user configuration.
 *
 * Included by Mbed TLS *after* the default include/mbedtls/mbedtls_config.h (MBEDTLS_USER_CONFIG_FILE is a
 * PUBLIC compile definition of the mbedcrypto/mbedx509/mbedtls targets, so the library, libcurl and our own
 * code always agree on struct layouts).
 *
 * POSIX builds enable the pthread threading layer: PSA crypto key slots / RNG and the X.509/TLS contexts are
 * only safe to share across threads with MBEDTLS_THREADING_C.  The production backend is Linux; the Windows
 * dev build keeps the upstream default (no threading layer) and must not share TLS state across threads.
 */
#ifndef GT_MBEDTLS_USER_CONFIG_H
#define GT_MBEDTLS_USER_CONFIG_H

#if !defined(_WIN32)
#define MBEDTLS_THREADING_C
#define MBEDTLS_THREADING_PTHREAD
#endif

#endif /* GT_MBEDTLS_USER_CONFIG_H */
