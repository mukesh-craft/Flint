#!/usr/bin/env bash
# Gate: Phase 2 / 2D -- a capturing closure may escape, and only pays for the
# heap when it actually does.
#
# The rule: captures are snapshotted by value into the env box. A box that
# stays inside its defining frame lives in an alloca; at an escape site
# (return, global store, call argument) the box is copied to the heap and
# every alias is repointed. A non-escaping closure must not allocate.
#
# Usage: bash tests/test_closure_escape.sh [path/to/flintc]
set -u
cd "$(dirname "$0")/.."
FLINTC="${1:-./flintc}"
T="${TMPDIR:-/tmp}/closure_escape"
mkdir -p "$T"
pass=0; fail=0

check_out() { # $1=file $2=expected stdout
    local file="$1" want="$2" out rc
    out="$("$FLINTC" "$file" 2>&1)"
    rc=$?
    if [ $rc -ne 0 ]; then
        echo "FAIL $file (exit $rc)"; printf '%s\n' "$out" | head -5
        fail=$((fail+1)); return
    fi
    if [ "$out" = "$want" ]; then pass=$((pass+1));
    else echo "FAIL $file (want '$want', got '$out')"; fail=$((fail+1)); fi
}

# The five escape shapes. Each prints 42 if the closure survived the frame.
check_out tests_manual/t_capturing_escape.fl "42"   # return a literal
check_out tests_manual/t_capturing_alias.fl  "42"   # return an alias
check_out tests_manual/t_capturing_global.fl "42"   # store into a global
check_out tests_manual/t_capturing_arg.fl    "42"   # pass as a call argument
check_out tests_manual/t_capturing_assign.fl "42"   # local assign, then return

# Codegen evidence: an escaping closure must call flint_malloc; a closure that
# stays in its frame must not. Checking the emitted module (not the source)
# keeps the gate honest about what the compiler actually did.
emit() { # $1=file $2=out.ll
    "$FLINTC" "$1" --no-run -o "$2" >/dev/null 2>&1
}

if emit tests_manual/t_capturing_escape.fl "$T/escape.ll"; then
    if grep -q "flint_lambox_alloc" "$T/escape.ll"; then pass=$((pass+1));
    else echo "FAIL escaped closure: no flint_lambox_alloc in the emitted IR"; fail=$((fail+1)); fi
else
    echo "FAIL tests_manual/t_capturing_escape.fl (could not emit IR)"; fail=$((fail+1))
fi

cat > "$T/inside.fl" <<'EOF'
fn main() {
    k = flint_time_ns() % 100
    cb = |x: i64| x + k
    g = cb
    print(g(37))
}
EOF
if emit "$T/inside.fl" "$T/inside.ll"; then
    if grep -q "flint_malloc" "$T/inside.ll"; then
        echo "FAIL non-escaping closure: flint_malloc in the emitted IR"; fail=$((fail+1))
    else
        pass=$((pass+1))
    fi
else
    echo "FAIL non-escaping closure (could not emit IR)"; fail=$((fail+1))
fi

# SAFE-0002: an owned escaped box is freed when its binding dies or is
# overwritten, so a loop creating escaping closures stays bounded.
# Each case also pins flint_lambox_free in the emitted IR.
check_free() { # $1=file $2=expected stdout $3=label
    check_out "$1" "$2"
    local ll="$T/$3.ll"
    if emit "$1" "$ll" && grep -q "flint_lambox_free" "$ll"; then pass=$((pass+1));
    else echo "FAIL $3: no flint_lambox_free in the emitted IR"; fail=$((fail+1)); fi
}

cat > "$T/loop_body.fl" <<'EOF'
fn make(k: i64) -> fn(i64) -> i64 { return |x: i64| x + k }
fn main() {
    mut i = 0
    mut s = 0
    while i < 1000 {
        f = make(i)
        s = s + f(0)
        i = i + 1
    }
    print(s)
}
EOF
check_free "$T/loop_body.fl" "499500" loop_body

cat > "$T/loop_global.fl" <<'EOF'
fn make(k: i64) -> fn(i64) -> i64 { return |x: i64| x + k }
mut g: fn(i64) -> i64 = |x: i64| x
fn main() {
    mut i = 0
    while i < 1000 {
        g = make(i)
        i = i + 1
    }
    print(g(7))
}
EOF
check_free "$T/loop_global.fl" "1006" loop_global

cat > "$T/discarded.fl" <<'EOF'
fn make(k: i64) -> fn(i64) -> i64 { return |x: i64| x + k }
fn main() {
    mut i = 0
    while i < 1000 {
        make(i)
        i = i + 1
    }
    print(i)
}
EOF
check_free "$T/discarded.fl" "1000" discarded

cat > "$T/return_other.fl" <<'EOF'
fn make(k: i64) -> fn(i64) -> i64 { return |x: i64| x + k }
fn use(k: i64) -> i64 {
    f = make(k)
    return f(7)
}
fn main() {
    mut i = 0
    mut s = 0
    while i < 1000 {
        s = s + use(i)
        i = i + 1
    }
    print(s)
}
EOF
check_free "$T/return_other.fl" "506500" return_other

# A capture-less (static) box freed through the same path must be a no-op:
# the registry only releases pointers it allocated.
cat > "$T/static_box.fl" <<'EOF'
fn make0() -> fn(i64) -> i64 { return |x: i64| x + 1 }
fn main() {
    mut i = 0
    mut s = 0
    while i < 1000 {
        f = make0()
        s = s + f(i)
        i = i + 1
    }
    print(s)
}
EOF
check_free "$T/static_box.fl" "500500" static_box

echo "closure-escape: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
