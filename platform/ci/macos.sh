#!/usr/bin/env bash
# Build both architecture slices and their dependencies from pinned sources.
set -euo pipefail
cd "$(dirname "$0")/../.."
repo=$PWD
host=$(uname -s)
work=${NETBLOOD_BUILD_ROOT:-$repo/.ci-build/macos}
mkdir -p "$work/downloads" "$work/src" "$repo/dist"
work=$(cd "$work" && pwd)
export MACOSX_DEPLOYMENT_TARGET=11.0
ar=ar
ranlib=ranlib
strip=strip
nm=nm
case "$host" in
    Linux)
        jobs=${BUILD_JOBS:-$(nproc)}
        makecmd=${MAKE:-make}
        checksum=(sha256sum)
        export LLVM_SUFFIX=${LLVM_SUFFIX:--20}
        toolchain=$work/toolchain
        bash platform/ci/macos-toolchain.sh "$toolchain"
        ar=llvm-ar$LLVM_SUFFIX
        ranlib=llvm-ranlib$LLVM_SUFFIX
        strip=llvm-strip$LLVM_SUFFIX
        nm=llvm-nm$LLVM_SUFFIX
        cmake_cross_args=(-DCMAKE_SYSTEM_NAME=Darwin
            -DCMAKE_OSX_SYSROOT="$toolchain/MacOSX15.5.sdk"
            -DCMAKE_AR="$(command -v "$ar")" -DCMAKE_RANLIB="$(command -v "$ranlib")"
            -DCMAKE_INSTALL_NAME_TOOL="$(command -v "llvm-install-name-tool$LLVM_SUFFIX")")
        python3 platform/ci/embed-metal-shaders.py --check
        ;;
    Darwin)
        jobs=${BUILD_JOBS:-$(sysctl -n hw.ncpu)}
        makecmd=${MAKE:-gmake}
        checksum=(shasum -a 256)
        ;;
    *) echo "Unsupported macOS build host: $host" >&2; exit 1 ;;
esac

fetch_source() {
    local url=$1 digest=$2 name=$3
    if [[ ! -f $work/downloads/$name.tar.gz ]]; then
        curl --fail --location --retry 3 "$url" -o "$work/downloads/$name.tar.gz"
    fi
    printf '%s  %s\n' "$digest" "$work/downloads/$name.tar.gz" | "${checksum[@]}" -c -
    mkdir -p "$work/src/$name"
    tar -xzf "$work/downloads/$name.tar.gz" --strip-components=1 -C "$work/src/$name"
}
fetch_source https://github.com/libsdl-org/SDL/archive/refs/tags/release-2.30.11.tar.gz \
    cc6136dd964854e8846c679703322f3e2a341d27a06a53f8b3f642c26f1b0cfd SDL2
fetch_source https://github.com/xiph/flac/archive/refs/tags/1.4.3.tar.gz \
    0a4bb82a30609b606650d538a804a7b40205366ce8fc98871b0ecf3fbb0611ee FLAC
fetch_source https://github.com/webmproject/libvpx/archive/refs/tags/v1.14.1.tar.gz \
    901747254d80a7937c933d03bd7c5d41e8e6c883e0665fadcb172542167c7977 libvpx
