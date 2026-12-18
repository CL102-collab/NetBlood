# quicly in NNBuild

QUIC, for players who join a host from a web browser over WebTransport
(`source/build/src/webnet_wt.cpp`). MIT licence, see `LICENSE`.

- Upstream: https://github.com/h2o/quicly
- Commit: `35d5ef562116b612a0dc85829035296600896bf1` (2026-11-28)

## What is here

| Path | From |
| --- | --- |
| `lib/*.c`, `include/` | upstream, unchanged |
| `deps/klib/khash.h` | https://github.com/attractivechaos/klib at `de09fb7dff67be7c1a58e5be9fee4b4a9ca3a265`, the commit quicly's submodule names; MIT, the terms are at the top of the file |
| `win32-compat/` | **NNBuild's own**, not upstream; see below |
| `LICENSE` | upstream |

Left out: everything else (the command-line tools in `src/`, `examples/`,
tests, fuzzers, the DTrace probe definitions and the scripts that turn them
into a tracer, build files). quicly's TLS library, picotls, is a submodule
upstream and lives in `source/picotls` here.

## Local changes

None to upstream files.

`win32-compat/` holds four small headers that stand in for `<sys/socket.h>`,
`<netinet/in.h>`, `<netinet/ip.h>` and `<arpa/inet.h>` on Windows, where
quicly and picotls would otherwise not compile: both include those headers
for a few types and never open a socket. The directory goes on the include
path for Windows builds only. It also keeps `inet_ntop` and `inet_pton` out of
the program, which Windows XP does not have.

A fifth file there, `posix_memalign.h`, supplies the one function of that name
that MinGW lacks and `picotls.c` mentions. It is given to the compiler with
`-include` for the picotls source files of a Windows build; the header says
why it is safe.

## Building

Compile every file in `lib/` as C (`-std=gnu11`), with

    -Isource/quicly/include -Isource/quicly/deps/klib -Isource/picotls/include -DPTLS_HAVE_LOG=0

and, on Windows, `-Isource/quicly/win32-compat` in front. `PTLS_HAVE_LOG=0`
switches off picotls's event log, which quicly's headers would otherwise expect
to link against. Do not define `QUICLY_USE_TRACER` or `QUICLY_USE_DTRACE`: the
headers they need are generated upstream and are not here.

`assert()` is left on (no `-DNDEBUG`): quicly uses it to check its own state,
and stopping is better than carrying on with that state wrong.

## Updating

Replace `lib/` and `include/` with upstream's, take `khash.h` from the klib
commit that upstream's `deps/klib` submodule names, and update `source/picotls`
to a commit at least as new as upstream's `deps/picotls`. Then run
`tests/webnet/wt/run.sh`.
