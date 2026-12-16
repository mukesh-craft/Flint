# Chapter 4 — Working with text: strings

> **Review first (from memory):**
> 1. How do you declare a variable that can change?
> 2. `=` vs `==`, one sentence each.
> 3. What does `17 / 5` print, and why?

**Must know**

- Strings are `"..."` UTF-8 text. Lengths and indexes count **bytes**, not characters.
- `{name}` inside a string interpolates a variable; `{{`/`}}` print literal braces.
- String methods (`s.upper()`, `s.len()`…) are sugar over `str_*` functions and work in JIT and AOT.
- Strings returned by `input()` (and some runtime calls) are heap-owned: free them with `str_free`.

**Key terms**

| Term | Meaning |
|---|---|
| Escape | A backslash sequence like `\n` meaning one special character |
| Interpolation | Embedding `{name}` so its value is inserted |
| Byte | One unit of storage; `é` is 2 bytes in UTF-8 |
| Heap-owned | Allocated at runtime; the caller must free it |

## 4.1 Escapes and interpolation

```flint
fn main() -> i64 {
    name = "world"
    print("hello {name}")
    print("tab:\there")
    print("json: {{\"a\": 42}}")
    e = "é"
    print(e)
    print(e.len())
    word = "hi"
    print("{word} {word}")
    0
}
```

```text
hello world
tab:	here
json: {"a": 42}
é
2
hi hi
```

Read the rules off the example:

- Escapes: `\n` (newline), `\t` (tab), `\r` (carriage return), `\\`
  (backslash), `\"` (quote), `\xHH` (hex byte), `\uHHHH` (unicode code
  point — written `e` above via its escape in the source).
- `{identifier}` interpolates — **identifiers only**. `{1}` and `{a + b}`
  are not interpolated expressions; they fail loudly, by design.
- `{{` and `}}` are the literal-brace escapes. JSON/SQL/printf-style text
  needs them. This is the single most surprising rule in Flint — learn it now.
- Length counts bytes: `é` has length **2**, not 1. Indexes count bytes too.

## 4.2 String methods

Methods are zero-cost sugar (`s.upper()` is exactly `str_to_upper(s)`),
rewritten at parse time. Lengths/indexes are byte-based; case methods work
on ASCII bytes and leave multi-byte UTF-8 unchanged.

```flint
fn main() -> i64 {
    s = "  Hello, Flint  "
    print(s.len())
    print(s.trim())
    print(s.upper())
    print(s.lower())
    print(s.reverse())
    print(s.startswith("  He"))
    print(s.endswith("  "))
    print(s.indexof("Flint"))
    print(s.count("l"))
    print(s.replace("Flint", "world"))
    print(s.substring(2, 7))
    print("42".to_i64() + 1)
    print("".is_empty())
    0
}
```

Predict each line on paper first (byte indexes! `substring(2, 7)` on
`"  Hello, Flint  "` starts at the space before `H`), then run and compare.
Multi-word methods accept both spellings (`startswith`/`starts_with`).

## 4.3 A palindrome check, and owning strings

```flint
fn main() -> i64 {
    s = "racecar"
    print(s.len())
    print(if s.reverse() == s { 1 } else { 0 })
    print(s.upper())
    print(s.indexof("car"))
    print(s.count("a"))
    print(s.replace("race", "fast"))
    0
}
```

```text
7
1
RACECAR
4
2
fastcar
```

(The `if … { } else { }` here is an if-*expression* — Chapter 5.)

Strings from literals are static. Strings returned by `input()` are
heap-owned: the caller frees them with `str_free` (Chapter 16 shows the
pattern). Runtime calls such as `replace` likewise return owned strings —
return values like `"42".to_i64()` are plain numbers, nothing to free.

**Common traps**

- Writing JSON `{"a": 1}` without doubling the braces → interpolation
  error. Always `{{`/`}}` for literal braces.
- Assuming `len()` counts characters. It counts bytes — plan indexing accordingly.
- Interpolating expressions (`{a + b}`) — only identifiers interpolate. Compute first, bind a name, then interpolate.

**Practice**

1. Predict then run: print the length of the 2-byte escape `é`, then print `é.upper()` — what happens to the accent?
2. Print the literal text `{"count": 3}` (hint: double the braces).
3. `s = "hello"`: print `s.get(1)` (a byte value) and `s.codepointat(0)`.
4. Spot the bug: `print("sum is {a + b}")`. Fix it in two lines.

**30-second recall**

1. How do you print a literal `{` in a string?
2. `len()` counts what?
3. `s.upper()` is sugar for which call?