# Chapter 3 — Expressions and arithmetic (checked math)

> **Review first (from memory):**
> 1. What type does `x = 41` infer? What about `x = 3.5`?
> 2. How do you make a variable changeable?
> 3. What does `print(true)` show?

**Must know**

- Arithmetic: `+ - * / %`, comparison: `== != < > <= >=`, logic: `&& || !` (also `and`/`or`/`not`).
- Integer division truncates (`17 / 5` is `3`); `%` is the C-style remainder (`-7 % 3` is `-1`).
- Flint **checks** overflow, bounds, and division by zero by default — they panic loudly instead of corrupting silently. `--unsafe` skips the checks.

**Key terms**

| Term | Meaning |
|---|---|
| Expression | Code that computes a value (`x + 1`, `a > b`) |
| Precedence | Which operation happens first (`*` before `+`) |
| Truncate | Drop the fractional part toward zero |
| Panic | A loud runtime stop with a message (never silent corruption) |

## 3.1 Arithmetic and precedence

```flint
fn main() -> i64 {
    print(2 + 3 * 4)
    print((2 + 3) * 4)
    print(17 / 5)
    print(17 % 5)
    print(-7 % 3)
    print(7 % -3)
    a = 1.5
    b = 2.0
    print(a + b)
    print(a * 2.0)
    0
}
```

```text
14
20
3
2
-1
1
3.5
3
```

- `*` binds tighter than `+` (like maths). Parentheses override.
- `/` on integers truncates toward zero; `%` is the matching remainder,
  so `-7 % 3 == -1` (sign follows the dividend, C-style — *not* Python's
  floor modulo). Predict `7 % -3` before running: it prints `1`.
- Whole floats print without `.0` (`3.0` above prints `3`) — the *value*
  is still an `f64`; printing is formatting, not the value itself.

Mixed int/float arithmetic promotes to float. Keep types explicit at
boundaries (`x: i64 = ...`) when it matters.

## 3.2 Comparisons and logic return booleans

```flint
fn main() -> i64 {
    x = 7
    print(x > 5)
    print(x == 7)
    print(x != 7)
    print(x > 5 && x < 10)
    print(x < 5 || x > 10)
    print(!(x == 7))
    print(x > 5 and not (x > 100))
    0
}
```

```text
1
1
0
1
0
0
1
```

Booleans print as `1`/`0`. `&&`/`||` short-circuit (the right side is
skipped when the left decides the answer) — important when the right side
could panic: `x != 0 && 10 / x > 1` is safe.

## 3.3 Checked arithmetic: panics are a feature

```flint-panic
fn main() -> i64 {
    a = 9223372036854775807
    b = a + 1
    print(b)
    0
}
```

Running this **panics**: `i64` overflow is trapped instead of wrapping to
a negative number. Same for division/modulo by zero and out-of-bounds
indexing (Chapter 8). The program stops with a diagnostic and a nonzero
exit — loud, never silent.

`--unsafe` removes overflow and bounds checks (a measured speed trade-off,
Chapter 11). The default is checks on; unsafe is a deliberate, visible
choice, announced by a warning on every compile.

Bitwise operators exist for `i64` (`& | ^ << >> ~`); shifts are arithmetic
and shift counts wrap mod 64. Compound assignment: `+= -= *= /= %=`.

**Common traps**

- Integer division surprises: `17 / 5 == 3`, not `3.4`. Convert first:
  `17.0 / 5` (predict-then-run it).
- `%` is not Python's modulo for negatives (see above).
- Assuming overflow wraps (C) — in Flint it panics unless `--unsafe`.
- Mixing `=` and `==` in conditions (Chapter 2's trap, repeated because
  it also compiles-then-bites in loops).

**Practice**

1. Predict then run: `print(2 + 3 * 4 - 5)`, `print(100 / 7)`, `print(100 % 7)`, `print(-100 % 7)`.
2. Write a program printing `1` if `n = 17` is even, else `0` (hint: `%`).
3. Spot the bug: `x = 10 / 0`. What happens at runtime? How would you guard it with `&&`?
4. What does `print(1.5 + 1)` show — and what type is the result? Run to check.

**30-second recall**

1. `17 / 5` and `-7 % 3` — results and why.
2. Name three things that panic by default.
3. `&&` short-circuits: complete the sentence "x != 0 && … is safe because…".