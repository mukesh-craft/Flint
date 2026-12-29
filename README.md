# Flint

<p align="center">
  <a href="VERSION"><img src="https://img.shields.io/badge/version-0.0.23-informational.svg" alt="Version 0.0.23"></a>
  <img src="https://img.shields.io/badge/license-Apache--2.0-blue.svg" alt="License Apache-2.0">
  <img src="https://img.shields.io/badge/LLVM-18%2B-purple.svg" alt="LLVM 18 or newer">
</p>

<p align="center"><strong>A small, compiled language that fails loudly instead of lying to you.</strong></p>

I am Mukesh. I build Flint on a phone — Termux, AArch64, no workstation, no
build server humming in another room. That constraint shaped every decision in
this repository, and honestly, it is the reason Flint exists at all.

I got tired of the usual bargain. In C, a small mistake does not stop your
program. It smiles, keeps going, and corrupts something three functions away,
so you spend your evening hunting a bug that was never loud enough to be
found. In Rust the checks are real, but the ceremony follows you everywhere.
In Go everything feels easy until the garbage collector pauses in the middle
of the work you actually care about.

So I wanted three unfashionable things at once: a binary small enough to feel
personal, errors that stop the program *at the mistake*, and a language calm
enough that I do not have to fight it for every line. Flint is my attempt at
that bargain. It compiles to native code through LLVM, checks bounds and
overflow by default, has strings that interpolate, and links only the parts
of the standard library your program actually reaches. A hello-world comes
out around 8 KB. No garbage collector. No interpreter waiting underneath.

It is experimental — version 0.0.23, one maintainer, no team hiding behind
it. When this README claims a number, a command in this tree produced it. When
something is not finished, I would rather tell you here than let you discover
it at midnight. That rule matters more to me than looking impressive.

> New here? Work through the 8 runnable lessons in [`tutorial/`](tutorial/)
> (`01_hello.fl` … `08_wrap.fl`). They check their own answers:
> `bash tests/run_tutorial.sh ./flintc`.

> **Status, plainly:** working compiler, green gate suite on the Termux device
> it is developed on, and a list of honest gaps near the bottom of this page.
> Live counts live in [`STATE.md`](STATE.md) §2.2 — they move too fast to
> freeze into a landing page.

## Try it

You need LLVM 18+ (`llvm-config` on PATH), matching `clang`/`clang++`,
Python 3, `make`, and `bash`. Per-platform packages are in
[`REQUIREMENTS.md`](REQUIREMENTS.md).

```bash
git clone https://github.com/mukesh-craft/Flint.git
cd Flint
bash build.sh
./flint run tutorial/01_hello.fl
```

```text
hello, flint!
42
15
```

Termux (where Flint lives day to day):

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

`flint` is the friendly driver: `run` builds (through a content-addressed
cache) and executes, `build` stops after the link. `flintc` is the lower-level
tool: bare `flintc file.fl` JIT-runs in memory, `-o` compiles and links,
`--no-run` keeps the artifact, and a `.ll` or `.o` output name means emit-only.
`./flintc --help` lists every flag; `./flintc --version` prints
`flintc 0.0.23`.

Every program starts at `fn main`. Variables are immutable unless you say
`mut` — mutation should be visible when you read the code, not something you
have to guess at later:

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

That is `tutorial/01_hello.fl`, word for word. Its `EXPECT` block pins the
output above, and `bash tests/run_tutorial.sh ./flintc` checks all 8 lessons.

### Run it from anywhere

A release tarball is a self-contained prefix: `bin/flintc` and `bin/flint`,
runtime objects in `lib/flint/`, stdlib modules in `lib/flint/std/`. The
compiler finds its runtime relative to its own path — never relative to your
working directory — so an installed Flint works in any folder, like a normal
toolchain should:

```bash
tar -xzf flint-0.0.23-macos-arm64.tar.gz
cd flint-0.0.23-macos-arm64
./install.sh            # installs to ~/.local/flint, links into ~/.local/bin
# or skip installing:  export PATH="$PWD/bin:$PATH"
cd ~
mkdir play && cd play
printf 'fn main() {\n    print(40 + 2)\n}\n' > hello.fl
flint run hello.fl      # prints 42
```

`./install.sh [prefix]` also works from a source build tree after
`bash build.sh`, and setting `FLINT_HOME` to a prefix works too.

## Flint in one small program

This one touches most of what makes the language feel like itself — `mut`,
string methods, interpolation, a map, a struct, an exhaustive `match`, and a
lambda. I ran it verbatim before putting it here; it prints
`15 / FLINT / hello flint! / 10 / 7 / 42 / 42` and exits 0:

```flint
struct Pt { x: i64, y: i64 }
enum Opt { None, Some(i64) }

fn main() -> i64 {
    mut y = 10
    y += 5
    print(y)
    name = "flint"
    print(name.upper())
    print("hello {name}!")
    scores = map{"alice": 10, "bob": 20}
    print(scores.get("alice"))
    p = Pt { x: 3, y: 4 }
    print(p.x + p.y)
    v = Opt.Some(40)
    r = match v {
        Opt.None => 0,
        Opt.Some(n) => n + 2,
    }
    print(r)
    dbl = |n| n + n
    print(dbl(21))
    0
}
```

Two things worth knowing before they surprise you. Top-level statements parse
but do not execute yet — everything that runs lives inside a function (script
mode is planned). And there is no `null`: absence is `Option`, and `unwrap`
tells you *why* it failed instead of dereferencing nothing in silence.

## What Flint gives you

- **Native code, no runtime tax.** LLVM underneath; JIT-run, AOT binary, or
  `.ll` text. No GC pauses, no interpreter.
