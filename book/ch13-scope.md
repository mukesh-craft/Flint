# Chapter 13 — Scope: where names live

> **Review first (from memory):**
> 1. A closure captures `base` — by value or by reference?
> 2. Global `mut` variables: reassignable where?
> 3. `for x in a` spends what?

**Must know**

- A name declared inside a block `{ … }` dies at the closing brace.
- Loop variables live only inside their loop.
- Outer `mut` variables can be assigned from inner blocks; outer immutable ones cannot (error).
- Globals (top-level declarations) live for the whole program; locals live for their function/block.

**Key terms**

| Term | Meaning |
|---|---|
| Scope | The region of code where a name is visible |
| Block | A `{ … }` region (loop body, if branch, function) |
| Shadowing | Redeclaring a visible name — Flint rejects it (E0135); there is no shadow-declaration |
| Lifetime | How long a name/value exists |

## 13.1 Block scope

This does **not** compile:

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

`y` was born inside the braces and dies with them. Loop variables behave
the same way. Declare what you need *outside* the block when it must
survive it:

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

Assignment inside a block still refers to the outer `mut` variable (no
copy made). With an immutable outer `x`, that inner assignment is a
compile error (`cannot assign to immutable 'x'`) — the compiler protects
you from accidentally "changing" a constant.

## 13.2 Globals and locals

Top-level declarations are globals, visible across the file (Chapter 15
modules extend this across files):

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

Prefer locals/parameters (explicit data flow) over globals in real
programs — Chapter 14 workers are even *forbidden* from touching mutable
globals, by design.

**Common traps**

- Using a block variable after the block (`E0121` above) — hoist the declaration.
- Assigning to an outer immutable from an inner block — declare it `mut` if it must change.
- Expecting the loop variable after the loop — it ended with the loop; use an accumulator outside.

**Practice**

1. Predict then run: declare `y` before the block, assign inside, print after. Which version compiles?
2. Spot the bug: `for i in range(3) { … }` then `print(i)`. Fix by hoisting a `mut` counter if you need the final value.
3. Shadowing probe: outer `x = 1`, inner block with a *new* `mut x = 2` declaration, print inside and after. Run it — does Flint shadow or assign? Adjust your mental model to the result.
4. Explain aloud (60 seconds, no notes): the lifetime of a loop variable, a local, and a global.

**30-second recall**

1. A name declared in `{ }` — visible where?
2. Inner block assigning outer immutable `x` → ?
3. Loop variable after the loop → ?