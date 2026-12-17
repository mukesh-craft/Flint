# Chapter 11 — Enums and Pattern Matching

Sometimes a value can be one of a few *kinds*, and one kind carries extra
data. An **enum** lists those kinds. A **match** then handles every kind —
and the compiler checks that you handled them all.

**In this chapter you will learn**

- How to declare an enum and make its values
- How `match` picks a path for each kind, and gives back a value
- Why the compiler insists every case is covered

## 11.1 Kinds, with and without extra data

```flint
enum Opt { None, Some(i64) }
enum Color { Red, Green, Blue }

fn main() -> i64 {
    a = Opt.Some(40)
    print(match a {
        Opt.None => 0,
        Opt.Some(x) => x + 2,
    })
    c = Color.Blue
    print(match c {
        Color.Red => 10,
        Color.Green => 20,
        Color.Blue => 30,
    })
    0
}
```

```text
42
30
```

- `None`, `Red`, `Green`, `Blue` carry no data.
- `Some(i64)` carries one whole number. In the match, `x` captures it:
  `Opt.Some(x) => x + 2` means "if it is `Some`, name its number `x`,
  and answer `x + 2`".
- `match` gives back a value, here printed. Every kind must have an
  arm — leave one out and the program does not compile. That check is
  the whole point: no case can slip through silently.

## 11.2 Match as steps, and comparing enums

```flint
enum Option {
    None,
    Some(i64),
}

fn main() -> i64 {
    x = Option.Some(42)
    match x {
        Option.Some(v) => { print(v) },
        Option.None => { print(0) },
    }
    print(if x == Option.Some(42) { 1 } else { 0 })
    print(if x == Option.None { 1 } else { 0 })
    0
}
```

```text
42
1
0
```

As a statement, match arms hold blocks of steps. Two enum values are
equal when they are the same kind carrying the same data:
`Option.Some(42) == Option.Some(42)` is true.

**Watch out**

- Missing an arm. The compiler will name the missing kind — add the arm.
- Comparing values from two different enums. Kinds belong to one enum.
- Long `if` chains testing one value again and again. `match` says it
  better, and checks it.

**Exercises**

1. Guess, then run: match `Opt.Some(7)` returning `x * x`.
2. Print `1` if `Color.Red == Color.Red`, else `0` — first with `==`,
   then with `match`.
3. Spot the bug: a match with only the `Some` arm. Read the compiler's message.
4. Traffic light: enum `Light { Red, Yellow, Green }`; match prints
   `stop` / `slow` / `go`. Try it with `Yellow`.