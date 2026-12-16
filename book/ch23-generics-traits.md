# Chapter 13 — Generics and traits

> **Review first (from memory):**
> 1. What does `for x in a` do to `a` afterwards?
> 2. A borrow forbids what, while it lives?
> 3. Name the three frees from Chapter 8's collections example.

**Must know**

- Generics: write once with `<T>`, compile a specialized copy per concrete type (**monomorphization** — zero runtime cost, no boxing).
- Explicit type arguments: `f::<i64>(…)` pin the type when inference can't.
- Traits are signature contracts; implementations are ordinary functions resolved by name + arity (+ receiver type in the C++ compiler).

**Key terms**

| Term | Meaning |
|---|---|
| Type parameter (`<T>`) | A placeholder type in a generic declaration |
| Monomorphization | Stamping out a concrete copy per used type |
| Trait | A named set of method signatures |
| Turbofish (`::<T>`) | Explicit type arguments at a call site |

## 13.1 Generic functions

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
    0
}
```

```text
5
2.5
```

One `max` serves both integers and floats: the compiler stamps out a
`max<i64>` and a `max<f64>` copy. There is no runtime type dictionary and
no boxing cost — the price is compile time and binary size per instance,
which is why the repo tracks generic blowup in its benchmarks.

When inference can't decide (the argument doesn't determine `T`), pin it:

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

## 13.2 Traits: signatures first, functions second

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

Read it carefully — this surprises everyone first time: the trait carries
**signatures only**. The implementation is an ordinary function named
`area` taking the receiver. `c.area()` resolves by name + arity (and, in
the C++ compiler, receiver type) to that function. Honest limitation: the
self-hosted pipeline's function table holds **one entry per method name**,
so two trait impls of the same name cannot coexist there — the C++ compiler
allows them and filters on the receiver. Design accordingly.

**Common traps**

- Expecting trait impls to live in an `impl` block (Rust style) — in Flint the impl is a free function.
- Assuming one generic definition = one runtime function — it's per-type copies; watch binary size on generic-heavy code.
- Forgetting that `T` must support the operations you use (`a > b` needs comparable `T`) — the error will name the operation.

**Practice**

1. Predict then run: `max(10, 2)`, `max("a", "b")` — does the second work? Why/why not?
2. Write `fn first<T>(a: T, b: T) -> T { return a }` and call it with both `i64` and `str`.
3. Add a `Square` struct + `area` for it. What breaks in the self-hosted pipeline (see above)? What does the C++ compiler do?
4. Use turbofish to call `idc::<f64>(2.5)` and print it.

**30-second recall**

1. Monomorphization in one sentence.
2. Where does a trait implementation live in Flint?
3. When do you need `::<T>`?