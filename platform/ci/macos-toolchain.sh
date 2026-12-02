#!/usr/bin/env bash
# Prepare a Darwin sysroot and target compiler commands on Linux.
set -euo pipefail
toolchain=${1:?Usage: macos-toolchain.sh TOOLCHAIN_DIRECTORY}
llvm_suffix=${LLVM_SUFFIX:--20}
for tool in clang clang++ ld64.lld llvm-ar; do
    command -v "$tool$llvm_suffix" >/dev/null || {
        echo "Missing macOS cross-build tool: $tool$llvm_suffix" >&2
        exit 1
    }
done

sdk_name=MacOSX15.5.sdk
sdk_sha256=c15cf0f3f17d714d1aa5a642da8e118db53d79429eb015771ba816aa7c6c1cbd
mkdir -p "$toolchain/bin"
staging=$(mktemp -d "$toolchain/.staging.XXXXXX")
trap 'rm -rf -- "$staging"' EXIT
fetch_pinned() {
    local url=$1 checksum=$2 destination=$3
    curl --fail --location --retry 3 --output "$destination" "$url"
    printf '%s  %s\n' "$checksum" "$destination" | sha256sum --check --strict
}
if [[ ! -d "$toolchain/$sdk_name" ]]; then
    sdk_archive=$staging/$sdk_name.tar.xz
    fetch_pinned "https://github.com/joseluisq/macosx-sdks/releases/download/15.5/$sdk_name.tar.xz" \
        "$sdk_sha256" "$sdk_archive"
    tar -xf "$sdk_archive" -C "$staging" --no-same-owner --no-same-permissions
    test -f "$staging/$sdk_name/usr/lib/libSystem.tbd"
    mv -T "$staging/$sdk_name" "$toolchain/$sdk_name"
fi
test -f "$toolchain/$sdk_name/usr/lib/libSystem.tbd"

# Linux Clang has no Darwin compiler-rt. The SDK's libSystem provides the
# arithmetic builtins, but Objective-C availability checks need this runtime.
runtime_url=https://raw.githubusercontent.com/llvm/llvm-project/llvmorg-20.1.8/compiler-rt
runtime_source=os_version_check.c
runtime_license=compiler-rt-LICENSE.txt
runtime_source_sha=37accdfb259f9228c1e5049e8bc3dcc2c996fa17c7fda542eed977237af71a9e
runtime_license_sha=1a8f1058753f1ba890de984e48f0242a3a5c29a6a8f2ed9fd813f36985387e8d
if [[ ! -f "$toolchain/$runtime_source" || ! -f "$toolchain/$runtime_license" ]]; then
    fetch_pinned "$runtime_url/lib/builtins/$runtime_source" "$runtime_source_sha" "$staging/$runtime_source"
    fetch_pinned "$runtime_url/LICENSE.TXT" "$runtime_license_sha" "$staging/$runtime_license"
    mv -f "$staging/$runtime_source" "$staging/$runtime_license" "$toolchain/"
fi
printf '%s  %s\n' "$runtime_source_sha" "$toolchain/$runtime_source" \
    "$runtime_license_sha" "$toolchain/$runtime_license" | sha256sum --check --strict

for arch in x86_64 arm64; do
    mkdir -p "$toolchain/lib/$arch"
    "clang$llvm_suffix" --target="$arch-apple-macos11.0" -isysroot "$toolchain/$sdk_name" \
        -fPIC -fvisibility=hidden -O2 -c "$toolchain/$runtime_source" -o "$staging/$runtime_source.o"
    "llvm-ar$llvm_suffix" rcs "$staging/libclang_rt.osx.a" "$staging/$runtime_source.o"
    mv -f "$staging/libclang_rt.osx.a" "$toolchain/lib/$arch/"
done

cat > "$staging/clang-macos" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
toolchain=$(cd -- "$(dirname -- "$0")/.." && pwd -P)
name=${0##*/}
arch=${name%%-*}
compiler=${name#*-}
llvm_suffix=${LLVM_SUFFIX:--20}
linker=$(command -v "ld64.lld$llvm_suffix")
exec "$compiler$llvm_suffix" --target="$arch-apple-macos11.0" -isysroot "$toolchain/MacOSX15.5.sdk" \
    --start-no-unused-arguments -fuse-ld=lld "--ld-path=$linker" --end-no-unused-arguments \
    "$@" --start-no-unused-arguments -Xlinker "$toolchain/lib/$arch/libclang_rt.osx.a" --end-no-unused-arguments
EOF
chmod +x "$staging/clang-macos"
mv -f "$staging/clang-macos" "$toolchain/bin/clang-macos"
for arch in x86_64 arm64; do
    ln -sfn clang-macos "$toolchain/bin/$arch-clang"
    ln -sfn clang-macos "$toolchain/bin/$arch-clang++"
done
