#!/usr/bin/env bash
# Gate: differential fuzz of the pure-Flint TOML/YAML parsers vs the C
# parsers (tests/fuzz_parsers.py): generated valid documents plus
# mutated malformed ones must agree (identical value_encode output,
# or both reject).
#
# Usage: bash tests/test_parser_fuzz.sh [path/to/flintc]   (default: ./flintc)
set -u
REPO="$(cd "$(dirname "$0")/.." && pwd)"
exec python3 "$REPO/tests/fuzz_parsers.py" "${1:-$REPO/flintc}"
