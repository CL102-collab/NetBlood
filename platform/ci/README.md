# Validation and packages

The GitHub Actions **Build** workflow runs automatically for pull requests.
Updating a branch with an open PR runs its PR checks. Run **Build** manually
to test and package a branch without publishing, or run **Release** to test,
package, tag, and publish it. All Windows binaries are cross-compiled on Ubuntu.
The obsolete Windows-hosted AppVeyor configuration has been removed; GitHub
Actions is the maintained validation and packaging pipeline.

## Workflow dependencies

GitHub Actions uses `.github/workflows/actions.lock` to lock third-party
actions and their nested action dependencies. Build verifies the lockfile
before fetching game fixtures or compiling. Dependabot updates the lockfile
when it bumps an action in a locked workflow.

After adding or changing a workflow action, run `gh actions-lock --no-narrow`
from the repository root and review the generated changes together. Use
`gh actions-lock --verify` to check the lockfile without writing changes.

## Mandatory test gate

The first job builds NBlood and Rednukem with GCC 13 and LTO, then runs the complete legacy
Blood 1.21 demo corpus. It requires the identities of all **144** checked-in demos,
144 passes, and **zero skips**. A crash, timeout, missing asset, duplicate result,
desync, or compiler exclusion fails the job. It then runs the standalone network
regressions with ASan/UBSan, URI registration checks, and pipeline integrity tests.
Headless demo validation disables frame limiting so a missing display refresh
rate cannot stall the event loop; simulation and checksum checks are unchanged.

Only after that succeeds do the integration shards run:

- Network transport, prediction, content verification and map downloads, version
  negotiation, names and passwords, server rules, votes, teams, chat, lives,
  cinematics, scoreboard, intermission, URI/Discord joins, and STUN.
- Rednukem multiplayer with a real Duke Nukem 3D server and two graphical
  clients, including hot-join, input, map changes, and packet demo replay.
- Duke Nukem 3D Rich Presence, cold and running invitation joins, and password
  retry using a local Discord IPC stand-in. This check uses no Discord accounts.
- Vulkan backend and validation-layer checks, Polymost/Vulkan comparisons,
  rendering fixtures and room-over-room maps, renderer switching and lifecycle,
  operation without OpenGL, ambient occlusion, and save previews.
- Reproducible shader compilation against the checked-in SPIR-V.
- Windows URI registration and Discord named-pipe tests, cross-compiled and run
  under Wine on Linux in a disposable prefix. Wine's explicit registry-class
  mirror checks dispatch, not native Windows' per-user association lookup.

Polymer is not exercised. Every packaging job depends on **all** the regression
shards. There are no allow-failure or missing-data skip paths. Test logs and JSON
reports are retained for 14 days, including on failure. Integration tests use
the exact executables uploaded by the first job.

`platform/ci/validate.py --help` lists individual shards. For example:

```sh
python3 platform/ci/validate.py --suite demos --binary ./nblood \
  --data-dir /path/to/blood121 --output /tmp/netblood-demo-results
python3 platform/ci/validate.py --suite unit --output /tmp/netblood-unit-results
python3 platform/ci/validate.py --suite render-ror --binary ./nblood \
  --data-dir /path/to/blood121 --output /tmp/netblood-ror-results
```

Output directories must be new. Graphical shards create their own Xvfb display
and use Mesa lavapipe, avoiding a dependency on the runner's physical GPU. Install
the packages listed in `.github/actions/validation-environment/action.yml` to run
them locally. The shader compiler is separately pinned:

```sh
bash platform/ci/validate-shaders.sh /tmp/netblood-shader-tools \
  --output /tmp/netblood-shader-results
```

### Game data

`fetch-test-assets.py` retrieves the same Blood 1.21 disc used for the development
environment from Internet Archive. It verifies the full disc SHA256, builds a
checksum-pinned extractor, and verifies all 50 extracted test assets against the
checked-in manifest. The demo fixture archive itself remains under
`tests/demo-validation/` and is exercised in full by the demo runner.

```sh
python3 platform/ci/fetch-test-assets.py \
  --output-dir /path/to/blood121 --cache-dir /path/to/download-cache
```

