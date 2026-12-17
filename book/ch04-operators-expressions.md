# Chapter 4 — Operators and expressions

An **expression** is a small piece of code that works out a value:
`x + 1` is an expression, `age > 10` is an expression. Operators are the
symbols (`+`, `==`, `&&`) that join values into expressions.

**In this chapter you will learn**

- The arithmetic signs and the order they are worked out in
- How whole-number division really works (it throws the fraction away)
- Yes/no questions (`==`, `<`, `&&`, `||`, `!`) and what they give back
- That Flint checks its maths: overflowing numbers stop the program
  loudly instead of silently wrapping around

## 4.1 Arithmetic: +, −, ×, ÷, and the leftover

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

Four lessons hide in those eight lines:

1. **Order matters.** `2 + 3 * 4` is `14`, not `20`: multiplication
   happens before addition, just like in school maths. Brackets `( )`
   force your order.
2. **Whole-number division throws the fraction away.** `17 / 5` is `3`,
   not `3.4`. Whatever is left over is the `%` sign's job:
3. **`%` gives the leftover.** `17 % 5` is `2` (5 goes into 17 three
   times, 2 remains). For negative numbers the leftover takes the sign
   of the *first* number: `-7 % 3` is `-1`, and `7 % -3` is `1`.
   Work a few by hand before trusting `%` near negatives.
4. **Decimals behave the same way, with fractions kept.** `1.5 + 2.0`
   is `3.5`. Mixing a whole number and a decimal promotes the whole
   number to a decimal automatically.

## 4.2 Yes/no questions

Comparisons (`==`, `!=`, `<`, `>`, `<=`, `>=`) answer `true` (shown as
`1`) or `false` (shown as `0`). Logic signs combine answers: `&&` means
"and", `||` means "or", `!` means "not". The words `and`, `or`, `not`
work too.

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

**Short-circuit:** in `a && b`, if `a` is already false, `b` is never
checked. That makes this pattern safe even when the right side could
crash: `n != 0 && 100 / n > 1` never divides by zero, because when
`n` is 0 the left side is already false and the division never happens.

## 4.3 Flint checks its maths (and stops loudly)

```flint-panic
fn main() -> i64 {
    a = 9223372036854775807
    b = a + 1
    print(b)
    0
}
```

`9223372036854775807` is the biggest `i64`. Adding 1 makes it overflow —
too big to fit. In many languages the number silently wraps to a huge
negative. In Flint the program **panics**: it stops at once, prints a
message, and ends with a nonzero number. The same happens for division
by zero and for reading past the end of a list (Chapter 8).

You can turn these checks off with `--unsafe`. The compiler prints a
loud warning every time you do. Checks cost a little speed; Chapter 18
shows how the project measures that cost honestly. For now: leave the
checks on. A loud stop beats silent wrong answers every time.

There are also bit operators for whole numbers (`&`, `|`, `^`, `<<`,
`>>`, `~`), and compound assignments (`+=`, `-=`, `*=`, `/=`, `%=`),
which you have already used (`y += 5`).

**Watch out**

- `17 / 5` is `3`. If you need `3.4`, write `17.0 / 5`.
- Forgetting brackets: `2 + 3 * 4` is not `(2 + 3) * 4`.
- Writing `=` where you meant `==` in a question.
- Assuming overflow wraps around. It stops the program instead.

**Exercises**

1. Guess, then run: `print(2 + 3 * 4 - 5)`, `print(100 / 7)`,
   `print(100 % 7)`, `print(-100 % 7)`.
2. Print `1` if `n = 17` is even, else `0`. (Hint: `% 2`.)
3. What happens with `x = 10 / 0`? Guard it the short-circuit way.
4. What does `print(1.5 + 1)` show, and what kind of number is the answer?