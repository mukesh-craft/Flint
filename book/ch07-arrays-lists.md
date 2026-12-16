# Chapter 7 — Arrays, lists, vec, and the string builder

> **Review first (from memory):**
> 1. `range(10)` vs `range(1, 101)` — endpoints?
> 2. Why must a loop accumulator be `mut`?
> 3. `len()` on a string counts what?

**Must know**

- Arrays `[10, 20, 30]` are indexed from 0 and bounds-checked; `len(a)` is the count.
- `for x in a` visits each element once and **consumes** the array.
- `vec` is the growable list (`vec_push`/`vec_get`/`vec_pop`/`vec_len`/`vec_free`).
- The `sb` string builder appends in place — use it instead of repeated concatenation in loops.

**Key terms**

| Term | Meaning |
|---|---|
| List/array | Ordered elements under one name |
| Index | Position, starting at 0 |
| Consume | `for x in a` moves the array; it's spent after one pass |
| Builder | A growable buffer you append to piece by piece |

## 7.1 Arrays: index, length, one pass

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

Dry-run the loop on paper before running (§6 habit): sum 10+20+30+40=100,
max climbs 10→20→30→40. Indexes are 0-based; `a[4]` panics (bounds check).
Because `for x in a` consumes `a`, gather everything you need in that one
pass — a second loop over `a` is a compile error (Chapter 17).

## 7.2 vec: the growable list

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

`vec` is the dynamic array: `push` grows it, `pop` removes and returns the
last element, `get`/`set` index it. Note the *function-call* style —
`vec_push(v, x)`, not `v.push(x)`. Free it with `vec_free` when done.

## 7.3 The string builder

Repeated `s = s + piece` copies the whole string every time — quadratic
in a loop (the compiler's own known limitation, stated in `REQUIREMENTS.md`).
The builder appends in place:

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

`sb_build` returns the finished heap string (free it after use in longer
programs). `sb_append_char(sb, 65)` appends the byte for `'A'`.

**Common traps**

- Off-by-one indexing and `range` endpoints (Chapter 6's trap, again).
- Iterating an array twice — one pass, gather everything.
- `+`-concatenating in a loop instead of `sb` — correct but quadratic.
- Forgetting `vec_free`/`sb_free` in long-running programs.

**Practice**

1. Predict then run: sum and product in one `for-in` pass over `[2, 3, 4]`.
2. Build a vec of 1..5 with a `for` loop; print them back with `vec_get` in a second loop over indexes (vecs are not consumed by indexing).
3. Spot the bug: two consecutive `for x in a` loops. Fix to one pass.
4. Join `["a", "b", "c"]` into `"a,b,c"` with `sb` (commas between, not trailing).

**30-second recall**

1. Valid indexes of a 4-element array?
2. `vec_pop` returns what?
3. When does `sb` beat `+` concatenation?