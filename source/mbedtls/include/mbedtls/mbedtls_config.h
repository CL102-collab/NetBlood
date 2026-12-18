/*
 *  Mbed TLS configuration for NNBuild.
 *
 *  This file replaces upstream's include/mbedtls/mbedtls_config.h. It turns on
 *  only what the game's WebRTC host needs (source/build/src/webnet_rtc.cpp):
 *
 *    - a DTLS 1.2 server, ECDHE-ECDSA key exchange on P-256, AES-128-GCM
 *    - parsing of the built-in X.509 certificate and its P-256 key
 *    - HMAC-SHA1 (STUN message integrity) and HMAC-SHA256 (SCTP cookies)
 *
 *  Everything else is left out: no TLS client, no TLS 1.3, no RSA, no PSA
 *  crypto, no entropy collector or random generator (the game gives Mbed TLS a
 *  function that reads the operating system's generator), no time or file
 *  access, no threads. See ../../README.nnbuild.md.
 *
 *  SPDX-License-Identifier: Apache-2.0 OR GPL-2.0-or-later
 */

#ifndef MBEDTLS_CONFIG_H
#define MBEDTLS_CONFIG_H

/* Use the assembly multiplication loops where the compiler and CPU allow it;
   elsewhere this falls back to plain C. */
#define MBEDTLS_HAVE_ASM

/* The platform layer. Mbed TLS refuses to build for Windows without it (it
   holds a stand-in for snprintf there); elsewhere it adds next to nothing. */
#define MBEDTLS_PLATFORM_C

/* Ciphers and hashes. */
#define MBEDTLS_AES_C
#define MBEDTLS_GCM_C
#define MBEDTLS_CIPHER_C
#define MBEDTLS_MD_C
#define MBEDTLS_SHA1_C
#define MBEDTLS_SHA256_C

/* Elliptic curves: P-256 only. */
#define MBEDTLS_BIGNUM_C
#define MBEDTLS_ECP_C
#define MBEDTLS_ECP_DP_SECP256R1_ENABLED
#define MBEDTLS_ECP_NIST_OPTIM
#define MBEDTLS_ECDH_C
#define MBEDTLS_ECDSA_C

/* Certificate and key parsing (DER only). */
#define MBEDTLS_ASN1_PARSE_C
#define MBEDTLS_ASN1_WRITE_C
#define MBEDTLS_OID_C
#define MBEDTLS_PK_C
#define MBEDTLS_PK_PARSE_C
#define MBEDTLS_X509_USE_C
#define MBEDTLS_X509_CRT_PARSE_C
#define MBEDTLS_X509_REMOVE_INFO

/* On Windows, read IP addresses in certificate names with Mbed TLS's own code,
   not with the system's inet_pton(): Windows XP does not have that function,
   and a program that imports it does not start there. (No certificate name is
   ever checked here, but the code is linked in all the same.) Upstream sets
   this switch itself when it is told to expect a Windows older than Vista; the
   game's build does not say which Windows to expect. */
#if defined(_WIN32)
#define MBEDTLS_TEST_SW_INET_PTON
#endif

/* DTLS 1.2 server. */
#define MBEDTLS_SSL_TLS_C
#define MBEDTLS_SSL_SRV_C
#define MBEDTLS_SSL_PROTO_TLS1_2
#define MBEDTLS_SSL_PROTO_DTLS
#define MBEDTLS_SSL_DTLS_ANTI_REPLAY
#define MBEDTLS_SSL_EXTENDED_MASTER_SECRET
#define MBEDTLS_KEY_EXCHANGE_ECDHE_ECDSA_ENABLED

/* A browser's handshake messages are small (the largest is a ClientHello with
   a post-quantum key share, under 2 KB) and every record fits in one UDP
   packet, so small buffers are enough. Each connection holds one of each. */
#define MBEDTLS_SSL_IN_CONTENT_LEN 4096
#define MBEDTLS_SSL_OUT_CONTENT_LEN 4096
#define MBEDTLS_SSL_DTLS_MAX_BUFFERING 8192

#endif /* MBEDTLS_CONFIG_H */
