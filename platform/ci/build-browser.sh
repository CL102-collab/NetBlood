#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
set -eo pipefail

sdk=${1:?Pass the directory in which to install the Emscripten SDK}
emsdk_version=4.0.23
emsdk_commit=c0bb220cb6e6f4e0fabb6f6db9efd53390ef5e56

git init -q "$sdk"
git -C "$sdk" fetch --no-tags --depth=1 https://github.com/emscripten-core/emsdk.git "$emsdk_commit"
git -C "$sdk" checkout --detach FETCH_HEAD
"$sdk/emsdk" install "$emsdk_version"
"$sdk/emsdk" activate "$emsdk_version"
source "$sdk/emsdk_env.sh"

make -j"$(nproc)" PLATFORM=WEB NOOPENGL=0 web
make -j"$(nproc)" PLATFORM=WEB NOOPENGL=1 web
