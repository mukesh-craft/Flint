```{=typst}
#pagebreak()
```

# Appendix A — Syntax reference

The program below is the reference syntax example from the top-level
the top-level README, executed verbatim there. Read it as a catalogue: every form
it uses is taught in the chapter noted in the forms index after it.
Run it — its output is the exercises of Chapters 2–10 in one file.

```flint
# Top level holds globals, structs, enums, and functions ...
x = 5
mut y = 10

struct Pt { x: i64, y: i64 }
enum Opt { None, Some(i64) }

# ... everything that RUNS lives inside a function
# (top-level statements parse but do not execute yet — script mode is next)
fn main() -> i64 {
    # Mutable globals reassign (also works at top level as a declaration site)
    y = y + 1
    y += 1   # also -= *= /= %= (same overflow checks, less writing)

    # Logic: && / || / !  (or Python-style and / or / not)
    ok = x > 3 && y < 20
    done = not ok
    print(ok)

    # For loops: ranges, range(), collections
    for i in 0..3 { print(i) }
    for i in range(3) { print(i) }
    for i in range(2, 5) { print(i) }

    # While loop (break / continue work; continue keeps for-loop increments)
    mut i: i64 = 0
    while i < 10 {
        i = i + 1
    }

    # Maps: string keys, i64 values
    scores = map{"alice": 10, "bob": 20}
    print(scores.get("alice"))
    scores.set("carol", 30)
    print(scores.len())

    # Methods (zero-cost sugar over builtins)
    name = "flint"
    print(name.len())
    print(name.upper())
    print(name.startswith("fl"))

    # Struct values and if expressions
    p = Pt { x: 3, y: 4 }
    print(p.x + p.y)
    result = if x > 3 { 42 } else { 0 }
    print(result)

    # Value matching (must cover every variant)
    v = Opt.Some(40)
    r = match v {
        Opt.None => 0,
        Opt.Some(n) => n + 2,
    }
    print(r)

    # Lambdas (by-value captures) and closures as values stay direct calls
    dbl = |n| n + n
    base = 100
    addb = |n| n + base
    print(dbl(21))

    # Error handling: Result/Option, try/?, unwrap — or the err flag
    v2 = Opt.Some(5)
    print(try v2)
    code = err_occurred()

    # String + interpolation (UTF-8 bytes; str_length counts bytes,
    # \u00e9-style escapes supported, use str_codepoint_at for code points.
    # {{ and }} write literal braces)
    who = "world"
    greeting = "hello {who}!"
    print(greeting)

    # Arithmetic is C-like: % is the remainder (-7 % 3 == -1),
    # integer / and % by zero panic (use --unsafe to skip checks)
    print(-7 % 3)
    print(add(40, 2))
    0
}

# Function with return type (order does not matter)
fn add(a: i64, b: i64) -> i64 {
    a + b
}
```


## Forms index (where each form is taught)

| Form | Chapter |
|---|---|
| Globals, `mut` globals, top-level declarations | 13, 14 |
| `fn name(a: T, ...) -> R { … }`, early `return` | 11 |
| Generic `fn max<T>(…)`, turbofish `f::<T>(…)` | 23 |
| `struct Name { field: T, … }`, literals, dots | 8 |
| `enum E { A, B(T) }`, `match` arms, exhaustiveness | 10 |
| Lambdas `\|x\| expr`, captures, `fn(T) -> R` types | 12 |
| `if`/`elif`/`else`, if-expressions | 4 |
| `while`, `for i in range(…)`, `for x in coll`, `break`/`continue` | 5 |
| `try x`, `x?`, error flag `err_occurred()` | 16 |
| `import "mod"`, `import "std.json"`, packages | 14 |
| Comments `# …` and `// …` | 1 |
| No statements at top level: executable code lives in functions | 11 |

Semicolons are not used in this book's code; statements are
newline-separated as shown.
