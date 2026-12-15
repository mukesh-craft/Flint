#!/usr/bin/env bash
# Thread-spawn contract: the named target must accept exactly one i64.
# The runtime casts the target to void*(*)(void*) and passes one i64, so a
# different signature is an ABI mismatch, not a compile-time convenience.
# Usage: bash tests/test_thread_spawn.sh [path/to/flintc]   (default: ./flintc)
set -u
FLINTC="${1:-./flintc}"
_TMPBASE="${TMPDIR:-/data/data/com.termux/files/usr/tmp}"
TMPD="$_TMPBASE/slipstream/thread_spawn"
mkdir -p "$TMPD"
pass=0; fail=0
ok()  { pass=$((pass+1)); echo "PASS $1"; }
bad() { fail=$((fail+1)); echo "FAIL $1${2:+ — $2}"; }

reject() {
  name="$1"; want="$2"; src="$3"
  printf '%s\n' "$src" > "$TMPD/$name.fl"
  out="$("$FLINTC" "$TMPD/$name.fl" --emit-llvm -o "$TMPD/$name.ll" 2>&1)"
  if printf '%s' "$out" | grep -qF "$want"; then
    ok "$name"
  else
    bad "$name" "expected '$want', got: $(printf '%s' "$out" | head -n1)"
  fi
}

cat > "$TMPD/good.fl" <<'EOF'
fn worker(n: i64) -> i64 { n + 1 }

fn main() -> i64 {
    t = flint_thread_spawn("worker", 41)
    r = flint_thread_join(t)
    if r != 42 { return 1 }
    if flint_thread_join(t) != -1 { return 2 }
    print(42)
    0
}
EOF
if "$FLINTC" "$TMPD/good.fl" --no-run -o "$TMPD/good.bin" >/dev/null 2>&1; then
  out="$("$TMPD/good.bin" 2>&1)"; rc=$?
  if [ "$rc" -eq 0 ] && [ "$out" = "42" ]; then ok "valid i64 target runs"; else bad "valid i64 target runs" "rc=$rc out='$out'"; fi
else
  bad "valid i64 target compiles"
fi

reject zero_arg "E0082" 'fn worker() -> i64 { 1 }
fn main() -> i64 { t = flint_thread_spawn("worker", 1) 0 }'

reject wrong_param "E0081" 'fn worker(f: f64) -> i64 { 1 }
fn main() -> i64 { t = flint_thread_spawn("worker", 1) 0 }'

reject unknown_target "unknown function 'nope'" 'fn main() -> i64 { t = flint_thread_spawn("nope", 1) 0 }'

echo "thread-spawn: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
