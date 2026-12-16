#!/usr/bin/env bash
# AEGIS static pass: each documented compile-time reject must be produced,
# and valid lease code must still compile. These are the errors
# runtime/flint_aegis.h documents as "compile-time rejects"; before
# AegisChecker was restored all of them were runtime-only panics.
# Usage: bash tests/test_aegis.sh [path/to/flintc]   (default: ./flintc)
set -u
FLINTC="${1:-./flintc}"
_TMPBASE="${TMPDIR:-/data/data/com.termux/files/usr/tmp}"
TMPD="$_TMPBASE/slipstream/aegis"
mkdir -p "$TMPD"
pass=0; fail=0

# trap <name> <expected-substring> <source> -- must compile, then panic at run
trap() {
  name="$1"; want="$2"; src="$3"
  printf '%s\n' "$src" > "$TMPD/$name.fl"
  if ! "$FLINTC" "$TMPD/$name.fl" --no-run -o "$TMPD/$name.bin" > "$TMPD/$name.err" 2>&1; then
    echo "FAIL $name: failed to compile: $(head -n1 "$TMPD/$name.err")"
    fail=$((fail+1)); return
  fi
  out="$("$TMPD/$name.bin" 2>&1)"
  if printf '%s' "$out" | grep -qF "$want"; then
    pass=$((pass+1))
  else
    echo "FAIL $name: expected trap '$want', got: $(printf '%s' "$out" | head -n1)"
    fail=$((fail+1))
  fi
}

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

# accept <name> <source> -- must compile cleanly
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

ALLOC='a = flint_aegis_alloc(64)'

reject uaf "aegis_uaf" \
"fn main() -> i64 {
    $ALLOC
    flint_aegis_write_i64(a, 0, 5)
    flint_aegis_free(a)
    print(flint_aegis_read_i64(a, 0))
    0
}"

reject double_free "aegis_double_free" \
"fn main() -> i64 {
    $ALLOC
    flint_aegis_free(a)
    flint_aegis_free(a)
    0
}"

reject branch_uaf "aegis_branch_uaf" \
"fn main(c: i64) -> i64 {
    $ALLOC
    if c == 1 {
        flint_aegis_free(a)
        print(flint_aegis_read_i64(a, 0))
    } else {
        print(flint_aegis_read_i64(a, 1))
    }
    0
}"

reject move_twice "moved twice" \
"fn main() -> i64 {
    $ALLOC
    b = flint_aegis_move(a)
    c = flint_aegis_move(a)
    0
}"

reject use_after_move "used after move" \
"fn main() -> i64 {
    $ALLOC
    b = flint_aegis_move(a)
    print(flint_aegis_read_i64(a, 0))
    0
}"

reject free_while_borrowed "while it is borrowed" \
"fn main() -> i64 {
    $ALLOC
    c = flint_aegis_borrow(a)
    flint_aegis_free(a)
    0
}"

# One-arm retirement must become a maybe-dead state at the join, not vanish.
reject one_arm_free_then_use "may be freed or moved" \
"fn main(c: i64) -> i64 {
    $ALLOC
    if c == 1 {
        flint_aegis_free(a)
    }
    print(flint_aegis_read_i64(a, 0))
    0
}"

reject one_arm_move_then_use "may be freed or moved" \
"fn main(c: i64) -> i64 {
    $ALLOC
    if c == 1 {
        b = flint_aegis_move(a)
    }
    print(flint_aegis_read_i64(a, 0))
    0
}"

reject borrow_after_one_arm_free "may be retired" \
"fn main(c: i64) -> i64 {
    $ALLOC
    if c == 1 {
        flint_aegis_free(a)
    }
    b = flint_aegis_borrow(a)
    0
}"

reject double_free_same_arm "aegis_double_free" \
"fn main(c: i64) -> i64 {
    $ALLOC
    if c == 1 {
        flint_aegis_free(a)
        flint_aegis_free(a)
    }
    0
}"

reject unborrow_without_borrow "aegis_unborrow" \
"fn main() -> i64 {
    $ALLOC
    flint_aegis_unborrow(a)
    0
}"

