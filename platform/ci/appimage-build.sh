#!/usr/bin/env bash
# Bundle an executable built in its target architecture's Debian 12 userspace.
set -euo pipefail
binary=${1:?Usage: appimage-build.sh BINARY OUTPUT [GAME] [ARCH] [VERSION]}
output=${2:?Output directory required}
game=${3:-netblood}
image_arch=${4:-x86_64}
case "$game" in
    netblood) executable=nblood; desktop=linux.desktop ;;
    rednukem) executable=rednukem; desktop=rednukem.desktop ;;
    *) echo "Unknown package game: $game" >&2; exit 2 ;;
esac

# QEMU's binfmt rules do not match the AppImage signature in the ELF header.
# Invoke the emulator directly for ARM AppImages inside emulated containers.
appimage_runner=()
case "$image_arch" in
    x86_64)
        tool_arch=x86_64
        deploy_arch=x86_64
        multiarch=x86_64-linux-gnu
        deploy_sha=c20cd71e3a4e3b80c3483cef793cda3f4e990aca14014d23c544ca3ce1270b4d
        appimagetool_sha=ed4ce84f0d9caff66f50bcca6ff6f35aae54ce8135408b3fa33abfc3cb384eb0
        runtime_sha=2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d
        ;;
    i686|i686-nosse2)
        tool_arch=i686
        deploy_arch=i386
        multiarch=i386-linux-gnu
        deploy_sha=a2a88d142aac42db779483ca07c10dbf318b27f514691107fc88a202faae17b5
        appimagetool_sha=7ad9ff47c203aae0149b18f6df9e3018b2e2f470ea644a0413e3ded39e9e3bdb
        runtime_sha=e72ea0b140a0a16e680713238a6f30aad278b62c4ca17919c554864124515498
        ;;
    armhf)
        tool_arch=armhf
        deploy_arch=armhf
        multiarch=arm-linux-gnueabihf
        appimage_runner=(qemu-arm)
        deploy_sha=e359161979fa4bee50b92ce7102fb510299caebf34f711d983fba7a8f4bb1c2e
        appimagetool_sha=42b61cba5495d8aaf418a5c9a015a49b85ad92efabcbd3c341f1540440e4e23d
        runtime_sha=e9060d37577b8a29914ec12d8740add24e19ff29012fb1fa0f60daf62db0688d
        ;;
    arm64)
        tool_arch=aarch64
        deploy_arch=aarch64
        multiarch=aarch64-linux-gnu
        appimage_runner=(qemu-aarch64)
        deploy_sha=620095110d693282b8ebeb244a95b5e911cf8f65f76c88b4b47d16ae6346fcff
        appimagetool_sha=f0837e7448a0c1e4e650a93bb3e85802546e60654ef287576f46c71c126a9158
        runtime_sha=00cbdfcf917cc6c0ff6d3347d59e0ca1f7f45a6df1a428a0d6d8a78664d87444
        ;;
    *) echo "Unknown AppImage architecture: $image_arch" >&2; exit 2 ;;
esac
runtime_release=20251108
runtime_asset=runtime-$tool_arch
if [[ "$image_arch" == i686-nosse2 ]]; then
    # The current i686 runtime contains SSE2. Use the upstream FUSE 3 runtime
    # from commit 201654d and check the complete image on an emulated Pentium III.
    runtime_release=old
    runtime_asset=runtime-fuse3-i686
    runtime_sha=3828c777f7dec2459c375609c21e855662bef0ff6bcee3095c96e484c6494f5b
fi

repository=$(cd -- "$(dirname -- "$0")/../.." && pwd)
version=${5:-$(python3 "$repository/platform/ci/package.py" appimage-version)}
artifact_name=$(python3 "$repository/platform/ci/package.py" appimage-name \
    --game "$game" --arch "$image_arch" --version "$version")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
appdir="$work/$game.AppDir"
mkdir -p "$appdir/usr/bin" "$appdir/usr/share/applications" "$output"
output=$(cd "$output" && pwd)
install -m755 "$binary" "$appdir/usr/bin/$executable"
python3 "$repository/platform/ci/package.py" stage --game "$game" --destination "$appdir/usr/share/games/$executable"
sed 's|^Exec=/usr/games/|Exec=|' "$repository/platform/ci/$desktop" \
    > "$appdir/usr/share/applications/$game.desktop"
python3 "$repository/platform/ci/linux-icon.py" "$appdir/usr/share/icons/hicolor/48x48/apps/$game.png" "$game"

fetch_tool() {
    local url=$1 checksum=$2 destination=$3
    curl --fail --location --retry 3 --output "$destination" "$url"
    printf '%s  %s\n' "$checksum" "$destination" | sha256sum --check --strict
    chmod +x "$destination"
}
fetch_tool "https://github.com/linuxdeploy/linuxdeploy/releases/download/1-alpha-20251107-1/linuxdeploy-$deploy_arch.AppImage" \
    "$deploy_sha" "$work/linuxdeploy"
fetch_tool "https://github.com/AppImage/appimagetool/releases/download/1.9.1/appimagetool-$tool_arch.AppImage" \
    "$appimagetool_sha" "$work/appimagetool"
fetch_tool "https://github.com/AppImage/type2-runtime/releases/download/$runtime_release/$runtime_asset" \
    "$runtime_sha" "$work/runtime"

