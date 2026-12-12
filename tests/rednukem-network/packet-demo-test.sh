#!/bin/sh
# Exercise Rednukem's production packet-demo container with the shared corpus.
set -eu
repo=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
build_dir=$(mktemp -d "${TMPDIR:-/tmp}/rednukem-packet-demo.XXXXXX")
trap 'rm -rf "$build_dir"' EXIT HUP INT TERM
sanitize=
if [ "${SANITIZE:-0}" = 1 ]; then
    sanitize='-fsanitize=address,undefined -fno-omit-frame-pointer'
fi
for source in miniz miniz_tdef miniz_tinfl; do
    "${CC:-cc}" -std=c99 -O1 -g -funsigned-char $sanitize ${CPPFLAGS:-} ${CFLAGS:-} \
        -I"$repo/source/build/include" -c "$repo/source/build/src/$source.c" -o "$build_dir/$source.o"
done
# The container treats the shared fixture's packet payloads as opaque bytes.
"${CXX:-c++}" -std=c++11 -O1 -g -funsigned-char -Wall -Wextra -Werror $sanitize \
    ${CPPFLAGS:-} ${CXXFLAGS:-} -DREDNUKEM_PACKET_DEMO_TEST \
    -I"$repo/source/rr/src" -I"$repo/source/blood/src" -I"$repo/source/build/include" \
    "$repo/tests/network/packet-demo.cpp" "$repo/source/rr/src/rnet_demo.cpp" \
    "$build_dir/miniz.o" "$build_dir/miniz_tdef.o" "$build_dir/miniz_tinfl.o" \
    ${LDFLAGS:-} -o "$build_dir/packet-demo-test"
"$build_dir/packet-demo-test" "$build_dir"
