#!/usr/bin/env bash
# SAFE-1/19 start: the typed HIR/MIR query modes must consume the same
# post-check types as codegen and must stay behavior-neutral (no artifact).
set -u
FLINTC="${1:-./flintc}"
TMPD="$(mktemp -d "${TMPDIR:-/tmp}/flint-hir.XXXXXX")"
trap 'rm -rf "$TMPD"' EXIT
SRC="$TMPD/t.fl"
cat > "$SRC" <<'FL'
struct Pair { a: i64, b: i64 }
enum Color { Red, Green(i64) }
fn add(a: i64, b: i64) -> i64 {
    return a + b;
}
fn mk() -> Pair { return Pair { a: 1, b: 2 }; }
fn en() -> Color { return Color.Green(7); }
fn arr() -> [i64] { return [1, 2]; }
fn fld(p: Pair) -> i64 { return p.a; }
fn idx(a: [i64], i: i64) -> i64 { return a[i]; }
fn callAdd(a: i64, b: i64) -> i64 { return add(a, b); }
fn sl(a: [i64]) -> ptr { return a[1:3]; }
fn uw(c: Color) -> i64 { return c?; }
fn apply(f: fn(i64) -> i64, x: i64) -> i64 { return f(x); }
fn go() -> i64 { return apply(|x| x + 1, 5); }
fn paint(c: Color) -> i64 { return match c { Color.Red => 10, Color.Green(v) => v }; }
fn rf(x: i64) -> i64 { return *&x; }
fn main() {
    mut i = 0;
    let x = 5;
    let y = 10;
    let z = add(x, y);
    if z > 10 {
        print(1);
    } else {
        print(0);
    }
    while i < 3 {
        print(i);
        i = i + 1;
    }
}
FL
pass=0; fail=0
check() { # $1=label $2=needle $3=haystack
    if printf '%s\n' "$3" | grep -Fq -- "$2"; then pass=$((pass+1));
    else echo "FAIL $1 (missing '$2')"; fail=$((fail+1)); fi
}
HIR="$("$FLINTC" --emit-hir "$SRC" 2>&1)"; rc=$?
if [ $rc -ne 0 ]; then echo "FAIL emit-hir exit $rc"; echo "$HIR" | head -5; fail=$((fail+1)); fi
check "hir fn signature" "func add(a: i64, b: i64) -> i64" "$HIR"
check "hir typed param" "param a : i64" "$HIR"
check "hir typed binop" "binary + : i64" "$HIR"
check "hir inferred let" "let z : i64" "$HIR"
check "hir control flow" "while" "$HIR"
MIR="$("$FLINTC" --emit-mir "$SRC" 2>&1)"; rc=$?
if [ $rc -ne 0 ]; then echo "FAIL emit-mir exit $rc"; echo "$MIR" | head -5; fail=$((fail+1)); fi
check "mir fn signature" "func add(i64 %a, i64 %b) -> i64" "$MIR"
check "mir typed binop" "bin +(%a, %b) : i64" "$MIR"
check "mir let place" "let %z = %" "$MIR"
check "mir store place" "store %i, %" "$MIR"
check "mir branch" "br(" "$MIR"
check "mir cfg labels" "while.cond" "$MIR"
check "mir return" "ret void" "$MIR"
VER="$("$FLINTC" --verify-mir "$SRC" 2>&1)"; rc=$?
if [ $rc -ne 0 ]; then echo "FAIL verify-mir exit $rc"; echo "$VER" | head -5; fail=$((fail+1)); fi
check "mir verifier" "mir verify: ok" "$VER"
# Payload matches define one place per binding; the verifier must see those
# definitions in the arm block, not only in a linearized expression list.
for f in tests/t_payload_match.fl tests/t_types.fl examples/enums.fl; do
    VER="$("$FLINTC" --verify-mir "$f" 2>&1)"; rc=$?
    if [ $rc -ne 0 ]; then echo "FAIL verify-mir $f"; echo "$VER" | tail -5; fail=$((fail+1));
    else pass=$((pass+1)); fi
