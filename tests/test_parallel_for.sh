#!/usr/bin/env bash
# Gate: flint_parallel_for from Flint code.
#
# Contract: a named `fn(i64) -> i64` worker passed as `&wp` is called once
# per index in [0, n), partitioned across threads; it returns 0. Workers
# here write squares into distinct slots of a heap vec bound to an
# immutable top-level global (the sanctioned sharing pattern: binding is
# immutable, contents are mutated at disjoint indices -- the thread
# checker (E0311) forbids reaching mut globals from workers).
# JIT and AOT must agree byte-for-byte.
#
# Usage: bash tests/test_parallel_for.sh [path/to/flintc]   (default: ./flintc)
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
_TMPBASE="${TMPDIR:-/tmp}"
T="$(mktemp -d "$_TMPBASE/flint-pf.XXXXXX" 2>/dev/null || echo "$_TMPBASE/flint-pf.$$")"
trap 'rm -rf "$T"' EXIT
pass=0; fail=0

check() { # $1=description $2=expected $3=actual
    if [ "$2" = "$3" ]; then
        pass=$((pass+1))
    else
        fail=$((fail+1))
        echo "FAIL: $1"
        echo "  expected: $(printf '%s' "$2" | tr '\n' '|')"
        echo "  actual:   $(printf '%s' "$3" | tr '\n' '|')"
    fi
}

cat > "$T/pf.fl" <<'EOF'
_pf_res = flint_vec_new()

fn wp(i: i64) -> i64 {
    flint_vec_set(_pf_res, i, i * i)
    i
}

fn main() -> i64 {
    mut k = 0
    while k < 100 {
        flint_vec_push(_pf_res, 0)
        k = k + 1
    }
    rc = flint_parallel_for(100, &wp, 4)
    print(rc)
    mut sum = 0
    mut j = 0
    while j < 100 {
        sum = sum + flint_vec_get(_pf_res, j)
        j = j + 1
    }
    print(sum)
    print("pf-ok")
    0
}
EOF

want="0
328350
pf-ok"

out="$(with_timeout 300 "$FLINTC" "$T/pf.fl" 2>"$T/jit.err")"
check "JIT parallel_for output" "$want" "$out"

if ! out="$(with_timeout 600 "$FLINTC" "$T/pf.fl" -o "$T/pf.bin" 2>"$T/build.log")"; then
    echo "FAIL: parallel_for fixture did not compile (AOT)"; cat "$T/build.log"; exit 1
fi
check "AOT parallel_for output (-o runs it)" "$want" "$out"
out="$("$T/pf.bin" 2>"$T/run.err")"
check "AOT parallel_for output (rerun)" "$want" "$out"

echo "parallel_for: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
