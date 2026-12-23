#!/bin/sh
# One-time setup (macOS / Linux). Everything stays inside the project folder:
#   .venv/                         cmake, ninja, numpy
#   build/release/                 the bot, tools and tests
#   local/server/pokemon-showdown  private Showdown server for offline matches
# Needs only a C++20 compiler, python3, git and node. Safe to re-run.
set -eu
cd "$(dirname "$0")/.."

[ -d .venv ] || python3 -m venv .venv
.venv/bin/pip install -q --disable-pip-version-check cmake ninja numpy
PATH="$PWD/.venv/bin:$PATH"
export PATH

cmake --preset release
cmake --build --preset release

server=local/server/pokemon-showdown
if [ ! -d "$server" ]; then
    git clone -q --depth 1 https://github.com/smogon/pokemon-showdown "$server"
fi
if [ ! -d "$server/dist" ]; then
    (cd "$server" && npm install --omit=optional --no-audit --no-fund && node build)
fi
# Matches run without login checks: never listen beyond this machine.
grep -q "bindaddress = '127.0.0.1'" "$server/config/config.js" ||
    echo "exports.bindaddress = '127.0.0.1';" >>"$server/config/config.js"

echo "ready: ctest --preset release"
