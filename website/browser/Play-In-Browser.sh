#!/bin/sh

if ! python3 -c 'from http.server import ThreadingHTTPServer' >/dev/null 2>&1; then
    printf '%s\n' 'Install Python 3.7 or later and make python3 available on PATH.' >&2
    exit 1
fi

exec python3 "$(dirname "$0")/serve-browser-game.py" "$@"