reject free_through_borrowed_alias "while it is borrowed" \
"fn main() -> i64 {
    $ALLOC
    c = flint_aegis_borrow(a)
    flint_aegis_free(c)
    0
}"

accept ok_reinit_after_free \
"fn main(c: i64) -> i64 {
    mut a = flint_aegis_alloc(64)
    if c == 1 {
        flint_aegis_free(a)
        a = flint_aegis_alloc(64)
    }
    print(flint_aegis_read_i64(a, 0))
    0
}"

# Valid: alloc, write, read, move, borrow/unborrow, free, and the documented
# weak-reference query on a freed lease (which must NOT be a use-after-free).
accept ok_basic \
"fn main() -> i64 {
    $ALLOC
    flint_aegis_write_i64(a, 0, 42)
    print(flint_aegis_read_i64(a, 0))
    flint_println(\"\")
    b = flint_aegis_move(a)
    print(flint_aegis_len(b))
    flint_println(\"\")
    c = flint_aegis_borrow(b)
    print(flint_aegis_read_i64(c, 0))
    flint_println(\"\")
    flint_aegis_unborrow(c)
    flint_aegis_free(b)
    print(flint_aegis_check(b))
    flint_println(\"\")
    0
}"

accept ok_branch_free \
"fn main(c: i64) -> i64 {
    $ALLOC
    if c == 1 {
        flint_aegis_free(a)
    } else {
        flint_aegis_free(a)
    }
    0
}"

# Integer division/modulo by zero is UB in LLVM, not a panic: `100 / 0`
# silently produced a garbage exit status. Both must trap.
trap div_zero "division by zero" \
"fn main() -> i64 {
    z = 0
    print(100 / z)
    0
}"

trap mod_zero "division by zero" \
"fn main() -> i64 {
    print(5 % 0)
    0
}"

accept ok_div \
"fn main() -> i64 {
    a = 84
    b = 2
    print(a / b)
    print(a % b)
    print(a / 7)
    0
}"

# ---- S5: UAF quarantine for str / map / chan ----
# Leases cover only explicit flint_aegis_* allocations, so a stale pointer to a
# freed string used to read whatever the allocator handed out next. With
# FLINT_AEGIS_QUARANTINE=1 the freed block is retained and poisoned, so the
# same read traps. Both behaviours are asserted: without the flag the program
# runs (that is the default fast path), with it the read must panic.

run_ok() { # $1=name $2=src -- must compile and exit 0
  name="$1"; src="$2"
  printf '%s\n' "$src" > "$TMPD/$name.fl"
  if ! "$FLINTC" "$TMPD/$name.fl" --no-run -o "$TMPD/$name.bin" > "$TMPD/$name.err" 2>&1; then
    echo "FAIL $name: failed to compile: $(head -n1 "$TMPD/$name.err")"
    fail=$((fail+1)); return
  fi
  if timeout 60 "$TMPD/$name.bin" > "$TMPD/$name.out" 2> "$TMPD/$name.run.err"; then
    pass=$((pass+1))
  else
    echo "FAIL $name: runtime exit $? $(head -n1 "$TMPD/$name.run.err")"
    fail=$((fail+1))
  fi
}

quarantine_traps() { # $1=name $2=src $3=expected-output-before-panic
  name="$1"; src="$2"; want="$3"
  printf '%s\n' "$src" > "$TMPD/$name.fl"
  if ! "$FLINTC" "$TMPD/$name.fl" --no-run -o "$TMPD/$name.bin" > "$TMPD/$name.err" 2>&1; then
    echo "FAIL $name: failed to compile: $(head -n1 "$TMPD/$name.err")"
    fail=$((fail+1)); return
  fi
  # No env var: the quarantine is on by default, so this asserts the default.
  out="$("$TMPD/$name.bin" 2>&1)"
  if printf '%s' "$out" | grep -q "use-after-free"; then
    if printf '%s' "$out" | grep -qF "$want"; then pass=$((pass+1));
    else echo "FAIL $name: trapped but output before it was wrong"; fail=$((fail+1)); fi
  else
    echo "FAIL $name: stale read did not trap: $(printf '%s' "$out" | head -n1)"
    fail=$((fail+1))
  fi
}

