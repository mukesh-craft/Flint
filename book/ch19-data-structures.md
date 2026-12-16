# Chapter 19 — Data structures: stack, queue, sorting, searching

> **Review first (from memory):**
> 1. After `write_file`, which check comes first?
> 2. `temp_dir()` — why not hardcode `/tmp`?
> 3. `vec_pop` returns what?

**Must know**

- A **stack** is last-in-first-out (LIFO): `push`/`pop` on one end — a `vec` *is* a stack.
- A **queue** is first-in-first-out (FIFO): enqueue at the back, dequeue from the front.
- Sorting orders data for fast searching; linear search scans, binary search halves (needs sorted data).

**Key terms**

| Term | Meaning |
|---|---|
| Stack | LIFO structure — last pushed, first popped |
| Queue | FIFO structure — first in, first out |
| Sorted | Ascending (`sort_i64`) so binary search applies |
| Linear search | Check each element in order until found |

## 19.1 A stack on a vec

```flint
fn main() -> i64 {
    st = vec_new()
    vec_push(st, 10)
    vec_push(st, 20)
    vec_push(st, 30)
    print(vec_pop(st))
    print(vec_pop(st))
    print(vec_get(st, vec_len(st) - 1))
    vec_free(st)
    0
}
```

```text
30
20
10
```

Push 10, 20, 30 → pop yields 30, 20 (last in, first out). Peeking is
`vec_get` at the last index. Classic use: reversing (next section),
undo stacks, and parenthesis matching.

## 19.2 Reversing text with a stack

```flint
fn main() -> i64 {
    s = "flint"
    st = vec_new()
    mut i: i64 = 0
    while i < s.len() {
        vec_push(st, s.get(i))
        i += 1
    }
    sb = sb_new()
    while vec_len(st) > 0 {
        sb_append_char(sb, vec_pop(st))
    }
    print(sb_build(sb))
    vec_free(st)
    sb_free(sb)
    0
}
```

```text
tnilf
```

Push every byte, pop them all into the builder — order flips. (Bytes, not
characters — Chapter 6's byte rule applies to `get` too.)

## 19.3 Queues, sorting, searching

A queue over a vec with a head index: enqueue appends, dequeue advances
the head — first in, first out. Sorting a vec in place is one builtin
call, `sort_i64(v)`; searching a *sorted* vec can halve the range each
step (binary search, `bsearch_i64` in the runtime — Chapter 18), while an
unsorted vec needs a plain linear scan you write yourself:

```flint
fn main() -> i64 {
    v = vec_new()
    vec_push(v, 5)
    vec_push(v, 2)
    vec_push(v, 9)
    vec_push(v, 1)
    sort_i64(v)
    mut i: i64 = 0
    while i < vec_len(v) {
        print(vec_get(v, i))
        i += 1
    }
    mut idx: i64 = -1
    mut j: i64 = 0
    while j < vec_len(v) {
        if vec_get(v, j) == 9 {
            idx = j
        }
        j += 1
    }
    print(idx)
    vec_free(v)
    0
}
```

```text
1
2
5
9
3
```

**Common traps**

- Stack vs queue confusion: pop order tells you which you built (30-before-10 = stack).
- Binary-searching unsorted data — undefined answers, no error. Sort first.
- Popping/peeking an empty stack — guard with `vec_len(st) > 0` (as above).
- Queue-by-shifting (`vec_pop` from the front doesn't exist) — head index or `flint_deque_*` (Chapter 18).

**Practice**

1. Predict then run §19.1 with pushes 1, 2, 3, 4 — write the pop order first.
2. Reverse `"abc"` with the stack; then reverse a palindrome and confirm it matches itself.
3. Implement FIFO with head index over `[10, 20, 30]`: dequeue twice, print both.
4. Linear-search `[5, 2, 9, 1]` for `7` (absent): print the index variable. Why `-1`?

**30-second recall**

1. Stack order in one sentence; queue order in one sentence.
2. `sort_i64` does what to the vec?
3. Binary search precondition?