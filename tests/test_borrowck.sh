#!/usr/bin/env bash
# Borrow-checker soundness regressions. Every reject must be a compile-time
# error; every accept must compile. These cover the 2026-10-30 audit holes:
# loop move revival, move-while-borrowed, use-after-move, and copy types.
# Usage: bash tests/test_borrowck.sh [path/to/flintc]   (default: ./flintc)
set -u
FLINTC="${1:-./flintc}"
_TMPBASE="${TMPDIR:-/data/data/com.termux/files/usr/tmp}"
TMPD="$_TMPBASE/slipstream/borrowck"
mkdir -p "$TMPD"
pass=0; fail=0

# reject <name> <expected-substring> <source>
reject() {
  name="$1"; want="$2"; src="$3"
  printf '%s\n' "$src" > "$TMPD/$name.fl"
  out="$("$FLINTC" "$TMPD/$name.fl" --emit-llvm -o "$TMPD/$name.ll" 2>&1)"
  if printf '%s' "$out" | grep -qF "$want"; then
    pass=$((pass+1))
  else
    echo "FAIL $name: expected '$want', got: $(printf '%s' "$out" | head -n1)"
    fail=$((fail+1))
  fi
}

# accept <name> <source>
accept() {
  name="$1"; src="$2"
  printf '%s\n' "$src" > "$TMPD/$name.fl"
  if "$FLINTC" "$TMPD/$name.fl" --emit-llvm -o "$TMPD/$name.ll" > "$TMPD/$name.err" 2>&1; then
    pass=$((pass+1))
  else
    echo "FAIL $name: valid code rejected: $(head -n1 "$TMPD/$name.err")"
    fail=$((fail+1))
  fi
}

reject loop_move_next_iteration "use of moved variable 's'" \
"fn main() -> i64 {
    s = flint_str_concat(\"a\", \"b\")
    mut i = 0
    while i < 1 {
        t = s
        i = i + 1
    }
    0
}"

reject use_after_loop_move "use of moved variable 's'" \
"fn main() -> i64 {
    s = flint_str_concat(\"a\", \"b\")
    mut i = 0
    while i < 1 {
        i = i + 1
        t = s
    }
    print(flint_str_length(s))
    0
}"

reject move_while_borrowed "while borrowed" \
"fn main() -> i64 {
    s = flint_str_concat(\"a\", \"b\")
    r = &s
    t = s
    0
}"

reject borrow_after_move "cannot borrow moved variable 's'" \
"fn main() -> i64 {
    s = flint_str_concat(\"a\", \"b\")
    t = s
    r = &s
    0
}"

reject use_after_move "use of moved variable 's'" \
"fn main() -> i64 {
    s = flint_str_concat(\"a\", \"b\")
    t = s
    print(flint_str_length(s))
    0
}"

reject immutable_assign "cannot assign to immutable 'x'" \
"fn main() -> i64 {
    x = 1
    x = 2
    x
}"

accept copy_types_do_not_move \
"fn main() -> i64 {
    x = 1
    y = x
    x + y
}"

accept mutable_assign \
"fn main() -> i64 {
    mut x = 1
    x = 2
    x
}"

accept borrow_then_read \
"fn main() -> i64 {
    s = flint_str_concat(\"a\", \"b\")
    _r = &s
    print(flint_str_length(s))
    0
}"

accept reinit_after_move \
"fn main() -> i64 {
    mut s = flint_str_concat(\"a\", \"b\")
    t = s
    s = flint_str_concat(\"c\", \"d\")
    print(flint_str_length(s))
    0
}"

reject branch_move_one_arm "use of moved variable 's'" \
"fn main() -> i64 {
    mut s = flint_str_concat(\"a\", \"b\")
    c = 1
    if c > 0 {
        t = s
    } else {
        s = flint_str_concat(\"c\", \"d\")
    }
    print(flint_str_length(s))
    0
}"

accept branch_reinit_both \
"fn main() -> i64 {
    mut s = flint_str_concat(\"a\", \"b\")
    c = 1
    if c > 0 {
        s = flint_str_concat(\"c\", \"d\")
    } else {
        s = flint_str_concat(\"e\", \"f\")
    }
    print(flint_str_length(s))
    0
}"

accept branch_move_then_reinit \
"fn main() -> i64 {
    mut s = flint_str_concat(\"a\", \"b\")
    c = 1
    if c > 0 {
        t = s
        s = flint_str_concat(\"c\", \"d\")
    }
    print(flint_str_length(s))
    0
}"

accept mut_borrow_deref \
"fn main() -> i64 {
    mut x = 1
    r = &mut x
    print(*r)
    0
}"

reject shared_while_mut "cannot borrow 'x' while it is mutably borrowed" \
"fn main() -> i64 {
    mut x = 1
    r = &mut x
    s = &x
    0
}"

reject mut_while_shared "cannot mutably borrow 'x' while it is borrowed" \
"fn main() -> i64 {
    mut x = 1
    r = &x
    s = &mut x
    0
}"

reject use_while_mut "cannot use 'x' while mutably borrowed" \
"fn main() -> i64 {
    mut x = 1
    r = &mut x
    print(x)
    0
}"

reject mut_immutable "cannot mutably borrow immutable 'x'" \
"fn main() -> i64 {
    x = 1
    r = &mut x
    0
}"


