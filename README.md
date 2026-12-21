# Flint Programming Language

<p align="center">
  <a href="VERSION"><img src="https://img.shields.io/badge/version-0.0.23-informational.svg" alt="Version 0.0.23"></a>
  <img src="https://img.shields.io/badge/license-Apache--2.0-blue.svg" alt="License Apache-2.0">
  <img src="https://img.shields.io/badge/LLVM-18%2B-purple.svg" alt="LLVM 18 or newer">
</p>

<p align="center">
  <strong>A safe, small, fast compiled language for every device</strong>
</p>

<p align="center">
  Flint compiles to native binaries via LLVM — on the phone in your hand, a laptop,
  or a server. It pairs Rust-like ownership and borrow checking with generational
  runtime leases, Python-style ergonomics, immutable-by-default variables, and a
  standard library that links only what a program actually reaches.
</p>

> **Try it now:** work through the 8 runnable lessons in [`tutorial/`](tutorial/)
> (`01_hello.fl` … `08_wrap.fl`) — `bash tests/run_tutorial.sh ./flintc` checks your answers.

> **Status: experimental 0.0.23.** Flint is a solo-maintained, working compiler
> with a green gate suite on the Termux AArch64 device it is developed on.
> Every claim in this README carries the session that measured it, and anything
> not yet verified is marked as such — see [Status and honest gaps](#status-and-honest-gaps).
> Live counts live in [`STATE.md`](STATE.md) §2.2, not here.

## Table of Contents

- [About Flint](#about-flint)
  - [Why Flint exists](#why-flint-exists)
  - [Design principles](#design-principles)
- [Quick Start](#quick-start)
- [Flint in 60 seconds](#flint-in-60-seconds)
- [Features](#features)
- [Strings: escapes and interpolation](#strings-escapes-and-interpolation)
- [Packages](#packages)
- [Machine learning](#machine-learning)
- [Concurrency](#concurrency)
- [Standard library](#standard-library)
- [Reading input](#reading-input)
- [Tooling](#tooling)
- [Diagnostics](#diagnostics)
- [Architecture](#architecture)
- [Cross-target output (emit-only)](#cross-target-output-emit-only)
- [Benchmarks](#benchmarks)
- [Testing](#testing)
- [Repository layout](#repository-layout)
- [Documentation](#documentation)
- [Status and honest gaps](#status-and-honest-gaps)
- [Development](#development)
- [License](#license)

## About Flint

**Small binaries. Loud errors. No garbage collector.**

Flint is a systems language that compiles straight to native code via LLVM —
no interpreter, no GC pauses, no runtime tax. It takes Rust's suspicion of
dangerous code (ownership, borrow checking, checked bounds and overflow) and
backs it with a runtime net: generational leases that turn a stale handle
into a panic with a message, instead of a silent read of freed memory. There
is no `null` — absence is `Option`, and `unwrap` tells you why it failed.

Then it gets out of your way. Variables are immutable unless you say `mut`,
so mutation is always visible. Strings interpolate (`"hello {name}"`) and
carry their methods with them (`s.upper()`); structs, enums with exhaustive
`match`, closures, threads, channels, maps, and C FFI in both directions are
just the language, not plugins. One `flintc` binary compiles, JIT-runs,
links, tests, and reports artifact size — and hello-world lands at roughly
8 KB against `libc` alone, because the standard library links only what
your program actually reaches.

Flint also proves itself in public: its own lexer, parser, and emitter are
written in Flint and bootstrapped to a byte-identical fixed point. Tensors
with tape autograd, a DataFrame library benchmarked against pandas,
JSON/TOML/YAML parsers in C and in pure Flint, an LSP, and a formatter all
ship in-tree and are reachable from Flint — no extra toolchain to assemble.

Flint is for builders who want C-sized binaries without C's silent failures,
checked memory without Rust's ceremony, and Go-style simplicity without a
garbage collector. And honestly, it is exactly what it claims to be — no
more: not proven memory-safe (escaped closure boxes are not freed yet), not
faster than C, not a production ecosystem. The full rationale, non-goals,
and trade-offs are in [`docs/DESIGN-PHILOSOPHY.md`](docs/DESIGN-PHILOSOPHY.md).

| Question | Answer |
|---|---|
| What is it? | A compiled systems language: one `flintc` binary that JIT-runs, AOT-links, or emits LLVM IR / objects from `.fl` source. |
| Who is it for? | Developers who want native, small binaries with checked memory and Python-ish ergonomics; learners of compilers and runtimes. |
| Where does it run? | Termux AArch64 (primary), Linux x86_64 and ARM64 (CI), macOS Apple silicon (Tier 2), Windows MinGW (Tier 3, emit/cross-link) — see [`REQUIREMENTS.md`](REQUIREMENTS.md). |
| What does it produce? | Native executables (libc only), `.ll` IR text, `.o` objects, interface files, and cached module artifacts under `.flint/`. |
| How is it verified? | Gate suites in `tests/` (safety, diagnostics, differential, fuzz, sanitizers), session-dated benchmarks, and a docs-sync check — a claim needs a command in this tree behind it. |
| Status? | Experimental 0.0.23, solo-maintained. The CLI is stable where documented; honest gaps are listed below. |
| License? | Apache-2.0 — see [License](#license). |

### Why Flint exists

Flint is a small systems language for devices where C/C++ manual memory
management is too error-prone, Rust's borrow checker and compile times are too
expensive, and Go's garbage collector adds pauses and gives up control.

| | **Flint** | **C/C++** | **Rust** | **Go** |
|---|---|---|---|---|
| Memory errors | Ownership + borrows, generational leases, bounds/overflow traps by default | Manual; UB is silent by default | Ownership + lifetimes, statically proven in the safe subset | Garbage collected |
| Binaries | Native LLVM, hello-world ≈ 8 KB raw / 4 KB stripped, `libc` only | Native, small | Native, usually larger | Native + runtime, larger |
| Runtime | No GC, no interpreter; `--unsafe` opts out of checks | None | None | Tracing GC with pauses |
| Ergonomics | Immutable by default, interpolation, native string methods, maps | Verbose plumbing | Powerful, stricter learning curve | Simple, GC-paced |

- **vs C/C++**: bounds- and overflow-checks by default, generational leases
  (`--unsafe` opts out), C-sized binaries, no GC — and UB modelled as loud
  traps, not silent bugs.
- **vs Rust**: lexical borrow counting plus a runtime lease backstop instead
  of full `Send`/`Sync`/region inference — simpler diagnostics and faster
  compiles, without statically proving every path memory-safe. A pragmatic
  mid-ground, not a Rust clone.
- **vs Go**: native LLVM binaries with no GC pauses and lease-based control,
  rather than a tracing runtime.

The honest cost: integer loops run within a few percent of C on the recorded
workloads and slower on others — Flint does not claim to be faster than C
(see [Benchmarks](#benchmarks)). Safety checks are emitted by default and are
elided only where a closed-world analysis proves them redundant.

### Design principles

- **Loud failure over guessing.** One error per input, checked arithmetic,
  bounded input that reports EOF instead of returning a silent empty string.
- **Explicitness over convenience.** `mut`, `{identifier}`-only interpolation,
  explicit conversions — where a convenience would hide a decision, Flint
  makes the decision visible.
- **Small on purpose.** One compiler binary does the work, the standard
  library links only what you reach, and ML runs in-process — no toolchain
  zoo, no server-side build.
- **Claims need commands.** A feature is documented only after a command in
  this tree produced the result; measurements carry their date and device.
- **Deliberate non-goals.** No tracing GC, no exceptions (`Result`/`Option`,
  `try`, `?` instead), no async runtime, no macros, no C header emission —
  see [`docs/DESIGN-PHILOSOPHY.md`](docs/DESIGN-PHILOSOPHY.md).

## Quick Start

Requires LLVM 18+ (`llvm-config` on PATH), matching `clang`/`clang++`, Python 3,
`make`, and `bash`. Per-platform packages are in [`REQUIREMENTS.md`](REQUIREMENTS.md).

```bash
git clone https://github.com/mukesh-craft/Flint.git
cd Flint
```

Termux (the primary development device):

```bash
pkg update && pkg install clang llvm python make bash
```

Debian/Ubuntu:

```bash
sudo apt-get update && sudo apt-get install -y clang llvm python3 make
```

macOS (Apple silicon):

```bash
brew install llvm python make
export PATH="$(brew --prefix llvm)/bin:$PATH"
```

Build the compiler, then run the tutorial's first lesson:

```bash
bash build.sh
./flint run tutorial/01_hello.fl
```

```text
hello, flint!
42
15
```

`flint` is the high-level driver: `run` builds through the content-addressed
cache and executes the artifact (`.flint/bin/<name>` by default; `-- one two`
forwards program arguments), `build` stops after the link. `flintc` is the
lower-level interface: bare `flintc file.fl` JIT-runs in memory, `-o` compiles,
links, and runs, `--no-run` keeps the artifact, `.ll`/`.o` are emit-only.
`./flintc --help` lists every flag; `./flintc --version` prints `flintc 0.0.23`.

Commands in this README were executed against this tree on Termux AArch64
(2026-10-25); benchmark rows keep their own session dates. New here? Work
through `tutorial/01_hello.fl` … `tutorial/08_wrap.fl` first.

### Install a release (run Flint from any folder)

A release tarball is a self-contained prefix: `bin/flintc` and
`bin/flint`, the runtime objects in `lib/flint/`, and the stdlib
modules in `lib/flint/std/`. The compiler finds its runtime and
stdlib relative to its own real path — never relative to your working
directory — so once it is installed you write and run Flint programs
in any folder, exactly like other toolchains:

```bash
tar -xzf flint-0.0.23-macos-arm64.tar.gz
cd flint-0.0.23-macos-arm64
./install.sh            # installs to ~/.local/flint, links flintc/flint into ~/.local/bin
# (or skip installing:  export PATH="$PWD/bin:$PATH")
cd ~
mkdir play && cd play
printf 'fn main() {\n    print(40 + 2)\n}\n' > hello.fl
flint run hello.fl      # prints 42
```

`./install.sh [prefix]` does the same job from a source build tree
(after `bash build.sh`): it copies the built binaries, runtime
objects, and `std/` modules into the prefix. Setting `FLINT_HOME`
to a prefix also works for a `flintc` invoked from anywhere.

### Your first Flint program

Every program starts at `fn main`. Variables are immutable unless declared
`mut`, and the value of the last expression is the function's result:

```flint
fn main() -> i64 {
    print("hello, flint!")
    x = 41
    print(x + 1)
    mut y = 10
    y += 5
    print(y)
    0
}
```

That is `tutorial/01_hello.fl`; its `EXPECT` block pins the output above, and
`bash tests/run_tutorial.sh ./flintc` checks all 8 lessons.

## Flint in 60 seconds

One program touching most of the language — globals, structs, enums, loops,
maps, methods, `match`, lambdas, and error handling. This program was executed
verbatim (`rc=0`) on Termux AArch64 to verify this section:

```flint
# Top level holds globals, structs, enums, and functions ...
x = 5
mut y = 10

struct Pt { x: i64, y: i64 }
enum Opt { None, Some(i64) }

# ... everything that RUNS lives inside a function
# (top-level statements parse but do not execute yet — script mode is next)
fn main() -> i64 {
    # Mutable globals reassign (also works at top level as a declaration site)
    y = y + 1
    y += 1   # also -= *= /= %= (same overflow checks, less writing)

    # Logic: && / || / !  (or Python-style and / or / not)
    ok = x > 3 && y < 20
    done = not ok
    print(ok)

    # For loops: ranges, range(), collections
    for i in 0..3 { print(i) }
    for i in range(3) { print(i) }
    for i in range(2, 5) { print(i) }

    # While loop (break / continue work; continue keeps for-loop increments)
    mut i: i64 = 0
    while i < 10 {
        i = i + 1
    }

    # Maps: string keys, i64 values
    scores = map{"alice": 10, "bob": 20}
    print(scores.get("alice"))
    scores.set("carol", 30)
    print(scores.len())

    # Methods (zero-cost sugar over builtins)
    name = "flint"
    print(name.len())
    print(name.upper())
    print(name.startswith("fl"))

    # Struct values and if expressions
    p = Pt { x: 3, y: 4 }
    print(p.x + p.y)
    result = if x > 3 { 42 } else { 0 }
    print(result)

    # Value matching (must cover every variant)
    v = Opt.Some(40)
    r = match v {
        Opt.None => 0,
        Opt.Some(n) => n + 2,
    }
    print(r)

    # Lambdas (by-value captures) and closures as values stay direct calls
    dbl = |n| n + n
    base = 100
    addb = |n| n + base
    print(dbl(21))

    # Error handling: Result/Option, try/?, unwrap — or the err flag
    v2 = Opt.Some(5)
    print(try v2)
    code = err_occurred()

    # String + interpolation (UTF-8 bytes; str_length counts bytes,
    # \u00e9-style escapes supported, use str_codepoint_at for code points.
    # {{ and }} write literal braces)
    who = "world"
    greeting = "hello {who}!"
    print(greeting)

    # Arithmetic is C-like: % is the remainder (-7 % 3 == -1),
    # integer / and % by zero panic (use --unsafe to skip checks)
    print(-7 % 3)
    print(add(40, 2))
    0
}

# Function with return type (order does not matter)
fn add(a: i64, b: i64) -> i64 {
    a + b
}
```

Top-level statements parse but do not execute yet — everything that runs lives
inside a function (script mode is planned). Function order does not matter.

## Features

- **Compiled to native code** via LLVM IR — JIT run, AOT binary, or `.ll` text;
  default target is the host (Termux: `aarch64-unknown-linux-android24`)
- **Immutable by default** — variables are immutable unless declared with `mut`
- **Memory safety mechanisms** — ownership + borrow checker, generational
  Aegis leases, no null keyword, bounds traps, overflow panics (all loud).
  This covers the model the compiler implements, not a proof of memory
  safety; escaped closure boxes are not freed yet and C FFI / `--unsafe`
  sit outside the checked model (see [Status and honest gaps](#status-and-honest-gaps))
- **Small binaries** — hello-world AOT is **8,048 B raw / 4,160 B stripped**
  (re-measured 2026-10-25); `libc` only. `--print-size` attributes a freshly
  linked artifact
- **Faster builds** — parallel import scanning (`--parallel`) and a
  content-addressed module cache that skips unchanged modules
- **C FFI** — call any C function via `extern "C"` plus `--link` objects *and
  the reverse*: a Flint module with no `main` compiles to an object exporting
  unmangled functions, so C or Rust can link Flint and call it directly
  (gate: `tests/test_rust_ffi.sh`, both directions)
- **Python embedding** — `python { }` blocks and `py_eval()` work in AOT builds
  (`-o`); JIT mode cannot resolve Python symbols
- **Generics** — monomorphized, zero runtime cost (verified: `examples/generics.fl`)
- **Enums + pattern matching** — exhaustive, value-yielding `match`
- **Maps, methods, lambdas** — `map{"k": v}`, `s.upper()`, `|x| x + 1` closures
  with by-value captures, including closures that escape their defining frame
- **Threads + channels** — `thread_create(&fn, arg)` / `thread_join`,
  `chan_new/send/recv/free` (see [Concurrency](#concurrency))
- **Packages** — `flint.toml` next to your program, `import "name"`, auto-fetch
  on first build into `~/.cache/flint_pkgs`, `flint.lock` pins revisions, and
  `--offline` (a flag, not a subcommand) uses the cache only
- **DataFrame** — a pandas/Polars-style columnar library in pure Flint
  (`std/dataframe.fl`, `examples/dataframe.fl`), benchmarked against pandas
  in [`benchmarks/README.md`](benchmarks/README.md) (2026-12-12/13)
- **Developer tools** — `python3 flint-fmt`, `python3 flint-doc`, `flint-lsp`
  (Rust language server), editor support in `editors/`; always invoke the
  Python tools via `python3`, never directly

## Strings: escapes and interpolation

Flint strings are `"..."` with C-style escapes **and** `{identifier}`
interpolation. The two interact, which is worth stating plainly because it is
the single most common surprise:

```flint
name = "world"
print("hello {name}")                  # -> hello world
print("json: {{\"a\": 42}}")           # -> json: {"a": 42}
print("tab:\there hex:\x41 uni:\u00e9")  # escapes: \n \t \r \\ \" \xHH \uHHHH
```

Rules:

- `{{` and `}}` are the escapes for a **literal** brace. Anything else after a
  single `{` is treated as an interpolation of an identifier, so `{{1}}` (not
  `{1}`) is how you write the number 1 in braces — SQL, JSON and printf-style
  text all need this.
- Interpolation takes an **identifier**. `{name}` works; `{1}` and `{a + b}`
  are not interpolated expressions and fail loudly.
- A JSON document with quoted keys is written `{{"key": value}}`.

`tests/t_strings.fl` pins all of this, and `tests/run.sh` gates it.

### String methods

The common operations are native runtime calls, rewritten at parse time
(`s.upper()` is exactly `str_to_upper(s)`), so they work in JIT and AOT builds
with no Python detour. Multi-word names accept both spellings
(`startswith` / `starts_with`). Lengths and indices count **bytes**, not
Unicode code points; `upper`, `lower`, `capitalize`, and `title` map ASCII
bytes and leave multi-byte UTF-8 sequences unchanged.

| group | methods |
|---|---|
| length / emptiness | `len()`, `is_empty()` / `isempty()` |
| case | `upper()`, `lower()`, `capitalize()`, `title()` |
| whitespace | `trim()` / `strip()`, `lstrip()` / `ltrim()`, `rstrip()` / `rtrim()` |
| order | `reverse()` |
| indexing | `get(i)`, `charat(i)` / `char_at(i)` — the **byte value** (0–255); `codepointat(i)` — the UTF-8 code point, or -1 |
| search | `startswith(p)` / `starts_with(p)`, `endswith(s)` / `ends_with(s)`, `indexof(sub)` / `find(sub)`, `rfind(sub)` / `last_index_of(sub)`, `contains(sub)`, `count(sub)` |
| edit | `repeat(n)`, `replace(old, new)`, `substring(start, end)` / `slice(start, end)` |
| inspect / convert | `is_ascii()` / `isascii()`, `to_i64()` / `toi64()`, `to_f64()` / `tof64()`, `to_bool()` / `tobool()` |

`capitalize()` lowercases everything and uppercases the first byte;
`title()` does that per whitespace-separated word. `count("")` returns
`len + 1` (Python's convention), and the search methods return `-1` when
there is no match. The gate is `tests/test_string_methods.sh` (11 checks,
JIT + AOT).

### Bytes: the scoped i8 buffer

`bytes` is a checked buffer of bytes, distinct from `[i64]` even though both
use the runtime's `{ptr, i64}` slice. Allocate it with `bytes_alloc(n)`
(zero-initialised), index it with `b[i]` (reads zero-extend to 0–255), assign
with `b[i] = v` (stores the low 8 bits), and release it with `bytes_free(b)`:

```flint
fn main() -> i64 {
    b: bytes = bytes_alloc(4)
    b[0] = 300          # stores 44 (the low 8 bits)
    print(b[0])         # 44
    print(len(b))       # 4
    bytes_free(b)
    0
}
```

Reads and writes are bounds-checked by default; the check disappears only
under `--unsafe`, exactly as for `[i64]`. The checker rejects mixing the two
types (`E0290`), because an i64 GEP would read eight bytes per element.
`bytes` is not a generic array and does not support `for x in b`; use an
indexed loop. The gate is `tests/test_bytes.sh` (18 checks, JIT + AOT).

## Packages

A package is a `flint.toml` next to the directory you build. There are no
subcommands: dependency fetch is a build step, and `--offline` is a flag.

```toml
# flint.toml
[dependencies]
calc = "https://github.com/you/flint-calc"
```

```flint
import "calc"
```

```bash
./flintc main.fl                 # first build fetches "calc" into ~/.cache/flint_pkgs
./flintc --offline main.fl       # cache only; fail if the package is missing
```

`flint.lock` pins the resolved revisions. The registry gate is
`tests/test_registry.sh`.

## Machine learning

Tensors, a tape-based autograd, optimizers and layers, in f64 **or f32**.
All reachable from Flint. Verified by `bash tests/test_ai.sh ./flintc`.

### Tensors — `flt_*`

`flt_create` / `flt_create_1d` / `_2d` / `_3d` / `_4d` / `_5d` ·
`flt_zeros_like` `flt_clone` `flt_destroy` · `flt_size` `flt_ndim` `flt_shape`
`flt_get` `flt_set` `flt_fill` `flt_copy` `flt_set_all` `flt_get_at`
`flt_set_at` `flt_data` `flt_randn` `flt_uniform`.

```flint
a = flt_create_2d(2, 3)          # f64
b = flt_create_f32_2d(2, 3)       # f32: half the memory, ~2x the matmul
print(flt_bytes(a))              # 48
print(flt_bytes(b))              # 24
```

Elementwise `flt_neg exp log sqrt pow relu sigmoid tanh` ·
`flt_add_tt sub_tt mul_tt div_tt` · `flt_matmul` `flt_matmul_blas` ·
`flt_sum` `flt_mean` `flt_reshape` `flt_transpose` · in-place
`flt_relu_inplace` `flt_sigmoid_inplace` `flt_tanh_inplace`.

> `flt_matmul_blas` is the **deterministic reference** (portable loop, never
> BLAS). It is what the gate compares the live BLAS path against, and it returns
> the same answer with no floating-point variance. `flt_matmul` is the fast one.
> `blas_available()` and `blas_backend()` report which path is live; with
> OpenBLAS installed, both AOT and JIT use it.

### f32

`flt_to_f32` / `flt_to_f64` / `flt_is_f32` convert. A tensor is one of the two
widths; `flt_data` returns NULL for an f32 tensor so a `double*` cannot be
forced onto f32 storage (`flt_data_f32` is the f32 accessor).

Measured on the gate device, N=500: **f64 41.7 ms → f32 22.3 ms (1.86×)** at
half the footprint. f32 **computes in double and narrows on store**, so
`exp`/`tanh`/`sigmoid` keep double precision where it matters; mixed-width
ops promote to f64.

### Autograd — `ag_*`

`ag_init` `ag_cleanup` `ag_track_tensor` `ag_grad_id` `ag_grad_at`
`ag_grad_len` `ag_zero_grad` · `ag_matmul` `ag_add` `ag_sub` `ag_mul` `ag_sum`
`ag_mean` `ag_relu` `ag_sigmoid` `ag_tanh` `ag_exp` `ag_log` `ag_neg` ·
`ag_backward` `ag_seed` `ag_seed_scalar`.

```flint
ag_init()
x = flt_create_1d(3)
xid = ag_track_tensor(x)
a = ag_mul(x, x)
ag_seed_scalar(ag_grad_id(a), 1.0)
ag_backward(ag_grad_id(a))
print(ag_grad_at(xid, 0))    # 0 (d(x*x)/dx at 0)
```

> Two things to know. `ag_grad_id(a)` names the node the op recorded —
> re-tracking with `ag_track_tensor` allocates a *second* id and orphans the
> node, so `ag_backward` finds nothing. And a loss gradient that is not itself
> on the tape must be attached with `ag_seed`, or `ag_backward` begins at ones
> and trains a fabricated objective.

### Layers — `flint_nn.c`

`flt_conv2d` (NCHW, stride, padding, optional bias) · `flt_maxpool2d`
`flt_avgpool2d` `flt_global_avgpool` · `flt_batchnorm` `flt_layer_norm`
`flt_rms_norm` · `flt_softmax` `flt_dropout` `flt_l2_reg` `flt_flatten` ·
`flt_xavier_uniform` `flt_he_uniform`.

### Optimizers and loss

`adam_create` `_add_param` `_step` `_destroy` · `sgd_create` (with momentum)
`_add_param` `_step` `_destroy` · `mse_loss` `mse_loss_grad`.

### Verified models

- `tests/nn_two_layer.fl` — trains on `f(x) = 2x+1`; predicts exactly
  **3, 5, 7, 9** (checkable by hand, not just "the loss went down")
- `tests/xor_mlp.fl` — **XOR solved**, loss 0.148 → 1e-25
- `tests/gradcheck.c` — analytic gradients vs **central finite differences**
  (f64 and f32): what proves the tape is right, since a gradient can pass
  every type/shape check and still be numerically wrong

> Not present: model serialisation. Saving weights means writing the tensor
> yourself.

## Concurrency

The program below was executed verbatim (`42`, `42`, `rc=0`) on Termux AArch64:

```flint
fn worker(a: i64) -> i64 {
    print(a + 1)
    0
}

fn main() -> i64 {
    t = thread_create(&worker, 41)
    thread_join(t)
    ch = chan_new(4)
    chan_send(ch, 42)
    print(chan_recv(ch))
    chan_free(ch)
    0
}
```

Rules: values crossing threads are copied (i64) or passed by handle; join
threads before freeing what they touch. Not working today: `parallel for`
bodies (`undefined var '__pfor_0'`), `chan`-typed variable annotations, and
channel method-call syntax — use the plain `flint_chan_*` functions above.
Aegis leases stay memory-safe across threads (generational checks). Worker
functions that reach a mutable global, directly or through a helper, are
rejected at compile time. The thread entry ABI is a function pointer plus one
copied `i64`, so there is no closure-capture path; FFI callbacks and hand-built
native threads are outside the checker. Use channels for handoff.

## Standard library

18 `flint_*` runtime modules plus the core runtime (`runtime.c`) and the
Python bridge (`pyruntime.c`) — 20 C files, 13,331 lines of C in total
(recounted 2026-12-16 with `wc -l runtime/*.c`), all reachable from Flint as
`flint_*` builtins (except the Python bridge). Verified by
`bash tests/test_ai.sh ./flintc` (17/17) and the `stdlib` gate in
`tests/v1_gate_check.sh`.

### Pure-Flint modules — `std/`

Four modules written entirely in Flint (December 2026), sharing the C
parsers' value tree and rejection behaviour — bounded recursion (depth cap
512), and every malformed document fails loudly via panic, never a silent
partial tree:

```flint
import "std.dataframe"
import "std.json"
import "std.toml"
import "std.yaml"
```

- `std/dataframe.fl` — columnar DataFrame: CSV load with a two-stage fused
  parser, expression/mask filtering, groupby, joins, `value_counts`, stats,
  `write_csv` (see [`docs/DATAFRAME.md`](docs/DATAFRAME.md))
- `std/json.fl`, `std/toml.fl`, `std/yaml.fl` — pure-Flint counterparts of the
  C parsers below, same `FlintValue` tree; dates/times in TOML become strings
  preserved verbatim, matching the C parser's stance

### Maths and statistics — `flint_math.c`

`sin cos tan asin acos atan atan2 sinh cosh tanh sqrt exp log log10 pow`
`cbrt expm1 log1p log2 hypot copysign` · `fmod trunc signum ldexp frexp`
`ulp nextafter` · `isfinite isinf isnan isclose` · `erf erfc gamma lgamma` ·
constants `pi e tau inf nan`.

```flint
print(factorial(10))      # 3628800
print(gcd_i64(12, 18))     # 6
print(degrees(pi()))  # 180
print(gamma(5.0))         # 24
```

Descriptive statistics take a `vec` of i64 and return a scalar:
`mean median min max mode percentile` · `variance pvariance stdev pstdev`
`geometric_mean harmonic_mean skewness kurtosis covariance correlation`
`linear_regression`. `flint_accum_*` is a Welford streaming accumulator for
statistics that arrive one value at a time.

### Formatting — `flint_fmt.c`

`flint_format` is printf-style: flags `- + space 0`, width, precision, `*`,
and `%d %i %u %f %F %e %E %g %G %s %c %p %%`.

```flint
r = formatd2("n=%d x=%.2f", 3.5, 42)
print(r)   # n=42 x=3.50
str_free(r)
```

> **Note:** a variadic LLVM call needs `isVarArg` plus every call site lowered
> to the platform's variadic ABI, which the compiler does not do. Rather than
> register a fixed `(char*)` signature and read garbage arguments, the
> compiler exposes fixed-arity shims (`format1..4`, `formatd1..4`,
> `formats1..3`) whose signatures the verifier checks.

### Collections — `flint_coll.c` and `runtime.c`

Existing: `vec` (dynamic array), `sb` (string builder), `map`, `chan`.

Added: `sort_i64` / `sort_desc_i64` (quicksort with median-of-three,
depth-limited, heapsort fallback) · `flint_sort_i64_stable` (merge sort) ·
`bsearch_i64` · `flint_set_*` (open-addressed hash set) ·
`flint_heap_*` (binary min-heap / priority queue) · `flint_deque_*` (ring
buffer, O(1) both ends).

### Synchronisation and randomness — `flint_util.c`

`flint_mutex_*` (plain and recursive) · `flint_cond_*` · `flint_rwlock_*` ·
`flint_atomic_*` (get/set/add/sub/CAS on a heap cell, so a counter cannot be
copied by value and lose the lock) · `flint_rng_*` (xoshiro256\*\*, seeded from
`/dev/urandom`).

> `rand_f64` is a plain LCG: fine for jitter, **wrong for keys, tokens and
> nonces**. `rng_below` rejection-samples, because `u64 % n` biases toward
> low values.

### Command-line parsing — `flint_util.c`

`cli_new` / `_flag` / `_opt` / `_parse` / `_get_str` / `_get_i64` / `_has` /
`_positional` / `_usage`. Supports `--name=v` and `--name v`, bundled short
flags, and `--`. An **unknown option is an error**, not a silent default — a
typo must not become a default.

```flint
cli: ptr = cli_new("prog")
cli_flag(cli, "verbose", 118, 0)     # 'v'
cli_opt(cli, "output", 111, 0)       # 'o'
cli_parse(cli, arg_count(), get_argv())
print(cli_get_str(cli, "output"))
```

### Config formats — `flint_value.c`, `flint_toml.c`, `flint_yaml.c`

One dynamic-value model (`flint_value_*`) shared by every format, so TOML and
JSON are walked with the same code: `value_obj_get`, `value_path`
(`"server.http.port"`), typed accessors that return a default on a type
mismatch rather than coercing, `value_encode`, `value_clone`, `value_free`.

`toml_parse` — TOML v1.0.0: tables, arrays of tables, dotted keys, inline
tables, all integer/float forms, multi-line strings, and the four date/time
forms normalised to RFC 3339. `yaml_parse` — block/flow mappings and
sequences, `|`/`>` block scalars with chomping, comments, document marker;
tags, directives, anchors and merge keys are **rejected with a line and
column**, never silently mis-parsed.

> Keys written after a `[[table]]` header belong to that table until the next
> header. That is TOML's rule, and it surprises people.

## Reading input

`input` is the language's line-input primitive — the `input()`/`scanf` slot,
but bounded and explicit about failure:

```flint
fn main() -> i64 {
    name = input("Name: ")
    if input_status() != 0 {
        print("could not read a line")
        return 1
    }
    print("hello {name}")
    str_free(name)

    n = input_i64("How many: ")
    if input_status() != 0 {
        print("that was not a whole number")
        return 2
    }
    print(n * 2)

    x = input_f64("Scale: ")
    if input_status() != 0 {
        print("that was not a number")
        return 3
    }
    println_f64(x)
    0
}
```

Verified transcript (`printf 'Alice\n21\n0.5\n' | ./readme_input`, Termux):

```
Name: hello Alice
How many: 42
Scale: 0.5
```

The contract:

| call | result |
|---|---|
| `input(prompt)` | one line as a heap `str`; the caller owns it (`str_free`) |
| `input_i64(prompt)` | whole line parsed as `i64`; `0` on any error |
| `input_f64(prompt)` | whole line parsed as `f64`; `0.0` on any error |
| `input_status()` | status of the most recent input call |

Status codes: `0` ok · `1` EOF before any byte · `2` line longer than 1 MiB
(the first 1 MiB is returned, the rest is drained) · `3` read error · `4` out
of memory · `5` not a number / trailing junk · `6` number out of range ·
`7` embedded NUL bytes were skipped (Flint strings are NUL-terminated).

Safety properties, all covered by `tests/test_input.sh` (8/8): one call
consumes exactly one line; the buffer is capped at 1 MiB; over-long lines are
drained, not left in the stream; CRLF is stripped; EOF is a status, not a
silent empty string; numeric helpers require the whole line to parse
(`"12abc"` is an error, never a partial `12`).

## Tooling

`./flintc --help` lists every flag; `./flintc --version` prints the version.
`./flint` is the high-level driver with two verbs (`run`, `build`); `flintc`
itself has no subcommand verbs — its interface is flags plus standalone
Python scripts:

```bash
./flint run main.fl                   # build if needed, then run
./flint build main.fl                 # build only (.flint/bin/main)
./flint run main.fl -- one two        # forward program arguments
./flint build main.fl -o myapp        # explicit artifact path
./flint --help                        # driver usage; --version too
./flintc --help                       # every flintc flag, grouped
./flintc --version                    # flintc 0.0.23
./flintc main.fl -o myapp            # native binary (AOT); builds and runs
./flintc main.fl -o myapp --no-run   # native binary (AOT); build only
./flintc main.fl out.ll              # LLVM IR text (by output extension)
./flintc main.fl out.o               # object file (by output extension)
./flintc --test main.fl              # run every test_ function, prints a summary
./flintc --opt-level 0 main.fl       # 0|1|2|3, default 2
./flintc --fast main.fl              # accepted anywhere; currently a no-op tier flag
./flintc --unsafe main.fl            # skip overflow/bounds checks (--safe is default)
./flintc --backend llvm main.fl      # llvm (default) or qbe (experimental, slower)
./flintc --parallel 4 main.fl        # parallel import scanning
./flintc --lib-path DIR main.fl      # extra library search path
./flintc --link "ffi_helper.o" main.fl  # extra linker objects/flags
./flintc --offline main.fl           # registry: cache only, fail if missing
./flintc --check-bce main.fl         # diagnostic: safety checks emitted
                                     # vs surviving O2 (changes nothing)
./flintc --emit-interface a.fl b.flint.bc  # declarations only
./flintc --emit-signatures a.fl b.sig      # resolved fn signatures (query
                                     # mode; feeds the self-host emitter)
./flintc --use-interface b.flint.bc main.fl -o app  # build against them
./flintc --target x86_64-pc-linux-gnu main.fl -o main.x86.ll
                                     # cross-target emit (.ll text or .o
                                     # object; JIT execution stays host-only)
./flintc --debug main.fl -o prog     # DWARF line tables in the artifact
                                     # (llvm-dwarfdump/lldb); `--debug` needs
                                     # -o, bare run refuses (JIT can't carry
                                     # debug metadata)
./flintc --dump-tokens main.fl       # stable token dump (matches stage1)
python3 flint-fmt main.fl [--check]  # format (--check fails if unformatted)
python3 flint-doc main.fl            # docs to stdout
lsp/target/release/flint-lsp         # Rust language server (stdio):
                                     # diagnostics, completion, hover,
                                     # definition, references, outline,
                                     # signature help, formatting, rename,
                                     # workspace symbols, inlay hints,
                                     # document highlight, folding, run lens
./flintc_prof main.fl -o app         # profiled build, writes profile_report.json
python3 tools/flamegraph.py profile_report.json flame.svg  # tree SVG view
python3 tools/flamegraph.py profile_report.json --folded   # folded stacks
python3 tools/flint_highlight.py main.fl  # ANSI syntax highlighter (Termux)
bash tools/install_termux_syntax.sh       # native nano highlighting in Termux
```

Known tooling gaps (do not rely on these):

- `flintc run/build/test/fmt/doc/lsp/fetch/new/api` subcommands do not exist —
  `flint run`/`build` plus the separate `flint-fmt`, `flint-doc`, `flint-lsp`
  tools are the whole surface (package fetch is built into `flintc`).
- `--cgu`, `--no-strip`, `--emit-obj`, `--emit-header`, `--emit-llvm` are not
  flags: the **output extension** picks the artifact (`.ll`, `.o`, executable).
- `flint-lsp` covers diagnostics, completion, hover, definition, references,
  outline, signature help, formatting (via `flint-fmt`), workspace symbols,
  document highlight, folding, parameter inlay hints, and top-level rename
  (locals are refused). Still absent: semantic tokens, type inlay hints,
  call hierarchy, and a debug adapter — Run is compile+execute, not debug.
  Editors: `editors/vscode/`, `editors/vim/`,
  `editors/neovim/`, Termux nano via `bash tools/install_termux_syntax.sh`
  (see `editors/README.md`).

## Diagnostics

`flintc --api` prints the machine-readable manifest (every builtin with
its signature, plus every CLI flag) as JSON to stdout — the reference
agents should consult instead of guessing names. There is no `llms.txt`.
The diagnostic catalogs are the reference for what the compiler will reject:

- [`docs/errors-cpp.md`](docs/errors-cpp.md) — the C++ `flintc` you run:
  **171 fixed-pattern diagnostics over 177 stable codes**. Eight codes
  (E0137–E0144) build their message at runtime and appear as
  `<variable message>` in the code table; retired codes are not reused.
  The two warning codes (`W0001`, `W0002`) share the catalogue and the
  renderer but never fail a build (except under `--strict-agent`, where
  they are errors).
- [`docs/errors.md`](docs/errors.md) — the self-hosted emitter:
  **171 messages**.
- [`docs/error-codes.csv`](docs/error-codes.csv) and
  [`docs/error-codes-pipeline.csv`](docs/error-codes-pipeline.csv) — the
  machine-readable code → message tables.

`tests/test_errors_cpp.sh`, `tests/test_errors.sh`, and
`tests/test_diagnostic_codes.sh` keep the catalogs and the code tables in
sync. The tutorial is the language tour; it is not a diagnostics reference.

### Warnings: unused variables

A local binding that is never **read** is reported like Rust's
`unused_variables` lint. A write is not a use, so `mut x = 0; x = 1` reports
`W0002` ("assigned but never read"), while a binding that is never touched at
all reports `W0001` ("unused variable"). Parameters, match bindings, and
destructured names are included; top-level globals are not (another imported
file may use them).

```flint
fn main() -> i64 {
    x = 1          # warning[W0001]: unused variable 'x'
    _scratch = 2   # silent: the underscore opts out
    0
}
```

Warnings never change the exit status, and they are printed for cached builds
too (the cache stores artifacts, not diagnostics). Silence them with
`--no-warn-unused` or `-Wno-unused`. The gate is
`tests/test_unused_warnings.sh` (20 checks).

## Architecture

```text
.fl source
  → lex / parse            C++ flintc (src/main.cpp)  ·  stage1/lexer.fl, stage2/parser.fl
  → type check (Phase 2A)  E0290–E0294 diagnostics before codegen · --type-audit
  → safety checkers        borrow checker · Aegis leases · thread/global rules
  → LLVM IR                monomorphized generics · bounded-range check elision
  → artifact               ORC JIT run · AOT link (flint) · .ll (IR) · .o (object)
  → native binary          libc only; --gc-sections keeps only what is reached
```

| Piece | Where | Notes |
|---|---|---|
| Compiler front-end + codegen | `src/main.cpp` (23,199 lines, recounted 2026-12-16), `src/flint_os.cpp` | Lexer, parser, diagnostics, safety checkers, LLVM emission |
| High-level driver | `src/flint_cli.cpp` → `./flint` | `run` / `build` verbs over the content-addressed cache |
| Runtime | `runtime/*.c` (20 C files) | Core, Aegis, channels, tensors/autograd, math, fmt, collections, net, crypto, TOML/YAML/JSON values, Python bridge |
| Pure-Flint stdlib | `std/*.fl` | DataFrame, JSON, TOML, YAML — imported as `std.<name>` |
| Self-hosted pipeline | `stage1/lexer.fl` (958 lines), `stage2/parser.fl` (8,211), `stage3/emitter.fl` (12,025), `driver/flintc.fl` | Bootstrapped by `flintc`; fixed point byte-identical; differential gate measures drift (see [`COMPATIBILITY.md`](COMPATIBILITY.md) D5) |
| Proof-of-concept app | `prism/` | A terminal browser written in Flint (`prism/README.md`); built by `flintc` itself |
| Language server | `lsp/` (Rust) | Diagnostics, completion, hover, definition, references, outline |

Modules are cached by content hash under `.flint/` (unchanged modules are not
recompiled), interfaces (`--emit-interface` / `--use-interface`) let separate
compilations agree, and `--emit-signatures` feeds resolved signatures to the
self-hosted emitter. The authority is always the C++ `flintc`; the pipeline
may never be more permissive than it.

## Cross-target output (emit-only)

`--target <triple>` exists and writes `.ll` text or `.o` for that triple. A
real WASM object was verified on 2026-10-25:

```bash
./flintc --target x86_64-pc-linux-gnu examples/hello.fl -o hello.x86.ll
./flintc --target wasm32-unknown-wasi examples/hello.fl -o hello.wasm.o
file hello.wasm.o     # WebAssembly (wasm) binary version 0x1 (MVP module)
```

What does **not** exist: cross-target linking or execution (asking for an
executable target fails in the host linker), a WASI sysroot/runner on the
device, and `--emit-header` (a C compiler cannot consume Flint prototypes
today). `--target` without `-o` refuses. These are tracked future work
([`docs/tiers.md`](docs/tiers.md)), not current features.

## Benchmarks

The suite has two harnesses: `tools/bench_compare.sh` for runtime against C,
C++, Rust, and Python, and `tools/bench_tooling.sh` for binary size, cold
build time, and startup. The method, device, and reproduction commands are in
[`benchmarks/README.md`](benchmarks/README.md) — including the December 2026
DataFrame-vs-pandas measurements (2026-12-12/13: Flint faster on filter,
groupby, `value_counts`, `write_csv`; slower on CSV load — thermals noted).

```bash
bash tools/bench_compare.sh sum_array primes pi strrev
bash tools/bench_tooling.sh
./flintc benchmarks/matmul.fl -o matmul   # builds, runs, keeps ./matmul
```

Historical snapshots are labeled with their session — numbers move with device
thermal state, so compare same-session medians, not a number from one month
with a number from another. The large table below is a 2026-09-12 JIT snapshot
(in-program timers; `clang -O2` for the C/C++ columns), with AOT medians of 3
runs on Termux AArch64 recorded 2026-11-01 where noted per row.

### Runtime — large workloads

| Benchmark | Flint default | Flint `--unsafe` | C | C++ | Python |
|-----------|---------------|------------------|---|-----|--------|
| sum_array 10M | 12.3 ms | n/m | 9.2 ms | 8.8 ms | 170 ms |
| pi 100M iters | 717 ms | n/m | 727 ms | 734 ms | 83.2 s |
| primes 10M | 462 ms | n/m | 195 ms | 195 ms | 1,898 ms |
| fib(45) | 7,766 ms | n/m | 8,549 ms | 8,550 ms | skipped |
| strrev (100K builder) | 4.4 ms | n/m | 6.0 ms | 31.5 ms | 408 ms |
| matmul 500² (10 iters, AOT) | 42.6 ms | n/m | 428.4 ms (naive) | n/m | 42.7 ms (numpy 2.4.4) |

Session notes behind the headline rows (full text in
[`benchmarks/README.md`](benchmarks/README.md)):

- **fib(45), 2026-10-26**: a closed-world bounded-range analysis proves the
  `fib(n-1) + fib(n-2)` overflow check safe and stops emitting it; same-session
  AOT: Flint **8.60–9.17 s** vs `clang -O2` **8.54–8.76 s**. Only whole-program
  executables get the facts; `.ll`, `.o`, interface, `--link`, `--target`, and
  `--check-bce` keep every check.
- **sum_array, 2026-10-26**: with a TargetMachine for the module's triple, the
  loop vectorizer fires — `--unsafe` **7.49–7.88 ms** vs `clang -O2`
  **7.60–7.91 ms** (C parity). The default build (**11.0–11.1 ms**) still emits
  its accumulator check, and a checked reduction cannot be reassociated or
  vectorized. `tests/test_vectorize.sh` pins this.
- **primes element size, 2026-10-27**: `[i64]` is 8-byte elements (80 MB sieve);
  the `bytes` type is 1-byte (10 MB, same as the C/C++/Rust mirrors). Same-session
  AOT medians: Flint `bytes` **185.8 ms** vs C **195.5 ms** — the gap is closed
  by the new type, not by dropping checks. Generic element-size arrays (M7)
  remain future work. Controls are in `benchmarks/controls/`.
- **matmul, 2026-10-10**: Flint (OpenBLAS) ≈ numpy within noise (both
  OpenBLAS-backed; checksums agree), ~10× the naive C triple loop.
- **strrev, 2026-09-24**: re-measured stable (checksum 5044012). Workloads
  differ by column (Flint builds + checksums a 100K digit-string while the
  mirrors reverse 10M chars), so cross-column ratios on this row are rough.
  A spot-check that day did **not** reproduce `sum_array` (~90 ms vs 19.3 ms,
  JIT and AOT agreeing with each other — thermal variance, not presented as a
  new number).

`--unsafe` column: not re-measured in those sessions; it skips overflow and
bounds checks.

### Binary size

Measured 2026-10-25 with `./flintc examples/hello.fl -o hello`:

| Artifact | Size |
|---|---:|
| raw executable | **8,048 B** |
| stripped | **4,160 B** |
| `.text` | 320 B |
| `.bss` reserved | 24 B |
| dynamic dependencies | `libc.so` only |

The 141 KB / 111 KB figure from 2026-09-24 predates the `-Wl,--gc-sections`
link fix (`STATE.md` §6.1) and is history, not the current size.
`tools/bench_tooling.sh` reproduces the current number.

### Compile speed — large files (2026-10-25 snapshot)

Cache-miss builds on an idle Termux AArch64 (unique comment per copy, median
of 3); `clang` rows are single runs on the same device. Input sizes are that
session's tree.

| Compiler | Input (size) | Time | Throughput |
|---|---|---:|---:|
| `clang++ -O2 -c` | `src/main.cpp` (787,276 B, 16,225 lines) | 79,700 ms | 9.6 KB/s, 204 lines/s |
| `clang++ -O0 -emit-llvm` | `src/main.cpp` (same) | 32,373 ms | 23.7 KB/s, 501 lines/s |
| `clang -O2 -c` | `runtime/runtime.c` (48,525 B, 1,454 lines) | 1,447 ms | 32.7 KB/s, 1,005 lines/s |
| `flintc` default | `stage2/parser.fl` (135,513 B, 4,379 lines) | 896 ms | 147.7 KB/s, 4,887 lines/s |
| `flintc` default | `stage1/lexer.fl` (71,594 B, 904 lines) | 328 ms | 213.2 KB/s, 2,756 lines/s |

Caveats, plainly: different input languages (headers are C++'s real cost);
`flintc` rows stop at `.ll` text while `clang -c` emits full objects; a cache
hit is not a compile and is not a row; devices throttle across sessions. The
one same-session fact is wall time — Flint compiles its own parser in 896 ms —
which is why the bootstrap stays practical even on modest hardware, not
a claim of being 36× faster than C++.

**Slipstream trade-off:** `--fast` is currently accepted as a no-op tier flag,
so no `--fast` row is listed as a current measurement. Historically (pre-no-op)
it compiled faster (2.2× at 48 KB → ~4.5× at 112 KB) but emitted larger,
less-optimized code (`parser.fl` IR 828 KB vs 628 KB; `sum_array` 42.5 ms vs
19.3 ms).

## Testing

Deterministic counts below are the ones `tools/docs_check.sh` verifies
(`failures=0` when this README is in sync; recounted 2026-12-16). Live gate
counts — the full per-gate table — are in [`STATE.md`](STATE.md) §2.2.

| Suite | Contents | Run |
|---|---|---|
| Smoke tests | 5 `.fl` files (`t_hello`, `t_arith`, `t_flow`, `t_funcs`, `t_types`) · 120 lines | `bash tests/run.sh ./flintc` |
| Runners | `run.sh` (116) + `run_tutorial.sh` (21) + `test_registry.sh` (43) = 180 lines | `bash tests/test_registry.sh ./flintc` |
| Tutorial | 8 lessons (`01_hello`–`08_wrap`), each with `EXPECT` checks · 211 lines, 8/8 on the gate device | `bash tests/run_tutorial.sh ./flintc` |
| Benchmark workloads | 6 shootout `.fl` + 13 `test_*` probes · 233 lines; iterative-fib set 122 lines; C/C++/Python mirrors 628 lines | `bash tools/bench_compare.sh` |
| Safety gates | AEGIS static (63/63) · borrow/move (37/37) · ASan/UBSan sweep (10/10) · release gate · security audit | `bash tests/test_aegis.sh ./flintc` et al. — see `AGENTS.md` |
| Diagnostics | C++ catalog 171 fixed-pattern over 177 codes (incl. `W0001`/`W0002`) + emitter catalog 171 messages | `bash tests/test_errors_cpp.sh` · `bash tests/test_errors.sh` |
| Language features | Strings (11 string-method checks), bytes (18), bounded input (8/8), unused warnings (20), AI stack (17/17), HTTPS, Rust stdlib + FFI both directions | `bash tests/test_bytes.sh ./flintc` et al. |
| Self-host pipeline | Stage-1 lexer differential · stage-2 parse/fixpoint · stage-3 emitter goldens · C++↔pipeline differential · driver gate | `bash tests/test_differential.sh ./flintc` et al. |
| Tooling | LSP (35 unit tests + 59 protocol checks) · VS Code extension check · formatter gate · highlight gates | `bash tests/test_lsp.sh ./flintc` |
| Agent tasks | 13 `agent-bench` tasks · 524 lines total | `bash agent-bench/check.sh ./flintc` |

Sweep every example (exit code is `main`'s return value, so nonzero is
*expected* for demos that prove loud failure — `aegis_*` panics,
`borrow_error` compile error, `overflow` panic, `unwrap_panic`, and the
`try_demo`/`unwrap_demo`/`ffi_printf` demos that return a value):

```bash
for f in examples/*.fl; do echo "=== $f ===" && timeout 30 ./flintc "$f" 2>&1 | head -5; done

# FFI demo needs its helper object; Python demo needs an AOT build:
./flintc examples/ffi_demo.fl --link "ffi_helper.o"
./flintc examples/python_demo.fl -o pydemo   # builds, runs, keeps ./pydemo
```

Note: `examples/enums.fl` currently aborts the compiler (match block arms —
see Status), and `python_demo` needs AOT (`-o`): JIT cannot link Python
symbols.

## Repository layout

| Path | Contents |
|---|---|
| `src/` | The compiler: `main.cpp` front-end/codegen/checkers, `flint_os.*` OS layer, `flint_cli.cpp` driver |
| `runtime/` | C runtime — core, Aegis leases, channels, tensors/autograd/NN, math, net, crypto, config parsers, Python bridge; `rust/` holds the `no_std` Rust stdlib modules |
| `std/` | Pure-Flint modules: `dataframe.fl`, `json.fl`, `toml.fl`, `yaml.fl` |
| `stage1/`–`stage3/`, `driver/` | The self-hosted pipeline: Flint lexer, parser, emitter, and `flintc.fl` driver |
| `prism/` | Prism, a terminal browser written in Flint — proof the language builds real programs |
| `lsp/` | Rust language server (`flint-lsp`, stdio) |
| `examples/` | 43 example programs (`hello.fl` is the place to start) |
| `tutorial/` | 8 runnable lessons with `EXPECT` checks |
| `tests/` | 135 entries — gate suites, fixtures, fuzz corpus, differential tests |
| `benchmarks/` | Shootout workloads + C/C++/Rust/Python mirrors, controls, and the harness |
| `tools/` | Bench harnesses, formatter/docs helpers, SBOM, highlight script, docs-sync check |
| `editors/` | VS Code extension, Vim/Neovim syntax + LSP setup, nano syntax for Termux |
| `docs/` | Safety guarantees, error catalogs, design philosophy, roadmaps, tiers |
| `agent-bench/` | 13 agent-coding tasks with references, expected outputs, and a two-mode checker |
| `fuzz/`, `bench/` | Fuzz corpus/driver; compile-time benchmark and perf gate |

## Documentation

- **[book/README.md](book/README.md)** — *Programming in Flint*: learn the language from zero (28 chapters + appendices, PDF in `book/flint-book.pdf`)
- **[STATE.md](STATE.md)** — the live state, the queue, the gates, the traps
- **[docs/INDEX.md](docs/INDEX.md)** — which document owns which fact
- **[docs/DESIGN-PHILOSOPHY.md](docs/DESIGN-PHILOSOPHY.md)** — the why, the non-goals, the trade-offs
- **[REQUIREMENTS.md](REQUIREMENTS.md)** — setup and build requirements
- **[ROADMAP.md](ROADMAP.md)** — the historical phase log (not the live queue)
- **[docs/LANGUAGE-ROADMAP.md](docs/LANGUAGE-ROADMAP.md)** — research assessment and forward phases
- **[docs/SAFETY-GUARANTEES.md](docs/SAFETY-GUARANTEES.md)** — per-guarantee matrix and residual risks
- **[COMPATIBILITY.md](COMPATIBILITY.md)** — C++ compiler vs self-hosted pipeline (D5)
- **[benchmarks/README.md](benchmarks/README.md)** — device, method, and reproduction commands
- **[CREDITS.md](CREDITS.md)** — maintainer, AI-assistance disclosure, third-party components
- **[memory.md](memory.md)** — the project ledger for agent-assisted development

## Status and honest gaps

Tree as of the December 2026 checkpoint merge; per-claim evidence sessions are
dated in the sections above. The live gate table is [`STATE.md`](STATE.md) §2.2.

- **Working end to end** — compile, JIT, LLVM IR, interfaces, cache, generics,
  traits, closures, enums + `match`, `bytes`, native string methods, unused-
  variable warnings, C FFI, Python embedding, LSP, formatter, stdlib/AI stack.
  Phase 2A type checking rejects provable type errors (`E0290`–`E0294`);
  `--type-audit` reports 0 violations / 0 drift. Bounded line input is gated
  by `tests/test_input.sh` (8/8).
- **Self-hosted** — lexer/parser/emitter are Flint programs (`stage1-3/*.fl`);
  `flintc` bootstraps them to a byte-identical fixed point, the pipeline
  compiles generics and traits, consumes the C++ compiler's resolved
  signatures (`--emit-signatures`), and implements explicit `::<T>` calls.
  Closures that escape (returned, stored in a global, or retained by a callee)
  get a heap-promoted environment box; frame-local closures allocate nothing.
- **New in December 2026** — a pure-Flint DataFrame library (`std/dataframe.fl`)
  with pandas-compared benchmarks, pure-Flint JSON/TOML/YAML parsers in `std/`,
  lambda-as-a-value, and compound index-assign (FF-5/FF-6 checkpoint).
- **Honest gaps** — escaped closure boxes are allocated with `malloc` and are
  **not freed** (no closure destructor yet); `[T]` containers (M7) are deferred
  by decision; `--target` emits cross-target `.ll`/`.o` but cannot link or run
  a cross-target executable; Windows and macOS are not executed from the gate
  device; and the self-host pipeline is **not** at feature parity with the
  authoritative C++ compiler (one function-table entry per method name —
  two trait impls of the same name cannot coexist — and lambda-as-a-value
  parsing is partial). `examples/enums.fl` currently aborts the compiler
  (match block arms). The full compatibility table is
  [`COMPATIBILITY.md`](COMPATIBILITY.md) D5.

## Development

```bash
bash build.sh                                        # compiler + driver + runtime
bash tools/docs_check.sh .                           # README counts vs tree (docs-sync gate)
bash tests/run.sh ./flintc                           # smoke tests
bash tests/run_tutorial.sh ./flintc                  # 8 tutorial lessons
bash tests/test_aegis.sh ./flintc                    # AEGIS static gate (63/63)
bash tests/test_borrowck.sh ./flintc                 # borrow/move gate (37/37)
bash tests/test_sanitizers.sh ./flintc               # ASan/UBSan sweep (10/10)
bash tests/test_security_audit.sh ./flintc           # borrowck + Aegis + runtime + gate
bash tools/bench_compare.sh sum_array primes pi strrev
```

`AGENTS.md` is the agent/maintainer quickstart: exact gate commands, directory
ownership, and the rule that no claim ships without a command behind it.
Issues and pull requests are welcome — if you find a claim in this README that
no command in the tree reproduces, please open an issue with the file and the
claim. A star helps others discover the project.

## Learn

```bash
bash tests/run_tutorial.sh ./flintc  # 8 runnable lessons in tutorial/ (8/8 on the gate device)
bash agent-bench/check.sh ./flintc    # 13 tasks; add solution.fl per task first
                                      # (checker SKIPs tasks without one)
bash agent-bench/check.sh --reference ./flintc  # harness self-check: every reference must PASS
```

## Project provenance and AI assistance

Flint is maintained by **Mukesh** as a solo project; the repository history
starts on 2026-07-02. AI coding assistants, including **OpenCode**, are used
for implementation drafts, test scaffolding, and documentation drafts. The
architecture, the phase order, release decisions, and the final review are the
maintainer's, recorded in [`STATE.md`](STATE.md),
[`docs/LANGUAGE-ROADMAP.md`](docs/LANGUAGE-ROADMAP.md), and
[`memory.md`](memory.md). The full disclosure is in [`CREDITS.md`](CREDITS.md).

The project treats a documentation claim like a test: if no command in this
tree produces the result, the claim is wrong — counts are checked by
`tools/docs_check.sh` and the catalog gates, and every benchmark row carries
its session date.

## License

Apache License 2.0 — see [LICENSE](LICENSE). Flint links or embeds LLVM/Clang,
the Rust standard library and the crates in `runtime/rust/`, OpenBLAS
(optional), libcurl and sqlite3 (only when a program reaches them), and Python
(only for `python { }` / `py_eval`); their licenses remain their own.

## Author

**Mukesh** — [GitHub](https://github.com/mukesh-craft)

---

<div align="center"><sub>A safe, small, fast compiled language for every device · Apache-2.0 · created by mukesh-craft</sub></div>