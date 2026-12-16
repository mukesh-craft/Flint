#!/bin/sh
# Compile-time benchmark (v2): thin portable shim -> bench.py (stdlib-only).
# Usage: sh bench/compile_time/bench.sh [flintc] [reps] [--quick] [--json FILE] ...
#   (also works under bash: bash bench/compile_time/bench.sh ./flintc 3)
# CSV goes to stdout (pipe/tee it as before); human table + env go to stderr.
# All timing/methodology lives in bench.py — see its docstring.
set -eu
DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
exec python3 "$DIR/bench.py" "$@"