CI caches the extracted data and checks its hashes on every use. A repository
variable `NETBLOOD_TEST_DISC_URL` may point to a mirror of the **same disc image**;
the expected checksums cannot be overridden. Download failures fail validation.
No credentials are needed for the default source.

Retail game files are excluded from packages and test-report artifacts. Some
runtime tests copy game files into their evidence directories, so never upload
those directories wholesale. The workflow uses an explicit log/JSON allowlist.

### Duke Nukem 3D fixtures

`fetch-duke-test-assets.py` verifies the original Duke Nukem 3D 1.3D shareware
ZIP and extracts only the checksum-pinned `DUKE3D.GRP`. The two Rednukem
integration jobs use generated test maps and CON scripts with that GRP. A
repository variable named `NETBLOOD_TEST_DUKE_URL` can select a byte-identical
mirror. The checks fail when the fixture is unavailable or changed.

```sh
make -j2 rednukem
python3 platform/ci/fetch-duke-test-assets.py \
  --output-dir /tmp/duke13 --cache-dir /tmp/duke-downloads
python3 platform/ci/validate.py --suite rednukem-network --binary ./rednukem \
  --data-dir /tmp/duke13 --output /tmp/rednukem-network-results
python3 platform/ci/validate.py --suite rednukem-discord-presence --binary ./rednukem \
  --data-dir /tmp/duke13 --output /tmp/rednukem-discord-results
```

See the [Rednukem integration test guide](../../tests/rednukem-network/README.md)
for the other scenarios that can be run locally.

## Package matrix

Every successful build produces 24 packages, one `netblood-` and one
`rednukem-` package for each target below. Each package records its source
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
| `macos-universal.zip` | macOS 11+, Intel and Apple Silicon | macOS 14 |
| `freebsd-amd64.tar.xz` | FreeBSD 14.5+, amd64 | FreeBSD VM on Ubuntu |
| `netbsd-i386-nosse2.tar.xz` | NetBSD 10.1, i386/Pentium III, no SSE2 | NetBSD amd64 VM, i386 cross compiler |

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

Linux AppImages bundle the application libraries and use the host's glibc 2.36
or later, graphics drivers, and Vulkan runtime. Builds use Debian 12 to retain
the i686 CPU baseline. The no-SSE2 AppImage uses a pinned i686 runtime and
checks the runtime and bundled game under QEMU's Pentium III CPU model.
URI and Discord handlers use the persistent AppImage path. Make the downloaded
file executable before launching it.

The macOS executable and bundled libraries are checked for both architectures.
`USE_METAL=1` is the default for macOS SDL2 builds; `USE_METAL=0` disables it.
Metal is disabled automatically on other platforms, SDL1, and software-only builds.
Select **Metal** in the startup window or graphics menu, or use `setrendermode 6`
in the game console. The selection is saved between launches.
Its Objective-C++ backend uses ARC independently of the existing Cocoa sources.
Before packaging, the macOS job compiles the Metal shader with Apple's compiler
and builds the backend tests against the same SDL2 dependency as the game. The
tests exercise rendering when the runner exposes a usable Metal device/display.
Hosted runners without one record an explicit runtime skip in the uploaded Metal
report; shader/backend compilation still has to pass. On a Mac with a GPU, run
`tests/metal/backend-test.sh --require-device --output test-results/metal` to
require the rendering checks as well. A hosted-runner skip does not establish
visual parity or GPU runtime compatibility.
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

Run `bash platform/ci/macos.sh` on macOS with Xcode, CMake, GNU Make, pkg-config,
and Python. Run `bsd-freebsd.sh` or `bsd-netbsd.sh` inside the corresponding VM
with the prerequisite packages listed in the workflow. Each macOS and BSD
script produces both packages on its corresponding host.

## Publication

Enable **Settings → General → Releases → Enable release immutability** in the
GitHub repository. GitHub locks the assets and tags of future releases when
they are published. The workflow attaches all assets to the draft and
requires GitHub to report that the published release is immutable.

In GitHub, open **Actions → Release → Run workflow**, select the source branch,
and enter a new version such as `1.0.0`. The required input is exactly three
numeric components in `x.y.z` format. GitHub requires the workflow file to be
present on the default branch before it accepts manual dispatches.

The workflow builds and tests the commit selected at dispatch. When all 24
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
