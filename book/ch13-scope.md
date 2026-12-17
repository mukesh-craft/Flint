# Chapter 13 — Scope

**Scope** means: where can this name be seen? A name made inside a
`{ }` block (a loop, an `if`, a function) can only be used inside that
block. When the block ends, the name is gone. This chapter is about
those invisible walls — knowing them saves hours of confusing errors.

**In this chapter you will learn**

- Names made inside a block die at the closing brace
- Loop counters live only inside their loop
- Outer `mut` boxes can be changed from inside a block; fixed boxes cannot
- Names made at the top level (globals) live for the whole program

## 13.1 Block scope

```flint-error
fn main() -> i64 {
    if true {
        y = 5
        print(y)
    }
    print(y)
    0
}
```

```text
error[E0121]: undefined var 'y'
```

`y` was made inside the braces. After the braces, `y` no longer exists,
so the last `print(y)` cannot compile. The fix: make the box *before*
the block when you need it after.

Here the outer box is `mut`, so the block can change it — and the change
is still there after the block:

```flint
fn main() -> i64 {
    mut x = 1
    if true {
        x = 2
        print(x)
    }
    print(x)
    0
}
```

```text
2
2
```

With a fixed (non-`mut`) outer box, assigning inside the block is an
error: the compiler says you cannot assign to an immutable box.
Loop counters follow the same rule — the `i` in `for i in range(3)`
does not exist after the loop.

## 13.2 Globals and locals

A name made *inside* `main` (or any function) is a **local**: it lives
only while that function runs. A name made at the top level of a file is
a **global**: every function in the file can see it.

```flint
total = 0
mut counter = 0

fn bump() -> i64 {
    counter += 1
    counter
}

fn main() -> i64 {
    print(bump())
    print(bump())
    print(counter)
    0
}
```

```text
1
2
2
```

Globals are handy for small programs, but prefer passing values as
function inputs (Chapter 12). Chapter 24 shows one place the compiler
*forbids* globals outright: inside worker threads.

**Watch out**

- Using a block variable after the block. Move its declaration out.
- Trying to change a fixed outer box from inside a block. Declare it
  `mut` first — or don't change it.
- Declaring the same name twice in nested blocks (`x = 1` outside,
  `mut x = 2` inside). Flint rejects this too (`E0135`) — there is
  no shadowing. Rename the inner box.

**Exercises**

1. Guess, then run: make `y` before the block, set it inside, print after.
2. Spot the bug: `for i in range(3) { print(i) }` followed by `print(i)`
   after the loop. How do you get the final count instead?
3. Probe it: outer `x = 1`, inner block with a *new* `mut x = 2`. Run it.
   What error do you get, and what does that tell you about shadowing?
4. Explain aloud, in one minute each: where a loop variable lives, where
   a local lives, where a global lives.