quarantine_traps uaf_str \
"fn main() -> i64 {
    s = flint_str_concat(\"ab\", \"cd\")
    flint_println(s)
    flint_str_free(s)
    print(flint_str_length(s))
    0
}" "abcd"

quarantine_traps uaf_map \
"fn main() -> i64 {
    m = flint_map_new()
    flint_map_set(m, \"k\", 7)
    flint_println(\"mapped\")
    flint_map_free(m)
    print(flint_map_get(m, \"k\"))
    0
}" "mapped"

quarantine_traps uaf_chan \
"fn main() -> i64 {
    ch = flint_chan_new(4)
    flint_chan_send(ch, 7)
    flint_println(\"sent\")
    flint_chan_free(ch)
    flint_chan_send(ch, 9)
    print(flint_chan_recv(ch))
    0
}" "sent"

# FLINT_AEGIS_QUARANTINE=0 is the documented opt-out and must still work.
accept ok_after_free \
"fn main() -> i64 {
    s = flint_str_concat(\"ab\", \"cd\")
    flint_println(s)
    flint_str_free(s)
    0
}"

# The documented opt-out must still work: quarantine off, the stale read
# completes (that is the point of the escape hatch) and valid code is fine.
optout_ok() { # $1=name $2=src
  name="$1"; src="$2"
  printf '%s\n' "$src" > "$TMPD/$name.fl"
  if ! "$FLINTC" "$TMPD/$name.fl" --no-run -o "$TMPD/$name.bin" > "$TMPD/$name.err" 2>&1; then
    echo "FAIL $name: failed to compile: $(head -n1 "$TMPD/$name.err")"
    fail=$((fail+1)); return
  fi
  if FLINT_AEGIS_QUARANTINE=0 "$TMPD/$name.bin" > /dev/null 2>&1; then
    pass=$((pass+1))
  else
    echo "FAIL $name: FLINT_AEGIS_QUARANTINE=0 should let the read through"
    fail=$((fail+1))
  fi
}

optout_ok optout_str \
"fn main() -> i64 {
    s = flint_str_concat(\"ab\", \"cd\")
    flint_println(s)
    flint_str_free(s)
    print(flint_str_length(s))
    0
}"

trap double_str_free "use-after-free on a quarantined pointer" \
"fn main() -> i64 {
    s = flint_str_concat(\"a\", \"b\")
    flint_str_free(s)
    flint_str_free(s)
    0
}"

run_ok concurrent_quarantine \
"fn worker(_arg: i64) -> i64 {
    mut j = 0
    while j < 2000 {
        s = flint_str_concat(\"aaaa\", \"bbbb\")
        flint_str_free(s)
        j = j + 1
    }
    0
}
fn main() -> i64 {
    t1 = flint_thread_spawn(\"worker\", 1)
    t2 = flint_thread_spawn(\"worker\", 2)
    t3 = flint_thread_spawn(\"worker\", 3)
    t4 = flint_thread_spawn(\"worker\", 4)
    flint_thread_join(t1)
    flint_thread_join(t2)
    flint_thread_join(t3)
    flint_thread_join(t4)
    print(1)
    0
}"


reject toctou_check_then_unchecked "aegis_toctou" \
"fn main() -> i64 {
    $ALLOC
    if flint_aegis_check(a) != 0 {
        x = flint_aegis_read_i64_unchecked(a, 0)
    }
    flint_aegis_free(a)
    0
}"

accept checked_access_after_check \
"fn main() -> i64 {
    $ALLOC
    if flint_aegis_check(a) != 0 {
        x = flint_aegis_read_i64(a, 0)
    }
    flint_aegis_free(a)
    0
}"


# F8/F9: a helper that retires a lease parameter must affect the caller.
reject helper_free "aegis_uaf: lease 'a' used after free" \
"fn drop(x: i64) -> i64 { flint_aegis_free(x) }
fn main() -> i64 {
    a = flint_aegis_alloc(8)
    drop(a)
    print(flint_aegis_read_i64(a, 0))
    0
}"

reject helper_free_transitive "aegis_uaf: lease 'a' used after free" \
"fn drop(x: i64) -> i64 { flint_aegis_free(x) }
fn wrapper(x: i64) -> i64 { drop(x) }
fn main() -> i64 {
    a = flint_aegis_alloc(8)
    wrapper(a)
    print(flint_aegis_read_i64(a, 0))
    0
}"

reject helper_move "aegis_uaf: lease 'a' used after move" \
"fn take(x: i64) -> i64 { flint_aegis_move(x) }
fn main() -> i64 {
    a = flint_aegis_alloc(8)
    take(a)
    print(flint_aegis_read_i64(a, 0))
    0
}"

reject helper_borrow "cannot free lease 'a' while it is borrowed" \
"fn hold(x: i64) -> i64 { flint_aegis_borrow(x) }
fn main() -> i64 {
    a = flint_aegis_alloc(8)
    hold(a)
    flint_aegis_free(a)
    0
}"

accept helper_unborrow \
"fn release(x: i64) -> i64 { flint_aegis_unborrow(x) }
fn main() -> i64 {
    a = flint_aegis_alloc(8)
    b = flint_aegis_borrow(a)
    release(b)
    flint_aegis_free(a)
    0
}"

run_ok helper_make \
"fn make() -> i64 { flint_aegis_alloc(8) }
fn main() -> i64 {
    a = make()
    flint_aegis_write_i64(a, 0, 1)
    flint_aegis_free(a)
    0
}"


# F8: lease projections (struct field / constant array index).
reject field_uaf "aegis_uaf: lease 'b.lease' used after free" \
"struct Box { lease: i64 }
fn main() -> i64 {
    b = Box { lease: flint_aegis_alloc(8) }
    flint_aegis_free(b.lease)
    print(flint_aegis_read_i64(b.lease, 0))
    0
}"

reject index_uaf "aegis_uaf: lease 'arr[0]' used after free" \
"fn main() -> i64 {
    arr = [flint_aegis_alloc(8), flint_aegis_alloc(8)]
    flint_aegis_free(arr[0])
    print(flint_aegis_read_i64(arr[0], 0))
    0
}"

reject dynamic_index "aegis_projection: dynamic index into lease container 'arr'" \
"fn main() -> i64 {
    arr = [flint_aegis_alloc(8), flint_aegis_alloc(8)]
    i = 0
    flint_aegis_free(arr[i])
    0
}"

accept field_ok \
"struct Box { lease: i64 }
fn main() -> i64 {
    b = Box { lease: flint_aegis_alloc(8) }
    flint_aegis_write_i64(b.lease, 0, 7)
    flint_aegis_free(b.lease)
    0
}"


# F9: a returning arm does not poison the fallthrough path, but a break or
# continue after a retirement does.
accept return_arm_ok \
"fn main() -> i64 {
    a = flint_aegis_alloc(8)
    if flint_aegis_check(a) == 0 {
        flint_aegis_free(a)
        return 0
    }
    print(flint_aegis_read_i64(a, 0))
    flint_aegis_free(a)
    0
}"

reject break_after_free "is already freed" \
"fn main() -> i64 {
    a = flint_aegis_alloc(8)
    mut i = 0
    while i < 1 {
        flint_aegis_free(a)
        break
    }
    print(flint_aegis_read_i64(a, 0))
    0
}"

reject continue_after_free "is already freed" \
"fn main() -> i64 {
    a = flint_aegis_alloc(8)
    mut i = 0
    while i < 1 {
        flint_aegis_free(a)
        i = i + 1
        continue
    }
    print(flint_aegis_read_i64(a, 0))
    0
}"

