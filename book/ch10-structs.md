# Chapter 10 — Structs

A **struct** groups several values under one name, each with its own
field name. Think of a point on a map: it has an `x` and a `y`. A struct
lets you keep them together as one thing.

**In this chapter you will learn**

- How to declare a struct and make values of it
- How to read and write its fields with dots
- How to pass structs into functions

## 10.1 Making points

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

- The `struct` declaration lists the field names and kinds once.
- `Pt { x: 3, y: 4 }` makes a value. Every field must be named.
- `p.x` reads one field. `q` is a new point built from `p`'s fields,
  swapped: `q.x` is `p`'s old `y`.

## 10.2 Structs inside functions

Functions take and return structs like any other value. First say it in
English — "`area` takes a rectangle and gives back width times height" —
then the code is obvious:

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

Fields may have different kinds: a book struct can hold `title: str`
beside `pages: i64`.

**Watch out**

- Forgetting a field in a literal — the compiler stops you and names it.
- Dot names must match the declaration exactly (`p.X` is not `p.x`).
- Changing a field needs the box to be `mut` (try it in the exercises).

**Exercises**

1. Make a `Book` struct (`title: str`, `pages: i64`). Print `pages` doubled.
2. Write `fn describe(p: Pt) -> i64` returning `p.x - p.y`. Call it with `(10, 4)`.
3. Spot the bug: `Pt { x: 1 }` with no `y`. Read the compiler's message.
4. Make `p` a `mut` box and set `p.x = 99`; print it. Now remove `mut` — what error do you get?