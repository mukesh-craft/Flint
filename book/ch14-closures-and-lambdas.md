# Chapter 14 — Closures and Lambdas

A **lambda** is a tiny unnamed function written right where you need it:
`|x| x + x` means "a function that takes `x` and gives back `x + x`".
A lambda can remember boxes from around it — that remembered copy is
called a **capture**. A lambda that remembers is a **closure**.

**In this chapter you will learn**

- How to write and call a lambda
- How captures work: the lambda keeps its own snapshot copy
- How functions themselves can be values — passed, stored, returned

## 14.1 Lambdas remember a snapshot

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

`addb` captured `base` **by value**: it took a snapshot copy (100) when
it was made. Changing `base` later does not change what `addb` remembers.
Parameters may carry types: `|x: i64| x + x`. A lambda is a value — you
can store it in a box, copy it, and call it later.

## 14.2 Functions are values too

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

`fn(i64) -> i64` is a type that means "takes one whole number, gives one
back". A named function (`inc`) fits that type, and so does a lambda.
So functions can be passed to other functions, stored in boxes, and
returned — watch:

## 14.3 A function that makes functions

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

Each call to `make_adder` makes a new closure with its own captured `k`.
`a` and `b` remember different numbers.

One honest warning: a closure that **escapes** its function (returned,
stored, handed to another function that keeps it) gets its snapshot put
on the heap — and freed never, in this version. Making escaping closures
in a tight loop leaks memory a little each time. Closures that stay
inside their function cost nothing extra. (Chapter 24 threads cannot
capture at all — entries take one plain number.)

**Watch out**

- Expecting captures to see later changes. They snapshot at birth.
  Set the box *before* making the lambda.
- Making escaping closures in a hot loop (the leak above).
- Trying to capture in a thread. Pass the number as the thread argument.

**Exercises**

1. Guess, then run: `k = 10`, `c = |x| x + k`, then `k = 100`, then
   print `c(5)`. Snapshot or live view — which prints?
2. Write `apply` calls: once with `inc`, once with a squaring lambda.
   Print both results for input 9.
3. Write `make_multiplier(k)` returning `|x| x * k`. Print
   `make_multiplier(6)` applied to 7 (store it in a box first).
4. Explain aloud: `a = make_adder(35)`, then the caller changes its own
   box. Does `a` notice? Why not?