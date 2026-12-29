#!/usr/bin/env bash
# Sanitizer gate (S2): build runnable Flint programs with
# -fsanitize=address,undefined and run them. Fails on any sanitizer
# finding. Leak detection is OFF (no GC yet — leaks are a separate
# story, not memory safety); OOM panics are expected-clean.
# Expected-fail programs (panic tests) must print their flint PANIC
# with no sanitizer ERROR lines.
# Usage: bash tests/test_sanitizers.sh [path/to/flintc]   (default: ./flintc)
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
CLANG_BIN="$(pick_llvm clang)"
# C2 hermetic tmp: $TMPDIR honored; fallback is the historical path (unchanged default).
_TMPBASE="${TMPDIR:-/tmp}"
TMPD="$_TMPBASE/slipstream/sanitizers"
mkdir -p "$TMPD"
export ASAN_OPTIONS=detect_leaks=0
export UBSAN_OPTIONS=print_stacktrace=1
pass=0; fail=0
build_run() { # $1=label $2=fl $3=want_exit $4=want_grep(optional)
  label="$1"; src="$2"; want="$3"; wantgrep="${4:-}"
  if ! with_timeout 300 "$FLINTC" "$src" --emit-llvm -o "$TMPD/t.ll" > /dev/null 2>&1; then
    echo "FAIL $label (emit)"; fail=$((fail+1)); return
  fi
  # flint_std.o carries the array primitives (runtime/rust/src/array.rs),
  # so an emit that calls flint_array_* cannot link against runtime.c
  # alone -- the same link line the differential gate uses.
  if ! "$CLANG_BIN" -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
      "$TMPD/t.ll" runtime/runtime.c runtime/flint_aegis.c flint_std.o \
      -lsqlite3 -lcurl -lm -o "$TMPD/t.bin" 2> "$TMPD/build.err"; then
    echo "FAIL $label (sanitizer build)"; head -n 3 "$TMPD/build.err"; fail=$((fail+1)); return
  fi
  out="$("$TMPD/t.bin" 2> "$TMPD/run.err")"; rc=$?
  if grep -q "ERROR: AddressSanitizer\|runtime error:" "$TMPD/run.err"; then
    echo "FAIL $label (sanitizer finding)"; head -n 6 "$TMPD/run.err"; fail=$((fail+1)); return
  fi
  if [ "$rc" -ne "$want" ]; then
    echo "FAIL $label (exit $rc, want $want)"; fail=$((fail+1)); return
  fi
  if [ -n "$wantgrep" ] && ! printf '%s' "$out" | grep -qF -- "$wantgrep"; then
    echo "FAIL $label (output mismatch)"; fail=$((fail+1)); return
  fi
  echo "PASS $label"; pass=$((pass+1))
}
# Memory-heavy but finite: arrays, strings, sieve, concat builder.
# print("...") appends a newline after the label, so expectations key on
# the value itself (still an exact-value check:
# "sum: \n99999990000000", "pi = \n3.14159", "checksum: \n5044012").
build_run "sum_array" benchmarks/sum_array.fl 0 "99999990000000"
build_run "primes" benchmarks/primes.fl 0 "664579"
build_run "pi" benchmarks/pi.fl 0 "3.14159"
build_run "strrev" benchmarks/strrev.fl 0 "5044012"
build_run "fib2" benchmarks/fib2.fl 0 "55"
build_run "strings-ex" examples/strings.fl 0 ""
build_run "arrays-ex" examples/arrays.fl 0 ""
# Expected panics: flint PANIC (abort) with the right message on stderr
# and no sanitizer ERROR lines.
panic_run() { # $1=label $2=fl $3=message
  label="$1"; src="$2"; msg="$3"
  if ! with_timeout 300 "$FLINTC" "$src" --emit-llvm -o "$TMPD/t.ll" > /dev/null 2>&1; then
    echo "FAIL $label (emit)"; fail=$((fail+1)); return
  fi
  # flint_std.o carries the array primitives (runtime/rust/src/array.rs),
  # so an emit that calls flint_array_* cannot link against runtime.c
  # alone -- the same link line the differential gate uses.
  if ! "$CLANG_BIN" -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
      "$TMPD/t.ll" runtime/runtime.c runtime/flint_aegis.c flint_std.o \
      -lsqlite3 -lcurl -lm -o "$TMPD/t.bin" 2> "$TMPD/build.err"; then
    echo "FAIL $label (sanitizer build)"; head -n 3 "$TMPD/build.err"; fail=$((fail+1)); return
  fi
  "$TMPD/t.bin" > /dev/null 2> "$TMPD/run.err"; rc=$?
  if grep -q "ERROR: AddressSanitizer\|runtime error:" "$TMPD/run.err"; then
    echo "FAIL $label (sanitizer finding)"; head -n 6 "$TMPD/run.err"; fail=$((fail+1)); return
  fi
  if [ "$rc" -eq 0 ]; then
    echo "FAIL $label (expected panic abort, exited 0)"; fail=$((fail+1)); return
  fi
  if ! grep -qF -- "$msg" "$TMPD/run.err"; then
    echo "FAIL $label (panic message missing)"; head -n 3 "$TMPD/run.err"; fail=$((fail+1)); return
  fi
  echo "PASS $label"; pass=$((pass+1))
}
printf 'fn main() -> i64 {\n    a = [10, 20, 30]\n    print(a[5])\n    0\n}\n' > "$TMPD/oob.fl"
panic_run "oob-panic" "$TMPD/oob.fl" "index 5 out of bounds"
printf 'fn main() -> i64 {\n    a = [10, 20, 30]\n    print(a[0 - 1])\n    0\n}\n' > "$TMPD/neg.fl"
panic_run "neg-panic" "$TMPD/neg.fl" "index -1 out of bounds"
printf 'fn f(n: i64) -> i64 {\n    if n <= 1 {\n        n\n    } else {\n        f(n - 1) + f(n - 2)\n    }\n}\nfn main() -> i64 {\n    print(f(30))\n    0\n}\n' > "$TMPD/fib30.fl"
build_run "fib30" "$TMPD/fib30.fl" 0 "832040"
echo "sanitizers: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
