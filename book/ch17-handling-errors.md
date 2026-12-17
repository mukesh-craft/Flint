# Chapter 17 — Handling Errors

Programs fail. Files go missing. Numbers overflow. Flint's answer is
simple and strict: **expected problems are values you check; unexpected
problems stop the program loudly.** There are no exceptions to catch,
and no `null` keyword anywhere.

**In this chapter you will learn**

- How `Option` (“maybe a value”) models missing answers
- How `try` and `?` take the value out — and panic when it is missing
- The error flag for file-style calls, and the panic catalogue

## 17.1 try and ? take the value out

```flint
enum Option {
    None,
    Some(i64),
}

fn main() -> i64 {
    x = Option.Some(42)
    val = try x
    print(val)
    y = Option.Some(7)
    v2 = y?
    print(v2)
    print(if x == Option.Some(42) { 1 } else { 0 })
    0
}
```

```text
42
7
1
```

`try x` and `x?` mean the same thing: "give me the number inside". Use
them only when a missing value would be a *bug*. When missing is a
normal, expected answer (not found, empty list), use `match` instead
(Chapter 11) and handle both cases yourself.

On `None`, `try` stops the program (this is a deliberate *panic* — the
program ends at once with a nonzero code):

```flint-panic
enum Option {
    None,
    Some(i64),
}

fn main() -> i64 {
    x = Option.None
    val = try x
    print(val)
    0
}
```

## 17.2 The error flag

File functions do not panic when a file is missing. They set a flag:

```flint
fn main() -> i64 {
    missing = read_file("/tmp/flint_nope_xyz.txt")
    print(err_occurred())
    print(str_length(missing))
    0
}
```

```text
1
0
```

The rule: **call → check `err_occurred()` → then use the result.**
The flag is per call: check it immediately after the call you care about.

## 17.3 Panics: loud stops for bugs

| Mistake | What happens (checks on) |
|---|---|
| List index past the end | Stops with a message |
| Whole number overflow | Stops |
| Division or `%` by zero | Stops |
| `try` / `?` on `None` | Stops |
| Reading freed memory (Chapter 18) | Stops |

All of these end the program at once with a nonzero end number. They are
for *bugs* — mistakes in your code. Expected problems (missing file,
empty search) stay as values you handle.

**Watch out**

- Using `try` where "not found" is normal. Handle it with `match`.
- Ignoring `err_occurred()` after a file call and trusting the result.
- Expecting to catch panics. There is no catch — design so panics mean bugs.
  There is no catch — design so panics mean "bug", loudly.

**Exercises**

1. Guess, then run: `try` on `Option.Some(5)` printed directly.
2. Rewrite the §17.1 panic program with `match` so `None` prints `-1`.
   Run both versions.
3. Read a missing file, then a real one (Chapter 16's pattern).
   Compare `err_occurred()` after each.
4. Spot the problem: `x = Option.None`, then `print(x?)`. What happens,
   and what is the fix if `None` is expected here?