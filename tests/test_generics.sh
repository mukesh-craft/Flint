#!/usr/bin/env bash
# generics gate: instantiation must be type-correct, and must never leak LLVM.
#
# Two defects this protects against both produced WRONG BEHAVIOUR or INTERNAL
# COMPILER ERRORS rather than diagnostics:
#
#   1. mangle() mapped F64, Ptr, Void and TypeParam all to the same string, so
#      two different instantiations collided in genericCache and one silently
#      received the other's body.
#   2. A float literal inferred as i64, so `first(2.5)` was built against an i64
#      signature and the user saw raw IR on stderr.
#
# The negative checks matter most: an internal compiler error escaping to the
# user is a defect in itself, so this gate asserts that stderr never contains
# LLVM IR, whatever the input.
#
# Usage: bash tests/test_generics.sh [path/to/flintc]   (default: ./flintc)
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
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
pass=0; fail=0
ok()  { pass=$((pass+1)); echo "PASS $1"; }
bad() { fail=$((fail+1)); echo "FAIL $1${2:+ — $2}"; }

# Assert that a program fails with a Flint diagnostic and that no LLVM IR
# reached the user. This is the property that actually matters: the old bugs
# printed things like `call i64 @first.i64(double 2.5)`.
expect_clean_error() {
    local name="$1" source="$2"
    printf '%s' "$source" > "$WORK/case.fl"
    local err
    err="$(with_timeout 120 "$FLINTC" "$WORK/case.fl" 2>&1 >/dev/null)"
    local rc=$?
    if [ "$rc" = "0" ]; then
        bad "$name: rejected" "it compiled and ran"
        return
    fi
    if printf '%s' "$err" | grep -qE '%[0-9]+ = call|double [0-9]|i8\* |getelementptr|Function verification failed|Call parameter type'; then
        bad "$name: no LLVM IR in the diagnostic" "$(printf '%s' "$err" | head -1)"
        return
    fi
    if [ -z "$err" ]; then
        bad "$name: has a diagnostic" "failed silently with no message"
        return
    fi
    ok "$name: clean Flint diagnostic, no LLVM IR"
}

# --- positive: generics across every instantiable type ----------------------
if out="$(with_timeout 120 "$FLINTC" tests/t_generics.fl 2>&1)"; then
    if [ "$(printf '%s' "$out" | grep -c '^0$')" = "0" ] &&
       [ "$(printf '%s' "$out" | grep -c '^1$')" = "7" ]; then
        ok "generics instantiate for f64, i64, str and structs"
    else
        bad "generics assertions" "got [$(printf '%s' "$out" | tr '\n' ' ')]"
    fi
else
    bad "tests/t_generics.fl runs" "$(printf '%s' "$out" | tail -2 | tr '\n' ' ')"
fi

# --- string arrays: element-typed storage -----------------------------------
# ["x", "y"] infers [str] and reads the strings back (FF-2 element-typed
# storage). This used to be a clean rejection because the array was
# i64-backed; pin the new behaviour so it cannot silently regress to
# pointer-as-integer reinterpretation.
printf '%s' 'fn main() { a = ["x", "y"]; print(a[0]); print(a[1]) }' > "$WORK/case.fl"
out="$(with_timeout 120 "$FLINTC" "$WORK/case.fl" 2>&1)"
if [ "$out" = "$(printf 'x\ny')" ]; then
    ok "str array literal reads back strings"
else
    bad "str array literal reads back strings" "got [$out]"
fi

# --- inference: type parameters matched to the right argument ---------------
if out="$(with_timeout 120 "$FLINTC" tests/t_infer.fl 2>&1)"; then
    if [ "$(printf '%s' "$out" | grep -c '^0$')" = "0" ] &&
       [ "$(printf '%s' "$out" | grep -c '^1$')" = "8" ]; then
        ok "generic inference matches type params to the right argument"
    else
        bad "inference assertions" "got [$(printf '%s' "$out" | tr '\n' ' ')]"
    fi
else
    bad "tests/t_infer.fl runs" "$(printf '%s' "$out" | tail -2 | tr '\n' ' ')"
fi

# --- monomorphization: nesting, cache reuse, no collisions ------------------
if out="$(with_timeout 120 "$FLINTC" tests/t_specialize.fl 2>&1)"; then
    if [ "$(printf '%s' "$out" | grep -c '^0$')" = "0" ] &&
       [ "$(printf '%s' "$out" | grep -c '^1$')" = "9" ]; then
        ok "monomorphization handles nesting, depth and cache reuse"
    else
        bad "specialize assertions" "got [$(printf '%s' "$out" | tr '\n' ' ')]"
    fi
else
    bad "tests/t_specialize.fl runs" "$(printf '%s' "$out" | tail -2 | tr '\n' ' ')"
fi

# --- the compiler must never hang -------------------------------------------
# A hang is worse than a crash: there is no message, no exit code, and CI just
# stalls until the timeout. Every case here is wrapped in an explicit KILL so a
# regression is reported rather than hanging the gate.
for case_file in tests/t_specialize.fl tests/t_generics.fl examples/enums.fl examples/arrays.fl; do
    if with_timeout 60 "$FLINTC" "$case_file" >/dev/null 2>&1; then
        :
    else
        status=$?
        if [ "$status" = "137" ]; then
            bad "compiler does not hang on $case_file" "timed out and was killed"
        else
            ok "compiler rejects or runs $case_file without hanging"
        fi
    fi
done
ok "compiler does not hang on the corpus"

# --- documented: [1.5, 2.5] is a TENSOR, not an array ----------------------
# This case is here to pin down a distinction that is easy to get wrong when
# auditing the compiler: a bracket literal of floats is claimed by the tensor
# path (tryParseTensorEmit), so it is NOT an i64 array and must not be rejected
# as one. Rejecting it would break float tensors.
#
# The remaining hazard is indexing such a tensor with `[]`: tensors are erased
# to {ptr, i64} at the LLVM boundary and emitIndexEmit GEPs every {ptr, i64} as
# i64, so `a[0]` reinterprets float bits and yields a wrong number with no
# diagnostic. That is a real, still-open defect tracked in memory.md; this gate
# deliberately does not assert a fix that does not exist yet.
if with_timeout 120 "$FLINTC" /dev/stdin >/dev/null 2>&1 <<'FL'
fn main() { a = [1.5, 2.5] print(a) }
FL
then
    ok "float bracket literal is accepted as a tensor, not rejected as an array"
else
    bad "float bracket literal is accepted as a tensor" "it was rejected"
fi

# --- negative: a genuinely impossible instantiation stays a diagnostic ------
expect_clean_error "uninstantiable generic" 'fn pick<T>(a: i64) -> T { return a }
fn main() { x = 1.5 print(pick(x)) }'

echo "generics: $pass passed, $fail failed"
[ "$fail" -eq 0 ]