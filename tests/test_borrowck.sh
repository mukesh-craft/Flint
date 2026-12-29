#!/usr/bin/env bash
# Borrow-checker soundness regressions. Every reject must be a compile-time
# error; every accept must compile. These cover the 2026-10-30 audit holes:
# loop move revival, move-while-borrowed, use-after-move, and copy types.
# Usage: bash tests/test_borrowck.sh [path/to/flintc]   (default: ./flintc)
set -u
FLINTC="${1:-./flintc}"
_TMPBASE="${TMPDIR:-/tmp}"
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
    print(*r)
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
    print(*r)
    0
}"

reject mut_while_shared "cannot mutably borrow 'x' while it is borrowed" \
"fn main() -> i64 {
    mut x = 1
    r = &x
    s = &mut x
    print(*r)
    0
}"

reject use_while_mut "cannot use 'x' while mutably borrowed" \
"fn main() -> i64 {
    mut x = 1
    r = &mut x
    print(x)
    print(*r)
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
    print(*s)
    0
}"

reject reborrow_twice "cannot mutably borrow 'r' while it is borrowed" \
"fn main() -> i64 {
    mut x = 1
    r = &mut x
    s = &mut *r
    t = &mut *r
    print(*s)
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
    print(*r)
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
    print(*a)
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
    print(*a)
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
    print(*x)
    0
}"

reject index_read_same "while mutably borrowed" \
"fn main() -> i64 {
    mut a = [1, 2, 3]
    x = &mut a[0]
    print(a[0])
    print(*x)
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
    print(*x)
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
    print(*x)
    0
}"

# NLL slice (SAFE-0001): a loan ends at its holder's last use, not at
# scope exit. Each accept below was a lexical false reject.
accept nll_dead_shared_then_move \
"fn main() -> i64 {
    s = flint_str_concat(\"a\", \"b\")
    r = &s
    print(*r)
    t = s
    print(flint_str_length(t))
    0
}"

accept nll_dead_mut_then_use \
"fn main() -> i64 {
    mut x = 1
    r = &mut x
    print(*r)
    print(x)
    0
}"

accept nll_dead_shared_then_mut \
"fn main() -> i64 {
    mut x = 1
    r = &x
    print(*r)
    s = &mut x
    print(*s)
    0
}"

accept nll_dead_borrow_then_assign \
"fn main() -> i64 {
    mut x = 1
    r = &x
    print(*r)
    x = 2
    print(x)
    0
}"

accept nll_inline_borrow_then_assign \
"fn main() -> i64 {
    mut x = 1
    print(*&mut x)
    x = 2
    print(x)
    0
}"

accept nll_dead_field_then_use \
"struct P { x: i64 }
fn main() -> i64 {
    mut p = P { x: 1 }
    r = &mut p.x
    print(*r)
    print(p.x)
    0
}"

accept nll_dead_index_then_read \
"fn main() -> i64 {
    mut a = [1, 2, 3]
    x = &mut a[0]
    print(*x)
    print(a[0])
    0
}"

# NLL slice 2 (SAFE-0001): conditional borrows are path-sensitive. A
# loan whose holder is used only on the other arm (or after the join on
# a path through that arm) is dead on this arm; arm-created loans used
# after the join stay live there. Rebinding a holder ends its old loan.
accept nll_cond_shared_mutate_then \
"fn main() -> i64 {
    mut x = 1
    r = &x
    c = 1
    if c > 0 {
        x = 2
    } else {
        print(*r)
    }
    print(x)
    0
}"

accept nll_cond_mut_mutate_then \
"fn main() -> i64 {
    mut x = 1
    r = &mut x
    c = 1
    if c > 0 {
        x = 2
    } else {
        print(*r)
    }
    print(x)
    0
}"

accept nll_cond_use_owner_then \
"fn main() -> i64 {
    mut x = 1
    r = &mut x
    c = 1
    if c > 0 {
        print(x)
    } else {
        print(*r)
    }
    0
}"

accept nll_cond_create_else_mut \
"fn main() -> i64 {
    mut x = 1
    mut y = 2
    mut r = &mut y
    c = 1
    if c > 0 {
        r = &mut x
    } else {
        x = 2
    }
    print(*r)
    0
}"

