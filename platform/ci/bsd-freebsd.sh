#!/usr/bin/env bash
# Run in the FreeBSD 14.5 amd64 VM, hosted by an Ubuntu Actions runner.
set -euo pipefail
cd "$(dirname "$0")/../.."
repo=$PWD
[[ $(uname -s) == FreeBSD && $(uname -m) == amd64 ]] || {
    echo 'Requires the FreeBSD amd64 VM.' >&2; exit 1;
}
work=${NETBLOOD_BUILD_ROOT:-$repo/.ci-build/freebsd}
stage_root=$work/stage
mkdir -p "$work" "$repo/dist"
gmake -j"${BUILD_JOBS:-2}" "$work/nblood" "$work/rednukem" \
    PLATFORM=BSD ARCH=x86_64 CC=clang CXX=clang++ NOASM=1 \
    obj="$work/obj" blood_game="$work/nblood" rr_game="$work/rednukem" LTO=0 \
    HAVE_GTK2=0 USE_VULKAN=1 DEPENDENCY_PREFIX=/usr/local \
    SDLCONFIG=/usr/local/bin/sdl2-config 'OPTOPT=-march=x86-64 -mtune=generic' \
    'VULKAN_CFLAGS=-I/usr/local/include' \
    'CUSTOMOPT=-Wl,-rpath,/usr/local/lib'

package_game() {
    local game=$1 binary=$2 name=$3 game_data=$4
    local stage=$stage_root/$game archive=$repo/dist/$game-freebsd-amd64.tar.xz
    file "$work/$binary" | tee "$work/$game-binary-format.txt"
    grep -q 'ELF 64-bit.*x86-64' "$work/$game-binary-format.txt"
    "$work/$binary" -dedicated '-?' > "$work/$game-smoke.log" 2>&1
    grep -q 'Usage:' "$work/$game-smoke.log"
    python3 platform/ci/package.py stage --game "$game" --destination "$stage"
    ldd "$work/$binary" | tee "$stage/runtime-libraries.txt"
    if grep -q 'not found' "$stage/runtime-libraries.txt"; then exit 1; fi
    install -m 755 "$work/$binary" "$stage/$binary"
    pkg info sdl2 flac libvpx vulkan-loader > "$stage/dependency-versions.txt"
    cat > "$stage/INSTALL.txt" <<EOF
$name for FreeBSD 14.5 or later, amd64.

Install the runtime libraries with:
  pkg install sdl2 flac libvpx vulkan-loader
Install the Vulkan/OpenGL driver appropriate to your GPU separately.

Extract this directory anywhere, then run the game with your own $game_data files.
  ./$binary -j /path/to/game-data
EOF
    tar -cJf "$archive" -C "$stage_root" "$game"
    sha256 "$archive"
}
package_game netblood nblood NetBlood "Blood 1.21"
package_game rednukem rednukem Rednukem "Duke Nukem 3D"
