# Flint agent benchmark (`agent-bench/`)

Thirteen small, self-contained Flint programs used to check that an agent
(human or AI) can write working Flint from a short spec. Each task is a
directory `task-N-<name>/` with:

| File | Purpose |
|---|---|
| `TASK.md` | The spec given to the agent being benchmarked |
| `expected.txt` | Exact expected stdout (byte-for-byte) |
| `reference.fl` | The maintainer's solution — validates the harness, never shown to the agent |
| `input.txt` (optional) | Fed on stdin (task 9) |
| `solution.fl` (agent-written) | What the checker runs in the default mode |

## Run it

```bash
bash build.sh                                      # once, at the repo root
bash agent-bench/check.sh ./flintc                 # grade solution.fl files (SKIP until written)
bash agent-bench/check.sh --reference ./flintc     # harness self-check: every reference must PASS
```

The checker caps each run at `AGENT_BENCH_TIMEOUT` seconds (default 30)
when `timeout`/`gtimeout` is on PATH, feeds `input.txt` when present, and
byte-compares output with `expected.txt`. Exit status is 0 only when at
least one task ran and none failed. Like the other repo gates it drives
`flintc` in its default (JIT) mode; on macOS, where JIT object loading is
limited, verify a reference by AOT instead:
`./flintc <file>.fl -o /tmp/prog --no-run && /tmp/prog`.

## Tasks

| # | Task | Skills exercised |
|---|---|---|
| 1 | sum | `for`/`range`, `mut` accumulation, `%`, if-expression |
| 2 | fizzbuzz | loops, `%`, `elif` chains, counting |
| 3 | strings | methods (`.len()` `.reverse()` `.upper()` `.indexof()` `.count()` `.replace()`), `==` |
| 4 | match | two enums, exhaustive `match` (payload + unit variants) |
| 5 | math | recursion (`fib`, `fact`), loop power, sum of squares |
| 6 | arrays | array literals, indexing, `for x in arr`, max-scan |
| 7 | structs | struct literals, field access, swapped construction |
| 8 | lambda | lambdas, by-value capture, nested calls |
| 9 | input | bounded `input()`/`input_i64()`, `input_status()`, interpolation |
| 10 | option | `Option`, `try`, `?`, enum equality |
| 11 | bytes | `bytes_alloc`/`bytes_free`, i8 wrap-around, bounds-checked indexing |
| 12 | gcd | user `fn`, `mut` params/locals, `while`, `%` (Euclid) |
| 13 | json | `import "std.json"`, `json_parse`, `value_encode`, literal-brace escapes |

Difficulty ramps from loops-and-print (1–2) through language features
(3–8) to I/O, memory, algorithms, and the standard library (9–13).

## Adding a task

1. Add `agent-bench/task-N-<name>/{TASK.md, expected.txt, reference.fl}`
   (plus `input.txt` if the task reads stdin). Keep the spec self-contained:
   exact output, no extra prints, exit 0.
2. Prove the reference: `bash agent-bench/check.sh --reference ./flintc`
   must PASS the new task (this is the gate — a task without a passing
   reference is not a task).
3. Recount and update the two hardcoded numbers in `tools/docs_check.sh`
   (`agent-bench tasks`, `agent-bench total`) and the counts in the
   top-level README, then run `bash tools/docs_check.sh .`.