accept reborrow_mut \
"fn main() -> i64 {
    mut x = 1
    r = &mut x
    s = &mut *r
    print(*s)
    0
}"

reject reborrow_shared "cannot mutably reborrow through shared reference 'r'" \
"fn main() -> i64 {
    mut x = 1
    r = &x
    s = &mut *r
    0
}"

reject reborrow_use_owner "cannot use 'x' while mutably borrowed" \
"fn main() -> i64 {
    mut x = 1
    r = &mut x
    s = &mut *r
    print(x)
    0
}"

reject reborrow_twice "cannot mutably borrow 'r' while it is borrowed" \
"fn main() -> i64 {
    mut x = 1
    r = &mut x
    s = &mut *r
    t = &mut *r
    0
}"


accept field_mut_borrow \
"struct P { x: i64 }
fn main() -> i64 {
    mut p = P { x: 1 }
    r = &mut p.x
    print(*r)
    0
}"

reject field_mut_immutable "cannot mutably borrow immutable 'p'" \
"struct P { x: i64 }
fn main() -> i64 {
    p = P { x: 1 }
    r = &mut p.x
    0
}"

reject field_use_while_mut "cannot use 'p' while mutably borrowed" \
"struct P { x: i64 }
fn main() -> i64 {
    mut p = P { x: 1 }
    r = &mut p.x
    print(p.x)
    0
}"

accept field_disjoint_mut \
"struct P { x: i64, y: i64 }
fn main() -> i64 {
    mut p = P { x: 1, y: 2 }
    a = &mut p.x
    b = &mut p.y
    print(*a)
    print(*b)
    0
}"

reject field_overlap_mut "while field 'p.x' is borrowed" \
"struct P { x: i64, y: i64 }
fn main() -> i64 {
    mut p = P { x: 1, y: 2 }
    a = &mut p.x
    b = &mut p.x
    0
}"

accept field_disjoint_read \
"struct P { x: i64, y: i64 }
fn main() -> i64 {
    mut p = P { x: 1, y: 2 }
    a = &mut p.x
    print(p.y)
    0
}"

accept field_nested_mut \
"struct Inner { x: i64 }
struct Outer { inner: Inner }
fn main() -> i64 {
    mut o = Outer { inner: Inner { x: 1 } }
    r = &mut o.inner.x
    print(*r)
    0
}"

reject field_nested_overlap "cannot mutably borrow 'o' while field" \
"struct Inner { x: i64 }
struct Outer { inner: Inner }
fn main() -> i64 {
    mut o = Outer { inner: Inner { x: 1 } }
    a = &mut o.inner
    b = &mut o.inner.x
    0
}"

accept index_disjoint_mut \
"fn main() -> i64 {
    mut a = [1, 2, 3]
    x = &mut a[0]
    y = &mut a[1]
    print(*x)
    print(*y)
    0
}"

reject index_overlap_mut "while field 'a[0]' is borrowed" \
"fn main() -> i64 {
    mut a = [1, 2, 3]
    x = &mut a[0]
    y = &mut a[0]
    0
}"

reject index_read_same "while mutably borrowed" \
"fn main() -> i64 {
    mut a = [1, 2, 3]
    x = &mut a[0]
    print(a[0])
    0
}"

accept index_read_disjoint \
"fn main() -> i64 {
    mut a = [1, 2, 3]
    x = &mut a[0]
    print(*x)
    print(a[1])
    0
}"

reject index_whole_base "while it is borrowed" \
"fn main() -> i64 {
    mut a = [1, 2, 3]
    x = &mut a
    y = &mut a[0]
    0
}"

accept index_nested_disjoint \
"struct S { arr: [i64] }
fn main() -> i64 {
    mut s = S { arr: [1, 2, 3] }
    x = &mut s.arr[0]
    y = &mut s.arr[1]
    print(*x)
    print(*y)
    0
}"

reject index_dynamic_whole "while field 'a[0]' is borrowed" \
"fn main() -> i64 {
    mut a = [1, 2, 3]
    mut i = 0
    x = &mut a[i]
    y = &mut a[0]
    0
}"

echo "borrowck: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
