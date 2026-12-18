# picotls in NNBuild

TLS 1.3, used by quicly (`source/quicly`) for players who join a host from a
web browser over WebTransport. Only the "minicrypto" backend is here: it is
self-contained C, so the game needs no OpenSSL or other system library.
MIT licence, see `LICENSE`.

- Upstream: https://github.com/h2o/picotls
- Commit: `e999a3d9980843905b6c3b0f519c8a59fa45efdb` (2026-11-17)

This is newer than the commit quicly's submodule names
(`4b8e8715a181ca560d1740ed391509f789158867`), to include the fixes made since.

## What is here

| Path | What |
| --- | --- |
| `include/picotls.h`, `include/picotls/minicrypto.h` | the interface |
| `lib/picotls.c`, `lib/hpke.c` | TLS itself |
| `lib/cifra.c`, `lib/cifra/{aes128,aes256,chacha20,x25519}.c`, `lib/uecc.c` | the minicrypto backend: glue between TLS and the two libraries below |
| `deps/cifra/src/` | cifra: AES, GCM, ChaCha20, Poly1305, SHA-2, HMAC, Curve25519. CC0, see `deps/cifra/COPYING` |
| `deps/micro-ecc/` | micro-ecc: the P-256 curve, for the certificate's signature. BSD 2-clause, see `deps/micro-ecc/LICENSE.txt` |

All files are upstream's, unchanged.

Left out:

- the OpenSSL, mbedTLS, Windows bcrypt and "fusion" backends, certificate
  compression, PEM and ASN.1 reading (the game's key and certificates are
  built in as plain bytes), tests, tools and build files;
- `lib/cifra/random.c`, which supplies `ptls_minicrypto_random_bytes()`.
  `webnet_wt.cpp` defines that function instead and takes random numbers
  straight from the operating system (on Windows through `RtlGenRandom`, which
  exists on Windows XP; upstream's file would use bcrypt there). cifra's
  `drbg.c`, which only that file needs, is left out with it;
- the parts of cifra and micro-ecc that minicrypto does not use (other
  ciphers and hashes, their tests, micro-ecc's AVR assembly and its optional
  faster ARM multiplication).

## Local changes

None.

## Building

Compile as C (`-std=gnu11`), with

    -Isource/picotls/include -Isource/picotls/deps/cifra/src -Isource/picotls/deps/cifra/src/ext
    -Isource/picotls/deps/micro-ecc -DPTLS_HAVE_LOG=0

and, on Windows, `-Isource/quicly/win32-compat` in front and
`-include source/quicly/win32-compat/posix_memalign.h` (see
`source/quicly/README.nnbuild.md`). The files to compile:

    lib/picotls.c lib/hpke.c lib/cifra.c lib/uecc.c
    lib/cifra/aes128.c lib/cifra/aes256.c lib/cifra/chacha20.c lib/cifra/x25519.c
    deps/micro-ecc/uECC.c
    deps/cifra/src/{aes,blockwise,chacha20,chash,curve25519,gcm,gf128,hmac,modes,poly1305,sha256,sha512}.c

Two of these files share a name (`chacha20.c`, in `lib/cifra` and in
`deps/cifra/src`): object files must keep their directories apart.

Do not compile `deps/cifra/src/curve25519.tweetnacl.c`; `curve25519.c` includes it.

Do not define `_WINDOWS` for MinGW: that selects upstream's Visual Studio
port, which wants a header that is not here. Without it the code builds with
MinGW's own POSIX headers plus `source/quicly/win32-compat`.

On 32-bit ARM micro-ecc would use inline assembly (`asm_arm.inc`). The game's
makefile passes `-DuECC_PLATFORM=0` there, which selects plain C: the assembly
has not been tried with this build, and the C is fast enough for the one
signature a connection needs.
