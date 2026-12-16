# Chapter 2 — Values, variables, and types

> **Review first (from memory):**
> 1. What does `fn main() -> i64` mean?
> 2. What happens if you reassign a variable declared without `mut`?
> 3. How do you build the compiler, and run a file with the driver?

**Must know**

- Every value has a **type**. Flint's core types: `i64`, `f64`, `str`, `bool`, `ptr`, `bytes`.
- Variables are **immutable by default**; `mut` makes one changeable.
- You rarely write types: `x = 41` infers `i64` from the value.
- Flint reports errors loudly: wrong type, reassignment of an immutable, or a missing value is a compile error, not a silent surprise.

**Key terms**

| Term | Meaning |
|---|---|
| Value | A piece of data: `41`, `"hi"`, `true` |
| Variable | A name bound to a value (`x = 41`) |
| Type | The kind of a value; controls what operations make sense |
| Immutable | Cannot be reassigned after declaration |
| Inference | The compiler figuring out the type from the value |

## 2.1 Literals: writing values directly

```flint
fn main() -> i64 {
    print(41)
    print(-7)
    print(9007199254740993)
    print(3.5)
    print("text in quotes")
    print(true)
    print(false)
    0
}
```

```text
41
-7
9007199254740993
3.5
text in quotes
1
0
```

Notes a beginner must internalize:

- `i64` is a 64-bit signed integer: exact for whole numbers (note the big
  literal above prints exactly — integers in Flint never "round").
- `f64` is a 64-bit decimal float: `3.5`. Writing `3.0` makes a float even
  when the value is whole.
- `true`/`false` are bool literals. Printed, they show as `1`/`0` —
  booleans behave as 0/1 values while keeping their own type.
- Text needs double quotes: `"text"`. Bare words are names, not text.

## 2.2 Variables: naming values

```flint
fn main() -> i64 {
    x = 41
    print(x)
    mut y = 10
    y = 20
    print(y)
    name = "Ada"
    print(name)
    pi = 3.5
    print(pi)
    0
}
```

```text
41
20
Ada
3.5
```

- `x = 41` declares an immutable `x`. The compiler infers `i64`.
- `mut y = 10` declares a changeable `y`; `y = 20` reassigns it.
- You may write the type explicitly — `mut total: i64 = 0` — the compiler
  checks the value matches. Explicit types help when the intent matters.

Try the mistake from Chapter 1's practice now — reassigning an immutable
variable is a compile error, by design:

```flint-error
fn main() -> i64 {
    x = 41
    x = 42
    print(x)
    0
}
```

```text
borrow/move error in 'main': cannot assign to immutable 'x'
```

(Reassigning an immutable binding fails at compile time — the exact code
is whatever your build reports; the lesson is *loud* failure, not silence.
Variables you never read get a warning (`W0001`), and prefixing with `_`
(`_scratch`) silences it, per the diagnostics chapter.)

**Naming:** letters, digits, and `_`; must not start with a digit.
Names are case-sensitive (`Total` and `total` differ).

## 2.3 print shows types differently than you'd expect

`print` takes strings, integers, and floats (Chapter 18 covers the
`format*` shims). Note that `print(3.0)` shows `3`: the value is an
`f64`, but printing drops the trailing `.0` for whole floats. Predict
`print(3.50)` before running it in Chapter 3's exercises.

**Common traps**

- `=` (bind/assign) vs `==` (compare for equality). `x = 5` creates/changes
  a variable; `x == 5` asks a yes/no question. Mixing them is the #1
  beginner bug in every language.
- Forgetting `mut` and then reassigning — the compiler will stop you; let
  it. Declare changeable only what truly changes.
- Expecting `i32`/`int`/`string` types from other languages. Flint's set
  above is the whole core list.

**Practice**

1. Predict, then run: `a = 2`, `b = 3`, print `a + b`, print `a`.
2. Write a program with an unused variable `tmp = 9`. What warning appears?
   Now rename it `_tmp`. What changes?
3. Spot the bug: `mut x: i64 = "hello"`. What error do you expect?
4. Declare `price = 9.99` and print it twice. What type was inferred?

**30-second recall**

1. Name Flint's core types.
2. Default: mutable or immutable? How do you opt into the other?
3. `=` vs `==` — one sentence each.