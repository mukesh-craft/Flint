```{=typst}
#pagebreak()
```

# Chapter 11 — Enums and pattern matching


- `enum` lists variants; variants may carry payloads (`Some(i64)`).
- `match` must cover **every** variant (exhaustive) and yields a value.
- Enum equality compares tag + payload.
- The compiler proves every variant is handled; a missing arm does not compile.

| Term | Meaning |
|---|---|
| Variant | One alternative of an enum |
| Payload | Data carried by a variant |
| Exhaustive | Every variant handled — compiler-enforced |
| Pattern | The left side of a match arm (`Opt.Some(x)`) |

## Variants with and without payloads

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

Unit variants (`None`, `Red`) carry no data; payload variants (`Some(i64)`)
carry values bound by the pattern (`x`). `match` as an expression returns
the chosen arm's value. Forget an arm and the program does not compile —
exhaustiveness is checked, which is the point.

## Match as a statement, and equality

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

As a statement, arms hold blocks. Equality is structural: same tag *and*
equal payload. (Chapter 17 builds error handling on exactly this type.)

**Common traps**

- Non-exhaustive match — add the missing arm; the compiler names it.
- Comparing enums from two different enum types — tags must belong to the same enum.
- Long `if`/`elif` chains discriminating one enum — that's `match`'s job (exhaustiveness included).

## Exercises

1. Predict then run: match `Opt.Some(7)` returning `x * x`.
2. Print `1` if `Color.Red == Color.Red`, else `0` — via equality, then via match.
3. Spot the bug: match with only the `Some` arm. Read the compiler's message.
4. Model a traffic light: enum `Light { Red, Yellow, Green }`, match printing `stop`/`slow`/`go` for `Yellow`.

