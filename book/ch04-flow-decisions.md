# Chapter 5 — Making decisions

> **Review first (from memory):**
> 1. What do `&&` and `||` short-circuit, and why is that useful?
> 2. `=` vs `==` — which one asks a question?
> 3. What does an expression return, in one sentence?

**Must know**

- `if` / `elif` / `else` choose a path; braces `{ }` group the statements.
- `if` is also an *expression*: `x = if cond { a } else { b }` picks a value.
- Conditions combine with `&&`, `||`, `!` (or `and`/`or`/`not`).

**Key terms**

| Term | Meaning |
|---|---|
| Branch | One path through an if/elif/else |
| Condition | The boolean question an `if` asks |
| Expression-if | `if` used as a value-producing expression |

## 5.1 if / elif / else statements

```flint
fn main() -> i64 {
    x = 7
    if x > 10 {
        print("big")
    } elif x > 5 {
        print("medium")
    } else {
        print("small")
    }
    0
}
```

```text
medium
```

Read it as a questionnaire: "Is `x > 10`? No. Is `x > 5`? Yes → run this
block, skip the rest." Exactly one branch runs — or none, if there is no
`else` and no condition holds. Comparisons: `== != < > <= >=`.

## 5.2 if as an expression

```flint
fn main() -> i64 {
    x = 7
    r = if x > 10 { 100 } else { 200 }
    print(r)
    print(if x == 7 { 1 } else { 0 })
    0
}
```

```text
200
1
```

An if-expression must produce a value on *both* sides. This is how Flint
replaces the ternary operator of other languages.

## 5.3 Guard patterns with short-circuiting

```flint
fn main() -> i64 {
    n = 0
    safe = n != 0 && 100 / n > 1
    print(safe)
    m = 4
    safe2 = m != 0 && 100 / m > 1
    print(safe2)
    0
}
```

```text
0
1
```

`&&` stops at the first `false`, `||` at the first `true` — the right side
is not evaluated. That makes `n != 0 && …` a guard against division by
zero (which would panic, Chapter 3).

**Common traps**

- Assigning in a condition: `if x = 5` asks nothing — that's a binding,
  not a comparison. Conditions need `==`.
- Forgetting a branch's value in an if-expression (both sides must produce one).
- Deep `elif` ladders that should be a `match` (Chapter 9) — if you're
  comparing one variable against many constants, `match` says it better.

**Practice**

1. Predict then run: `x = 3`; if/elif/else printing "neg"/"zero"/"pos" for `x < 0` / `x == 0` / else. Then try `x = 0` and `x = -2`.
2. One-liner it: `sign = if n > 0 { 1 } else { if n < 0 { -1 } else { 0 } }` — wait, can if-expressions nest like that? Test it (predict first!).
3. Spot the bug: `if x = 5 { print("five") }`. Fix it.
4. Grade classifier: score ≥ 90 → "A", ≥ 80 → "B", ≥ 70 → "C", else "F". Print for 85.

**30-second recall**

1. How many branches of an if/elif/else run?
2. What must both sides of an if-expression do?
3. Why does `n != 0 && 100 / n > 1` not panic when `n` is 0?