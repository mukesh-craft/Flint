#!/usr/bin/env bash
# AEGIS runtime gate: lease lifecycle, unborrow/double-free panics, quarantine
# ring invariants, and concurrent table growth. The C harness includes
# runtime/flint_aegis.c so it can assert the ring/set invariants directly.
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
_TMPBASE="${TMPDIR:-/data/data/com.termux/files/usr/tmp}"
TMPD="$_TMPBASE/slipstream/aegis-runtime"
mkdir -p "$TMPD"
if ! clang -O2 -pthread -I"$ROOT/runtime" \
    "$ROOT/tests/aegis_runtime_test.c" -o "$TMPD/aegis_runtime_test" \
    > "$TMPD/build.err" 2>&1; then
  echo "FAIL aegis-runtime: harness build failed"
  head -n 10 "$TMPD/build.err"
  exit 1
fi
if timeout 120 "$TMPD/aegis_runtime_test"; then
  exit 0
fi
echo "FAIL aegis-runtime: harness failed"
exit 1
