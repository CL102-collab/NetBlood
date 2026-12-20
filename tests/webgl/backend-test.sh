#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail

here=$(cd -- "$(dirname -- "$0")" && pwd)
root=$(cd -- "$here/../.." && pwd)
src=$root/source/build/src
work=$(mktemp -d "${TMPDIR:-/tmp}/netblood-webgl.XXXXXX")
trap 'rm -rf -- "$work"' EXIT

# Embed the same GLSL strings as the normal .glsl rule in GNUmakefile.
for shader in ambient_occlusion realtime_lighting; do
    {
        printf 'char const *%s = R"shader(\n' "$shader"
        cat "$src/$shader.glsl"
        printf '\n)shader";\n'
    } > "$work/$shader.cpp"
done

em++ -std=c++14 -O2 -DUSE_WEBGL -I"$root/source/build/include" \
    "$here/backend.cpp" "$src/webgl_renderer.cpp" "$src/webgl_lighting.cpp" \
    "$work/ambient_occlusion.cpp" "$work/realtime_lighting.cpp" -o "$work/backend.mjs" \
    -pthread -sPTHREAD_POOL_SIZE=2 -sPROXY_TO_PTHREAD=1 -sOFFSCREENCANVAS_SUPPORT=1 \
    '-sOFFSCREENCANVASES_TO_PTHREAD=#canvas' -sUSE_SDL=2 -sEXIT_RUNTIME=1 -sASSERTIONS=1 \
    -sMIN_WEBGL_VERSION=2 -sMAX_WEBGL_VERSION=2 -sENVIRONMENT=web,worker -sMODULARIZE=1 -sEXPORT_ES6=1 \
    --embed-file "$src/vulkan_polymost.vert@/assets/vulkan_polymost.vert" \
    --embed-file "$src/vulkan_polymost.frag@/assets/vulkan_polymost.frag"

node "$here/backend-test.mjs" "$work"
