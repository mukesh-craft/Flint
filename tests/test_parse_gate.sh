#!/usr/bin/env bash
# Stage 2 corpus gate: every valid repo .fl file must parse with exit 0.
# Exclusions (both fail in C++ too — verified):
#   stage1/lex_edge.fl — token-valid but syntax-invalid (`=>` in expr)
#   stage1/lex_err.fl  — lexer errors (parse driver rejects before parsing)
#   tests/differential/t_scopebad.fl — shadow redeclaration: C++ E0135,
#     stage2 parse error (both reject; differential both-reject fixture)
# Usage: bash tests/test_parse_gate.sh [path/to/flintc]   (default: ./flintc)
set -u
FLINTC="${1:-./flintc}"
SELF_DIR="${SELF_DIR:-}"
if [ -n "$SELF_DIR" ] && [ -x "$SELF_DIR/parse.0" ] && [ -x "$SELF_DIR/lex.0" ]; then
  echo "using SELF_DIR $SELF_DIR for parse/lex" >&2
fi
# Portable 60s timeout: GNU timeout may be absent (or a BSD variant
# without -s KILL) on stock macOS runners (exit 127 for every file).
# Probe capability once; perl's alarm survives exec and kills the child.
if command -v timeout >/dev/null 2>&1 && timeout -s KILL 0 true >/dev/null 2>&1; then
  USE_GNU_TIMEOUT=1
else
  USE_GNU_TIMEOUT=0
fi
with_timeout() {
  if [ "$USE_GNU_TIMEOUT" = "1" ]; then
    timeout -s KILL 60 "$@"
  else
    perl -e 'alarm 60; exec @ARGV' -- "$@"
  fi
}
pass=0; fail=""
for f in $(find tests tutorial benchmarks examples stage1 stage2 agent-bench -name "*.fl" | grep -v "stage1/lex_edge.fl\|stage1/lex_err.fl\|tests/differential/t_scopebad.fl" | sort); do
  if [ -n "$SELF_DIR" ] && [ -x "$SELF_DIR/parse.0" ]; then
    with_timeout "$SELF_DIR/parse.0" "$f" > /dev/null 2>&1
  else
    with_timeout "$FLINTC" stage2/parser.fl -- "$f" > /dev/null 2>&1
  fi
  rc=$?
  if [ $rc -eq 0 ]; then pass=$((pass+1)); else fail="$fail $f($rc)"; fi
done
echo "parse-gate pass=$pass"
if [ -n "$fail" ]; then echo "nonzero:$fail"; exit 1; fi
