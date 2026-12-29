#!/usr/bin/env bash
# Driver test: build driver/flintc.fl + matrix (single/multi/emit-llvm/errors).
# Usage: bash tests/test_driver.sh [path/to/flintc]   (default: ./flintc)
# Env: SELF_DIR with parse.0/emit.0 (default $TMPDIR/slipstream/self).
# C2 hermetic tmp: $TMPDIR honored; fallback is the historical path (unchanged default).
set -u
# Portable timeout: probe GNU timeout -s support once, else perl alarm
# (stock macOS may lack timeout entirely or ship a variant without -s).
if command -v timeout >/dev/null 2>&1 && timeout -s KILL 0 true >/dev/null 2>&1; then
  USE_GNU_TIMEOUT=1
else
  USE_GNU_TIMEOUT=0
fi
with_timeout() {
  _wt_secs="$1"; shift
  if [ "$USE_GNU_TIMEOUT" = "1" ]; then
    timeout -s KILL "$_wt_secs" "$@"
  else
    perl -e 'my $t = shift @ARGV; alarm $t; exec @ARGV' -- "$_wt_secs" "$@"
  fi
}
FLINTC="${1:-./flintc}"
# Match the LLVM the compiler was built with: bare llvm-as/opt/clang may be an
# older default that cannot parse current IR (e.g. Apple clang 21 vs the
# LLVM 23 attribute groups flintc emits). Mirror build.sh: honor
# $LLVM_CONFIG, else probe newest llvm-config, else versioned PATH names.
LLVM_BIN=""
for _lc in "${LLVM_CONFIG:-}" llvm-config-23 llvm-config-22 llvm-config-21 llvm-config-20 llvm-config-19 llvm-config; do
  [ -n "$_lc" ] || continue
  if command -v "$_lc" >/dev/null 2>&1; then LLVM_BIN="$("$_lc" --bindir 2>/dev/null)"; break; fi
done
if [ -z "$LLVM_BIN" ]; then
  for _d in /opt/homebrew/opt/llvm@23/bin /opt/homebrew/opt/llvm@22/bin /opt/homebrew/opt/llvm@21/bin /opt/homebrew/opt/llvm@20/bin /opt/homebrew/opt/llvm@19/bin /opt/homebrew/opt/llvm/bin /usr/local/opt/llvm/bin; do
    if [ -x "$_d/llvm-as" ]; then LLVM_BIN="$_d"; break; fi
  done
fi
pick_llvm() {
  if [ -n "$LLVM_BIN" ] && [ -x "$LLVM_BIN/$1" ]; then printf '%s' "$LLVM_BIN/$1";
  else command -v "$1-23" || command -v "$1-22" || command -v "$1-21" || command -v "$1-20" || command -v "$1" || printf '%s' "$1"; fi
}
LLVM_AS_BIN="$(pick_llvm llvm-as)"
_TMPBASE="${TMPDIR:-/tmp}"
SELF_DIR="${SELF_DIR:-$_TMPBASE/slipstream/self}"
TMPD="$_TMPBASE/slipstream/driver"
mkdir -p "$TMPD"
pass=0; fail=0; skip=0
[ -x "$SELF_DIR/parse.0" ] && [ -x "$SELF_DIR/emit.0" ] \
  || { echo "MISSING self binaries (build via tests/test_selfhost.sh A)"; exit 1; }

if ! with_timeout 600 "$FLINTC" driver/flintc.fl --no-run -o "$TMPD/driver.bin" > /dev/null 2>&1; then echo "FAIL driver (build)"; exit 1; fi
if ! with_timeout 600 "$FLINTC" tools/merge_sexp.fl --no-run -o "$TMPD/merge_sexp.bin" > /dev/null 2>&1; then echo "FAIL driver (merge build)"; exit 1; fi
D="$TMPD/driver.bin"; P="$SELF_DIR/parse.0"; E="$SELF_DIR/emit.0"; M="$TMPD/merge_sexp.bin"

# 1. single-file build+run
if with_timeout 500 "$D" tests/differential/common.fl --parse "$P" --emit "$E" --merge "$M" --rt runtime -o "$TMPD/c.bin" > "$TMPD/c.out" 2>&1 \
   && grep -q "^done$" "$TMPD/c.out"; then pass=$((pass+1)); else echo "FAIL driver (single)"; fail=$((fail+1)); fi
# 2. multi-file with import
if with_timeout 500 "$D" tests/fixtures/driver/main.fl --parse "$P" --emit "$E" --merge "$M" --rt runtime -o "$TMPD/m.bin" --no-run > /dev/null 2>&1 \
   && [ "$("$TMPD/m.bin")" = 42 ]; then pass=$((pass+1)); else echo "FAIL driver (multi)"; fail=$((fail+1)); fi
# 3. --emit-llvm produces assemblable IR
if with_timeout 500 "$D" tests/differential/common.fl --parse "$P" --emit "$E" --merge "$M" --rt runtime --emit-llvm -o "$TMPD/c.ll" > /dev/null 2>&1 \
   && "$LLVM_AS_BIN" "$TMPD/c.ll" -o /dev/null 2>/dev/null; then pass=$((pass+1)); else echo "FAIL driver (emit-llvm)"; fail=$((fail+1)); fi
# 4. error paths exit nonzero
if "$D" > /dev/null 2>&1; then echo "FAIL driver (noargs ok)"; fail=$((fail+1)); else pass=$((pass+1)); fi
if "$D" /nonexistent.fl --parse "$P" > /dev/null 2>&1; then echo "FAIL driver (missing ok)"; fail=$((fail+1)); else pass=$((pass+1)); fi
# 5. --self-hosted uses emit.1 when present
if [ -x "$SELF_DIR/emit.1" ]; then
  if with_timeout 500 "$D" tests/differential/common.fl --parse "$P" --emit "$E" --merge "$M" --rt runtime --self-hosted -o "$TMPD/s.bin" --no-run > /dev/null 2>&1 \
     && [ "$("$TMPD/s.bin" | tail -n 1)" = done ]; then pass=$((pass+1)); else echo "FAIL driver (self-hosted)"; fail=$((fail+1)); fi
else
  echo "SKIP driver (self-hosted; no emit.1)"; skip=$((skip+1))
fi
# 6. --signatures passes the C++ query file through to the emitter (2E.5).
# Without it the pipeline defaults the untyped param to i64 and prints the
# pointer; with it the same source prints the string.
if with_timeout 300 "$FLINTC" --emit-signatures tests/signatures/untyped.fl "$TMPD/untyped.sig" > /dev/null 2>&1 \
   && with_timeout 500 "$D" tests/signatures/untyped.fl --parse "$P" --emit "$E" --merge "$M" --rt runtime --signatures "$TMPD/untyped.sig" -o "$TMPD/sig.bin" --no-run > /dev/null 2>&1 \
   && [ "$("$TMPD/sig.bin")" = hi ]; then pass=$((pass+1)); else echo "FAIL driver (signatures)"; fail=$((fail+1)); fi
echo "driver: $pass passed, $fail failed, $skip skipped"
[ "$fail" -eq 0 ]
