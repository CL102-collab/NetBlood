# Validation and packages

The GitHub Actions **Build** workflow runs automatically for pull requests.
Updating a branch with an open PR runs its PR checks. Run **Build** manually
to test and package a branch without publishing, or run **Release** to test,
package, tag, and publish it. All Windows binaries are cross-compiled on Ubuntu.
The obsolete Windows-hosted AppVeyor configuration has been removed; GitHub
Actions is the maintained validation and packaging pipeline.

## Workflow dependencies

Workflow YAML uses exact action release tags. The generated
`.github/workflows/actions.lock` pins the corresponding commits and nested
action dependencies. **Verify workflow lockfile** runs on pushes to `main`
and can run manually. Build calls it before compiling, including builds for
pull requests and releases. Dependabot updates the lockfile when it bumps an
action in a locked workflow.

After adding or changing a workflow action, run `gh actions-lock` from the
repository root and review the workflow and lockfile diffs together. Use
`gh actions-lock --verify` to check the lockfile against GitHub without writing
changes, or `gh actions-lock --verify-local` for an offline coverage check.

## Required CI checks

The first job builds NBlood and Rednukem with GCC 13 and LTO. It then runs
standalone regressions for both games with ASan/UBSan, URI registration checks,
and pipeline integrity tests. After that job succeeds, CI runs five shards.

- Reproducible shader compilation against the checked-in SPIR-V.
- Windows URI registration and Discord named-pipe tests, cross-compiled and run
  under Wine on Linux in a disposable prefix. Wine checks dispatch through an
  explicit registry-class mirror.
- Vulkan and OpenGL backend checks, including validation layers and shadow mesh
  generation.
- Rednukem multiplayer and Discord Rich Presence, each in its own shard using
  a checksum-verified Duke Nukem 3D 1.3D shareware `DUKE3D.GRP`.

The standalone, shader, Windows runtime, and backend checks use repository
fixtures and build tools. Every packaging job depends on the standalone checks
and all five shards. CI retains test logs and JSON reports for 14 days, including
on failure.

