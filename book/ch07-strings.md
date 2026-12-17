# Chapter 7 — Strings (words and text)

A **string** is a piece of text in double quotes: `"hello"`. Strings
are the most used values in everyday programs — names, messages, file
contents. This chapter teaches how to build them, join them, search
them, and change them.

**In this chapter you will learn**

- How to write special characters inside text (new line, tab, quotes)
- How to put a value into the middle of text
- The most useful string helpers: size, upper/lower case, search, replace

## 7.1 Special characters and putting values inside text

Inside quotes, a backslash starts a *special code*:

- `\n` — new line
- `\t` — tab (a wide gap)
- `\"` — a quote mark ("do not end the text here")
- `\\` — one backslash
- `\xHH` — a byte written in hex, like `\x41` for `A`
- `\uHHHH` — a unicode character, like `é` for `é`

And `{name}` inside the text is replaced by the value in the box called
`name`. Braces can also be printed literally — double them: `{{` and
`}}`:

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

Three rules to remember from this one example:

1. Only a **name** goes inside `{ }`. `{1}` or `{a + b}` cannot be put
   there — first put the answer in a box, then use its name.
2. Literal braces are doubled: `{{` and `}}`. Text like
   `{"a": 42}` needs this.
3. Length counts **bytes**, not letters. The letter `é` is stored as
   2 bytes, so its length is 2. Indexes into a string count bytes too.

## 7.2 Handy string helpers

A *method* is a helper you call with a dot: `s.upper()`. Methods are
shortcuts — `s.upper()` does exactly what `str_to_upper(s)` does. The
most used ones:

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

Guess each line before running it. Watch `substring(2, 7)`: positions
start at 0, and the two spaces at the front of `s` count. The method
names come in pairs where spelling varies (`startswith` /
`starts_with`); both work.

## 7.3 A palindrome check

A *palindrome* is a word that reads the same backwards: `racecar`.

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

(The `if … else …` here picks a value — Chapter 5.)

Some strings are stored in memory the computer manages for you
(*heap strings* — input results and some helpers return these). You own
them, and you free them with `str_free` when done (Chapter 2 showed
`input`'s string). Text you typed directly in quotes is stored forever
and never needs freeing.

**Watch out**

- Writing `{"a": 1}` in text without doubling the braces — the computer
  will look for a name called `"a": 1` and fail. Double them.
- Counting letters when the machine counts bytes (`é` = 2).
- Putting sums inside `{ }` instead of a box name.

**Exercises**

1. Guess, then run: print the length of `é` (write it as `é`), then
   print `é.upper()`. What happens to the accent?
2. Print the literal text `{"count": 3}`.
3. With `s = "hello"`: print `s.get(1)` (the byte value at position 1)
   and `s.codepointat(0)` (the character code at position 0).
4. Spot the bug: `print("sum is {a + b}")`. Fix it in two lines.