reject nested_branch_use_after_free "aegis_branch_uaf" \
"fn main(c: i64) -> i64 {
    $ALLOC
    if c == 1 {
        flint_aegis_free(a)
        if c == 2 {
            print(flint_aegis_read_i64(a, 0))
        }
    }
    0
}"

reject nested_branch_else_use_after_free "aegis_branch_uaf" \
"fn main(c: i64) -> i64 {
    $ALLOC
    if c == 1 {
        flint_aegis_free(a)
        if c == 2 {
            print(1)
        } else {
            print(flint_aegis_read_i64(a, 0))
        }
    }
    0
}"

reject nested_branch_join "may be freed or moved" \
"fn main(c: i64) -> i64 {
    $ALLOC
    if c == 1 {
        flint_aegis_free(a)
        if c == 2 {
            print(1)
        }
    }
    print(flint_aegis_read_i64(a, 0))
    0
}"

accept nested_branch_both_free \
"fn main(c: i64) -> i64 {
    $ALLOC
    if c == 1 {
        if c == 2 {
            flint_aegis_free(a)
        } else {
            flint_aegis_free(a)
        }
    } else {
        flint_aegis_free(a)
    }
    0
}"

reject loop_in_branch_uaf "may be freed or moved" \
"fn main(c: i64) -> i64 {
    $ALLOC
    if c == 1 {
        mut i = 0
        while i < 2 {
            print(flint_aegis_read_i64(a, 0))
            if i == 0 {
                flint_aegis_free(a)
            }
            i = i + 1
        }
    }
    0
}"

