# Chapter 11 — Memory and safety: ownership, borrows, leases

> **Review first (from memory):**
> 1. `try` on `None` — compiles? runs? outcome?
> 2. `err_occurred()` — check it when, exactly?
> 3. Enum equality compares what two parts?

**Must know**

- Assignment **moves** owned values (strings, arrays): the source name is spent.
- `&x` borrows; while borrowed, the original can't be mutated.
- Runtime **Aegis leases** backstop what static checking can't track: stale handles panic.
- Bounds and overflow checks are on by default; `--unsafe` turns them off (loudly announced).

**Key terms**

| Term | Meaning |
|---|---|
| Move | Ownership transfers; the old name becomes unusable |
| Borrow | A temporary reference (`&x`, read via `*ref`) |
| Lease | A generational handle from `aegis_alloc` to tracked memory |
| Generation | A counter bumped on free; stale tickets mismatch and panic |

## 11.1 Moves: using a string spends it

```flint
fn main() -> i64 {
    x = "hello"
    y: str = x
    print(y)
    0
}
```

```text
hello
```

That works — `y` now owns the string. This doesn't:

```flint-error
fn main() -> i64 {
    x = "hello"
    y = x
    print(x)
}
```

Chapter 8 hit the same rule with arrays (`for x in a` consumes `a`).
Integers (`i64`) are plain copies — moving them copies the number. Owned
heap values (strings, arrays, bytes, handles) move instead. The compiler
tells you the moment you use a spent name; it is never a runtime surprise.

## 11.2 Borrows: look, don't touch

```flint
fn main() -> i64 {
    x = 42
    ref = &x
    print(*ref)
    0
}
```

```text
42
```

While `ref` lives, `x` may not be mutated:

```flint-error
fn main() -> i64 {
    mut x = 42
    ref = &x
    x = 99
    print(*ref)
}
```

Borrow checking catches use-after-move and conflicting access at compile
time. References are for *looking*; the codecision about who owns the data
stays explicit (Chapter 14 threads lean on exactly these rules).

## 11.3 Aegis leases: the runtime backstop

Some misuse is invisible statically — a handle laundered through
arithmetic, an FFI escape, a dynamic free. Aegis leases track allocations
generationally: free a lease and its generation bumps, so any stale copy
panics instead of reading freed memory.

```flint
fn main() -> i64 {
    lease = aegis_alloc(16)
    aegis_write_i64(lease, 0, 7)
    print(aegis_read_i64(lease, 0))
    print(aegis_check(lease))
    aegis_free(lease)
    print(aegis_check(lease))
    0
}
```

```text
7
1
0
```

`aegis_check` reports liveness (1 = alive, 0 = retired). Now the laundered
stale read — this compiles (the compiler can't track `lease + 0`) and then
the runtime lease table panics, exactly as designed:

```flint-panic
fn main() -> i64 {
    lease = aegis_alloc(16)
    aegis_write_i64(lease, 0, 123)
    raw = lease + 0
    aegis_free(lease)
    v = aegis_read_i64(raw, 0)
    print(v)
    0
}
```

## 11.4 Checks, `--unsafe`, and honest scope

Bounds, overflow, division-by-zero, and lease checks are **on by default**
and this is a deliberate speed-for-safety trade (measured in the repo
README benchmarks). `--unsafe` disables overflow and bounds checks — and
prints a warning on *every* compile saying so. Reach for it only with
measurements in hand, never by habit.

Honest scope, in the project's own words: these mechanisms cover the
safe-code model the compiler implements — this is **not** a proof that
every path is memory-safe. Escaped closure environments are allocated but
not yet freed (Chapter 12), C FFI sits outside the checked model, and
`--unsafe` opts out. Treat Flint as "loud failure by default", which is
still a large step from C's silent corruption.

**Common traps**

- Use-after-move (`print(x)` after `y = x`) — restructure to one owner.
- Mutating while borrowed — finish with the reference first.
- Forgetting the matching free (`free`, `str_free`, `vec_free`…) in loops — leaks accumulate silently in long-running programs.
- Reaching for `--unsafe` to "fix" a panic instead of fixing the bug.

**Practice**

1. Predict then run the move-error program. Read the compiler's exact complaint.
2. Rewrite it legally two ways: print `y` only; or copy the value out as an `i64` first.
3. Predict then run the borrow-error program. Which line does the compiler reject?
4. Extend the lease demo: read via the stale `raw` *before* freeing — works. Free first, then read — panics. Run both.

**30-second recall**

1. `y = x` for a string does what to `x`?
2. What does a borrow forbid while it lives?
3. Why does the laundered-lease read panic instead of returning 123?