accept nll_reassign_ref_kills_loan \
"fn main() -> i64 {
    mut x = 1
    mut r = &x
    print(*r)
    r = &mut x
    print(*r)
    0
}"

reject nll_cond_live_after_join "while borrowed" \
"fn main() -> i64 {
    mut x = 1
    r = &x
    c = 1
    if c > 0 {
        x = 2
    } else {
        print(*r)
    }
    print(*r)
    0
}"

reject nll_branch_loan_conflict_after_join "while mutably borrowed" \
"fn main() -> i64 {
    mut x = 1
    mut y = 2
    mut r = &mut y
    c = 1
    if c > 0 {
        r = &mut x
    } else {
        print(0)
    }
    print(x)
    print(*r)
    0
}"

# NLL slice 3 (SAFE-0001): self-reborrow transfer, match arms, and
# loop back-edge pinning. Shapes mirror Rust NLL (RFC 2094):
# `r = &mut *r` is accepted and stays a loan on the referent; a loan
# used in a match arm is dead on the other arms; a pre-loop loan used
# in the body crosses the back edge, so mutating the referent after
# its last textual use in the body still rejects.
accept nll_self_reborrow_mut \
"fn main() -> i64 {
    mut x = 1
    mut r = &mut x
    r = &mut *r
    print(*r)
    print(x)
    0
}"

accept nll_self_reborrow_shared \
"fn main() -> i64 {
    mut x = 1
    mut r = &x
    r = &*r
    print(*r)
    0
}"

reject nll_self_reborrow_through_shared "cannot mutably reborrow through shared reference 'r'" \
"fn main() -> i64 {
    mut x = 1
    mut r = &x
    r = &mut *r
    print(*r)
    0
}"

accept nll_loop_self_reborrow \
"fn main() -> i64 {
    mut x = 0
    mut r = &mut x
    mut i = 0
    while i < 2 {
        r = &mut *r
        print(*r)
        i = i + 1
    }
    print(x)
    0
}"

accept nll_match_mutate_other_arm \
"enum E { A, B }
fn main() -> i64 {
    mut x = 1
    r = &x
    c = E.A
    y = match c {
        E.A => { x = 2, 0 },
        E.B => { print(*r), 0 },
    }
    print(y)
    print(x)
    0
}"

reject nll_match_live_after_join "while borrowed" \
"enum E { A, B }
fn main() -> i64 {
    mut x = 1
    r = &x
    c = E.A
    y = match c {
        E.A => { x = 2, 0 },
        E.B => { print(*r), 0 },
    }
    print(*r)
    0
}"

reject nll_loop_backedge_assign "while borrowed" \
"fn main() -> i64 {
    mut x = 0
    mut r = &mut x
    mut i = 0
    while i < 2 {
        print(*r)
        i = i + 1
        x = 5
    }
    print(x)
    0
}"

accept nll_loop_rebind_then_assign \
"fn main() -> i64 {
    mut x = 0
    mut r = &mut x
    mut i = 0
    while i < 2 {
        r = &mut x
        print(*r)
        i = i + 1
        x = 5
    }
    print(x)
    0
}"

reject nll_loop_live_after_only "while borrowed" \
"fn main() -> i64 {
    mut x = 1
    r = &x
    mut i = 0
    while i < 2 {
        x = 2
        i = i + 1
    }
    print(*r)
    0
}"

# NLL slice 4 (SAFE-0001): loop segment liveness. A loan created by a
# rebind at the bottom of the body wraps the back edge to its segment
# read (top of body, or the condition) next iteration, so mutating its
# referent after the rebind rejects. The carried loan dies after its
# last segment read, so mutating the old referent before the rebind
# accepts. Shapes verified against rustc (E0506 on the rejects).
reject nll_loop_bottom_rebind_mutate "while borrowed" \
"fn main() -> i64 {
    mut x = 0
    mut y = 9
    mut r = &mut y
    mut i = 0
    while i < 2 {
        print(*r)
        r = &mut x
        i = i + 1
        x = 5
    }
    print(x)
    0
}"

accept nll_loop_segment_mutate_old_referent \
"fn main() -> i64 {
    mut x = 0
    mut y = 9
    mut r = &mut y
    mut i = 0
    while i < 2 {
        print(*r)
        y = 5
        r = &mut x
        i = i + 1
    }
    print(x)
    0
}"