accept branch_sibling_isolation \
"fn main(c: i64) -> i64 {
    $ALLOC
    if c == 1 {
        flint_aegis_free(a)
    } else {
        print(flint_aegis_read_i64(a, 0))
    }
    0
}"


reject nested_branch_one_arm_join "may be freed or moved" \
"fn main(c: i64) -> i64 {
    $ALLOC
    if c == 1 {
        if c == 2 {
            flint_aegis_free(a)
        }
        print(flint_aegis_read_i64(a, 0))
    }
    0
}"

reject loop_zero_iteration_reinit "may be freed or moved" \
"fn main(c: i64, d: i64) -> i64 {
    mut a = flint_aegis_alloc(8)
    if c == 1 {
        flint_aegis_free(a)
        mut i = d
        while i != 0 {
            a = flint_aegis_alloc(8)
            i = 0
        }
        print(flint_aegis_read_i64(a, 0))
    }
    0
}"

reject loop_zero_iteration_toplevel "may be freed or moved" \
"fn main(d: i64) -> i64 {
    mut a = flint_aegis_alloc(8)
    flint_aegis_free(a)
    mut i = d
    while i != 0 {
        a = flint_aegis_alloc(8)
        i = 0
    }
    print(flint_aegis_read_i64(a, 0))
    0
}"

# The backend choice must not disable the checker: QBE runs the same AEGIS
# pass before emitting IL, so this fails at check time even without `qbe`.
printf '%s\n' "fn main() -> i64 {
    a = flint_aegis_alloc(8)
    flint_aegis_free(a)
    print(flint_aegis_read_i64(a, 0))
    0
}" > "$TMPD/qbe_uaf.fl"
if "$FLINTC" "$TMPD/qbe_uaf.fl" --backend qbe -o "$TMPD/qbe_uaf" 2>&1 | grep -qF "aegis_uaf"; then
  pass=$((pass+1))
else
  echo "FAIL qbe_aegis: QBE path did not reject use-after-free"
  fail=$((fail+1))
fi

reject branch_reinit_sibling "may be freed or moved" \
"fn main(c: i64) -> i64 {
    mut a = flint_aegis_alloc(8)
    if c == 1 {
        flint_aegis_free(a)
    } else {
        a = flint_aegis_alloc(8)
    }
    print(flint_aegis_read_i64(a, 0))
    0
}"

reject aggregate_loop_zero_iteration "may be freed or moved" \
"struct Box { lease: i64 }
fn main(d: i64) -> i64 {
    mut b = Box { lease: flint_aegis_alloc(8) }
    flint_aegis_free(b.lease)
    mut i = d
    while i != 0 {
        b = Box { lease: flint_aegis_alloc(8) }
        i = 0
    }
    print(flint_aegis_read_i64(b.lease, 0))
    0
}"

reject branch_local_double_free "already freed" \
"fn main(c: i64) -> i64 {
    if c == 1 {
        x = flint_aegis_alloc(8)
        flint_aegis_free(x)
        flint_aegis_free(x)
    }
    0
}"

reject branch_aggregate_reinit_sibling "may be freed or moved" \
"struct Box { lease: i64 }
fn main(c: i64) -> i64 {
    mut b = Box { lease: flint_aegis_alloc(8) }
    if c == 1 { flint_aegis_free(b.lease) }
    else { b = Box { lease: flint_aegis_alloc(8) } }
    print(flint_aegis_read_i64(b.lease, 0))
    0
}"

