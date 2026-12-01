#!/usr/bin/env bash
# Called inside linux.Dockerfile, once for each target architecture.
set -euo pipefail

baseline=${1:?Usage: linux-build.sh standard|nosse2 OUTPUT [JOBS] [GAME]}
output=${2:?Output directory required}
jobs=${3:-2}
game=${4:-netblood}
repository=$(cd -- "$(dirname -- "$0")/../.." && pwd)
cd "$repository"
architecture=$(dpkg --print-architecture)

case "$baseline" in standard|nosse2) ;; *) echo "Unknown CPU baseline: $baseline" >&2; exit 2 ;; esac
case "$game" in
    netblood) executable=nblood ;;
    rednukem) executable=rednukem ;;
    *) echo "Unknown package game: $game" >&2; exit 2 ;;
esac
case "$architecture" in
    amd64) build_arch=x86_64; image_arch=x86_64; cpu_flags='-march=x86-64 -mtune=generic' ;;
    i386) build_arch=i386; image_arch=i686; cpu_flags='-march=pentium4 -mtune=generic -msse2 -mfpmath=sse' ;;
    armhf) build_arch=armv7l; image_arch=armhf; cpu_flags='-march=armv7-a -mfpu=vfpv3-d16 -mfloat-abi=hard' ;;
    arm64) build_arch=arm64; image_arch=arm64; cpu_flags='-march=armv8-a' ;;
    *) echo "Unsupported Debian architecture: $architecture" >&2; exit 2 ;;
esac
vulkan=1
allocator=1
sse2=1
if [[ "$baseline" == nosse2 ]]; then
    [[ "$architecture" == i386 ]] || { echo 'nosse2 requires Debian i386.' >&2; exit 2; }
    # Debian 12's i386 runtime baseline is i686; unlike Debian 13, it does not
    # require SSE2. Its optimized libraries select implementations at runtime.
    # Do not use a newer Debian image for this target without revisiting this.
    cpu_flags='-march=i686 -mtune=generic -mno-sse -mno-sse2 -mfpmath=387'
    vulkan=0
    allocator=0
    sse2=0
    image_arch=i686-nosse2
fi

: "${APPIMAGE_VERSION:?Set APPIMAGE_VERSION to the package version}"
: "${NETBLOOD_REVISION:?Set NETBLOOD_REVISION to the source commit}"
: "${SOURCE_DATE_EPOCH:?Set SOURCE_DATE_EPOCH to the source commit timestamp}"
[[ "$NETBLOOD_REVISION" =~ ^[0-9a-f]{40}$ ]] || { echo 'Invalid source revision.' >&2; exit 2; }
[[ "$SOURCE_DATE_EPOCH" =~ ^[0-9]+$ && "$jobs" =~ ^[1-9][0-9]*$ ]] || { echo 'Invalid timestamp or job count.' >&2; exit 2; }
mkdir -p "$output"
output=$(cd "$output" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

lto_workers=$jobs
# Common.mak treats literal LTO=1 as "enabled with 12 workers". GCC accepts 01
# as an explicit single worker, preserving BUILD_JOBS=1 on small CI runners.
[[ "$jobs" != 1 ]] || lto_workers=01
make -j"$jobs" "$executable" PLATFORM=LINUX ARCH="$build_arch" NOASM=1 NETCODE=1 \
    USE_SSE2="$sse2" \
    OPTOPT="$cpu_flags" USE_VULKAN="$vulkan" USE_MIMALLOC="$allocator" \
    HAVE_GTK2=1 LTO="$lto_workers" VC_REV=ci VC_HASH="${NETBLOOD_REVISION:0:9}"
file "$executable"
readelf -h "$executable"
# Help runs before assets are needed, and catches missing runtime libraries.
if ! SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy timeout 90 "./$executable" -dedicated '-?' \
    > "$work/help.txt" 2>&1 || ! grep -Fq "Usage: $executable " "$work/help.txt"; then
    cat "$work/help.txt" >&2
    echo 'Packaged executable failed the startup smoke check.' >&2
    exit 1
fi
if [[ "$baseline" == nosse2 ]]; then
    # Audit all engine/static-code sections. Shared Debian libraries may contain
    # CPUID-dispatched SIMD implementations; the CPU smoke below exercises their
    # baseline selection instead of rejecting those unreachable instructions.
    python3 - "$executable" <<'PY'
from pathlib import Path
import runpy
import sys
verify = runpy.run_path("platform/ci/windows-verify.py")["verify_no_sse2"]
verify(Path(sys.argv[1]), "objdump")
print("Verified engine instruction baseline: no SSE2 or newer instructions")
PY
    # Enforce the advertised CPU baseline against the executable and its actual
    # dynamically loaded Debian libraries, rather than checking flags alone.
    if ! SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy \
        timeout 90 qemu-i386 -cpu pentium3 "./$executable" -dedicated '-?' \
        > "$work/help-pentium3.txt" 2>&1 || ! grep -Fq "Usage: $executable " "$work/help-pentium3.txt"; then
        cat "$work/help-pentium3.txt" >&2
        echo 'Executable failed the Pentium III (no SSE2) startup smoke check.' >&2
        exit 1
    fi
fi

platform/ci/appimage-build.sh "$repository/$executable" "$output" "$game" "$image_arch" "$APPIMAGE_VERSION"
