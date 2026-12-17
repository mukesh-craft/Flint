# Chapter 26 — Calling C and Python

Flint does not live alone. It can call code written in **C** directly,
C code can call Flint back, and it can run short **Python** snippets.
This chapter shows all three, with their limits stated plainly.

**In this chapter you will learn**

- How to declare a C function in Flint and link its object file
- How to export a Flint function for C to call
- How Python blocks work, and why they need the AOT build

## 26.1 Calling C from Flint

Write `ffi_helper.c` next to your program:

```c
#include <stdint.h>

int64_t ffi_add(int64_t a, int64_t b) {
    return a + b;
}
```

Compile it once: `clang -c ffi_helper.c -o ffi_helper.o`. Then:

```flint
// link: ffi_helper.c
extern "C" {
    fn puts(s: str) -> i64
    fn ffi_add(a: i64, b: i64) -> i64
}

fn main() -> i64 {
    print(ffi_add(40, 2))
    puts("hello from C via flint")
    0
}
```

```text
42
hello from C via flint
```

Run: `./flintc main.fl --link ffi_helper.o`. The `extern "C"` block is
your promise about the C function's name and argument kinds. Break that
promise (wrong kinds, wrong order) and the result is undefined behaviour
— crashes with no friendly message. Rule: **foreign code sits outside
Flint's safety checks.** Flint's own leases still guard Flint memory,
but a careless C function can corrupt anything, including Flint's.

## 26.2 Calling Flint from C

A Flint file with **no `main`** compiles to an object file full of
plain, callable functions:

```flint
fn answer() -> i64 {
    42
}
```

Build it (`./flintc lib.fl -o lib.o`) and call it from C like any other
function:

```c
#include <stdio.h>
long answer(void);          /* the Flint function, plain name */

int main(void) {
    printf("%ld\n", answer());
    return 0;
}
```

Both directions are exercised by the repository's FFI tests
(Flint↔C and Flint↔Rust).

## 26.3 Python blocks (AOT builds only)

```flint
fn main() -> i64 {
    python {
        "import math"
    }
    result = py_eval("int(math.sqrt(81))")
    print(result)
    0
}
```

```text
9
```

`python { }` runs Python statements; `py_eval(...)` evaluates one
expression and hands back a whole number. Two honest limits: this works
in **AOT builds (`-o`) only** — the in-memory JIT cannot resolve Python
symbols — and it needs Python's development files present when *Flint*
was built (a machine without them simply has no Python bridge; building
Flint then still works, this chapter's last section just won't run).

**Watch out**

- Signature mismatches across the FFI boundary — undefined behaviour.
- Running Python blocks with bare `flintc file.fl` (JIT). Use `-o`.
- Handing a Flint-owned string to C and freeing it on both sides.
  One side owns; the other borrows. Write down which, every time.

**Exercises**

1. Add a `ffi_mul` to the helper; call it from Flint. Predict, then run.
2. Build the §26.2 object and its C caller; run and confirm `42`.
3. Change the Python to `py_eval("2 + 3 * 4")`. Predict (careful:
   Python rules), then run the AOT build.
4. Deep-think (write, don't run): a Flint heap string passed to C and
   freed on both sides. Explain the double-free danger in one paragraph.