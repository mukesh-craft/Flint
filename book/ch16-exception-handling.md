# Chapter 10 — Handling failure

> **Review first (from memory):**
> 1. Enum equality: what does `Opt.Some(42) == Opt.Some(42)` give?
> 2. Why must `match` cover every variant?
> 3. What does `main`'s return value become in the terminal?

**Must know**

- Flint has **no exceptions and no null**. Absence/failure is a value: `Option`, a custom enum, or an error flag you check.
- `try x` and `x?` unwrap an `Option` — and panic loudly on `None`.
- Many runtime functions report failure through an error flag: check `err_occurred()`.
- Unrecoverable misuse (out-of-bounds, overflow, division by zero, stale lease) **panics**: loud stop, nonzero exit, never silent corruption.

**Key terms**

| Term | Meaning |
|---|---|
| Option | An enum with `None` and `Some(value)` — "maybe a value" |
| Panic | Runtime stop with a diagnostic; the program ends nonzero |
| Error flag | A per-operation flag set by C-style runtime calls; read via `err_occurred()` |
| Exit code | `main`'s return value as seen by the shell (`0` = success) |

## 10.1 try and ? unwrap an Option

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

`try x` and `x?` mean the same thing: "give me the payload; if it's
`None`, panic — I have promised the caller a value exists." Use them when
`None` would be a *bug*, not a normal outcome. Normal outcomes deserve
`match` (Chapter 9), which forces you to handle `None` explicitly.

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

This compiles — then panics at runtime. That is the design: impossible
states stop the program immediately instead of flowing downstream as
silently wrong values.

## 10.2 The error flag for C-style calls

File functions don't panic on a missing file; they set a flag:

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

The pattern to memorize: **call → check `err_occurred()` → then use the
result.** Chapter 17 builds real file handling on this. (The flag is
per-operation: check it immediately after the call you care about.)

## 10.3 Panics: the loud failure catalogue

| Mistake | What happens (default checks) |
|---|---|
| Array/string index out of bounds | Panic |
| Integer overflow (`max + 1`) | Panic |
| Division or modulo by zero | Panic |
| `try`/`?` on `None` | Panic |
| Use-after-free of a lease (Ch. 11) | Panic |

All of these stop the program with a diagnostic and a nonzero exit code.
Compare C, where most are silent memory corruption. Flint's philosophy:
**loud and early beats silent and wrong** — but note panics are for
*bugs*, not for expected user errors. Expected errors stay values
(`Option`, `match`, error flags) that callers handle.

**Common traps**

- Using `try` where `None` is a perfectly normal answer (empty search, EOF) — use `match`.
- Ignoring `err_occurred()` after file calls — you'll read an empty/garbage result as if it were data.
- Catching panics mentally like exceptions — there is no try/catch; design so panics mean "bug".

**Practice**

1. Predict then run: `try` on `Option.Some(5)` inside `print(...)` directly.
2. Rewrite the panic demo with `match` so `None` prints `-1` instead. Run both versions.
3. Read a missing file, then a real one (Chapter 17's `temp_dir()` pattern): compare `err_occurred()` after each.
4. Spot the bug: `x = Option.None` then `print(x?)`. What happens, and what's the fix if `None` is expected here?

**30-second recall**

1. `try x` vs `match x` — when is each right?
2. After a file call, which line do you never skip?
3. Name three runtime panics from the table.