accept nll_loop_no_segment_use_mutate_before_rebind \
"fn main() -> i64 {
    mut x = 0
    mut y = 9
    mut r = &mut y
    mut i = 0
    while i < 2 {
        y = 5
        r = &mut x
        print(*r)
        i = i + 1
    }
    print(x)
    0
}"

reject nll_loop_cond_carried_mutate "while borrowed" \
"fn main() -> i64 {
    mut x = 0
    mut y = 3
    mut r = &mut y
    mut i = 0
    while i < *r {
        r = &mut x
        i = i + 1
        x = 5
    }
    print(x)
    0
}"

reject nll_loop_nested_segment_mutate "while borrowed" \
"fn main() -> i64 {
    mut x = 0
    mut y = 9
    mut r = &mut y
    mut i = 0
    mut j = 0
    while i < 2 {
        j = 0
        while j < 2 {
            print(*r)
            y = 5
            j = j + 1
        }
        r = &mut x
        i = i + 1
    }
    print(x)
    0
}"

# SAFE-0001 CFG region inference: loan expiry follows CFG liveness
# (live-in sets with loop fixpoint, break/continue/return edges), not
# textual last use. Rebind in both arms ends the carried loan before
# the join; a loan read only before break/return is dead past them;
# a conditional-origin rebind kills the old loan on that arm; the
# continue shape still wraps the back edge and rejects. All shapes
# verified against rustc.
accept cfg_both_arms_rebind_mutate_old \
"fn main() -> i64 {
    mut x = 0
    mut y = 9
    mut r = &y
    mut i = 0
    c = 1
    while i < 2 {
        print(*r)
        if c > 0 {
            r = &x
        } else {
            r = &x
        }
        y = 5
        i = i + 1
    }
    print(x)
    0
}"

accept cfg_break_exit_mutate \
"fn main() -> i64 {
    mut x = 1
    r = &x
    mut i = 0
    while i < 2 {
        print(*r)
        break
    }
    x = 5
    print(x)
    0
}"

accept cfg_return_edge_mutate \
"fn main() -> i64 {
    mut x = 1
    r = &x
    c = 1
    if c > 0 {
        x = 2
        print(x)
        return 0
    }
    print(*r)
    0
}"

accept cfg_cond_origin_mutate \
"fn main() -> i64 {
    mut x = 1
    mut y = 2
    mut r = &x
    c = 1
    if c > 0 {
        r = &y
        x = 5
    }
    print(*r)
    print(x)
    0
}"

reject cfg_continue_backedge_mutate "while borrowed" \
"fn main() -> i64 {
    mut x = 0
    mut y = 3
    mut r = &mut y
    mut i = 0
    while i < 2 {
        print(*r)
        r = &mut x
        i = i + 1
        if i < 2 {
            continue
        }
        x = 5
    }
    print(x)
    0
}"

# SAFE-0001 Polonius boundary pins (Round 13 descope): conditional-origin
# joins are path-sensitive where the origin is provably overwritten or the
# holder is dead; a live conditional origin at the join still rejects.
accept cfg_cond_origin_postjoin_both_arms_mutate_old \
"fn main() -> i64 {
    mut x = 1
    mut y = 2
    mut r = &x
    c = 1
    if c > 0 { r = &y } else { r = &y }
    x = 5
    print(*r)
    print(x)
    0
}"

accept cfg_cond_origin_postjoin_dead_holder_mutate \
"fn main() -> i64 {
    mut x = 1
    mut y = 2
    mut r = &x
    c = 1
    if c > 0 { r = &y } else { print(*r) }
    x = 5
    print(x)
    0
}"

accept cfg_cond_origin_arms_use_postjoin_mutate \
"fn main() -> i64 {
    mut x = 1
    mut y = 2
    mut r = &x
    c = 1
    if c > 0 { r = &y
        print(*r) } else { print(*r) }
    x = 5
    print(x)
    0
}"

reject cfg_cond_origin_postjoin_mutate_live_origin "while borrowed" \
"fn main() -> i64 {
    mut x = 1
    mut y = 2
    mut r = &x
    c = 1
    if c > 0 { r = &y }
    x = 5
    print(*r)
    0
}"

echo "borrowck: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
