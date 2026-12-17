# Chapter 23 — Generics and Traits

Sometimes the same steps work for many kinds of values. A **generic**
function is written once with a placeholder type, say `<T>`, and the
compiler makes a ready copy for each real type you actually use.
A **trait** is a list of method names that different types can promise
to provide.

**In this chapter you will learn**

- How to write one function that works for many types
- How to pin the type yourself with `::<T>` when the compiler cannot guess
- How traits declare methods, and where their implementations live

## 23.1 One function, many types

```flint
fn max<T>(a: T, b: T) -> T {
    if a > b {
        return a
    } else {
        return b
    }
}

fn main() -> i64 {
    print(max(3, 5))
    print(max(1.5, 2.5))
    print(max("apple", "pear"))
    0
}
```

```text
5
2.5
pear
```

`max` was written once. Used with whole numbers, the compiler makes a
whole-number copy. Used with decimals, a decimal copy. Used with words,
a word copy. Each copy is compiled separately — programmers call this
*monomorphization*, a long word for the simple idea "stamp out a copy
per type". There is no slowdown at runtime and no boxing of values.

Sometimes the values you pass do not tell the compiler which type you
mean. Then you pin it at the call with `::<T>` (called "turbofish" by
some programmers):

```flint
fn idc<T>(x: T) -> T {
    return x
}

fn main() -> i64 {
    print(idc::<i64>(5))
    print(idc::<str>("hi"))
    0
}
```

```text
5
hi
```

## 23.2 Traits: a promise list of methods

```flint
struct Circle { r: i64 }

trait Shape {
    fn area(self) -> i64
}

fn area(c: Circle) -> i64 {
    return c.r * c.r * 3
}

fn main() -> i64 {
    c = Circle { r: 2 }
    print(c.area())
    0
}
```

```text
12
```

Read this carefully — it surprises everyone the first time. The trait
lists **method names only** (`fn area(self)`). The actual work lives in
an ordinary function named `area` that takes the circle. When you write
`c.area()`, the compiler finds the function of that name and calls it
with `c` inside.

One honest limit: the self-hosted pipeline (the Flint-written compiler
half) keeps only one function per name, so two types cannot both have an
`area` there. The main compiler can tell them apart by the receiver.
Design with one implementation per name if you use the pipeline.

**Watch out**

- Expecting an `impl` block like in some languages. In Flint the
  implementation is just a free function with the method's name.
- Using `<T>` with operations `T` cannot do (like `>` on a kind that
  has no ordering). The compiler will name the operation it cannot do.
- Forgetting that each used type gets its own compiled copy — a library
  used with ten types carries ten copies.

**Exercises**

1. Guess, then run: what does `max(10, 2)` print? What about
   `max("a", "b")` — does it work, and why or why not?
2. Write `fn first<T>(a: T, b: T) -> T { return a }`. Call it with whole
   numbers and with words.
3. Add a `Square` struct with its own `area` function. What breaks in
   the self-hosted pipeline (see above)? What does the main compiler do?
4. Pin the type yourself: call `idc::<f64>(2.5)` and print it.