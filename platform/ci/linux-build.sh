#!/usr/bin/env bash
# Called inside linux.Dockerfile, once for each target architecture.
set -euo pipefail

kind=${1:?Usage: linux-build.sh deb|appimage standard|nosse2 OUTPUT [JOBS] [GAME]}
baseline=${2:?CPU baseline required}
output=${3:?Output directory required}
jobs=${4:-2}
game=${5:-netblood}
repository=$(cd -- "$(dirname -- "$0")/../.." && pwd)
cd "$repository"
architecture=$(dpkg --print-architecture)

case "$kind" in deb|appimage) ;; *) echo "Unknown package kind: $kind" >&2; exit 2 ;; esac
case "$baseline" in standard|nosse2) ;; *) echo "Unknown CPU baseline: $baseline" >&2; exit 2 ;; esac
case "$game" in
    netblood)
        executable=nblood
        resource=nblood.pk3
        desktop=linux.desktop
        description='NetBlood source port of Blood'
        original_game=Blood
        ;;
    rednukem)
        executable=rednukem
        resource=dn64widescreen.pk3
        desktop=rednukem.desktop
        description='Rednukem source port of Duke Nukem 3D'
        original_game='Duke Nukem 3D'
        ;;
    *) echo "Unknown package game: $game" >&2; exit 2 ;;
esac
case "$architecture" in
    amd64) build_arch=x86_64; cpu_flags='-march=x86-64 -mtune=generic' ;;
    i386) build_arch=i386; cpu_flags='-march=pentium4 -mtune=generic -msse2 -mfpmath=sse' ;;
    armhf) build_arch=armv7l; cpu_flags='-march=armv7-a -mfpu=vfpv3-d16 -mfloat-abi=hard' ;;
    arm64) build_arch=arm64; cpu_flags='-march=armv8-a' ;;
    *) echo "Unsupported Debian architecture: $architecture" >&2; exit 2 ;;
esac
if [[ "$kind" == appimage && ( "$architecture" != amd64 || "$baseline" != standard ) ]]; then
    echo 'The AppImage target requires standard amd64.' >&2
    exit 2
fi
vulkan=1
allocator=1
suffix=
if [[ "$baseline" == nosse2 ]]; then
    [[ "$architecture" == i386 ]] || { echo 'nosse2 requires Debian i386.' >&2; exit 2; }
    # Debian 12's i386 runtime baseline is i686; unlike Debian 13, it does not
    # require SSE2. Its optimized libraries select implementations at runtime.
    # Do not use a newer Debian image for this target without revisiting this.
    cpu_flags='-march=i686 -mtune=generic -mno-sse -mno-sse2 -mfpmath=387'
    vulkan=0
    allocator=0
    suffix=-nosse2
fi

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
    USE_SSE2="$([[ "$baseline" == nosse2 ]] && echo 0 || echo 1)" \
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

if [[ "$kind" == appimage ]]; then
    platform/ci/appimage-build.sh "$repository/$executable" "$output" "$game"
    exit
fi

package_root="$work/package"
install -Dm755 "$executable" "$package_root/usr/games/$executable"
python3 platform/ci/package.py stage --game "$game" --destination "$package_root/usr/share/games/$executable"
install -Dm644 package/common/gpl-2.0.txt "$package_root/usr/share/doc/$game/copyright"
install -Dm644 "platform/ci/$desktop" "$package_root/usr/share/applications/$game.desktop"
python3 platform/ci/linux-icon.py "$package_root/usr/share/icons/hicolor/48x48/apps/$game.png" "$game"

# Generate versioned runtime dependencies from the linked executable. GTK and
# OpenGL are loaded dynamically, so their dependencies are declared explicitly.
mkdir -p "$work/debian" "$package_root/DEBIAN"
cat > "$work/debian/control" <<EOF
Source: $game
Section: games
Priority: optional
Maintainer: NetBlood contributors <339625596+dukenukem-king@users.noreply.github.com>

Package: $game
Architecture: any
Description: $description
EOF
dependencies=$(cd "$work" && dpkg-shlibdeps -O -e"$package_root/usr/games/$executable")
[[ "$dependencies" == shlibs:Depends=* ]] || { echo 'Cannot determine runtime dependencies.' >&2; exit 1; }
dependencies=${dependencies#shlibs:Depends=}
if [[ "$vulkan" == 1 && "$dependencies" != *libvulkan1* ]]; then
    # Vulkan is loaded through SDL on demand; it need not appear in DT_NEEDED.
    dependencies+=', libvulkan1'
fi
version="0+git$(date -u -d "@$SOURCE_DATE_EPOCH" +%Y%m%d).${NETBLOOD_REVISION:0:9}"
[[ "$baseline" != nosse2 ]] || version+='+nosse2'
installed_size=$(du -sk "$package_root/usr" | cut -f1)
cat > "$package_root/DEBIAN/control" <<EOF
Package: $game
Version: $version
Architecture: $architecture
Section: games
Priority: optional
Maintainer: NetBlood contributors <339625596+dukenukem-king@users.noreply.github.com>
Homepage: https://github.com/dukenukem-king/NetBlood
Depends: $dependencies, libgtk2.0-0, libgl1
Recommends: xdg-utils
Installed-Size: $installed_size
Description: $description
 Includes the engine, multiplayer support and redistributable engine assets.
 Original $original_game game data must be supplied separately.
 CPU baseline: $baseline. Vulkan support: $vulkan.
EOF
artifact="$output/$game-debian12-${architecture}${suffix}.deb"
dpkg-deb --root-owner-group --build "$package_root" "$artifact"
dpkg-deb --info "$artifact"
dpkg-deb --contents "$artifact" > "$work/package-files.txt"
grep -Fq " ./usr/games/$executable" "$work/package-files.txt"
grep -Fq " ./usr/share/games/$executable/$resource" "$work/package-files.txt"
(cd "$output" && sha256sum "$(basename "$artifact")" > "$(basename "$artifact").sha256")
