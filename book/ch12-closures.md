# Chapter 12 — Closures and lambdas

> **Review first (from memory):**
> 1. Move semantics: what happens to the source after `y = x`?
> 2. What does a borrow forbid while it lives?
> 3. `aegis_check` returning 0 means what?

**Must know**

- A lambda `|x| x + x` is an anonymous function value; it can be stored, passed, and called.
- Lambdas capture surrounding variables **by value** (a snapshot at definition time).
- Function types look like `fn(i64) -> i64`; ordinary named functions are values too.
- A closure that *escapes* (returned, stored in a global, or retained by a callee) gets its environment heap-allocated at the escape site; frame-local closures allocate nothing. Escaped boxes are not freed yet (honest gap).

**Key terms**

| Term | Meaning |
|---|---|
| Lambda | An inline anonymous function (`\|x\| x * 2`) |
| Capture | A lambda remembering variables from where it was defined |
| Escape | A closure outliving its defining function |
| Function value | A function used as data (passed, stored, returned) |

## 12.1 Lambdas and captures

```flint
fn main() -> i64 {
    dbl = |x| x + x
    print(dbl(21))
    base = 100
    addb = |x| x + base
    print(addb(5))
    print(dbl(addb(0)))
    0
}
```

```text
42
105
200
```

`addb` captured `base` **by value** at definition: later changes to `base`
do not affect the closure. Parameters can be annotated: `|x: i64| x + x`.
A lambda is a value like any other — assign it, copy it (`m = l`), call it.

## 12.2 Functions as values

```flint
fn inc(x: i64) -> i64 { return x + 1 }

fn apply(f: fn(i64) -> i64, v: i64) -> i64 { return f(v) }

fn main() -> i64 {
    print(apply(inc, 41))
    print(apply(|x: i64| x * 2, 21))
    h = inc
    print(h(41))
    0
}
```

```text
42
42
42
```

`fn(i64) -> i64` is a type: functions taking one `i64` and returning one
can be passed where that type is expected — including a lambda literal
inline at the call.

## 12.3 Escaping closures

```flint
fn make_adder(k: i64) -> fn(i64) -> i64 {
    cb = |x: i64| x + k
    return cb
}

fn main() -> i64 {
    a = make_adder(35)
    print(a(7))
    b = make_adder(1)
    print(b(7))
    print(a(7))
    0
}
```

```text
42
8
42
```

`make_adder` *escapes*. Each call creates an independent captured `k`.
This is the honest caveat: escaped closure environments are heap-allocated
and **not yet freed** (no closure destructor yet — creating escaping
closures in a loop grows the heap; see Chapter 22). Frame-local closures
allocate nothing.

**Common traps**

- Expecting capture-by-reference: Flint captures by value. Mutating `base` after defining `addb` does not change `addb`.
- Passing closures to threads: thread entry takes a function pointer + one copied `i64` — no captures (Chapter 14).
- Creating escaping closures in a hot loop (leak above) — keep them frame-local where possible.

**Practice**

1. Predict then run: `k = 10; c = |x| x + k; k = 100; print(c(5))` — capture timing matters. What do you get?
2. Write `apply` twice: once passing `inc`, once passing a lambda that squares. Print both for input 9.
3. Make `make_adder` variant `make_multiplier` returning `|x| x * k`; print `make_multiplier(6)(7)` equivalent via a variable.
4. Spot the bug: store `a = make_adder(35)`, then call `a(7)` after `k` in caller changes — does the closure see it? Why not?

**30-second recall**

1. Capture: by value or by reference?
2. Three things a closure (function value) can do besides being called immediately.
3. Frame-local vs escaping closure: allocation difference?