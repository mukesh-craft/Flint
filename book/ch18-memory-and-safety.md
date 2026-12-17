# Chapter 18 — Memory and Safety

This chapter explains how Flint keeps your program safe without hiding
what is happening. The short version: Flint checks a lot at compile
time, checks more while running, and when something truly wrong
happens it stops loudly instead of corrupting your data silently.
It is *not* a proof that every program is safe — the last section says
exactly where the edges are.

**In this chapter you will learn**

- What "moving" a value means, and why the old name stops working
- Borrowing: looking at a value without owning it
- Leases: ticket-like handles whose stale copies panic instead of
  reading freed memory
- The `--unsafe` switch, and when (if ever) to use it

## 18.1 Moving: using a string spends it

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

`y` now owns the string. It is fine to print `y`. It is **not** fine to
print `x` — `x` was spent by the move:

```flint-error
fn main() -> i64 {
    x = "hello"
    y = x
    print(x)
    0
}
```

Whole numbers (`i64`) are copies — using the source name afterwards is
fine. Owned things (strings, lists, buffers, handles) move. The compiler
tells you the moment you touch a spent name, before the program runs.

## 18.2 Borrowing: look, don't touch

`&x` makes a *reference* — a way to look at `x` through another name:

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

While the reference lives, the original box must not change:

```flint-error
fn main() -> i64 {
    mut x = 42
    ref = &x
    x = 99
    print(*ref)
    0
}
```

## 18.3 Leases: tickets that expire loudly

Some mistakes are invisible until runtime: a handle passed through
arithmetic, a free done by foreign (C) code. Flint's runtime gives out
**leases** — numbered tickets for memory blocks. Freeing a ticket bumps
its number. A stale ticket (old number) no longer matches, and using it
panics instead of reading whatever now lives there.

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

`aegis_check` answers "is this ticket still valid?" (1 yes, 0 retired).
Now the sneaky version — the ticket is laundered through arithmetic
(`lease + 0`), so the *compiler* cannot track it. It compiles… and the
runtime still catches the stale read:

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

## 18.4 Checks, `--unsafe`, and honest limits

Bounds checks, overflow checks, division-by-zero checks, and lease
checks are **on by default**. They cost a little speed. `--unsafe`
turns the overflow and bounds checks off — and the compiler prints a
loud warning every single time you use it, so nobody enables it by
accident. Use it only with measurements in hand (Chapter 27), never by
habit, and never to silence a panic you don't understand — fix the bug.

Honest scope, plainly: these rules cover the kind of code the compiler
checks. They are **not** a proof that every program is memory-safe.
Closures that escape their function are allocated but not yet freed
(Chapter 14). Code you call through FFI (Chapter 26) sits outside the
checks. And `--unsafe` opts out by definition.

**Watch out**

- Using a name after moving its value. Restructure so one name owns it.
- Changing a box while a reference to it is alive.
- Forgetting the matching free (`str_free`, `vec_free`, `bytes_free`) —
  small leaks add up in long-running programs.
- Reaching for `--unsafe` to make an error go away. Fix the bug.

**Exercises**

1. Guess, then run the move-error program. Read the compiler's exact words.
2. Fix it two ways: print only `y`; or copy the length out as a number
   (`n = str_length(x)`) *before* moving.
3. Predict then run the borrow-error program. Which line does the
   compiler reject?
4. Extend the lease demo: read through the ticket *before* freeing
   (works), free it, then read the old ticket (panics). Run both.