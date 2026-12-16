# Chapter 26 — Calling C and Python (FFI both ways)

> **Review first (from memory):**
> 1. `flt_bytes` f32 vs f64 for a 2×3 tensor?
> 2. Autograd trap #1 (retracking) in one line?
> 3. `value_free` vs `value_free_string` — which frees what?

**Must know**

- Flint calls C via `extern "C"` declarations + `--link` objects.
- C/Rust can call Flint: a module with no `main` compiles to an object exporting unmangled functions.
- Python embedding (`python { }`, `py_eval`) works in **AOT builds only** — JIT cannot resolve Python symbols.
- FFI sits outside the checked memory model — garbage in, garbage out, loudly at best.

**Key terms**

| Term | Meaning |
|---|---|
| FFI | Foreign Function Interface — calling code in another language |
| Extern declaration | Flint's promise of a C function's signature |
| Object file | A compiled `.o` with exported symbols |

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
// link: examples/ffi_helper.c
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

Run: `./flintc main.fl --link ffi_helper.o` (the book's harness compiles
`examples/ffi_helper.c` for you). Rules: signatures must match reality
exactly (types here are the shared `i64`/`str` ABI); anything reachable
by C is outside Flint's ownership/borrow guarantees — the dynamic
Aegis checks still guard leases themselves, but a C bug can corrupt
anything, including Flint memory.

## 26.2 Calling Flint from C (reverse FFI)

A Flint module with **no `main`** compiles to an object exporting
unmangled functions (`./flintc lib.fl -o lib.o`):

```flint
fn answer() -> i64 {
    42
}
```

```c
#include <stdio.h>
long answer(void);          /* the Flint function, unmangled */

int main(void) {
    printf("%ld\n", answer());
    return 0;
}
```

Link them together and C drives Flint code. Both directions are gated
(`tests/test_rust_ffi.sh`): Flint→Rust and Rust→Flint.

## 26.3 Python blocks (AOT only)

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

`python { }` runs Python statements; `py_eval` evaluates an expression.
Honest limits: this works in AOT builds (`-o`) only — JIT mode cannot
resolve Python symbols — and needs Python headers at build time
(`pyruntime.o` is skipped with a note when they're absent; see
`REQUIREMENTS.md`). Treat the Python side as a library you call, with the
same trust boundary as C: cross-language values are your responsibility.

**Common traps**

- Signature mismatches across FFI (wrong types/order) — undefined behavior, possibly crashes with no diagnostic.
- Using Python blocks and then running bare `flintc file.fl` (JIT) — use `-o` AOT.
- Assuming the checkers protect FFI memory — they don't (stated plainly in Chapter 17's scope too).

**Practice**

1. Add `ffi_mul` to the helper; call it from Flint; predict then run.
2. Build the §26.2 object and a C caller; run and confirm `42`.
3. Change the Python to `py_eval("2 + 3 * 4")` — predict (14) then run AOT.
4. Spot the risk: pass a Flint heap string pointer to C and free it on both sides. Explain the double-free danger in one paragraph (English first, per Chapter 1).

**30-second recall**

1. Flint→C needs which two ingredients?
2. Reverse FFI entry requirement (main)?
3. Python blocks: which mode only, and why?