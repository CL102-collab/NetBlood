#!/bin/sh
# Run the combat planner without loading a map or game assets.
set -eu
repo=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
build_dir=$(mktemp -d "${TMPDIR:-/tmp}/rednukem-bot-combat.XXXXXX")
trap 'rm -rf "$build_dir"' EXIT HUP INT TERM
sanitize=
if [ "${SANITIZE:-0}" = 1 ]; then
    sanitize='-fsanitize=address,undefined -fno-omit-frame-pointer'
fi
"${CXX:-c++}" -std=c++14 -O1 -g -Wall -Wextra -Wno-unused-parameter $sanitize \
    ${CPPFLAGS:-} ${CXXFLAGS:-} -UNDEBUG -DNOASM -DDEBUG_MAIN_ARRAYS \
    -DRENDERTYPESDL=1 -DSDL_TARGET=2 -funsigned-char -ffunction-sections -fdata-sections \
    $(sdl2-config --cflags || pkg-config --cflags sdl2) \
    -I"$repo/source/rr/src" -I"$repo/source/build/include" \
    -I"$repo/source/mact/include" -I"$repo/source/audiolib/include" -I"$repo/source/glad/include" \
    "$repo/tests/rednukem-network/bot-combat.cpp" \
    ${LDFLAGS:-} -pthread -Wl,--gc-sections -o "$build_dir/bot-combat"
"$build_dir/bot-combat"
