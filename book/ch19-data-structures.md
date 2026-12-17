# Chapter 19 — Data Structures: Stack, Queue, Sorting, Searching

So far you have used lists. This chapter puts two classic shapes on
them — a **stack** (last in, first out) and a **queue** (first in,
first out) — and then sorting and searching, the two jobs every
program eventually needs.

**In this chapter you will learn**

- How to build a stack on a list, and one thing stacks are perfect for (reversing)
- How a queue differs, and how to fake one with a moving head pointer
- How to sort a list, and how to find a value in a sorted list

## 19.1 A stack: last in, first out

Picture a stack of plates in a kitchen. You put a plate on top; you
take the top plate off. The last plate placed is the first taken.
That is a **stack**: push on top, pop from the top.

A list (`vec`, Chapter 8) already works this way:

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

Push 10, 20, 30 → pop gives 30, then 20. The top item left is 10
(read it with `vec_get` at the last index — "peek" without popping).

## 19.2 Reversing text with a stack

Read the word backwards by pushing every letter, then popping them all
into a builder:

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

Push `f l i n t`, pop into the builder: `t n i l f`. (Bytes again —
Chapter 7's rule: `get` gives byte values, and the builder takes them
back one by one.)

## 19.3 Queues, sorting, searching

A **queue** is the waiting line at a ticket counter: first in, first
out. On a list, keep a *head* index: dequeue reads `vec_get(head)` and
moves the head up by one. Items never really leave the list — the head
just passes them. (Chapter 8's list also has ready-made deque helpers in
the runtime; the head-index version above is enough to learn the idea.)

Sorting puts items in order. Flint sorts a `vec` in place:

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

After sorting, `9` sits at index 3 — the plain scan above finds it.
On sorted data you can also search by halving (check the middle, keep
the half that can still hold the target) — faster on long lists, and
the runtime's `bsearch_i64` does exactly that. Binary search only works
on **sorted** data; on unsorted data it quietly gives wrong answers.

**Watch out**

- Mixing up stack and queue order — check with the numbers: pop order
  30-before-10 means stack.
- Popping or peeking an empty stack. Guard with `vec_len(st) > 0`.
- Binary-searching unsorted data. Sort first.
- Queue-by-shifting (removing the front item again and again) — use
  the head-index trick instead.

**Exercises**

1. Guess, then run: push 1, 2, 3, 4 on a stack. Write the pop order first.
2. Reverse `"abc"` with a stack. Then reverse a palindrome (`"racecar"`)
   and confirm it prints itself.
3. Build a queue with a head index over `[10, 20, 30]`: dequeue twice
   and print both values.
4. Search `[5, 2, 9, 1]` (unsorted) for `7` with a plain scan.
   What index prints, and why `-1`?