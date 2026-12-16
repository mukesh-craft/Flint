#!/usr/bin/env bash
# Safe-code data-race boundaries. A worker may not reach a mutable global,
# directly or through a helper; immutable globals and locals stay valid.
# The argument is copied by value, so a heap handle cannot be passed as one.
# Usage: bash tests/test_data_races.sh [path/to/flintc]   (default: ./flintc)
set -u
FLINTC="${1:-./flintc}"
_TMPBASE="${TMPDIR:-/data/data/com.termux/files/usr/tmp}"
TMPD="$_TMPBASE/slipstream/data_races"
mkdir -p "$TMPD"
pass=0; fail=0
ok()  { pass=$((pass+1)); echo "PASS $1"; }
bad() { fail=$((fail+1)); echo "FAIL $1${2:+ — $2}"; }

reject() {
  name="$1"; want="$2"; src="$3"
  printf '%s\n' "$src" > "$TMPD/$name.fl"
  out="$("$FLINTC" "$TMPD/$name.fl" --emit-llvm -o "$TMPD/$name.ll" 2>&1)"
  if printf '%s' "$out" | grep -qF "$want"; then ok "$name"; else bad "$name" "expected '$want', got: $(printf '%s' "$out" | head -n1)"; fi
}

accept_compile() {
  name="$1"; src="$2"
  printf '%s\n' "$src" > "$TMPD/$name.fl"
  if "$FLINTC" "$TMPD/$name.fl" --no-run -o "$TMPD/$name.bin" >"$TMPD/$name.err" 2>&1; then
    ok "$name"
  else
    bad "$name" "valid code rejected: $(head -n1 "$TMPD/$name.err")"
  fi
}

accept_run() {
  name="$1"; want="$2"; src="$3"
  printf '%s\n' "$src" > "$TMPD/$name.fl"
  if "$FLINTC" "$TMPD/$name.fl" --no-run -o "$TMPD/$name.bin" >"$TMPD/$name.err" 2>&1; then
    out="$("$TMPD/$name.bin" 2>&1)"; rc=$?
    if [ "$rc" -eq 0 ] && [ "$out" = "$want" ]; then ok "$name"; else bad "$name" "rc=$rc out='$out'"; fi
  else
    bad "$name" "valid code rejected: $(head -n1 "$TMPD/$name.err")"
  fi
}

reject mutable_global_direct "thread target 'worker' accesses mutable global 'g'" \
'mut g = 0
fn worker(n: i64) -> i64 { g = n }
fn main() -> i64 { t = flint_thread_spawn("worker", 1) flint_thread_join(t) 0 }'

reject mutable_global_transitive "thread target 'worker' accesses mutable global 'g'" \
'mut g = 0
fn bump() -> i64 { g = g + 1 }
fn worker(n: i64) -> i64 { bump() }
fn main() -> i64 { t = flint_thread_spawn("worker", 1) flint_thread_join(t) 0 }'

reject thread_create_global "thread target 'worker' accesses mutable global 'g'" \
'mut g = 0
fn worker(n: i64) -> i64 { g = n }
fn main() -> i64 { t = flint_thread_create(&worker, 1) flint_thread_join(t) 0 }'

reject parallel_for_global "thread target 'worker' accesses mutable global 'g'" \
'mut g = 0
fn worker(n: i64) -> i64 { g = n }
fn main() -> i64 { flint_parallel_for(10, &worker, 2) 0 }'

reject heap_arg "flint_thread_spawn argument must be i64" \
'fn worker(n: i64) -> i64 { n }
fn main() -> i64 {
    s = flint_str_concat("a", "b")
    t = flint_thread_spawn("worker", s)
    flint_thread_join(t)
    0
}'

accept_run local_worker "42" \
'fn worker(n: i64) -> i64 { n + 1 }
fn main() -> i64 {
    t = flint_thread_spawn("worker", 41)
    flint_thread_join(t)
    print(42)
    0
}'

accept_run immutable_global "42" \
'g = 41
fn worker(n: i64) -> i64 { g + n }
fn main() -> i64 {
    t = flint_thread_spawn("worker", 1)
    flint_thread_join(t)
    print(42)
    0
}'

accept_run thread_create_local "42" \
'fn worker(n: i64) -> i64 { n + 1 }
fn main() -> i64 {
    t = flint_thread_create(&worker, 41)
    flint_thread_join(t)
    print(42)
    0
}'

accept_compile parallel_for_local \
'fn worker(n: i64) -> i64 { n + 1 }
fn main() -> i64 {
    flint_parallel_for(10, &worker, 2)
    0
}'

echo "data-races: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
