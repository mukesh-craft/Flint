# Chapter 8 — Structs

> **Review first (from memory):**
> 1. `for x in a` — what happens to `a`?
> 2. `vec_len` vs `len` on an array — same idea?
> 3. A `mut` accumulator: needed when?

**Must know**

- `struct` groups named fields of possibly different types.
- Literals name every field: `Pt { x: 3, y: 4 }`. Access with dots: `p.x`.
- Structs are values: assigning copies the fields into a new value.
- Python's tuple role is filled here by structs (Flint has no tuple type).

**Key terms**

| Term | Meaning |
|---|---|
| Field | A named slot inside a struct |
| Literal | A constructed value: `Pt { x: 3, y: 4 }` |
| Dot access | `p.x` reads a field |

## 8.1 Declaring and using structs

```flint
struct Pt {
    x: i64,
    y: i64,
}

fn main() -> i64 {
    p = Pt { x: 3, y: 4 }
    print(p.x + p.y)
    print(p.x * p.x + p.y * p.y)
    q = Pt { x: p.y, y: p.x }
    print(q.x)
    print(q.y)
    0
}
```

```text
7
25
4
3
```

The declaration lists field names and types once. Each literal must name
every field. `q` is a *new* point built from `p`'s fields — structs are
values you construct, not references to a shared object.

## 8.2 Structs inside functions

Functions take and return structs like any other type:

```flint
struct Rect {
    w: i64,
    h: i64,
}

fn area(r: Rect) -> i64 {
    return r.w * r.h
}

fn main() -> i64 {
    a = Rect { w: 3, h: 4 }
    print(area(a))
    print(area(Rect { w: 5, h: 5 }))
    0
}
```

```text
12
25
```

Explain-before-code: "`area` takes a rectangle and hands back width times
height." Then the code is obvious. Field types may differ per field —
`name: str` beside `score: i64` is normal (Chapter 17's records use this).

**Common traps**

- Field-name typos in literals — the compiler catches missing/extra fields; read its message.
- Expecting tuple syntax (`(3, 4)`) or tuple unpacking — declare a struct instead.
- Mutating a struct field requires the variable to be `mut` (try `mut p = Pt {…}` then `p.x = 9` in Practice).

**Practice**

1. Predict then run: a `Book` struct (`title: str`, `pages: i64`); print pages × 2.
2. Write `fn describe(p: Pt) -> i64` returning `p.x - p.y`; call it for `(10, 4)`.
3. Spot the bug: `Pt { x: 1 }` (missing field). What does the compiler say?
4. Make `p` mutable and set `p.x = 99`; print it. Now remove `mut` — what error?

**30-second recall**

1. Struct declaration vs literal — which names the fields?
2. `p.x` does what?
3. Flint tuple equivalent?