- **Checks that stay on by default.** Ownership and borrow checking at
  compile time, generational Aegis leases at runtime, bounds and overflow
  traps. `--unsafe` opts out — deliberately, out loud. This is a safety
  model the compiler implements, not a proof of memory safety, and
  [Status and honest gaps](#status-and-honest-gaps) says exactly where it
  stops.
- **Small on purpose.** Hello-world AOT measured **8,048 B raw / 4,160 B
  stripped** (2026-10-25), `libc` only, because the stdlib links only what
  your program reaches. `./flintc --print-size` shows where an artifact's
  bytes went.
- **A language that gets out of the way.** Immutable by default, string
  interpolation (`"hello {name}"`), native string methods (`s.upper()`),
  structs, exhaustive enums with `match`, closures, maps, threads and
  channels, generics — monomorphized, so there is no runtime dictionary bill.
- **C in both directions.** Call C from Flint via `extern "C"` plus `--link`,
  and compile a Flint module with no `main` into an object C or Rust can link
  and call. Python embedding (`python { }`, `py_eval()`) works in AOT builds;
  JIT cannot resolve Python symbols.
- **It builds itself.** The lexer, parser, and emitter in `stage1/`–`stage3/`
  are written in Flint and bootstrap to a byte-identical fixed point. Prism,
  a terminal browser in `prism/`, is our standing proof that the language can
  carry a real program — not a toy that stops at hello-world.
- **More than a toy stdlib.** Tensors with tape autograd, NN layers and
  optimizers, a pure-Flint DataFrame benchmarked against pandas, JSON/TOML/
  YAML parsers in C and in pure Flint, an LSP, a formatter. All in-tree, all
  reachable from Flint, no second toolchain to assemble first. Details live
  in the sections and docs linked below, not in a wall of names here.

## Strings, without the guessing

Flint strings are `"..."` with C-style escapes **and** `{identifier}`
interpolation. The two interact, and this is the single most common surprise,
so it gets stated plainly:

```flint
name = "world"
print("hello {name}")                  // hello world
print("json: {{\"a\": 42}}")            // json: {"a": 42}
print("tab:\there hex:\x41 uni:\u00e9") // escapes: \n \t \r \\ \" \xHH \uHHHH
```

`{{` and `}}` are literal braces. Interpolation takes an identifier — `{name}`
works; `{a + b}` is not interpolated, it fails loudly. That narrowness is
deliberate: a full expression grammar inside every string would be a second
language with its own diagnostics. `tests/t_strings.fl` pins all of it.

The everyday operations are native calls with method spelling (`s.upper()` is
exactly `str_to_upper(s)`), working the same in JIT and AOT: length, case,
trimming, search (`startswith`, `contains`, `count`…), slicing, conversion.
Lengths and indices count **bytes**, not Unicode code points;
`codepointat(i)` is the one that speaks code points. The gate is
`tests/test_string_methods.sh` (11 checks, JIT + AOT).

When you need raw bytes, `bytes` is a checked buffer, distinct from `[i64]`:
`bytes_alloc(n)`, `b[i]` reads (zero-extended), `b[i] = v` stores the low 8
bits, `bytes_free(b)`. Bounds-checked like everything else; `--unsafe` is the
only way the check disappears. Mixing `bytes` and `[i64]` is a compile error
(`E0290`) — an i64 index would read eight bytes per element and corrupt your
evening. Gate: `tests/test_bytes.sh` (18 checks, JIT + AOT).

## Packages

A package is a `flint.toml` next to your program. There are no package
subcommands to memorise: fetching is a build step, `--offline` is a flag.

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
./flintc --offline main.fl       # cache only; fail loudly if it is missing
```

`flint.lock` pins the resolved revisions. The registry gate is
`tests/test_registry.sh`.

## Machine learning, on the device you have

Tensors, tape-based autograd, optimizers, and layers, in f64 **or** f32 —
reachable from Flint itself, no server-side anything. Verified by
`bash tests/test_ai.sh ./flintc` (17/17).

```flint
a = flt_create_2d(2, 3)          // f64
b = flt_create_f32_2d(2, 3)      // f32: half the memory, ~2x the matmul
print(flt_bytes(a))              // 48
print(flt_bytes(b))              // 24
```

`flt_matmul_blas` is the deterministic reference implementation; `flt_matmul`
is the fast path, and `blas_available()` / `blas_backend()` tell you which one
is live. f32 computes in double and narrows on store, so `exp`/`tanh`/
`sigmoid` keep their precision where it matters; on the gate device at N=500
that measured **f64 41.7 ms → f32 22.3 ms**, at half the footprint.

Autograd is the `ag_*` family: track tensors, run ops on the tape, seed the
loss, call `ag_backward`. One warning worth copying from the docs: re-tracking
with `ag_track_tensor` allocates a *second* id and orphans the node, and a
loss gradient that is not on the tape must be attached with `ag_seed` — or
backward silently trains a fabricated objective. Silent wrong answers are
exactly what Flint exists to refuse.

The part I am quietly proudest of: the evidence is checkable by hand.
`tests/nn_two_layer.fl` trains on `f(x) = 2x+1` and predicts exactly
**3, 5, 7, 9**. `tests/xor_mlp.fl` solves XOR, loss 0.148 → 1e-25.
`tests/gradcheck.c` compares analytic gradients against central finite
differences — because a gradient can pass every type and shape check and
still be numerically wrong. What is *not* there: model serialisation. Saving
weights means writing the tensor yourself.

## Concurrency, with the rules stated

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

Executed verbatim on Termux AArch64: `42`, `42`, exit 0. Values crossing
threads are copied (i64) or passed by handle; join threads before freeing
what they touch. A mutable global reached from a worker — directly or through
a helper — is rejected at compile time. Not working today, and I will not
pretty-print around it: `parallel for` bodies, `chan`-typed annotations, and
channel method syntax. Use the plain `chan_*` functions above; channels are
the handoff, the thread entry is a function pointer plus one copied `i64`,
and there is deliberately no closure-capture path across threads.

## Standard library

Eighteen `flint_*` runtime modules plus the core runtime and the Python
bridge — 20 C files, 13,331 lines of C (recounted 2026-12-16,
`wc -l runtime/*.c`) — all reachable from Flint as `flint_*` builtins except
the Python bridge. Four modules are written entirely in Flint:
`std/dataframe.fl` (columnar DataFrame: CSV, filter, groupby, joins, stats —
see [`docs/DATAFRAME.md`](docs/DATAFRAME.md)) and pure-Flint `json` / `toml` /
`yaml` parsers that share the C parsers' value tree and rejection behaviour,
cap recursion at depth 512, and panic loudly on malformed input instead of
returning a silent partial tree.

Around those sit the unglamorous things real programs need: maths and
statistics (`flint_math.c`, including a Welford streaming accumulator),
printf-style formatting (`flint_fmt.c`, via fixed-arity shims because the
compiler does not lower variadic calls — garbage arguments would be worse
than an honest limitation), collections (sorted vectors, a hash set, a heap,
a deque), synchronisation and a properly seeded RNG (`flint_util.c` — and
yes, the docs warn in plain words that the LCG `rand_f64` is fine for jitter
and *wrong* for keys), command-line parsing where an unknown option is an
error rather than a silent default, and one dynamic-value model shared by
JSON, TOML, and YAML so the same walk code serves every format.

Reading input gets the same treatment. `input(prompt)` returns one bounded
line and the caller owns it; `input_status()` says what happened — `0` ok,
`1` EOF before any byte, `2` line over the 1 MiB cap, `3` read error, `4` out
of memory, `5` not a number, `6` out of range, `7` embedded NULs skipped.
EOF is a status, never a silent empty string, and `"12abc"` is an error,
never a partial `12`. Gate: `tests/test_input.sh` (8/8).

## Tooling

`./flintc --help` lists every flag and `./flintc --version` prints the
version; `./flint` adds the two friendly verbs, `run` and `build`. A few you
will actually reach for:

```bash
./flint run main.fl                   # build if needed, then run
./flintc main.fl -o myapp             # native binary; builds and runs
./flintc main.fl -o myapp --no-run    # native binary; build only
./flintc main.fl out.ll               # LLVM IR text (by extension)
./flintc main.fl out.o                # object file (by extension)
./flintc --test main.fl               # run every test_ function
./flintc --unsafe main.fl             # skip overflow/bounds checks (safe is default)
./flintc --target x86_64-pc-linux-gnu main.fl -o main.x86.ll   # cross-target emit
./flintc --debug main.fl -o prog      # DWARF line tables (needs -o)
./flintc --check-bce main.fl          # which safety checks survive -O2
python3 flint-fmt main.fl [--check]   # formatter; --check fails if unformatted
python3 flint-doc main.fl             # docs to stdout
```

`flintc --api` prints a machine-readable manifest — every builtin with its
signature, every CLI flag — as JSON. Agents and editors should consult that
instead of guessing names. The Rust language server (`flint-lsp`, stdio;
`lsp/target/release/flint-lsp`) covers diagnostics, completion, hover,
definition, references, outline, formatting, signature help, and more, with
editors in [`editors/`](editors/) for VS Code, Vim/Neovim, and Termux nano.

Things that do *not* exist, so you do not go looking: `flintc` subcommands for
run/build/test (the driver and the separate tools are the surface), `--emit-obj`
or `--emit-header` flags (the output extension picks the artifact), and an
`llms.txt`. Diagnostics are catalogued in [`docs/errors-cpp.md`](docs/errors-cpp.md)
(**171 fixed-pattern diagnostics over 177 stable codes**, `W0001`/`W0002` are
warnings) and [`docs/errors.md`](docs/errors.md) (**171 messages**) for the
self-hosted emitter.

## How it is built

`src/main.cpp` is the compiler front end, codegen, and safety checkers
(Aegis leases, borrow checking). `runtime/` holds the C runtime — core,
channels, tensors/autograd, maths, config parsers, the Python bridge — plus
a `no_std` Rust stdlib under `runtime/rust/`. `stage1/`–`stage3/` and
`driver/` are the self-hosted pipeline: Flint lexer, parser, emitter, and a
`flintc.fl` driver, bootstrapped by the C++ compiler to a byte-identical
fixed point. Cross-target output (`--target <triple>`) is emit-only: `.ll` or
`.o` for that triple, including `wasm32-unknown-wasi`, but linking and running
stay on the host — there is no WASI sysroot on a phone, and pretending
otherwise helps nobody. The full layout table and the design reasoning are in
[`docs/DESIGN-PHILOSOPHY.md`](docs/DESIGN-PHILOSOPHY.md).

## Benchmarks, with the conditions attached

Numbers without their session are marketing. These carry theirs. The harness
is `tools/bench_compare.sh` (runtime) and `tools/bench_tooling.sh` (size and
startup); method and reproduction commands are in
[`benchmarks/README.md`](benchmarks/README.md), including the December 2026
DataFrame-vs-pandas runs (Flint faster on filter, groupby, `value_counts`,
`write_csv`; slower on CSV load, thermals noted).

```bash
bash tools/bench_compare.sh sum_array primes pi strrev
bash tools/bench_tooling.sh
```

| Benchmark | Flint (default) | C | C++ | Python |
|---|---:|---:|---:|---:|
| sum_array 10M | 12.3 ms | 9.2 ms | 8.8 ms | 170 ms |
| pi 100M iters | 717 ms | 727 ms | 734 ms | 83.2 s |
| primes 10M | 462 ms | 195 ms | 195 ms | 1,898 ms |
| fib(45) | 7,766 ms | 8,549 ms | 8,550 ms | skipped |
| strrev (100K builder) | 4.4 ms | 6.0 ms | 31.5 ms | 408 ms |

Same-session notes (2026-10-26, Termux AArch64): a bounded-range analysis
proves the `fib` overflow check safe, so Flint lands at 8.60–9.17 s against
`clang -O2` at 8.54–8.76 s; with a proper TargetMachine the vectorizer fires
and `--unsafe` sum_array hits C parity (7.49–7.88 ms vs 7.60–7.91 ms), while
the default checked reduction stays at 11.0–11.1 ms because a checked sum
cannot be reassociated. The `bytes` type closed the sieve gap the same way —
a 1-byte element instead of 8: 185.8 ms vs C's 195.5 ms. I am not claiming
Flint is faster than C. On integer loops it is within a few percent on these
workloads and slower on others, and that sentence is worth more than a
cherry-picked row.

Binary size, measured 2026-10-25 (`./flintc examples/hello.fl -o hello`):
**8,048 B raw, 4,160 B stripped**, 320 B of `.text`, `libc.so` the only
dynamic dependency. The old 141 KB figure predates the `--gc-sections` link
fix (`STATE.md` §6.1) — it is history, not a current size; a 743,520 B
regression is what taught me to keep `--print-size` honest. The same session
compiled Flint's own 4,379-line parser in 896 ms on the phone; that is why
the bootstrap stays practical on modest hardware, not a claim of beating
C++ at its own game.

## Testing

A claim in this README is only as good as the command behind it, so the gates
are part of the product, not an afterthought. Deterministic counts below are
the ones `tools/docs_check.sh` verifies (`failures=0` when this README is in
sync; recounted 2026-12-16). Live per-gate counts are in
[`STATE.md`](STATE.md) §2.2.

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
| Agent tasks | 13 `agent-bench` tasks · 528 lines total | `bash agent-bench/check.sh ./flintc` |

One honest wrinkle when you sweep the examples yourself: exit code is
`main`'s return value, so nonzero is *expected* for the demos that prove loud
failure — `aegis_*` panics, `borrow_error` is a compile error, `overflow`
panics, `unwrap_panic` panics. And `python_demo` needs an AOT build (`-o`);
JIT cannot link Python symbols:

```bash
for f in examples/*.fl; do echo "=== $f ===" && timeout 30 ./flintc "$f" 2>&1 | head -5; done
./flintc examples/ffi_demo.fl --link "ffi_helper.o"
./flintc examples/python_demo.fl -o pydemo   # builds, runs, keeps ./pydemo
```

## Repository layout

| Path | What lives there |
|---|---|
| `src/` | The compiler: `main.cpp` front end/codegen/checkers, `flint_os.*`, `flint_cli.cpp` |
| `runtime/` | C runtime — core, Aegis, channels, tensors/autograd/NN, maths, net, crypto, config parsers, Python bridge; `rust/` is the `no_std` Rust stdlib |
| `std/` | Pure-Flint modules: `dataframe.fl`, `json.fl`, `toml.fl`, `yaml.fl` |
| `stage1/`–`stage3/`, `driver/` | The self-hosted pipeline: Flint lexer, parser, emitter, `flintc.fl` driver |
| `prism/` | Prism, a terminal browser written in Flint |
| `lsp/` | Rust language server (`flint-lsp`, stdio) |
| `examples/` | 43 example programs (`hello.fl` is the place to start) |
| `tutorial/` | 8 runnable lessons with `EXPECT` checks |
| `tests/` | 135 entries — gate suites, fixtures, fuzz corpus, differential tests |
| `benchmarks/` | Shootout workloads + C/C++/Rust/Python mirrors, controls, harness |
| `tools/` | Bench harnesses, formatter/docs helpers, SBOM, highlight script, docs-sync check |
| `editors/` | VS Code extension, Vim/Neovim syntax + LSP setup, nano syntax for Termux |
| `docs/` | Safety guarantees, error catalogs, design philosophy, roadmaps, tiers |
| `agent-bench/` | 13 agent-coding tasks with references, expected outputs, two-mode checker |
| `fuzz/`, `bench/` | Fuzz corpus/driver; compile-time benchmark and perf gate |

## Documentation

- **[book/README.md](book/README.md)** — *Programming in Flint*, from zero (28 chapters + appendices, PDF in `book/flint-book.pdf`)
- **[STATE.md](STATE.md)** — the live state: queue, gates, traps, decisions
- **[docs/INDEX.md](docs/INDEX.md)** — which document owns which fact
- **[docs/DESIGN-PHILOSOPHY.md](docs/DESIGN-PHILOSOPHY.md)** — the *why*, the non-goals, the trade-offs
- **[REQUIREMENTS.md](REQUIREMENTS.md)** — setup and build requirements
- **[ROADMAP.md](ROADMAP.md)** — the historical phase log (not the live queue)
- **[docs/LANGUAGE-ROADMAP.md](docs/LANGUAGE-ROADMAP.md)** — research assessment and forward phases
- **[docs/SAFETY-GUARANTEES.md](docs/SAFETY-GUARANTEES.md)** — per-guarantee matrix and residual risks
- **[COMPATIBILITY.md](COMPATIBILITY.md)** — C++ compiler vs self-hosted pipeline (D5)
- **[benchmarks/README.md](benchmarks/README.md)** — device, method, reproduction commands
- **[CREDITS.md](CREDITS.md)** — maintainer, AI-assistance disclosure, third-party components
- **[memory.md](memory.md)** — the project ledger, including what failed and why

## Status and honest gaps

Where Flint stands at the December 2026 checkpoint, without the varnish:

- **Working end to end** — compile, JIT, LLVM IR, interfaces, module cache,
  generics, traits, closures, enums + `match`, `bytes`, native string
  methods, unused-variable warnings, C FFI both directions, Python embedding,
  LSP, formatter, stdlib and the AI stack. Phase 2A type checking rejects
  provable type errors (`E0290`–`E0294`); `--type-audit` reports 0 contract
  violations and 0 inferred drifts over the tree. Bounded line input is gated
  by `tests/test_input.sh` (8/8).
- **Self-hosted** — lexer, parser, and emitter are Flint programs in
  `stage1/`–`stage3/`, bootstrapped to a byte-identical fixed point. The
  pipeline compiles generics and traits, consumes the C++ compiler's resolved
  signatures (`--emit-signatures`), and implements explicit `::<T>` calls.
  Closures that escape get a heap-promoted environment box; frame-local
  closures allocate nothing.
- **New in December 2026** — a pure-Flint DataFrame library
  (`std/dataframe.fl`) with pandas-compared benchmarks, pure-Flint
  JSON/TOML/YAML parsers in `std/`, lambda-as-a-value, and compound
  index-assign (FF-5/FF-6).
- **The gaps, stated so you do not have to find them the hard way** — escaped
  closure boxes are heap-registered and freed when their owning binding
  dies or is overwritten (SAFE-0002); boxes with untracked retention
  (block/match-expression locals, globals at exit) still leak by design;
  `[T]` containers (M7) are deferred by decision; `--target` emits `.ll`/`.o`
  but cannot link or run a cross-target executable; Windows and macOS are not
  executed from the gate device; and the self-host pipeline is **not** at
  feature parity with the C++ compiler — one function-table entry per method
  name (two trait impls of the same name cannot coexist) and partial
  lambda-as-a-value parsing. The full table is [`COMPATIBILITY.md`](COMPATIBILITY.md) D5.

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
bash agent-bench/check.sh --reference ./flintc       # harness self-check: every reference must PASS
```

`AGENTS.md` is the agent/maintainer quickstart — gate commands, directory
ownership, and the rule that no claim ships without a command behind it. If
you find a claim anywhere in this README that no command in this tree
reproduces, that is a bug in the documentation, and I want the issue: file,
claim, and whatever you ran. A star helps other people find the project, and
I will not pretend otherwise.

## How much of this is AI?

You are right to ask, and I would rather answer it here than have you guess.
A lot of the drafting is. I develop Flint with AI coding assistants,
including OpenCode — implementation drafts and refactors in `src/main.cpp`,
`stage1/`–`stage3/`, and `runtime/`; test scaffolding and gate scripts;
documentation drafts, link checks, and consistency edits. That is what
[`CREDITS.md`](CREDITS.md) discloses, in full, because hiding it would be
exactly the kind of silent failure Flint refuses to ship.

What stays mine: the architecture and the phase order, the release decisions,
and the final review of every change. AI output is a draft until a gate and a
review accept it — the decisions are recorded in [`STATE.md`](STATE.md),
[`docs/LANGUAGE-ROADMAP.md`](docs/LANGUAGE-ROADMAP.md), and
[`memory.md`](memory.md), including the attempts that failed. There is no
honest percentage for "how much is AI" — nobody meters it line by line, and
any number I invented would be a claim with no command behind it. What I can
point to instead is the process: every commit here lands under my name, every
public claim needs a gate in this tree, and this README's numbers are
recounted by `tools/docs_check.sh`. If that sounds defensive, it is — a
language built on loud failure should hold its own documentation to the same
standard.

## License

Apache License 2.0 — see [LICENSE](LICENSE). Third-party components Flint
links or embeds, and their licenses, are listed in [CREDITS.md](CREDITS.md).

## Author

**Mukesh** — [GitHub](https://github.com/mukesh-craft)

---

<div align="center"><sub>A safe, small, fast compiled language for every device · Apache-2.0 · created by mukesh-craft</sub></div>