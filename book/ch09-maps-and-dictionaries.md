# Chapter 9 — Maps and Dictionaries

A **map** (also called a dictionary) stores values under names called
*keys*, instead of under numbers. You look a value up by its key:
`scores.get("alice")` gives you Alice's score.

**In this chapter you will learn**

- How to make a map, add items, and look items up by key
- Why you must check `has` before trusting `get`
- How `bytes` store raw numbers, one byte at a time

## 9.1 Counting with a map

```flint
fn main() -> i64 {
    scores = map{"alice": 10, "bob": 20}
    print(scores.get("alice"))
    scores.set("carol", 30)
    print(scores.len())
    print(scores.has("bob"))
    print(scores.has("zoe"))
    print(scores.get("zoe"))
    0
}
```

```text
10
3
1
0
0
```

Read it slowly:

- `map{"alice": 10, "bob": 20}` makes a map with two items.
- `get("alice")` fetches the value stored under `"alice"`: `10`.
- `set("carol", 30)` adds a new item, or replaces an old one.
- `len()` counts items. `has("bob")` answers yes (1), `has("zoe")` no (0).
- `get("zoe")` on a missing key gives `0`. That is a trap: `0` might be a
  real stored value. Always check `has` first in real programs.

The classic map job is *counting*: read a key, add one, store it back.
You will do exactly that in the exercises.

## 9.2 Bytes: raw numbers, still checked

```flint
fn main() -> i64 {
    b: bytes = bytes_alloc(4)
    b[0] = 300
    print(b[0])
    print(len(b))
    b[1] = 65
    print(b[1])
    bytes_free(b)
    0
}
```

```text
44
4
65
```

`bytes` is a row of single bytes (numbers from 0 to 255). Writing `300`
keeps only the low part: `44`. Reading gives back 0–255. Every access is
checked — reading index 4 of this 4-byte buffer stops the program
loudly, just like arrays. When done, `bytes_free(b)` returns the memory.

**Watch out**

- Trusting `get` for "is it there?" — use `has`.
- Mixing `bytes` and `[i64]` arrays — they are different kinds of boxes.
  The compiler will complain if you mix them.
- Forgetting `bytes_free` in a long-running program.

**Exercises**

1. Count the words `a`, `b`, `a`, `c`, `a` with a map. Print the count
   for `"a"` and for `"z"` (guard the second with `has`).
2. Guess, then run: put `511` into a bytes slot. What comes back?
3. Spot the bug: using `get("missing")` as if it were a real score.
   Fix it with `has`.
4. In §9.2, set `b[3] = 7` before freeing. Print `len(b)` and `b[3]`.