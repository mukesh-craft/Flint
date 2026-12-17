# Chapter 3 — Values, variables, and types

Think of a variable as a **labelled box** on a shelf. You put a value in
the box and write its name on the label. Later, the name finds the value.
This chapter is about those boxes: what can go inside them, and the rule
about changing what is inside.

**In this chapter you will learn**

- The kinds of values Flint holds: whole numbers, decimal numbers, words, yes/no answers
- How to name boxes (variables) and when a box may change
- How `print` shows each kind of value

**Key words in this chapter:** value (a piece of data), type (what kind
of value it is), variable (a named box), immutable (cannot change).

## 3.1 Writing values directly

A value written right in your code is called a **literal**:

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

Four kinds of literals appear here:

- `41`, `-7` — whole numbers. Flint's whole numbers are called `i64`.
  They are exact: even the huge number above prints digit for digit.
- `3.5` — a decimal number. Flint calls this kind `f64`.
- `"text in quotes"` — words. This kind is called `str`.
- `true` and `false` — yes/no answers. This kind is called `bool`.
  When printed, they show as `1` and `0`.

There are two more kinds you will meet later: `ptr` (a memory address,
for advanced work) and `bytes` (raw byte storage, Chapter 9). That is
the whole list — and notably, there is no `i32` (Chapter 1's error).

## 3.2 Naming boxes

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

- `x = 41` makes a box named `x` holding 41. You did not write its type:
  the compiler sees `41` and knows the box holds an `i64`. This is called
  *inference* — the compiler works the type out for you.
- `mut y = 10` makes a box that is allowed to change. `y = 20` puts a new
  value in it.
- A box WITHOUT `mut` cannot be changed after it is made. Try it:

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

The error is clear and kind: it stops the program *before* running, at
compile time, and tells you exactly which box and why. This is Flint
being strict so your later code stays predictable.

You may also write the type yourself when you want to be explicit:
`mut total: i64 = 0`. The compiler then checks the value fits.

**Naming rules:** a name starts with a letter or `_`, then letters,
digits, and underscores. Capital letters are different letters:
`Total` and `total` are two different boxes.

## 3.3 Showing values with print

`print` takes strings, integers, and floats (Chapter 18 covers the
`format*` shims). Note that `print(3.0)` shows `3`: the value is an
`f64`, but printing drops the trailing `.0` for whole floats. Predict
`print(3.50)` before running it in Chapter 4's exercises.

One more habit: if you make a box and never use it, Flint warns you
(`W0001`). Prefix the name with `_` (`_scratch`) to say "I made this on
purpose" and silence the warning.

**Watch out**

- `=` puts a value into a box. `==` asks "are these equal?" and answers
  yes (1) or no (0). Mixing them up is the most common beginner mistake
  in every language.
- Forgetting `mut` and then trying to change the box. The fix is one word.
- Writing `i32`, `int`, or `string` type names. Flint's words are the
  list in §3.1.

**Exercises**

1. Guess, then run: `a = 2`, `b = 3`, print `a + b`, print `a`.
2. Make a box `tmp = 9` you never print. Run it and read the warning.
   Rename it `_tmp`. What changes?
3. Spot the bug before running: `mut x: i64 = "hello"`. What will the
   compiler say?
4. `price = 9.99`, print it twice. What kind of box did the compiler make?