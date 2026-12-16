# Chapter 7 — Functions

> **Review first (from memory):**
> 1. `range(2, 5)` — which values, exactly?
> 2. What goes wrong without progress in a `while` body?
> 3. `break` vs `continue`?

**Must know**

- A function is a named, reusable block: parameters in, return value out.
- `fn name(a: i64, b: i64) -> i64 { … }`; the last expression is the return value, or use `return`.
- Functions can be defined in any order and can call themselves (recursion).
- `fn test_*` functions run under `flintc --test` — your first test harness.

**Key terms**

| Term | Meaning |
|---|---|
| Parameter | A typed input name in the declaration |
| Argument | The actual value passed at a call |
| Return value | The value `main` (or any fn) hands back |
| Recursion | A function calling itself on a smaller problem |
| Scope | Where a name is visible (inside its function/block) |

## 7.1 Defining and calling

```flint
fn add(a: i64, b: i64) -> i64 {
    a + b
}

fn main() -> i64 {
    print(add(20, 22))
    print(add(-5, 10))
    r = add(1, 2)
    print(r * 10)
    0
}
```

```text
42
5
30
```

Parameters without a declared type in a call are just values; the
declaration pins the types. Functions may be defined *after* `main` —
order doesn't matter. A function with no `-> type` returns nothing
useful (`void`); `main` uses `-> i64` because its value is the exit code.

Explain-before-code drill: in plain English, `add` "takes two integers
and hands back their sum". If you can't say that sentence, don't write
the function yet — the code follows the English.

## 7.2 Recursion: trust the smaller case

```flint
fn fib(n: i64) -> i64 {
    if n <= 1 { n } else { fib(n - 1) + fib(n - 2) }
}

fn fact(n: i64) -> i64 {
    if n <= 1 { 1 } else { n * fact(n - 1) }
}

fn main() -> i64 {
    print(fib(10))
    print(fact(5))
    0
}
```

```text
55
120
```

Trace `fact(4)` by hand before running: `4 * fact(3) = 4 * (3 * fact(2))
= 4 * (3 * (2 * fact(1))) = 4 * (3 * (2 * 1)) = 24`. Every recursive
function needs a **base case** that stops the chain (`n <= 1` here) —
without it, recursion never ends. Naive `fib` recounts overlapping calls;
fine for learning, exponential in cost — Chapter 18's loops beat it.

Early `return` exits immediately, skipping the rest:

```flint
fn sign(n: i64) -> i64 {
    if n > 0 {
        return 1
    }
    if n < 0 {
        return -1
    }
    0
}

fn main() -> i64 {
    print(sign(5))
    print(sign(-3))
    print(sign(0))
    0
}
```

```text
1
-1
0
```

## 7.3 Testing your own functions

Prefix a function with `test_` and `flintc --test` runs it like a test
case (printing its return value; `0` = pass by convention in these
examples):

```flint
fn square(x: i64) -> i64 {
    x * x
}

fn test_square() -> i64 {
    r = square(9)
    print(r)
    if r == 81 { 0 } else { 1 }
}

fn main() -> i64 {
    print(square(6))
    0
}
```

```bash
./flintc --test <this file>.fl
```

```text
36
```

**Common traps**

- Forgetting the return type arrow or mismatching it (`-> i64` but returning text) — the compiler stops you; listen to it.
- Recursion without a base case (infinite regress, not infinite loop).
- Expecting top-level statements to run: in Flint, everything executable lives inside a function (top-level statements parse but don't execute).
- Shadowing confusion: a parameter named like an outer variable hides the outer one inside the function.

**Practice**

1. Predict then run: `fib(6)` by hand-trace (count the calls), then print it.
2. Write `fn max2(a: i64, b: i64) -> i64` with early returns. Test `max2(3, 7)`, `max2(9, 9)`.
3. Spot the bug: `fn loop(n: i64) -> i64 { loop(n) }` — what happens when called? Fix by adding a base case.
4. Add `fn test_add()` checking `add(2, 3) == 5`; run with `--test`.

**30-second recall**

1. Last-expression return vs `return` keyword — when is each natural?
2. The two ingredients every recursive function needs.
3. How do you run this chapter's `test_` functions?