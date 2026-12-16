# Chapter 9 — Maps, dictionaries, and bytes

> **Review first (from memory):**
> 1. `vec_pop` returns what?
> 2. Array `for-in` consumes — what does that forbid?
> 3. Struct literal: how are fields given?

**Must know**

- Maps: `map{"k": v}` — string keys, `get`/`set`/`has`/`len` methods.
- `get` on a missing key returns `0` in 0.0.23 — guard with `has` first.
- `bytes` is a checked byte buffer (`bytes_alloc`…`bytes_free`); assignments keep only the low 8 bits.

**Key terms**

| Term | Meaning |
|---|---|
| Key | The lookup label in a map |
| Dictionary | Another word for a key→value map |
| Byte buffer | Fixed mutable storage of raw bytes |

## 9.1 Maps: counting with a dictionary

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

The classic dictionary use — counting: read the key, add one, store back.
`has` distinguishes "absent" from "stored 0", because `get` returns `0`
for missing keys in this version. (A runtime-level `map_new`/`map_get`/
`map_set`/`map_has`/`map_len`/`map_free` API also exists, used in
Chapter 18's collections tour.)

## 9.2 Bytes: raw storage, still checked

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

`bytes` is distinct from `[i64]` (the type checker rejects mixing them):
reads zero-extend to 0–255, writes keep the low 8 bits (`300` → `44`),
and every access is bounds-checked unless `--unsafe` (Chapter 17).
`for x in b` is not supported — index with a loop counter.

**Common traps**

- Trusting `get` for absence — `has` first, always.
- `bytes`/`[i64]` mixing — pick one representation per buffer.
- Forgetting `bytes_free` in loops (leaks), or using after free (Aegis/panic territory, Chapter 17).

**Practice**

1. Count word frequencies in `["a", "b", "a", "c", "a"]` with a map; print counts for "a" and "z" (guarded by `has`).
2. Predict then run: store `511` in a bytes slot; print it back.
3. Spot the bug: `print(m.get("missing"))` used as a real score. Fix with `has`.
4. Set `b[3] = 7` on the §9.2 buffer before freeing; print `len(b)` and `b[3]`.

**30-second recall**

1. `get` missing → ? and the guard?
2. `bytes` write of `300` stores?
3. Map literal syntax in one line?