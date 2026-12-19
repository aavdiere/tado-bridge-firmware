/* mbedTLS configuration for test_tls_trust (tests/host/test_tls_trust.c):
 * the firmware's own src/tado_mbedtls_config.h, unchanged, plus what the
 * test needs around it. The client side of the test is therefore the
 * firmware's TLS: TLS 1.2 only, ECDHE-ECDSA-AES128-GCM-SHA256 on P-256,
 * no MBEDTLS_HAVE_TIME (no date checks), no SNI, 4 KB / 2 KB records. */
#ifndef MBEDTLS_TLS_CONFIG_H
#define MBEDTLS_TLS_CONFIG_H

#include "tado_mbedtls_config.h"

/* The test's in-memory server, the stand-in for tanoclo's Node TLS server
 * (vendor/mbedtls/library/ssl_tls12_server.c). Only the server uses it. */
#define MBEDTLS_SSL_SRV_C

/* The firmware has no <sys/socket.h> or <arpa/inet.h> (newlib, no lwIP
 * POSIX compat headers on its include path, cmake/CMakeLists.txt), so
 * mbedTLS parses an IP address host with its own parser
 * (vendor/mbedtls/library/x509_crt.c:2706-2728). The host has the system
 * inet_pton(); this define makes the test use the firmware's parser. */
#define MBEDTLS_TEST_SW_INET_PTON

#endif