done
OUT="$("$FLINTC" --emit-hir --no-type-check "$SRC" 2>&1)"; rc=$?
if [ $rc -eq 0 ]; then echo "FAIL emit-hir accepted --no-type-check"; fail=$((fail+1));
elif printf '%s\n' "$OUT" | grep -Fq "require the type checker"; then pass=$((pass+1));
else echo "FAIL emit-hir missing type-checker error"; fail=$((fail+1)); fi
# Codegen consumption: the checked deref type drives both generic inference
# and the LLVM load width. This program was rejected before that path.
OUT="$("$FLINTC" tests_manual/t_hir_deref.fl 2>&1)"; rc=$?
if [ $rc -ne 0 ]; then echo "FAIL typed deref codegen exit $rc"; echo "$OUT" | head -5; fail=$((fail+1));
elif printf '%s\n' "$OUT" | grep -Fxq "1.5"; then pass=$((pass+1));
else echo "FAIL typed deref codegen (expected 1.5)"; fail=$((fail+1)); fi
# Statement/control-flow HIR consumption: the emitter must walk the typed
# tree for function bodies (block/if/while), not re-dispatch from the AST.
TRACE="$(FLINT_TRACE_HIR_EMIT=1 "$FLINTC" "$SRC" 2>&1)"; rc=$?
if [ $rc -ne 0 ]; then echo "FAIL hir-emit codegen exit $rc"; echo "$TRACE" | head -5; fail=$((fail+1));
else
    for op in "hir-emit block" "hir-emit if" "hir-emit while" "hir-emit let"; do
        if printf '%s\n' "$TRACE" | grep -Fqx -- "$op"; then pass=$((pass+1));
        else echo "FAIL control-flow HIR used ($op)"; fail=$((fail+1)); fi
    done
    for op in "hir-expr num" "hir-expr var" "hir-expr binary" "hir-expr compare" \
              "hir-expr field" "hir-expr struct" "hir-expr enum" "hir-expr array" \
              "hir-expr index" "hir-expr call" "hir-expr slice" "hir-expr unwrap" "hir-expr lambda" "hir-expr match" "hir-expr ref"; do
        if printf '%s\n' "$TRACE" | grep -Fqx -- "$op"; then pass=$((pass+1));
        else echo "FAIL expression HIR used ($op)"; fail=$((fail+1)); fi
    done
fi
# Operand-level migration: let initializers, assignment RHS, if-expressions
# and every call form (named fn, fn-value/lambda, method, builtin) emit their
# operands from HIR. This program must reach codegen with NO AST fallback.
OPSRC="$TMPD/ops.fl"
cat > "$OPSRC" <<'FL'
fn add(a: i64, b: i64) -> i64 { return a + b; }
fn main() -> i64 {
    x = 5
    y = 10
    z = add(x, y)
    mut i = 0
    i = i + 1
    f = |v| v + 1
    w = f(z)
    s = "hello"
    print(s.len())
    m = if z > 1 { 1 } else { 2 }
    print(z + i + w + m)
    0
}
FL
OTRACE="$(FLINT_TRACE_HIR_EMIT=1 "$FLINTC" "$OPSRC" 2>&1)"; rc=$?
if [ $rc -ne 0 ]; then echo "FAIL operand HIR codegen exit $rc"; echo "$OTRACE" | tail -5; fail=$((fail+1));
else
    for op in "hir-expr call" "hir-expr store" "hir-expr if"; do
        if printf '%s\n' "$OTRACE" | grep -Fqx -- "$op"; then pass=$((pass+1));
        else echo "FAIL operand HIR used ($op)"; fail=$((fail+1)); fi
    done
    if printf '%s\n' "$OTRACE" | grep -Fq -- "hir-expr fallback"; then
        echo "FAIL operand program fell back to AST"; fail=$((fail+1))
    else pass=$((pass+1)); fi
fi

# Declaration HIR: destructuring binds through the HIR node's names/flags,
# not the AST's copies.
DTRACE="$(FLINT_TRACE_HIR_EMIT=1 "$FLINTC" examples/destructure_demo.fl 2>&1)"; rc=$?
if [ $rc -eq 0 ] && printf '%s\n' "$DTRACE" | grep -Fqx -- "hir-emit destructure"; then
    pass=$((pass+1))