Use the same commands to run the CI checks locally. The composite action at
`.github/actions/validation-environment/action.yml` lists the Linux dependencies.
The Windows runtime shard also needs MinGW and Wine from the Build workflow.
See [Duke Nukem 3D](#duke-nukem-3d) for the Rednukem integration commands.

```sh
SANITIZE=1 python3 platform/ci/validate.py --suite unit --output /tmp/netblood-unit-results
python3 platform/ci/validate.py --suite backend --output /tmp/netblood-backend-results
python3 platform/ci/validate.py --suite windows-runtime --output /tmp/netblood-windows-results
bash platform/ci/validate-shaders.sh /tmp/netblood-shader-tools \
  --output /tmp/netblood-shader-results
```

## Local checks with game data

You can run the game-level integration suites locally with a built executable and
the corresponding game data directory. They cover rendered output and
renderer switching, save previews, live multiplayer and content transfer,
and Discord invitations. `platform/ci/validate.py --help` lists all suites.
Choose a new `--output` directory for each run. Graphical shards create their
own Xvfb display and default to Mesa lavapipe for Vulkan.

### Blood 1.21

Point `--data-dir` to a directory containing your Blood 1.21 game files. For
strict playback of the 144 DOS regression demos, build NBlood with GCC 14 or
earlier and LTO, then pass `--require-all`. Strict validation requires every
recording to pass with zero skips.
[Demo validation guide](../../tests/demo-validation/README.md)

```sh
make -j2 nblood CC=gcc-13 CXX=g++-13 LTO=2
python3 tests/demo-validation/run.py --binary ./nblood \
  --data-dir /path/to/blood121 --require-all
python3 platform/ci/validate.py --suite network --binary ./nblood \
  --data-dir /path/to/blood121 --output /tmp/netblood-network-results
python3 platform/ci/validate.py --suite discord-presence --binary ./nblood \
  --data-dir /path/to/blood121 --output /tmp/netblood-discord-results
python3 platform/ci/validate.py --suite render-ror --binary ./nblood \
  --data-dir /path/to/blood121 --output /tmp/netblood-ror-results
```

The optional local helper `fetch-test-assets.py` retrieves the Blood 1.21 disc
from Internet Archive and checks the disc and 50 extracted files against pinned
hashes. It requires `pycdlib` and C and C++ compilers. `NETBLOOD_TEST_DISC_URL`
can select a byte-identical mirror.

```sh
python3 platform/ci/fetch-test-assets.py \
  --output-dir /path/to/blood121 --cache-dir /path/to/download-cache
```

### Duke Nukem 3D

Point `--data-dir` to a directory containing `DUKE3D.GRP` from the 1.3D shareware
or 1.5 Atomic Edition release. The multiplayer suite starts a real dedicated
server and graphical clients. It covers late joins, movement, map changes, and
packet demo replay. The Rich Presence suite uses a local Discord IPC stand-in to
check default presence, cold and running invitation joins, and password retry.

```sh
make -j2 rednukem
python3 platform/ci/validate.py --suite rednukem-network --binary ./rednukem \
  --data-dir /path/to/duke3d --output /tmp/rednukem-network-results
python3 platform/ci/validate.py --suite rednukem-discord-presence --binary ./rednukem \
  --data-dir /path/to/duke3d --output /tmp/rednukem-discord-results
```

CI uses `fetch-duke-test-assets.py` to verify the Duke Nukem 3D 1.3D shareware ZIP
and extract its checksum-pinned `DUKE3D.GRP`. You can use the same helper locally
and pass the resulting directory as `--data-dir`. `NETBLOOD_TEST_DUKE_URL` can
select a byte-identical mirror. The tests supply generated maps and CON scripts.
[Rednukem integration test guide](../../tests/rednukem-network/README.md)

```sh
python3 platform/ci/fetch-duke-test-assets.py \
  --output-dir /tmp/duke13 --cache-dir /tmp/duke-downloads
```

Packages exclude the original game data. Local integration tests can copy game
files into their evidence directories. Check the directory contents before
sharing reports.

## Package matrix

Releases and manual builds with **Build uncommon** checked produce 25 packages.
Pull requests and default manual builds produce 15 packages covering Windows,
Linux x86-64, macOS, FreeBSD, and the browser. Each selected native target
produces one `netblood-` and one `rednukem-` package and records its source
revision. Players supply their own Blood or Duke Nukem 3D game data.

| Package filename suffix | Target and baseline | Build host |
| --- | --- | --- |
| `windows-x86_64.zip` | Windows 64-bit | Ubuntu, MinGW GCC |
| `windows-i686.zip` | Windows 32-bit | Ubuntu, MinGW GCC |
| `windows-xp-i686-nosse2.zip` | Windows XP 32-bit, Pentium III, no SSE2 | Ubuntu, MinGW GCC/MSVCRT |
| `windows-arm64.zip` | Windows 11 ARM64 | Ubuntu, pinned LLVM-MinGW/UCRT |
| `x.y.z-x86_64.AppImage` | Linux x86-64 | Debian 12 container |
| `x.y.z-i686.AppImage` | Linux 32-bit x86, SSE2 | Debian 12 container |
| `x.y.z-i686-nosse2.AppImage` | Linux 32-bit x86, Pentium III, no SSE2 | Debian 12 container |
| `x.y.z-armhf.AppImage` | Linux ARMv7, VFPv3-D16 hard float | Debian 12 container/QEMU |
| `x.y.z-arm64.AppImage` | Linux ARM64, ARMv8-A | Debian 12 container/QEMU |
| `macos-universal.zip` | macOS 11+, Intel and Apple Silicon | Ubuntu, macOS cross compiler |
| `freebsd-amd64.tar.xz` | FreeBSD 14.5+, amd64 | FreeBSD VM on Ubuntu |
| `netbsd-i386-nosse2.tar.xz` | NetBSD 10.1, i386/Pentium III, no SSE2 | NetBSD amd64 VM, i386 cross compiler |

Both package sets include `netblood-browser.zip` with NBlood and Rednukem as
threaded WebAssembly. Download it from the release assets or from the
`package-browser` artifact on a successful **Build** run. Extract the ZIP and use
the included launcher for your operating system with desktop Chrome or Edge.
The ZIP bundles CPython for Windows x64. Linux and macOS require Python 3.7 or
later on `PATH`. See the [browser launcher instructions](../../website/browser/README.md#play-locally).

The no-SSE2 packages provide software rendering and Polymost; Vulkan is disabled
for these legacy CPU targets. XP networking is IPv4-only because XP cannot create
the dual-stack sockets used on newer systems. Unsupported IPv6 joins show an
error. The macOS package provides software, Polymost OpenGL, and native Metal
rendering. Metal uses Apple's system framework and requires a Metal-capable GPU;
it does not use or bundle MoltenVK. Other modern targets retain Vulkan support when an
appropriate system Vulkan runtime and GPU driver are installed.

Windows dependencies are built from pinned source archives for each target.
The XP build disables the newer allocator and optimized dependency routines,
sets the Windows 5.1 subsystem, and checks PE imports and instruction usage.
Its audit rejects SSE2 and newer vector instructions throughout the executable.
The only newer scalar instructions allowed are libstdc++'s identified RDRAND and
RDSEED entropy helpers, after verifying their CPUID feature checks and conditional
selection. The package records those checks before stripping audit symbols.
The Windows 11 ARM64 package contains native ARM64 code, not an x86 emulator.

Linux AppImages support Ubuntu 16.04 LTS and later. They use a bundled glibc
and C++ runtime on hosts with glibc older than 2.36. Hosts with glibc 2.36 or
later use their system runtime. Graphics drivers and the optional Vulkan loader
come from the host. Builds use Debian 12 to retain the i686 CPU baseline, then
check startup on Ubuntu 16.04 for each architecture. The no-SSE2 AppImage also
checks the runtime and bundled game under QEMU's Pentium III CPU model.
URI and Discord handlers use the persistent AppImage path. Make the downloaded
file executable before launching it. On systems without FUSE, launch it with
`--appimage-extract-and-run`.

The macOS executable and bundled libraries are checked for both architectures.
`USE_METAL=1` is the default for macOS SDL2 builds; `USE_METAL=0` disables it.
Metal is disabled automatically on other platforms, SDL1, and software-only builds.
Select **Metal** in the startup window or graphics menu, or use `setrendermode 6`
in the game console. The selection is saved between launches.
Its Objective-C++ backend uses ARC independently of the existing Cocoa sources.
The Ubuntu packaging job cross-compiles the Metal backend and verifies that the
embedded shader source matches the checked-in Metal source. Apple's shader
compiler and the GPU tests require a Mac. On a Mac with a GPU, run
`tests/metal/backend-test.sh --require-device --output test-results/metal` to
exercise shader compilation and rendering.
The app is ad-hoc signed; notarization and a Developer ID are not configured.
FreeBSD packages include runtime installation instructions. NetBSD uses official
10.1 i386 release sets and a NetBSD cross toolchain, rebuilding its multimedia
libraries without SSE2. It audits the executable and bundled SDL2 instructions,
checks the ELF32 machine type, and runs the packaged executable through NetBSD's
32-bit compatibility support.

## Building packages locally

The package scripts are also usable outside Actions. Set source metadata when
building from an exported checkout:

```sh
export NETBLOOD_REVISION="$(git rev-parse HEAD)"
export SOURCE_DATE_EPOCH="$(git show -s --format=%ct HEAD)"
```

Windows (Linux host prerequisites are in the workflow):

```sh
python3 platform/ci/windows-build.py --target windows-xp-i686-nosse2 \
  --work-dir /tmp/netblood-windows --output dist --jobs 2
```

Pass `--game rednukem` to build the Rednukem package for the selected target.

Linux AppImage builds use Docker Buildx with QEMU/binfmt for foreign architectures.

```sh
docker buildx build --platform linux/arm64 --file platform/ci/linux.Dockerfile \
  --build-arg PACKAGE_GAME=rednukem --build-arg APPIMAGE_VERSION=1.0.0 \
  --build-arg NETBLOOD_REVISION --build-arg SOURCE_DATE_EPOCH \
  --build-arg BUILD_JOBS=2 --target artifact --output type=local,dest=dist .
```

This example builds `rednukem-1.0.0-arm64.AppImage`. Use `linux/386` and
`CPU_BASELINE=nosse2` for the older x86 CPU target. `PACKAGE_GAME` defaults
to `netblood`. Set `APPIMAGE_VERSION` to the desired `x.y.z` version.
An extra HTTPS CA can be passed with
`--secret id=proxy_ca,src=/path/to/combined-ca-bundle.pem`.

On Ubuntu x86-64, install the macOS cross-build prerequisites listed in the
workflow and run `bash platform/ci/macos.sh`. The script verifies the pinned
macOS 15.5 SDK archive and uses LLVM 20 to target macOS 11 or later. On a Mac,
the same script uses Xcode, CMake, GNU Make, pkg-config, and Python. Run
`bsd-freebsd.sh` or `bsd-netbsd.sh` inside the corresponding VM with the
prerequisite packages listed in the workflow. Each script packages both games.

## Publication

Enable **Settings → General → Releases → Enable release immutability** in the
GitHub repository. GitHub locks the assets and tags of future releases when
they are published. The workflow attaches all assets to the draft and
requires GitHub to report that the published release is immutable.

In GitHub, open **Actions → Release → Run workflow**, select the source branch,
and enter a new version such as `1.0.0`. The required input is exactly three
numeric components in `x.y.z` format. GitHub requires the workflow file to be
present on the default branch before it accepts manual dispatches.

The workflow builds and tests the commit selected at dispatch. When all 25
packages have passed verification, it creates the tag `v1.0.0` at that commit,
uploads the packages and `SHA256SUMS` to a draft, and publishes the draft after
checking the asset set and tag. An existing tag stops publication. A failure
after tag creation leaves the tag and any draft available for inspection.

AppImage filenames use the supplied version, for example
`netblood-1.0.0-x86_64.AppImage`. Standalone **Build** runs for PRs or manual
dispatch use version `0.0.0` and provide downloadable Actions artifacts.

The final release step uses GitHub's built-in token by default. If GitHub
requires authorization to modify workflow files for the selected commit,
configure the optional `RELEASE_TOKEN` secret with a token authorized to
write repository contents and workflows. Only the final release step uses it.

The build recipes and smoke checks run in CI on their named targets. Local syntax
checks or a successful Linux build do not establish that macOS, BSD, ARM, or XP
runtime compatibility has been tested; inspect the corresponding job reports.
