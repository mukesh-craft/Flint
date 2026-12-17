# Chapter 12 — Functions

A **function** is a named block of steps you can run again and again.
It takes inputs (called *parameters*), does its work, and gives back a
result. Functions keep programs small: write the steps once, use them
many times.

**In this chapter you will learn**

- How to define a function and call it with values
- How a function hands a value back — as its last step, or with `return`
- How a function can call itself (recursion), and why every such
  function needs a stopping case
- How to test your own functions with `test_` functions

## 12.1 Defining and calling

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

Say it in English first: "`add` takes two whole numbers and gives back
their sum." Then the code above says the same thing. Rules to notice:

- The declaration lists each parameter with its kind: `a: i64`.
- `-> i64` says what kind of answer comes back.
- The last step inside the braces *is* the answer (`a + b`). You may also
  leave early with `return` (§12.2).
- Functions can be written in any order — `add` may come before or after
  `main`.

## 12.2 Calling yourself: recursion

A function may call itself on a *smaller* problem. Two must-haves:

1. A **stopping case** that does not call again.
2. Each self-call must move toward that case.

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

Trace `fact(4)` on paper before running anything:
`4 × fact(3) = 4 × (3 × fact(2)) = 4 × (3 × (2 × fact(1))) = 4 × (3 × 2) = 24`.
Without the stopping case (`n <= 1`), the calls never end.

`return` leaves at once, skipping the rest:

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

## 12.3 Testing your own functions

Name a checking function `test_…` and run the file with `--test`:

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

Every function whose name starts with `test_` runs. Returning `0` is the
convention for "passed" in these examples.

**Watch out**

- Recursion with no stopping case. It never ends.
- Wrong answer kind: `-> i64` must hand back an `i64` on every path.
- Expecting top-level steps to run: executable steps live inside
  functions. Top-level text only declares globals, structs, enums,
  and functions.

**Exercises**

1. Guess, then run: work out `fib(6)` by hand. How many calls does the
   naive version make? (Count them in your trace.)
2. Write `fn max2(a: i64, b: i64) -> i64` with early returns.
   Test `max2(3, 7)` and `max2(9, 9)`.
3. Spot the bug: `fn loop(n: i64) -> i64 { loop(n) }`. What happens when
   called? Add a stopping case.
4. Add `fn test_add()` checking `add(2, 3) == 5`. Run it with `--test`.