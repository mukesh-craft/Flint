# Chapter 6 — Loops

> **Review first (from memory):**
> 1. `if` as an expression must produce what on both sides?
> 2. Why is `n != 0 && 100 / n > 1` safe? (Chapter 5)
> 3. What does a variable need to be reassignable inside a loop counter?

**Must know**

- `while cond { … }` repeats while the condition holds; `for i in range(n)` counts.
- `break` exits a loop; `continue` skips to the next iteration.
- Loop counters that change must be `mut`. Forgetting the increment is an infinite loop — the computer will happily obey forever.

**Key terms**

| Term | Meaning |
|---|---|
| Iteration | One pass through a loop body |
| Range | `range(n)` = `0..n-1`; `range(a, b)` = `a..b-1` |
| Infinite loop | A loop whose condition never becomes false |

## 6.1 Counting with for

```flint
fn main() -> i64 {
    mut total: i64 = 0
    for i in range(10) {
        if i % 2 == 0 {
            continue
        }
        total += i
    }
    print(total)
    for i in range(2, 5) {
        print(i)
    }
    0
}
```

```text
25
2
3
4
```

Dry-run it before running (the CSE habit): `total` adds only odd `i`:
0(skip) 1→1, 2(skip), 3→4, 4(skip), 5→9, 6(skip), 7→16, 8(skip), 9→25.
`range(10)` is `0..9`; `range(2, 5)` is `2, 3, 4` — end excluded.

## 6.2 Repeating with while

```flint
fn main() -> i64 {
    mut n: i64 = 0
    mut k: i64 = 0
    while k < 100 {
        k += 1
        n += k
    }
    print(n)
    mut countdown = 3
    while countdown > 0 {
        print(countdown)
        countdown -= 1
    }
    print("go")
    0
}
```

```text
5050
3
2
1
go
```

Every `while` needs visible progress toward `false` — here `k += 1` and
`countdown -= 1`. Remove one and the program runs forever (you'd stop it
with Ctrl+C; the *task* at the end of this chapter won't ask you to).

## 6.3 break, and for-in over a collection

```flint
fn main() -> i64 {
    mut i: i64 = 0
    while i < 100 {
        if i == 3 {
            break
        }
        print(i)
        i += 1
    }
    a = [10, 20, 30]
    for x in a {
        print(x)
    }
    0
}
```

```text
0
1
2
10
20
30
```

`for x in a` visits each element — and **consumes** the array: iterating
the same array twice is a compile error (Chapter 11 explains moves).
Gather everything you need in one pass.

**Common traps**

- Off-by-one: `range(10)` stops at 9. If you need 1..100 inclusive, it's `range(1, 101)`.
- Forgetting `mut` on the accumulator (`total += i` fails to compile without it).
- Infinite loops: no progress in the body = forever. Ctrl+C is your friend while learning.
- Iterating a collection twice with `for x in a` — plan one pass.

**Practice**

1. Predict then run: sum of `range(1, 11)` with a `while` loop. (Answer should be 55 — check *before* running.)
2. Print only the even numbers from 1 to 20, one per line, using `continue`.
3. Spot the bug: `mut n = 0` then `while n < 5 { print(n) }` — what's missing? Fix it.
4. Write the countdown from §6.2 with a `for` loop instead of `while`.

**30-second recall**

1. `range(3)` and `range(2, 5)` — what values?
2. `break` vs `continue`, one line each.
3. Why can't you `for x in a` twice?