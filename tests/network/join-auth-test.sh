#!/bin/sh
set -eu
repo=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
binary=$(mktemp "${TMPDIR:-/tmp}/netblood-join-auth.XXXXXX")
trap 'rm -f "$binary"' EXIT
"${CXX:-c++}" -std=c++14 -Wall -Wextra -Werror ${CPPFLAGS:-} ${CXXFLAGS:-} \
    -I"$repo/source/build/include" "$repo/tests/network/join-auth.cpp" ${LDFLAGS:-} -o "$binary"
"$binary"
