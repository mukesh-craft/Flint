# Flint — OpenCode Agent Quickstart (`AGENTS.md`)

**Repository:** `~/flint`, branch `main`, Flint `0.0.23`.  
**Base commit:** `f70dbac`. Working tree is already dirty from prior security work; **do not revert or edit those files** unless the task explicitly allows it.

---

## Highest-signal sources first

| Source | Why |
|---|---|
| `README.md` + `memory.md` | Project ledger, roadmap, status counts, benchmarks |
| `STATE.md` | Live gate counts, build recipes |
| `docs/SAFETY-GUARANTEES.md` | Per‑guarantee matrix and residual‑risk notes |
| `.github/workflows/flint.yml` | CI job list (build‑test‑bench‑sanitizer) |
| `tools/` and `tests/` | Developer‑level commands |
| `prism/` | Terminal browser MVP: engine, fixtures, golden gate, benchmark |
| `src/main.cpp`, `runtime/` | Entrypoints and runtime behaviour |

If architecture is still unclear after reading config/docs, inspect a small set of representative code files (e.g. `src/main.cpp` first two hundred lines, `runtime/flint_aegis.c` header, `tests/test_aegis.sh`) to locate the real execution flow.

---

## Developer commands (exact, non‑obvious)

| Goal | Command | Notes |
|---|---|---|
| Build compiler + runtime | `bash build.sh` | Full AOT build; generates `flintc`, `flint`, `flint_std.o` (if cargo present) |
| Run a `.fl` file (AOT) | `./flint run <file>.fl` | Produces native binary then executes it |
| JIT run (no binary) | `./flintc <file>.fl` | Compiles + runs in‑process; every invocation recompiles |
| Benchmark harness | `bash tools/bench_compare.sh sum_array primes pi strrev` | Emits Flint / C / C++ / Rust / Python table |
| AEGIS static tests | `bash tests/test_aegis.sh ./flintc` | 63/63 |
| Borrow/move/field/index | `bash tests/test_borrowck.sh ./flintc` | 37/37 |
| ASan/UBSan sweep | `bash tests/test_sanitizers.sh ./flintc` | 10/10 |
| Error‑catalog sync | `bash tests/test_errors_cpp.sh` | 159/159 |
| Release gate | `bash tests/test_release_gate.sh ./flintc` | seeded UAF/double‑free/move/data‑race rejected |
| Security audit entry point | `bash tests/test_security_audit.sh ./flintc` | runs borrowck + AEGIS + runtime + protocol model + gate |
| Fuzz corpus replay | `bash tests/test_fuzz_corpus.sh ./flintc` | CI PR fuzz replay |
| Build Prism | `./flintc prism/main.fl -o prism/prism --no-run --link "-Wl,--no-as-needed $(clang -print-file-name=libcurl.so)"` | AOT binary; omit `--link` if libcurl is absent (HTTPS then unavailable) |
| Prism gate | `bash prism/tests/run.sh ./prism/prism ./flintc` | 126 checks + 3 goldens (129 `ok:` lines) |
| Prism goldens | `bash prism/tests/golden.sh ./prism/prism` | exact-byte dumps |
| Prism baseline | `bash prism/bench/run.sh ./prism/prism` | 5 JSONL rows |
| Print size | `./flintc file.fl --print-size` | needed for PERF‑5/‑6/‑19 |
| Docs check | `bash tools/docs_check.sh .` | verifies README/CHANGELOG stale claims |

Many test commands require `./flintc` (compiler binary). If you only have `flint` (driver), prepend `./flintc`.

---

## Directory layout & ownership

| Dir / File | Contents / Owner |
|---|---|
| `src/main.cpp` | Compiler front‑end, codegen, diagnostics, safety checkers (AEGIS, borrow, thread) |
| `runtime/` | C runtime: `flint_aegis.c/h`, `flint_chan.c`, `runtime.c`, `flint_util.c/h` |
| `tests/` | Shell‑based test suites (`test_aegis.sh`, `test_borrowck.sh`, …) |
| `benchmarks/` | `.fl` workloads + C/Rust/Python mirrors; `bench_compare.sh`, `bench_primes_i64.sh` |
| `docs/` | `SAFETY-GUARANTEES.md`, `error-codes.csv`, `errors-cpp.md`, `LANGUAGE-ROADMAP.md`, `tiers.md` |
| `memory.md` | Project ledger, roadmap audit, progress counts, `PRISM-PAIN-###` ledger |
| `README.md` | User‑facing docs + performance table + “Why Flint exists” |
| `STATE.md` | Live gate counts and build recipes |
| `prism/` | Terminal browser MVP and its local evidence |
| `.github/workflows/flint.yml` | CI matrix (build + smoke + bench + sanitizer + fuzz + SBOM) |
| `AGENTS.md` | Agent‑level instruction file (this file) |

**Working constraints**

- Do not revert or edit unrelated dirty files from prior security work.
- Do not commit unless explicitly asked.
- Preserve task IDs and dependency edges in `memory.md`; status changes keep the existing IDs and order.
- Do not claim external conformance, live HTTPS, or clean-build evidence that was not actually run.
- Keep Prism claims tied to `prism/tests/run.sh`, `prism/tests/golden.sh`, and `prism/bench/run.sh` output.

---

## Environment gotchas

- `flint_std.o` is missing when cargo/rust stdlib has not been built; many AOT benchmarks cannot run until `cargo build --release --manifest-path runtime/rust/Cargo.toml && ld -r … -o flint_std.o` is performed.  
- `stage3/*.ll` files are absent; some gate checks may be skipped.  
- LLVM 21 build is warning‑free (`bash build.sh` reports 0 warnings).  
- `cargo` exists on this device, but the project can be bootstrapped without it (C‑only checkout).  

---

## MCPs and skills

- **No MCP server or skill is installed in this repository.** The earlier
  OpenRouter-only recommendations were not adopted.
- Before adding one, verify the official registry/URL, the transport, the
  credentials it needs, and a concrete Flint use case. Do not document an MCP
  or skill as installed until a tool call proves it works.
- Keep any local MCP/skill configuration out of commits unless the task
  explicitly includes harness setup.

---

## Quick checklist before starting any new task

1. `git status --short` — separate your changes from the pre-existing dirty tree.
2. If the task involves gates/tests, run the specific test suite first (e.g. `test_aegis.sh`, `test_borrowck.sh`, `prism/tests/run.sh`) and note pass/fail counts.
3. If benchmarks are needed, prefer `tools/bench_compare.sh` (AOT) over bare `./flintc` (JIT).
4. If you edit `memory.md`, preserve every task ID and its dependencies; update the audit table if PRISM statuses change.
5. If unsure about a command’s purpose, consult `README.md`, `memory.md`, `STATE.md`, or `prism/README.md` before consulting external sources.

---

*This file is intentionally compact. Keep it updated whenever a new invariant or constraint is encountered.*
