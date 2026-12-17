# Chapter 8 — Arrays and lists

An **array** is a row of boxes with numbers. The first box is number 0,
the next is 1, and so on. Arrays are how you keep many values under one
name — marks of a class, prices of items, daily temperatures.

**In this chapter you will learn**

- How to make an array, read its items by number, and walk through all of them
- The one-pass rule: walking a list with `for x in a` uses the list up
- The growable `vec` list and the `sb` string builder

## 8.1 Arrays: reading items by number

```flint
fn main() -> i64 {
    a = [10, 20, 30, 40]
    print(a[0] + a[3])
    print(len(a))
    mut s: i64 = 0
    mut m: i64 = a[0]
    for x in a {
        s += x
        if x > m {
            m = x
        }
    }
    print(s)
    print(m)
    0
}
```

```text
50
4
100
40
```

Four things to notice:

- Items are **numbered from 0**. The last item of a 4-item array is
  index 3. Index 4 does not exist — asking for it stops the program
  with a loud error (bounds check), never a silent wrong answer.
- `len(a)` tells you how many items there are.
- **One pass only.** `for x in a` walks the array *and uses it up*.
  Need the sum and the biggest item? Get both in that single walk, as
  above. A second walk is a compile error.
- The walk copies each item into `x` for that turn.

## 8.2 vec: a list that can grow

An array's size is fixed when you make it. A `vec` starts empty and
grows as you push:

```flint
fn main() -> i64 {
    v = vec_new()
    vec_push(v, 10)
    vec_push(v, 20)
    print(vec_len(v))
    print(vec_get(v, 1))
    vec_set(v, 0, 99)
    print(vec_get(v, 0))
    print(vec_pop(v))
    print(vec_len(v))
    vec_free(v)
    0
}
```

```text
2
20
99
20
1
```

Read it slowly: push 10, push 20 (size 2), read item 1 (20), replace
item 0 with 99, read it back (99), pop the last item (20, and the size
drops to 1). `vec_pop` hands you the item it removes. Notice the style:
helpers are called like `vec_push(v, 10)`, not `v.push(10)`.
`vec_free(v)` frees the list when you are done.

## 8.3 The string builder

Joining text again and again with `+` copies the whole text every time
— slow for long results. The *builder* grows in place:

```flint
fn main() -> i64 {
    sb = sb_new()
    sb_append(sb, "count=")
    sb_append_i64(sb, 42)
    sb_append(sb, "!")
    print(sb_build(sb))
    sb_free(sb)
    0
}
```

```text
count=42!
```

`sb_append_i64` puts a number in as text. `sb_build` finishes the string
(and gives you an owned string — free it after use in longer programs).
`sb_free` frees the builder itself.

**Watch out**

- Indexing past the end. Count your indexes.
- Walking a list twice with `for x in a`. Gather everything in one pass.
- Forgetting `vec_free` / `sb_free` in a long-running program — small
  leaks add up.

**Exercises**

1. Guess, then run: find the smallest of `[7, 2, 9, 4]` in one pass.
2. Push 1, 2, 3, 4, 5 into a `vec`, then print them back in order with
   `vec_get` in a counting loop.
3. Spot the bug: two `for x in a` loops in a row. Fix to one pass.
4. Join `"a"`, `"b"`, `"c"` with the builder into `a,b,c` (commas between, not at the end).