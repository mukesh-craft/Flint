# Chapter 6 — Loops

Loops let the computer do the same work many times, so you do not have
to write the same lines again and again.

**In this chapter you will learn**

- Repeating steps with `while` and with `for`
- Counting with `range`
- Stopping early with `break`, and skipping a turn with `continue`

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

Work it out on paper before you run it (this habit matters more than
speed): `total` adds only the odd numbers — 1, then +3 = 4, +5 = 9,
+7 = 16, +9 = 25. `range(10)` gives 0, 1, …, 9 (ten numbers, starting
at 0). `range(2, 5)` gives 2, 3, 4 — the last number is *not* included.
If you need 1 to 100 inclusive, write `range(1, 101)`.

The loop box `i` is made fresh each turn. You cannot use it after the
loop ends (Chapter 13). The box `total` is made with `mut` because it
must change each turn.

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

`while` keeps going as long as its question stays true. Every `while`
must move toward false, or the program loops forever. Here `k += 1`
does that job. If you ever forget, press Ctrl+C to stop the program.

## 6.3 break, and visiting every item in a list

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

`break` leaves the loop at once. `for x in a` visits each item in turn.
One warning that will matter in Chapter 8: this loop *uses up* `a`.
You cannot loop over the same list twice. Collect everything you need
in one pass.

**Watch out**

- `range(10)` stops at 9. Count the numbers, not the size.
- Forgetting `mut` on a changing box — the compiler will stop you; let it.
- A `while` loop with no step toward false. It runs forever. Ctrl+C is your friend while learning.
- Looping over a list twice with `for x in a`. One pass only.

**Exercises**

1. Guess, then run: sum of `range(1, 11)` with a `while` loop.
   (The answer should be 55 — check before running.)
2. Print only the even numbers from 1 to 20, one per line, using `continue`.
3. Spot the bug: `mut n = 0` then `while n < 5 { print(n) }`.
   What is missing? Fix it.
4. Write the countdown from §6.2 with a `for` loop instead of `while`.
   Hint: print `3 - i` inside `for i in range(3)`.