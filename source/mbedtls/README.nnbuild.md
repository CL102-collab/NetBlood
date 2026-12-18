# Mbed TLS in NNBuild

This folder holds the part of [Mbed TLS](https://github.com/Mbed-TLS/mbedtls)
that the game's WebRTC host uses (`source/build/src/webnet_rtc.cpp`): a DTLS 1.2
server, and the HMAC functions that STUN and SCTP cookies need.

- Upstream: https://github.com/Mbed-TLS/mbedtls, branch `mbedtls-3.6`
- Commit: `7405a0a8a068e6d84e758578e08eee0559348f46` (23 November 2026, shortly
  after the 3.6.8 release)
- Licence: Apache-2.0 OR GPL-2.0-or-later, at the user's choice; see `LICENSE`.
  NNBuild takes it under GPL-2.0-or-later. The notices in the files are kept.

## What is here

- `library/`: 29 of upstream's 105 source files, and the internal headers they
  include.
- `include/mbedtls/`, `include/psa/`: the public headers those files include.
- `LICENSE`: upstream's, unchanged.

The source files:

    aes asn1parse asn1write bignum bignum_core cipher cipher_wrap constant_time
    ecdh ecdsa ecp ecp_curves gcm md oid pk pk_ecc pk_wrap pkparse platform
    platform_util sha1 sha256 ssl_ciphersuites ssl_msg ssl_tls ssl_tls12_server
    x509 x509_crt

## What was left out

Everything else in upstream: the other 76 library files (TLS client, TLS 1.3,
RSA, PSA crypto, the entropy collector and random generators, other ciphers,
hashes and curves, PEM, certificate writing, sockets, timing, threading,
debugging and error text), all generated files, and the tests, programs,
scripts, documentation and build files.

## What differs from upstream

Two files. Everything else is byte for byte the upstream file.

1. `include/mbedtls/mbedtls_config.h` is replaced by NNBuild's own
   configuration. It turns on only: a DTLS 1.2 server with ECDHE-ECDSA on P-256
   and AES-128-GCM, parsing of an X.509 certificate and its key, SHA-1 and
   SHA-256. Randomness comes from a function the game passes in, which reads
   the operating system's generator.

2. `library/platform.c` has one changed line (marked `NNBuild:`): under MinGW,
   `mbedtls_platform_win32_vsnprintf()` calls `vsnprintf()` instead of
   `vsnprintf_s()`. Windows XP's C runtime has no `vsnprintf_s`, and a program
   that imports it does not start there. The branch it now takes is upstream's
   own, written for compilers without `vsnprintf_s`.

For the same reason the configuration sets `MBEDTLS_TEST_SW_INET_PTON` on
Windows, so that the system's `inet_pton()` (also missing from XP) is not used.

## Building

Compile every file in `library/` as C, with `include/` on the include path and
nothing else: no defines, no generated files, no other libraries.

    cc -std=gnu11 -w -Isource/mbedtls/include -c source/mbedtls/library/<file>.c

`tests/webnet/rtc/Makefile` does exactly this, for Linux and, with MinGW, for
32-bit and 64-bit Windows.

## Updating

Copy the same files from a newer `mbedtls-3.6` commit, keep
`include/mbedtls/mbedtls_config.h`, and make the `platform.c` change again. If
a file now includes a header that is not here, the compiler says which one.
Then run `tests/webnet/rtc/run.sh`, and check a 32-bit Windows build with
`platform/check-windows-xp.sh`.
