#!/bin/sh
set -eu
repo=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
build_dir=$(mktemp -d "${TMPDIR:-/tmp}/netblood-master-browser-test.XXXXXX")
trap 'rm -rf "$build_dir"' EXIT HUP INT TERM
sanitize=
if [ "${SANITIZE:-0}" = 1 ]; then
    sanitize='-fsanitize=address,undefined -fno-omit-frame-pointer'
fi
"${CXX:-c++}" -std=c++14 -O1 -g -funsigned-char -fno-exceptions -fno-rtti \
    -Wall -Wextra -Werror $sanitize ${CPPFLAGS:-} ${CXXFLAGS:-} -I"$repo/source/build/include" \
    "$repo/tests/network/master-browser.cpp" "$repo/source/build/src/netmaster.cpp" \
    "$repo/source/build/src/netmaster_browser.cpp" "$repo/source/build/src/enet.cpp" \
    "$repo/source/blood/src/netcountry.cpp" ${LDFLAGS:-} -pthread -o "$build_dir/master-browser"
python3 "$repo/tests/network/master-browser-test.py" "$build_dir/master-browser"
