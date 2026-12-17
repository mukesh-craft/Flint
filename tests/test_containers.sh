#!/usr/bin/env bash
# Gate: M7 generic containers in pure Flint.
#
# Contract under test (tests/t_containers.fl, JIT and AOT must agree):
#   * annotated [f64]/[str]/[bool]/[ptr] literals are typed arrays (not
#     tensors): len, typed index reads, index assignment (with i64->f64
#     widening), for-in with element-typed loop variables;
#   * [f64] parameters and `-> [f64]` returns carry the element type
#     across calls, and returned literals stay valid after the callee
#     returns (heap-owned storage, not a dangling stack alloca);
#   * unannotated float-var literals deduce [f64]; spread into a hinted
#     literal works; empty hinted arrays have length 0;
#   * legacy behaviour is pinned: an unannotated float literal is still
#     a tensor, and [i64] index/assign/for-in are unchanged;
#   * flint_vecf_* (dynamic f64 vec) and flint_vecp_* (dynamic pointer
#     vec) push/get/set/pop/clear/len behave like flint_vec_*, and the
#     vecf/vecp handles support typed indexing syntax, len() and for-in
#     (inline GEP loads, no per-element runtime call).
#
# Usage: bash tests/test_containers.sh [path/to/flintc]   (default: ./flintc)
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
REPO="$(cd "$(dirname "$0")/.." && pwd)"
_TMPBASE="${TMPDIR:-/tmp}"
T="$(mktemp -d "$_TMPBASE/flint-containers.XXXXXX" 2>/dev/null || echo "$_TMPBASE/flint-containers.$$")"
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

want="$(cat <<'EOF'
3
5
9
9.25
14.25
2
2.75
4
2
bob
ana
1
0
1
1
8
5
2
2.5
0
2
2.5
3
139
3
4.75
20
3.25
2
0
2
hello
5
2
2.5
9.5
12
2
aa
bb
containers-ok
EOF
)"

FIX="$REPO/tests/t_containers.fl"

# 1. One-command AOT: builds, runs once, keeps the executable.
if ! out="$(with_timeout 600 "$FLINTC" "$FIX" -o "$T/containers.bin" 2>"$T/build.log")"; then
    echo "FAIL: containers fixture did not compile (AOT)"; cat "$T/build.log"; exit 1
fi
check "AOT containers output (-o runs it)" "$want" "$out"
check "AOT containers executable remains" "yes" \
    "$(test -x "$T/containers.bin" && echo yes || echo no)"
out="$("$T/containers.bin" 2>"$T/run.err")"
check "AOT containers output (rerun)" "$want" "$out"

# 2. The JIT path produces the same answer.
out="$(with_timeout 300 "$FLINTC" "$FIX" 2>"$T/jit.err")"
check "JIT containers output" "$want" "$out"

# 3. Loud failures: mixed-kind literals and cross-kind assignment reject.
cat > "$T/bad1.fl" <<'EOF'
fn main() -> i64 {
    a: [f64] = [1.5, "x"]
    print(a[0])
    0
}
EOF
with_timeout 120 "$FLINTC" "$T/bad1.fl" >"$T/bad1.out" 2>"$T/bad1.err"
rc=$?
if [ "$rc" -eq 0 ]; then
    fail=$((fail+1)); echo "FAIL: mixed [f64] literal accepted (expected compile-time rejection)"
else
    check "mixed [f64] literal rejected with E0010" "yes" \
        "$(grep -q 'E0010' "$T/bad1.err" && echo yes || echo no)"
fi

cat > "$T/bad2.fl" <<'EOF'
fn main() -> i64 {
    a: [str] = ["x"]
    a[0] = 42
    print(a[0])
    0
}
EOF
with_timeout 120 "$FLINTC" "$T/bad2.fl" >"$T/bad2.out" 2>"$T/bad2.err"
rc=$?
if [ "$rc" -eq 0 ]; then
    fail=$((fail+1)); echo "FAIL: i64 assigned into [str] accepted (expected compile-time rejection)"
else
    check "i64 into [str] rejected with E0010" "yes" \
        "$(grep -q 'E0010' "$T/bad2.err" && echo yes || echo no)"
fi

echo "containers: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