elf_architecture() {
    LC_ALL=C readelf -h "$1" | awk '/^  (Class|Data|Machine):/ { print }'
}
binary_architecture=$(elf_architecture "$binary")
runtime_architecture=$(elf_architecture "$work/runtime")
if [[ "$binary_architecture" != "$runtime_architecture" ]]; then
    echo "Executable and AppImage runtime architectures differ for $image_arch." >&2
    exit 1
fi

{
    cat <<'EOF'
#!/usr/bin/env bash
set -e
appdir=${APPDIR:-$(cd -- "$(dirname -- "$0")" && pwd)}
export APPDIR="$appdir"
export LD_LIBRARY_PATH="$appdir/usr/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export XDG_DATA_DIRS="$appdir/usr/share:${XDG_DATA_DIRS:-/usr/local/share:/usr/share}"
EOF
    printf 'exec "$appdir/usr/bin/%s" "$@"\n' "$executable"
} > "$work/AppRun"
chmod +x "$work/AppRun"
library_cache=$(ldconfig -p)
library_path() {
    awk -v name="$1" -v architecture="$multiarch" \
        '$1 == name && index($NF, "/" architecture "/") { print $NF; exit }' <<< "$library_cache"
}
# GTK is dlopened by the startup window, so it is not in the executable's DT_NEEDED.
gtk=$(library_path libgtk-x11-2.0.so.0)
[[ -n "$gtk" ]] || { echo 'GTK 2 runtime was not found.' >&2; exit 1; }
"${appimage_runner[@]}" "$work/linuxdeploy" --appimage-extract-and-run --appdir "$appdir" \
    --executable "$appdir/usr/bin/$executable" --library "$gtk" \
    --exclude-library 'libvulkan.so*' \
    --desktop-file "$appdir/usr/share/applications/$game.desktop" \
    --icon-file "$appdir/usr/share/icons/hicolor/48x48/apps/$game.png" \
    --custom-apprun "$work/AppRun"
if find "$appdir" -name 'libvulkan.so*' -print -quit | grep -q .; then
    echo 'The Vulkan loader must be supplied by the host, not bundled.' >&2
    exit 1
fi

# Keep the distribution's copyright notices alongside bundled dependencies.
# Each library is still furnished under its original license, not the game's.
notices="$appdir/usr/share/doc/$game/dependencies"
mkdir -p "$notices"
install -m644 "$repository/platform/ci/appimage-runtime-LICENSE" "$notices/appimage-runtime.txt"
while IFS= read -r -d '' library; do
    soname=$(basename "$library")
    original=$(library_path "$soname")
    owner=
    if [[ -n "$original" ]]; then
        owner=$(dpkg-query -S "$original" 2>/dev/null | head -n1 || true)
    fi
    if [[ -z "$owner" && -n "$original" ]]; then
        owner=$(dpkg-query -S "$(readlink -f "$original")" 2>/dev/null | head -n1 || true)
    fi
    if [[ -z "$owner" ]]; then
        # Private dependencies such as libpulsecommon do not appear in ldconfig.
        owner=$(dpkg-query -S "*/$soname" 2>/dev/null | head -n1 || true)
    fi
    owner=${owner%%: *}
    owner=${owner%%:*}
    if [[ -z "$owner" || ! -f "/usr/share/doc/$owner/copyright" ]]; then
        echo "Cannot find the license notice for bundled library: $soname" >&2
        exit 1
    fi
    install -m644 "/usr/share/doc/$owner/copyright" "$notices/$owner.txt"
done < <(find "$appdir/usr/lib" -type f -print0)

artifact="$output/$artifact_name"
ARCH="$tool_arch" "${appimage_runner[@]}" "$work/appimagetool" --appimage-extract-and-run --no-appstream \
    --runtime-file "$work/runtime" "$appdir" "$artifact"
chmod +x "$artifact"
smoke_check() {
    local log=$1
    shift
    if ! SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy \
        timeout 90 "$@" -dedicated '-?' > "$log" 2>&1 \
        || ! grep -Fq "Usage: $executable " "$log"; then
        cat "$log" >&2
        echo 'AppImage failed the startup smoke check.' >&2
        exit 1
    fi
}
smoke_check "$work/help.txt" "${appimage_runner[@]}" "$artifact" --appimage-extract-and-run
if [[ "$image_arch" == i686-nosse2 ]]; then
    python3 - "$repository" "$artifact" <<'PY'
from pathlib import Path
import runpy
import sys

verify = runpy.run_path(Path(sys.argv[1]) / "platform/ci/windows-verify.py")["verify_no_sse2"]
verify(Path(sys.argv[2]), "objdump")
PY
    (
        cd "$work"
        # The outer runtime and the packaged game are separate ELF executables.
        # Run both on the emulated CPU, including the image's bundled libraries.
        timeout 90 qemu-i386 -cpu pentium3 "$artifact" --appimage-extract > "$work/extract-pentium3.txt"
        extracted="$work/squashfs-root"
        smoke_check "$work/help-pentium3.txt" qemu-i386 -cpu pentium3 \
            -E "APPDIR=$extracted" -E "LD_LIBRARY_PATH=$extracted/usr/lib" "$extracted/usr/bin/$executable"
    )
    echo 'Verified the AppImage runtime and packaged game on a Pentium III CPU model.'
fi
(cd "$output" && sha256sum "$(basename "$artifact")" > "$(basename "$artifact").sha256")