else echo "FAIL destructure HIR used"; fail=$((fail+1)); fi
# Same program, HIR bypassed: behavior must be identical.
OUT_HIR="$(FLINT_TRACE_HIR_EMIT=1 "$FLINTC" "$SRC" 2>/dev/null)"
OUT_AST="$("$FLINTC" --no-type-check "$SRC" 2>/dev/null)"
if [ "$OUT_HIR" = "$OUT_AST" ]; then pass=$((pass+1));
else echo "FAIL HIR/AST output drift"; fail=$((fail+1)); fi
DOUT_HIR="$(FLINT_TRACE_HIR_EMIT=1 "$FLINTC" examples/destructure_demo.fl 2>/dev/null)"
DOUT_AST="$("$FLINTC" --no-type-check examples/destructure_demo.fl 2>/dev/null)"
if [ "$DOUT_HIR" = "$DOUT_AST" ]; then pass=$((pass+1));
else echo "FAIL destructure HIR/AST output drift"; fail=$((fail+1)); fi
# Dominance (COMP-0001): temps are "%$tN", so a variable named t0 (place
# %t0) cannot collide with its initializer temp; a place defined on both
# arms of a branch is must-defined at the join; a loop-carried place stays
# must-defined in the condition, body and after the loop.
COLSRC="$TMPD/collide.fl"
cat > "$COLSRC" <<'FL'
fn pick(c: bool) -> i64 {
    mut x = 0;
    if c { x = 1; } else { x = 2; }
    return x;
}
fn main() {
    let t0 = 5;
    mut i = 0;
    while i < 3 { i = i + 1; }
    print(t0 + i + pick(true) + pick(false));
}
FL
CMIR="$("$FLINTC" --emit-mir "$COLSRC" 2>&1)"; rc=$?
if [ $rc -ne 0 ]; then echo "FAIL emit-mir collide exit $rc"; fail=$((fail+1));
elif printf '%s\n' "$CMIR" | grep -Fq -- "let %t0 = %\$t0"; then pass=$((pass+1));
else echo "FAIL temp/place collision (let %t0 = %\$t0 missing)"; fail=$((fail+1)); fi
VER="$("$FLINTC" --verify-mir "$COLSRC" 2>&1)"; rc=$?
if [ $rc -eq 0 ] && printf '%s\n' "$VER" | grep -Fq "mir verify: ok"; then pass=$((pass+1));
else echo "FAIL verify-mir dominance/collision program"; fail=$((fail+1)); fi
OUT="$("$FLINTC" "$COLSRC" 2>&1)"; rc=$?
if [ $rc -eq 0 ] && printf '%s\n' "$OUT" | grep -Fxq "11"; then pass=$((pass+1));
else echo "FAIL collide program output (expected 11)"; fail=$((fail+1)); fi
# SSA typing (COMP-0001): typed temps/places must be used at their type.
# The sweep files exercise field/struct.new/call/index/ref/deref/array
# typing and the bool-as-i64 + numeric-promotion equivalences.
for f in tests/differential/t_typed_arrays.fl tests/t_containers.fl tests/t_strings.fl benchmarks/pi.fl prism/main.fl; do
    VER="$("$FLINTC" --verify-mir "$f" 2>&1)"; rc=$?
    if [ $rc -ne 0 ]; then echo "FAIL verify-mir typing $f"; echo "$VER" | tail -3; fail=$((fail+1));
    else pass=$((pass+1)); fi
done
# Negative: a float index used to slip the checker (and crash codegen
# with an LLVM assertion). The checker now rejects it with E0009 before
# MIR/codegen; accept the MIR typing message too for unknown-base shapes.
NEGSRC="$TMPD/negidx.fl"
printf 'fn main() { a = [1, 2]; print(a[1.5]) }\n' > "$NEGSRC"
VER="$("$FLINTC" --verify-mir "$NEGSRC" 2>&1)"; rc=$?
if [ $rc -ne 0 ] && { printf '%s\n' "$VER" | grep -Fq "error[E0009]" || printf '%s\n' "$VER" | grep -Fq "index operand"; }; then pass=$((pass+1));
else echo "FAIL verify-mir typing negative (float index)"; fail=$((fail+1)); fi
# The same float index must be a clean E0009 in normal JIT too -- never
# an LLVM assertion abort (SIGABRT) from the bounds-check ICmp.
for spec in read assign slice unchecked; do
    case $spec in
        read)    SRCF="fn main() { a = [1, 2]; print(a[1.5]) }" ;;
        assign)  SRCF="fn main() { a = [1, 2]; a[1.5] = 9; print(a[1]) }" ;;
        slice)   SRCF="fn main() { a = [1, 2, 3]; print(a[0.5:2]) }" ;;
        unchecked) SRCF="fn main() { a = [1, 2]; print(a[1.5]!) }" ;;
    esac
    printf '%s\n' "$SRCF" > "$TMPD/neg_$spec.fl"
    OUT="$("$FLINTC" "$TMPD/neg_$spec.fl" 2>&1)"; rc=$?
    if [ $rc -eq 1 ] && printf '%s\n' "$OUT" | grep -Fq "error[E0009]" &&
       ! printf '%s\n' "$OUT" | grep -Fq "Assertion"; then pass=$((pass+1));
    else echo "FAIL float-index clean rejection ($spec, rc=$rc)"; echo "$OUT" | head -3; fail=$((fail+1)); fi
done
# Valid index types still work: i64 variable, bool (i64-backed), cast.
printf '%s\n' 'fn main() { a = [10, 20, 30]; i = 1; print(a[i]); print(a[true]); print(a[(1.9 as i64)]) }' > "$TMPD/ok_idx.fl"
OUT="$("$FLINTC" "$TMPD/ok_idx.fl" 2>&1)"; rc=$?
if [ $rc -eq 0 ] && [ "$OUT" = "20
20
20" ]; then pass=$((pass+1));
else echo "FAIL valid index types (rc=$rc, out=$OUT)"; fail=$((fail+1)); fi
echo "hir-gate: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
