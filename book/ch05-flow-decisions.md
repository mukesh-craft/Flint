# Chapter 5 — Making decisions

A program often must choose. "If the marks are 90 or more, print A.
Otherwise print something else." That choosing is done with `if`.

**In this chapter you will learn**

- How to ask a yes/no question and choose a path with `if`, `elif`, `else`
- How to use `if` to pick a value in one line
- How to combine questions with `&&`, `||`, and `!`

## 5.1 if, elif, else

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

Read it as a list of questions, in order:

1. Is `x` bigger than 10? No.
2. Is `x` bigger than 5? Yes → run this block, skip the rest.

Exactly one block runs — or none, if there is no `else` and every answer
is no. The questions use the comparison signs from Chapter 4
(`==`, `!=`, `<`, `>`, `<=`, `>=`).

## 5.2 if as a value

`if` can also *give back* a value. Both sides must give one:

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

## 5.3 Safe questions with `&&`

`&&` means "and". It stops checking as soon as the answer is decided:
in `a && b`, if `a` is false, `b` is never checked. That makes guards
like this safe:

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

When `n` is 0, the left side is already false, so the division never
happens. (Dividing by zero would stop the program — Chapter 4.)

**Watch out**

- Writing `if x = 5`. That puts a value in a box; it does not ask a
  question. Questions need `==`.
- Forgetting that an if-value needs a value on *both* sides.
- Long question chains about one variable. Chapter 11's `match` says
  those cases better, and checks that you covered them all.

**Exercises**

1. Guess, then run: `x = 3` with if/elif/else printing "neg" / "zero" /
   "pos". Then try `x = 0` and `x = -2`.
2. Try this one-liner and check your guess by running it:
   `sign = if n > 0 { 1 } else { if n < 0 { -1 } else { 0 } }` with `n = 5`.
3. Spot the bug: `if x = 5 { print("five") }`. Fix it.
4. Grade classifier: 90+ → "A", 80+ → "B", 70+ → "C", else "F".
   Print the grade for 85.