reject aggregate_loop_free_after_reinit "may be freed or moved" \
"struct Box { lease: i64 }
fn main(d: i64) -> i64 {
    mut b = Box { lease: flint_aegis_alloc(8) }
    mut i = d
    while i != 0 {
        b = Box { lease: flint_aegis_alloc(8) }
        flint_aegis_free(b.lease)
        i = 0
    }
    print(flint_aegis_read_i64(b.lease, 0))
    0
}"

accept branch_alias_reinit \
"fn main(c: i64) -> i64 {
    mut root = flint_aegis_alloc(8)
    mut alias = flint_aegis_borrow(root)
    if c == 1 { alias = flint_aegis_alloc(8) }
    else { alias = flint_aegis_alloc(8) }
    flint_aegis_free(root)
    0
}"

reject branch_loop_sibling "may be freed or moved" \
"struct Box { lease: i64 }
fn main(c: i64, d: i64) -> i64 {
    mut b = Box { lease: flint_aegis_alloc(8) }
    if c == 1 {
        mut i = d
        while i != 0 { b = Box { lease: flint_aegis_alloc(8) }; i = 0 }
    } else {
        flint_aegis_free(b.lease)
    }
    print(flint_aegis_read_i64(b.lease, 0))
    0
}"

reject branch_local_loop_projection "may be freed or moved" \
"struct Box { lease: i64 }
fn main(c: i64, d: i64) -> i64 {
    if c == 1 {
        mut b = Box { lease: flint_aegis_alloc(8) }
        mut i = d
        while i != 0 {
            b = Box { lease: flint_aegis_alloc(8) }
            flint_aegis_free(b.lease)
            i = 0
        }
        print(flint_aegis_read_i64(b.lease, 0))
    }
    0
}"

reject branch_loop_reinit_alias "while it is borrowed" \
"fn main(c: i64, d: i64) -> i64 {
    mut root = flint_aegis_alloc(8)
    mut alias = flint_aegis_borrow(root)
    if c == 1 {
        mut i = d
        while i != 0 { alias = flint_aegis_alloc(8); i = 0 }
    } else {
        alias = flint_aegis_alloc(8)
    }
    flint_aegis_free(root)
    0
}"

reject branch_borrow_after_reinit "while it is borrowed" \
"fn main(c: i64) -> i64 {
    mut root = flint_aegis_alloc(8)
    mut alias = flint_aegis_borrow(root)
    if c == 1 { alias = flint_aegis_alloc(8) }
    else { alias = flint_aegis_alloc(8); alias = flint_aegis_borrow(root) }
    flint_aegis_free(root)
    0
}"

reject aggregate_loop_self_assign_after_free "may be freed or moved" \
"struct Box { lease: i64 }
fn main(d: i64) -> i64 {
    mut b = Box { lease: flint_aegis_alloc(8) }
    mut i = d
    while i != 0 {
        flint_aegis_free(b.lease)
        b = b
        i = 0
    }
    print(flint_aegis_read_i64(b.lease, 0))
    0
}"

reject branch_borrow_two_roots "while it is borrowed" \
"fn main(c: i64) -> i64 {
    mut r1 = flint_aegis_alloc(8)
    mut r2 = flint_aegis_alloc(8)
    mut a = flint_aegis_borrow(r1)
    if c == 1 { a = flint_aegis_borrow(r1) }
    else { a = flint_aegis_borrow(r2) }
    flint_aegis_free(r1)
    0
}"

reject nested_branch_invalidates_reinit "while it is borrowed" \
"fn main(c: i64, d: i64) -> i64 {
    mut root = flint_aegis_alloc(8)
    mut alias = flint_aegis_borrow(root)
    if c == 1 {
        alias = flint_aegis_alloc(8)
        if d == 1 { alias = flint_aegis_borrow(root) }
        else { }
    } else {
        alias = flint_aegis_alloc(8)
    }
    flint_aegis_free(root)
    0
}"

echo "aegis: $pass passed, $fail failed"
[ "$fail" -eq 0 ]