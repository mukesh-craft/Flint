#!/usr/bin/env bash
# SAFE-18/SAFE-28: one entry point for the security reproducer corpus.
# Every suite below is a regression gate; a failure here is a security
# regression, not just a test failure.
# Usage: bash tests/test_security_audit.sh [path/to/flintc]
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
fail=0
run() {
  name="$1"; shift
  echo "== $name =="
  if ! bash "$@"; then
    echo "FAIL security suite: $name"
    fail=1
  fi
}
run borrowck tests/test_borrowck.sh "$FLINTC"
run aegis tests/test_aegis.sh "$FLINTC"
# Pure-Flint port of the static checker (tools/aegis_check.fl) must agree
# with the C++ oracle on the full test_aegis.sh corpus.
run aegis-flint tests/test_aegis_flint.sh "$FLINTC"
run aegis-runtime tests/test_aegis_runtime.sh "$FLINTC"
echo "== aegis-model =="
if ! python3 tests/aegis_protocol_model.py; then
  echo "FAIL security suite: aegis-model"
  fail=1
fi
# FF-3: the same bounded model in pure Flint (tools/security_audit.fl)
# must agree with the Python oracle state-for-state.
echo "== aegis-model-flint =="
flint_model_out="$(with_timeout 300 "$FLINTC" tools/security_audit.fl 2>/dev/null)"
if [ "$flint_model_out" != "aegis-model: 118 states, 4000 transitions, invariants hold" ]; then
  echo "FAIL security suite: aegis-model-flint (got: $flint_model_out)"
  fail=1
fi
run thread-spawn tests/test_thread_spawn.sh "$FLINTC"
run data-races tests/test_data_races.sh "$FLINTC"
run diagnostic-codes tests/test_diagnostic_codes.sh "$FLINTC"
if [ "$fail" -eq 0 ]; then
  echo "security-audit: all suites passed"
else
  echo "security-audit: FAILED"
fi
exit "$fail"
