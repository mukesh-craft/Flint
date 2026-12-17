#!/usr/bin/env bash
# Opt-identity gate (V1): the same program built at different opt levels
# must produce identical stdout (minus timing lines) and exit codes.
# Catches opt-level miscompiles (e.g. the historic O0 `trunc void`
# segfault class). `--unsafe` is included: on overflow-free programs it
# must agree exactly (it only drops traps, never changes values).
# Usage: bash tests/test_opt_identity.sh [path/to/flintc]   (default: ./flintc)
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
# C2 hermetic tmp: $TMPDIR honored; fallback is the historical path (unchanged default).
_TMPBASE="${TMPDIR:-/tmp}"
TMPD="$_TMPBASE/slipstream/optident"
mkdir -p "$TMPD"
pass=0; fail=0
# Deterministic, quick corpus (no timing dependence; fib45 excluded: slow).
CASES="benchmarks/fib2.fl benchmarks/sum_array.fl benchmarks/strrev.fl benchmarks/primes.fl benchmarks/pi.fl benchmarks/test_fib3.fl benchmarks/test_simple_if.fl benchmarks/test_rec.fl examples/fn_demo.fl examples/strings.fl examples/math.fl"
norm() { # strip timing lines + trailing whitespace
  # Benchmarks print time as a 3-line fragment block ("time: " / digits /
  # " ns") because print() adds a newline per call; also handle the
  # legacy single-line "time: N ns" form. A pure-number line NOT after
  # "time:" is real output and is kept.
  awk '/^time: [0-9]+ ns$/ {next} /^time: $/ {skip=2; next} skip==2 && /^[0-9]+$/ {skip=1; next} skip==1 && /^ ns$/ {skip=0; next} {skip=0; print}' | sed 's/[[:space:]]*$//'
}
for src in $CASES; do
  b="$(basename "$src" .fl)"
  ref_ok=1
  ref_out=""; ref_rc=0
  i=0
  for cfg in O2 fast O0 O3 unsafe; do
    case "$cfg" in
      O2)     flag="--opt-level 2" ;;
      fast)   flag="--fast" ;;
      O0)     flag="--opt-level 0" ;;
      O3)     flag="--opt-level 3" ;;
      unsafe) flag="--unsafe" ;;
    esac
    # shellcheck disable=SC2086
    if ! with_timeout 300 "$FLINTC" "$src" --no-run -o "$TMPD/p" $flag > /dev/null 2>&1; then
      echo "FAIL $b/$cfg (build)"; fail=$((fail+1)); ref_ok=0; continue
    fi
    out="$(with_timeout 120 "$TMPD/p" 2>&1 | norm)"; rc=$?
    if [ "$i" -eq 0 ]; then
      ref_out="$out"; ref_rc=$rc
    else
      if [ "$rc" -ne "$ref_rc" ] || [ "$out" != "$ref_out" ]; then
        echo "FAIL $b/$cfg (diverges from O2: rc=$rc vs $ref_rc)"
        diff <(printf '%s' "$ref_out") <(printf '%s' "$out") | head -n 4
        fail=$((fail+1)); ref_ok=0
      fi
    fi
    i=$((i+1))
  done
  if [ "$ref_ok" -eq 1 ]; then echo "PASS $b (5 configs agree)"; pass=$((pass+1)); fi
done
echo "opt-identity: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
