#!/usr/bin/env bash
# Gate: bitwise operators & | ^ << >> ~ (i64 only).
#
# Contract under test (tests/t_bitwise.fl, JIT and AOT must agree):
#   * & | ^ << >> ~ evaluate as integer ops; >> is arithmetic
#     (sign-extending); shift counts are masked to 0..63 so overshift
#     is defined (`1 << 64` == 1) and can never produce poison;
#   * C-like precedence: shifts bind below additive and above
#     comparison; & ^ | bind below comparison and above &&/||;
#   * plain `|` is bit-or (only `|>` is the pipeline operator);
#   * non-integer (f64/str) bitwise operands are rejected at compile
#     time with E0295 -- never silently lowered.
#
# Usage: bash tests/test_bitwise.sh [path/to/flintc]   (default: ./flintc)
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
T="$(mktemp -d "$_TMPBASE/flint-bitwise.XXXXXX" 2>/dev/null || echo "$_TMPBASE/flint-bitwise.$$")"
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
8
14
6
1024
-16
-1
-6
1
2
4
24
8
0
1
60
1
15
5474275
1
8
1
8
11
14
56
7
bitwise-ok
EOF
)"

FIX="$REPO/tests/t_bitwise.fl"

# 1. One-command AOT: builds, runs once, keeps the executable.
if ! out="$(with_timeout 600 "$FLINTC" "$FIX" -o "$T/bitwise.bin" 2>"$T/build.log")"; then
    echo "FAIL: bitwise fixture did not compile (AOT)"; cat "$T/build.log"; exit 1
fi
check "AOT bitwise output (-o runs it)" "$want" "$out"
check "AOT bitwise executable remains" "yes" \
    "$(test -x "$T/bitwise.bin" && echo yes || echo no)"
out="$("$T/bitwise.bin" 2>"$T/run.err")"
check "AOT bitwise output (rerun)" "$want" "$out"

# 2. The JIT path produces the same answer.
out="$(with_timeout 300 "$FLINTC" "$FIX" 2>"$T/jit.err")"
check "JIT bitwise output" "$want" "$out"

# 3. Loud failures: f64/str operands reject with E0295.
cat > "$T/bad1.fl" <<'EOF'
fn main() {
    print(1.5 & 2)
}
EOF
with_timeout 120 "$FLINTC" "$T/bad1.fl" >"$T/bad1.out" 2>"$T/bad1.err"
rc=$?
if [ "$rc" -eq 0 ]; then
    fail=$((fail+1)); echo "FAIL: f64 & i64 accepted (expected compile-time rejection)"
else
    check "f64 & i64 rejected with E0295" "yes" \
        "$(grep -q 'E0295' "$T/bad1.err" && echo yes || echo no)"
fi

cat > "$T/bad2.fl" <<'EOF'
fn main() {
    print(~2.5)
}
EOF
with_timeout 120 "$FLINTC" "$T/bad2.fl" >"$T/bad2.out" 2>"$T/bad2.err"
rc=$?
if [ "$rc" -eq 0 ]; then
    fail=$((fail+1)); echo "FAIL: ~f64 accepted (expected compile-time rejection)"
else
    check "~f64 rejected with E0295" "yes" \
        "$(grep -q 'E0295' "$T/bad2.err" && echo yes || echo no)"
fi

echo "bitwise: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
