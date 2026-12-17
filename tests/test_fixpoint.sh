#!/usr/bin/env bash
# Stage 2 fixpoint (AOT): parse -> pretty-print -> re-lex must yield
# identical kind+value token streams. Builds the parser once natively, then
# runs the binary per file (fresh process = clean globals; JIT-compile
# per file would dominate runtime).
# Same exclusions as test_parse_gate.sh (syntax-invalid files).
# Usage: bash tests/test_fixpoint.sh [path/to/flintc]   (default: ./flintc)
set -u
FLINTC="${1:-./flintc}"
SELF_DIR="${SELF_DIR:-}"
if [ -n "$SELF_DIR" ] && [ -x "$SELF_DIR/parse.0" ] && [ -x "$SELF_DIR/lex.0" ]; then
  echo "using SELF_DIR $SELF_DIR for parse/lex" >&2
fi
# C2 hermetic tmp: $TMPDIR honored (Termux sets it); portable fallbacks.
_TMPBASE="${TMPDIR:-/tmp}"
if ! mkdir -p "$_TMPBASE/slipstream" 2>/dev/null; then
  _TMPBASE="$(mktemp -d)"
  mkdir -p "$_TMPBASE/slipstream"
fi
FXBIN="$_TMPBASE/slipstream/fxbin"
if [ -n "$SELF_DIR" ] && [ -x "$SELF_DIR/parse.0" ]; then
  : # SELF_DIR provides parse.0; skip slow AOT build (C++ syntax has no `build` subcommand)
else
  "$FLINTC" stage2/parser.fl --no-run -o "$FXBIN" > /dev/null 2>&1
  if [ $? -ne 0 ]; then echo "fixpoint: AOT build failed"; exit 1; fi
fi
# Portable 120s timeout: GNU timeout may be absent (or a BSD variant
# without -s KILL) on stock macOS runners (exit 127 for every file).
# Probe capability once; perl's alarm survives exec and kills the child.
if command -v timeout >/dev/null 2>&1 && timeout -s KILL 0 true >/dev/null 2>&1; then
  USE_GNU_TIMEOUT=1
else
  USE_GNU_TIMEOUT=0
fi
with_timeout() {
  if [ "$USE_GNU_TIMEOUT" = "1" ]; then
    timeout -s KILL 120 "$@"
  else
    perl -e 'alarm 120; exec @ARGV' -- "$@"
  fi
}
pass=0; fail=""
for f in $(find tests tutorial benchmarks examples stage1 stage2 agent-bench -name "*.fl" | grep -v "stage1/lex_edge.fl\|stage1/lex_err.fl\|tests/differential/t_scopebad.fl" | sort); do
  if [ -n "$SELF_DIR" ] && [ -x "$SELF_DIR/parse.0" ]; then
    with_timeout "$SELF_DIR/parse.0" --fixpoint "$f" > /dev/null 2>&1
  else
    with_timeout "$FXBIN" --fixpoint "$f" > /dev/null 2>&1
  fi
  rc=$?
  if [ $rc -eq 0 ]; then pass=$((pass+1)); else fail="$fail $f($rc)"; fi
done
echo "fixpoint pass=$pass"
if [ -n "$fail" ]; then echo "nonzero:$fail"; exit 1; fi
