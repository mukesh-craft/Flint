#!/usr/bin/env bash
# Stage 3 de-risk gate: canonical .ll files must assemble, verify, link, run.
# 5 gates per file (weavec0 order): llvm-as (+verify) -> clang link -> run+exit.
# This proves the IR template, runtime ABI, and harness BEFORE the Flint
# emitter exists. Usage: bash tests/test_emit.sh
set -u
# C2 hermetic tmp: $TMPDIR honored; fallback is the historical path (unchanged default).
_TMPBASE="${TMPDIR:-/tmp}"
TMPD="$_TMPBASE/slipstream"
mkdir -p "$TMPD"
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
pass=0; fail=0; skip=0
check() { # $1=file $2=expected-exit
    local file="$1" want="$2" base out rc
    if [ ! -f "$file" ]; then echo "SKIP $file (missing; stage3 de-risk artifacts not in this checkout)"; skip=$((skip+1)); return; fi
    base="$(basename "$file" .ll)"
    out="$TMPD/emit_$base"
    if ! "$LLVM_AS_BIN" "$file" -o "$out.bc" 2>/dev/null; then echo "FAIL $file (llvm-as)"; fail=$((fail+1)); return; fi
    if ! "$OPT_BIN" -passes=verify "$out.bc" -o /dev/null 2>/dev/null; then echo "FAIL $file (verify)"; fail=$((fail+1)); return; fi
    if ! "$CLANG_BIN" "$file" -o "$out" 2>/dev/null; then echo "FAIL $file (clang)"; fail=$((fail+1)); return; fi
    "$out" > /dev/null 2>&1
    rc=$?
    if [ "$rc" -eq "$want" ]; then pass=$((pass+1));
    else echo "FAIL $file (exit $rc, want $want)"; fail=$((fail+1)); fi
}
check stage3/00_return_const.ll 42
check stage3/01_add.ll 42
check stage3/02_if_phi.ll 20
echo "emit-gate: $pass passed, $fail failed, $skip skipped"
[ "$fail" -eq 0 ]