for arch in x86_64 arm64; do
    prefix=$work/$arch/prefix
    mkdir -p "$prefix" "$work/$arch/vpx"
    cc=clang
    cxx=clang++
    if [[ $host == Linux ]]; then
        cc=$toolchain/bin/$arch-clang
        cxx=$toolchain/bin/$arch-clang++
    fi
    cmake_args=(-DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$prefix"
        -DCMAKE_OSX_ARCHITECTURES="$arch" -DCMAKE_OSX_DEPLOYMENT_TARGET="$MACOSX_DEPLOYMENT_TARGET"
        -DCMAKE_C_COMPILER="$cc" -DCMAKE_CXX_COMPILER="$cxx"
        -DCMAKE_INSTALL_LIBDIR=lib)
    if [[ $host == Linux ]]; then
        cmake_args+=("${cmake_cross_args[@]}")
    fi
    cmake -S "$work/src/SDL2" -B "$work/$arch/sdl" "${cmake_args[@]}" \
        -DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TEST=OFF -DSDL_TESTS=OFF
    cmake --build "$work/$arch/sdl" --parallel "$jobs"
    cmake --install "$work/$arch/sdl"
    cmake -S "$work/src/FLAC" -B "$work/$arch/flac" "${cmake_args[@]}" \
        -DBUILD_SHARED_LIBS=OFF -DBUILD_CXXLIBS=OFF -DBUILD_PROGRAMS=OFF \
        -DBUILD_EXAMPLES=OFF -DBUILD_TESTING=OFF -DBUILD_DOCS=OFF -DINSTALL_MANPAGES=OFF \
        -DWITH_OGG=OFF -DWITH_ASM=OFF
    cmake --build "$work/$arch/flac" --parallel "$jobs"
    cmake --install "$work/$arch/flac"
    (
        cd "$work/$arch/vpx"
        export CC="$cc -arch $arch" CXX="$cxx -arch $arch" LD="$cc -arch $arch"
        export AR="$ar" RANLIB="$ranlib" STRIP="$strip" NM="$nm"
        export CFLAGS="-O2 -mmacosx-version-min=$MACOSX_DEPLOYMENT_TARGET"
        export CXXFLAGS="$CFLAGS" LDFLAGS="$CFLAGS"
        "$work/src/libvpx/configure" --prefix="$prefix" --target=generic-gnu \
            --enable-pic --disable-shared --disable-examples --disable-tools \
            --disable-docs --disable-unit-tests --disable-vp8-encoder --disable-vp9-encoder
        "$makecmd" -j"$jobs"
        "$makecmd" install
    )
    # Command-line LIBDIRS overrides auto-detected Homebrew/Ports paths. The
    # dependency include directory must precede any host package manager headers.
    "$makecmd" -j"$jobs" "$work/$arch/nblood" "$work/$arch/rednukem" PLATFORM=DARWIN ARCH="$arch" \
        CC="$cc" CXX="$cxx" CLANGXXNAME="$cxx" STRIP="$strip" \
        obj="$work/$arch/obj" blood_game="$work/$arch/nblood" rr_game="$work/$arch/rednukem" \
        LTO=0 NOASM=1 HAVE_GTK2=0 USE_VULKAN=0 USE_METAL=1 POLYMER=0 \
        "DEPENDENCY_PREFIX=$prefix" \
        "SDLCONFIG=$prefix/bin/sdl2-config" \
        "LIBDIRS=-L$prefix/lib" \
        "CUSTOMOPT=-mmacosx-version-min=$MACOSX_DEPLOYMENT_TARGET" \
        LDFLAGS=-Wl,-headerpad_max_install_names
done

# Xcode's offline shader compiler and Metal runtime need a native Mac.
metal_summary=
if [[ $host == Darwin ]]; then
    metal_status=0
    metal_output=$work/metal-validation/run-$(date -u +%Y%m%dT%H%M%S)-$$
    SDL_CONFIG="$work/$(uname -m)/prefix/bin/sdl2-config" \
        bash tests/metal/backend-test.sh --output "$metal_output" || metal_status=$?
    if [[ $metal_status -eq 77 ]]; then
        metal_summary='Metal shader and backend compilation passed. Rendering requires a Metal-capable Mac.'
    elif [[ $metal_status -ne 0 ]]; then
        exit "$metal_status"
    fi
else
    metal_summary='Cross-compiled the Metal backend and verified the embedded shader source. Native Metal shader compilation and rendering tests require a Mac.'
fi
if [[ -n $metal_summary ]]; then
    echo "$metal_summary"
    if [[ -n ${GITHUB_STEP_SUMMARY:-} ]]; then
        printf '%s\n' "$metal_summary" >> "$GITHUB_STEP_SUMMARY"
    fi
fi

package_app() {
    local game=$1 app=$work/$2.app archive=$repo/dist/$1-macos-universal.zip
    python3 platform/ci/macos-bundle.py --game "$game" --build-root "$work" \
        --destination "$app" --archive "$archive"
    "${checksum[@]}" "$archive"
}
package_app netblood NetBlood
package_app rednukem Rednukem
