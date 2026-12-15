#!/usr/bin/env bash
# SAFE-32 release gate: a seeded known-unsound program must be rejected and
# a known-good program must still compile. This is the last line of defence
# before a release; it is intentionally small and independent of the larger
# corpus so a broken corpus cannot mask a regression.
# Usage: bash tests/test_release_gate.sh [path/to/flintc]
set -u
FLINTC="${1:-./flintc}"
_TMPBASE="${TMPDIR:-/data/data/com.termux/files/usr/tmp}"
TMPD="$_TMPBASE/slipstream/release_gate"
mkdir -p "$TMPD"
fail=0

reject() {
  name="$1"; want="$2"; src="$3"
  printf '%s\n' "$src" > "$TMPD/$name.fl"
  out="$("$FLINTC" "$TMPD/$name.fl" --emit-llvm -o "$TMPD/$name.ll" 2>&1)"
  if ! printf '%s' "$out" | grep -qF "$want"; then
    echo "FAIL $name: seeded unsoundness not rejected (wanted '$want')"
    fail=1
  fi
}

accept() {
  name="$1"; src="$2"
  printf '%s\n' "$src" > "$TMPD/$name.fl"
  if ! "$FLINTC" "$TMPD/$name.fl" --emit-llvm -o "$TMPD/$name.ll" > "$TMPD/$name.err" 2>&1; then
    echo "FAIL $name: valid program rejected: $(head -n1 "$TMPD/$name.err")"
    fail=1
  fi
}

reject seeded_uaf "aegis_uaf" \
"fn main() -> i64 {
    a = flint_aegis_alloc(8)
    flint_aegis_free(a)
    print(flint_aegis_read_i64(a, 0))
    0
}"

reject seeded_double_free "aegis_double_free" \
"fn main() -> i64 {
    a = flint_aegis_alloc(8)
    flint_aegis_free(a)
    flint_aegis_free(a)
    0
}"

reject seeded_move "use of moved variable 's'" \
'fn main() -> i64 {
    s = flint_str_concat("a", "b")
    t = s
    print(flint_str_length(s))
    0
}'

reject seeded_data_race "accesses mutable global 'g'" \
'mut g = 0
fn worker(n: i64) -> i64 { g = n }
fn main() -> i64 { t = flint_thread_spawn("worker", 1) flint_thread_join(t) 0 }'

accept seeded_valid \
"fn main() -> i64 {
    a = flint_aegis_alloc(8)
    flint_aegis_write_i64(a, 0, 42)
    print(flint_aegis_read_i64(a, 0))
    flint_aegis_free(a)
    0
}"

if ! python3 tests/aegis_protocol_model.py; then
  echo "FAIL aegis-model"
  fail=1
fi

if [ "$fail" -eq 0 ]; then
  echo "release-gate: seeded unsoundness blocked, valid program accepted"
fi
exit "$fail"
