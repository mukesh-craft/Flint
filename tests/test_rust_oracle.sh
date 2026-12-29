#!/usr/bin/env bash
# rust-oracle gate: a memory-safe reimplementation must agree with Flint on
# deterministic output. The benchmark suite compares timings; this compares
# *results*, so a semantic drift in Flint's arithmetic or array handling is
# caught by a compiler that shares no code with it.
#
# Timing lines differ by design, so only the deterministic line is compared.
#
# Usage: bash tests/test_rust_oracle.sh [path/to/flintc]   (default: ./flintc)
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
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
WORK="${TMPDIR:-/tmp}/flint-rust-oracle"
rm -rf "$WORK"; mkdir -p "$WORK"
pass=0; fail=0

command -v rustc >/dev/null 2>&1 || { echo "SKIP rust-oracle (rustc not installed: pkg install rust)"; exit 0; }

compare() { # $1=label $2=rust-src $3=flint-src $4=expected-line
    local label="$1" rsrc="$2" fsrc="$3" want="$4"
    if ! rustc --edition 2021 -O "$rsrc" -o "$WORK/$label.rs.bin" > "$WORK/$label.build" 2>&1; then
        echo "FAIL $label (rust build)"; sed -n '1,8p' "$WORK/$label.build"; fail=$((fail+1)); return
    fi
    local rout fout
    rout="$("$WORK/$label.rs.bin" 2>&1)"; local rrc=$?
    # Flint's print() terminates each call, so "sum: " and the value land
    # on separate lines. Normalize whitespace and take the leading tokens
    # (as many as the expected line has) from the full Flint output.
    local fout_full; fout_full="$(with_timeout 600 "$FLINTC" "$fsrc" 2>&1)"; local frc=$?
    local ntok; ntok=$(printf '%s' "$want" | wc -w | tr -d ' ')
    fout="$(printf '%s' "$fout_full" | tr '\n' ' ' | sed 's/  */ /g; s/^ //; s/ *$//' | cut -d' ' -f"1-$ntok")"
    rout="$(printf '%s' "$rout" | tr '\n' ' ' | sed 's/  */ /g; s/^ //; s/ *$//')"
    if [ "$rrc" -ne 0 ]; then
        echo "FAIL $label (rust exit $rrc): $rout"; fail=$((fail+1)); return
    fi
    if [ "$fout" != "$want" ]; then
        echo "FAIL $label (flint line '$fout' != expected '$want')"; fail=$((fail+1)); return
    fi
    if [ "$rout" != "$want" ]; then
        echo "FAIL $label (rust '$rout' != expected '$want')"; fail=$((fail+1)); return
    fi
    pass=$((pass+1)); echo "PASS $label ($fout)"
}

compare sum_array tests/rust/oracle_sum.rs benchmarks/sum_array.fl "sum: 99999990000000"
compare primes tests/rust/oracle_primes.rs benchmarks/primes.fl "primes up to 10M: 664579"

echo "rust-oracle: $pass passed, $fail failed"
[ "$fail" -eq 0 ]