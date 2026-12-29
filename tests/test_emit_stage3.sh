#!/usr/bin/env bash
# Stage 3 golden ladder: .sexp -> Flint emitter -> diff golden -> llvm-as ->
# opt verify -> clang+runtime link -> run, exit must match manifest.
# Usage: bash tests/test_emit_stage3.sh [path/to/flintc]   (default: ./flintc)
set -u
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
OPT_BIN="$(pick_llvm opt)"
CLANG_BIN="$(pick_llvm clang)"
SELF_DIR="${SELF_DIR:-}"
EMIT_CMD=("$FLINTC" stage3/emitter.fl --)
if [ -n "$SELF_DIR" ] && [ -x "$SELF_DIR/emit.0" ]; then
  EMIT_CMD=("$SELF_DIR/emit.0")
fi
pass=0; fail=0; skip=0
# C2 hermetic tmp: $TMPDIR honored (Termux sets it); portable fallbacks.
_TMPBASE="${TMPDIR:-/tmp}"
if ! mkdir -p "$_TMPBASE/slipstream" 2>/dev/null; then
  _TMPBASE="$(mktemp -d)"
  mkdir -p "$_TMPBASE/slipstream"
fi
TMPD="$_TMPBASE/slipstream/ladder"
# Portable 120s timeout: probe GNU timeout -s support, else perl alarm.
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
mkdir -p "$TMPD"
while read -r want name code; do
  case "$want" in
    \#*|"") continue ;;
  esac
  base="${name%.sexp}"
  # 1. emit
  if ! with_timeout "${EMIT_CMD[@]}" "stage3/ladder/$name" "$TMPD/$base.ll" > /dev/null 2>&1; then echo "FAIL $name (emit)"; fail=$((fail+1)); continue; fi
  # 2. diff golden (the .ll goldens are not in every checkout; when absent,
  # still validate the emitted IR end to end).
  if [ -f "stage3/ladder/$base.ll" ]; then
    if ! diff -q "stage3/ladder/$base.ll" "$TMPD/$base.ll" > /dev/null; then echo "FAIL $name (golden diff)"; fail=$((fail+1)); continue; fi
  else
    echo "SKIP $name (golden missing; validating emitted IR)"; skip=$((skip+1))
  fi
  if [ "$want" = "fail" ]; then echo "FAIL $name (expected fail, emitted ok)"; fail=$((fail+1)); continue; fi
  # 3. assemble + verify
  if ! "$LLVM_AS_BIN" "$TMPD/$base.ll" -o "$TMPD/$base.bc" 2>/dev/null; then echo "FAIL $name (llvm-as)"; fail=$((fail+1)); continue; fi
  if ! "$OPT_BIN" -passes=verify "$TMPD/$base.bc" -o /dev/null 2>/dev/null; then echo "FAIL $name (verify)"; fail=$((fail+1)); continue; fi
  # 4. link + 5. run
  if ! "$CLANG_BIN" -O2 "$TMPD/$base.ll" runtime/runtime.c runtime/flint_aegis.c -lm -o "$TMPD/$base" 2>/dev/null; then echo "FAIL $name (clang)"; fail=$((fail+1)); continue; fi
  "$TMPD/$base" > /dev/null 2>&1
  rc=$?
  if [ "$rc" -eq "$code" ]; then pass=$((pass+1));
  else echo "FAIL $name (exit $rc, want $code)"; fail=$((fail+1)); fi
done < stage3/ladder/manifest.txt
echo "stage3-ladder: $pass passed, $fail failed, $skip golden-skipped"
[ "$fail" -eq 0 ]
