# Benchmarks: what is measured and how to reproduce it

The numbers in the top-level [`README.md`](../README.md) are session-dated
measurements, not a leaderboard and not a claim that Flint beats C. This
file records the method, the device, and the commands so a reader can
reproduce or refute a row.

## Device and toolchain

The measurements in the README were taken on:

- Termux on Android, AArch64 (`Linux localhost 4.19.157-perf+`, 8 cores)
- `clang`/`clang++` 21.1.8 (`aarch64-unknown-linux-android24`)
- Python 3.14.6
- Flint `0.0.23` (`./flintc --version`)

Absolute timings on a phone move with thermal state. The README records the
observed core clocks when a session was noisy; compare same-session medians,
not a number from one month with a number from another.

## Runtime: the comparison harness

```bash
bash tools/bench_compare.sh                 # sum_array primes fib pi
bash tools/bench_compare.sh sum_array pi    # a subset
```

For each workload the harness:

1. builds the Flint program with `flintc ... -o` (AOT, default opt level);
2. builds the C and C++ mirrors with `clang -O2` / `clang++ -O2`;
3. builds the Rust mirror with `rustc -O` when the `.rs` file exists;
4. runs the Python mirror with `python3`;
5. reads the program's own `time: <ns>` line (`time_ns` /
   `clock_gettime(CLOCK_MONOTONIC)`), so process startup is outside the
   timed region.

The harness **does not** time JIT execution. The README's large runtime table
is a 2026-09-12 JIT snapshot; an AOT run through the harness will differ
slightly. Both use the same in-program timer.

## Same representation: the `primes` i64 and `bytes` controls

The headline `primes` row is not like-for-like: `[i64]` is 8-byte
elements (80 MB sieve), while the C/C++/Rust mirrors use 1-byte elements
(10 MB). `tools/bench_primes_i64.sh` builds i64 mirrors for all four
**and** the same algorithm over Flint's `bytes` type, then runs every
variant in one session, alternating:

```bash
bash tools/bench_primes_i64.sh 3
```

Medians on 2026-10-27: Flint i64 **509.5 ms**, C **423.5 ms**, C++
**386.7 ms**, Rust **418.3 ms** (the i64 rows were noisy this session:
419.8–542.3 ms; the 2026-10-26 session measured 422.5 ms, within 7% of
C). Flint `bytes` **185.8 ms** vs the 1-byte C sieve **195.5 ms** — the
scoped byte buffer closes the element-size gap without dropping checks.
Generic element-size arrays (M7) are still future work. The control
sources live in `benchmarks/controls/`.

`benchmarks/matmul.fl` is separate because it exercises the tensor/BLAS path:

```bash
./flintc benchmarks/matmul.fl -o matmul && ./matmul
clang -O2 benchmarks/matmul.c -o matmul_c && ./matmul_c
python3 benchmarks/matmul_np.py
```

## Iterative fib comparison

The original `fib.*` mirrors are naive recursive `fib(45)`. The Python
recursive version is too slow for a useful comparison, so `fib_iter.*`
implements the same **iterative** algorithm in Flint, C, C++, Rust and
Python and is benchmarked as its own workload:

```bash
bash tools/bench_compare.sh fib_iter
```

Each program times one `fib_iter(45)` call and prints the result
(`1134903170`) plus `time: <ns> ns`. The harness prints sub-millisecond
results in `us`; a single call is 0.6–0.9 us in the compiled languages and
roughly 15–18 us in Python here. These are single-run microbenchmarks at the
timer's resolution, so treat small differences as noise; the Python gap is
large enough to be stable. The recursive `fib.*` files stay in place and are
still the workload used by the historical README table.

## Bounded-range facts and the recursive fib

The recursive `fib.*` mirrors are the workload that exposed a check-induced
optimization loss. LLVM's accumulator-recursion transform turns
`fib(n-1) + fib(n-2)` into a loop, but only when the addition has no
overflow branch. The closed-world bounded-range analysis proves the sum
fits for an executable built from the whole program, so the branch is not
emitted and the transform fires; `fib(45)` runs at C speed (see the
top-level README note). The proof is disabled for `.ll`, `.o`, interface,
`--link`, and `--target` builds, which can be called from outside the
analyzed program:

```bash
./flintc --check-bce benchmarks/fib.fl   # 3 emitted, 1 survives O2
./flintc benchmarks/fib.fl -o fib.ll     # checked IR
```

`tests/test_range_facts.sh` is the gate: it checks the elision, the
overflow traps (constant, dynamic, branch-assigned, and map-literal call
sites), and the emit-mode retention.

## The middle-end TargetMachine and the vectorizer

The same session found a second, larger gap. `runLLVMOptimizations` built
`PassBuilder` with no `TargetMachine`, so `TargetTransformInfo` reported no
vector registers and LLVM's loop vectorizer declined every loop in every
build. `opt -O2` on the identical module vectorized it. Passing a TM for
the module's triple fixed it; `--unsafe sum_array 10M` went from 10.1 ms to
7.49–7.88 ms against `clang -O2` 7.60–7.91 ms. The default build stays at
11.0–11.1 ms because its accumulator check is still emitted and a checked
reduction cannot be vectorized. The compile-time cost on the stage3 emitter
is ~0.5–0.8 s. `tests/test_vectorize.sh` pins both directions.

## The pipeline's consumers now use `-O2`

The C++ compiler optimizes in-process; the self-hosted pipeline writes
text IR, and its consumers used to compile that IR at `-O0` — including
`driver/flintc.fl`, so pipeline-built programs shipped unoptimized. On
2026-10-26 the differential gate, the self-host bootstrap, the stage3
ladder and the driver switched to `clang -O2`. Same self IR, measured
three runs each: the pipeline-compiled emitter goes from 0.452 s to
0.191 s on the merged 331-form input, matching the C++-compiled emitter
(0.193 s), and both emit byte-identical IR. A pipeline-built
5M-iteration loop goes from 0.096–0.127 s to 0.059–0.068 s. The gates
stay green (differential 14/14, ladder 21/21, driver 6/6, fixed point
byte-identical); the differential's wall time rises from 30 s to 42 s
because it now optimizes 28 binaries.

## Tooling: binary size, build time, cold start

```bash
bash tools/bench_tooling.sh
```

This builds a fresh hello-world per compiler and reports raw and stripped
size, cold build wall time, and process start-to-exit time. The Flint source
carries a unique comment per run, because the cache is keyed by source
content rather than path (see the cache note below). The current hello-world
result is also recorded in `STATE.md` §6.1.

A one-off size check:

```bash
./flintc examples/hello.fl -o /tmp/hello
stat -c %s /tmp/hello            # 8048 on 2026-10-25
cp /tmp/hello /tmp/hello.stripped && strip /tmp/hello.stripped
stat -c %s /tmp/hello.stripped   # 4160 on 2026-10-25
```

The binary cache is keyed by **source content** (plus compiler identity,
codegen flags, and imported-module hashes), not by output path. Writing to a
new output path — or copying identical source bytes to a new path — still
hits the cache; `--print-size` then prints nothing, because nothing was
linked. To force a real build, clear the cache (`rm -rf ~/.cache/flintc`) or
change the source bytes (for example, append a unique comment). A cached
binary is not a new measurement.

## Compile speed

The README's compile-speed table was re-measured on 2026-10-25 against
today's tree. The `flintc` rows are **cache-miss builds**: each run compiles
a same-directory copy whose bytes differ (a unique comment), median of three
runs on an idle device. The `clang` rows are single runs on the same device.

The stage sources import siblings by relative path (`stage2/parser.fl`
imports `../stage1/lexer.fl`), so a copy in `/tmp` fails with `E9001`. Use a
same-directory copy and change its bytes every run:

```bash
T=$(mktemp -d)
for i in 1 2 3; do
    cp stage2/parser.fl stage2/zz_bench_parser.fl
    printf '\n# bench %s-%s\n' "$$" "$i" >> stage2/zz_bench_parser.fl
    time ./flintc stage2/zz_bench_parser.fl -o "$T/parser.$i.ll"
done
rm -f stage2/zz_bench_parser.fl
time clang++ -O2 -c src/main.cpp -o "$T/main.o"
```

The unique comment matters: the cache is keyed by source content, so
recompiling identical bytes is a cache hit (no lex/parse/codegen) and would
report a much smaller number. Clearing `~/.cache/flintc` is not required and
does not make the measurement more cold — imports are inlined into the one
module, so the compile work is the same once the source bytes differ.

Observed on 2026-10-25 (idle device): `parser.fl` median **896 ms**,
`lexer.fl` **328 ms**. The first compile of a fresh session measured
3,201 ms / 861 ms on the same tree — CPU ramp and cold page cache, not a
different build mode. `flintc` rows write `.ll` (text), `clang -c` rows
write an object — the comparison is not apples-to-apples, as the README says
next to the table.

## DataFrame: pure-Flint `std/dataframe.fl` vs pandas (2026-12-12)

Workload: `benchmarks/df_bench.fl` (Flint, AOT) and `benchmarks/df_bench.py`
(pandas 3.1.1 / numpy 2.5.4 / Python 3.14) over identical generated CSVs
(`benchmarks/gen_df_data.py`, seed 42; 20,000 rows: id, user_id, category,
qty, value). In-process timing only (compile/import excluded), per-rep
means over 3-10 reps, and every bench prints checksums that matched on
both sides. Reproduce: `bash benchmarks/run_df_bench.sh 20000 all`
(scaling: `bash benchmarks/run_df_bench.sh 80000 load_csv`; serial
comparison: `DF_THREADS=1 bash benchmarks/run_df_bench.sh 20000 filter_mask`).
Flint `flintc 0.0.23`, Termux AArch64 (8 cores), this device. This device
throttles hard under sustained load: pandas load_csv alone measured
16-94 ms across repeated runs, so treat single-run ratios as having wide
error bars -- the before/after deltas within a session are the stable
signal.

Current results (columnar storage + two-stage fused CSV parser; earlier
measurements in brackets):

| bench (20k rows) | Flint | pandas | ratio |
|---|---|---|---|
| load_csv (parse+infer) | 111 ms [724] | 15.6-43.4 ms | 2.5-7.1x slower (thermals) |
| filter (`value > 500.0`, expr) | 7 ms [90] | 11.2 ms | **0.6x (Flint faster)** |
| filter_mask (parallel >= 250k rows) | 6 ms | 2.6 ms | 2.3x slower |
| withcol (`qty * value`, expr) | 7 ms [94] | 5.0 ms | 1.4x slower |
| groupby sum/mean by category | 18-19 ms [32] | 22-28 ms | **0.8x (Flint faster)** |
| sort by value desc (full sort) | 20 ms [50] | 11.9 ms | 1.7x slower |
| value_counts | 1 ms [9] | 4-5 ms | **0.2-0.3x (Flint faster)** |
| join 20k x 10 on category | 23 ms [35] | 15.1 ms | 1.5x slower |
| join_users 5k x 2k on user_id | 28 ms [1602] | 7.6 ms | 3.7x slower |
| stats (mean+std of value) | <1 ms | 1.4 ms | Flint faster (rounding) |
| write_csv | 39 ms [74] | 181 ms | **0.2x (Flint faster)** |

Scaling (ms per rep, Flint / pandas): load_csv 20k 111/15.6-43.4, 80k 441/46.6;
groupby 5k 17/21.8, 20k 32/27.9, 80k 135/41.1; filter 20k 7/11.2, 80k 32/6.6.

Speed round (2026-12-13, ns profiler + code-translation copies + scalar
hashing). Per-op profiler (`--bench=profile`, tracker on) at 20k rows:
string interning dropped from 69,982 calls / 61 ms to 20,080 calls / 12 ms
(-71% calls, -80% time) because row copies now translate dictionary codes
once per column instead of re-interning per cell
(materialize/merge/join/workers). Single-key groupby and value_counts on
i64/str/bool keys now hash the scalar/dict-code directly (open-addressing
table in Flint) instead of formatting a string key and linearly scanning;
groupby profile 135 -> 102 ms, value_counts wall 9 -> 1 ms. Expression
column handles/dtypes resolve once at compile time. Wall-clock ratios at
20k move within thermal noise for the small benches; the stable signals
are the profiler deltas and the two wall-clock wins above (groupby
32 -> 18-19 ms, value_counts 9 -> 1 ms, both checksums matching pandas).

CSV parsing method (implemented 2026-12-12, pure Flint): the two-stage
shape used by simdcsv -- stage 1 locates field boundaries with one C
bulk scan (`str_find_any`, memchr-style) and classifies/parses
each field in a single fused char scan over its trimmed range, storing
only ranges + tentative scalars; stage 2 materializes typed columns
from those ranges, allocating strings only for str columns (interned)
and quoted fields. The previous parser built a FlintValue row tree
first (100k substrings + cells at 20k rows), then made two more passes
over it. Measured effect of the fused parser alone: load 390 -> 212 ms
at 20k rows (-46% vs immediately before; -71% vs the first measurement),
1110 ms at 80k (-32% vs 1629). A follow-up compiler feature then moved
the classify/parse scans themselves into inline IR
(`str_classify_range` / `_parse_i64_range` / `_parse_f64_range`,
lowered in `src/main.cpp` with no runtime C): load 212 -> 114 ms at
20k (-46% again; -84% vs the first measurement) and 1110 -> 443 ms at
80k (-60%). Remaining load cost is per-field substring allocation for
strtod/interning and the boundary scan; the library code itself stays
pure Flint, with language features living in the compiler.

Parallelism notes: library operations spawn per-chunk workers
(`thread_spawn`, spec pointers carried as i64 bits, results via
join returns / preallocated slots, inline fallback if spawn fails) only
above measured break-even thresholds -- stats partials past 500k rows (serial typed loops got much faster once vec
reads lowered inline -- 15 ms -> 1 ms at 80k rows, measured -- so the
parallel break-even moved out), mask/drop-nulls filtering past 250k rows,
expression filter/withcol past 500k rows (below those, spawn+merge and
allocator contention lose to serial execution -- measured, see git
history of this file). `df_set_parallel_threads(n)` forces the setting
(0 = auto by row count, 1 = always serial); the benchmark runner passes
it via `--threads`. Workers never touch module mutable globals (the
compiler enforces this with E0311); expression evaluation over the
shared compiled tree is global-free.

`write_csv` stays a Flint win: pandas' `to_csv` is its slowest path
here, while Flint writes one built string -- at the cost of a larger
file (round-trip float reprs: 689 KB vs 492 KB at 20k rows in the first
measurement), a trade-off recorded here rather than hidden.

Post-bugfix re-measurement (2026-12-12, after parser depth caps, seeded
hashing, cross-file type seeding, and self-host parity work): no
regression -- load_csv 110-114 ms at 20k and 441 ms at 80k across runs,
all other benches within thermal noise of the table above. The fixes
were correctness/security/parity items; their cost (two multiplies per
hash probe, one counter increment per container level) is below
measurement noise on this device.

Memory and storage (same 20k-row frame, measured 2026-12-12): pandas
holds the frame in 880 KB of column buffers (`memory_usage(deep=True)`,
2.9 MiB RSS growth). The columnar Flint frame with the fused parser
peaks at 2.4 MiB RSS growth during load (ranges + typed columns only;
steady-state column data ~1-2 MiB). Update (2026-12-13): null bitmaps
are bit-packed (1 bit/row/col instead of an i64 per row), so steady
state for this frame is 812,825 B by `df_memory_bytes` -- slightly
under pandas' 880 KB deep figure (tools/perf_audit.fl measures it). Earlier layouts peaked at 15.6 MiB
(columnar with row-tree intermediates) and 20.8 MiB (per-cell heap
objects, ~4-6 MiB steady-state). On disk the source CSV is 511,890 B;
pandas writes 491,889 B, Flint writes 689,032 B (round-trip float
reprs). Neither side has a binary format measured here; columnar binary
(parquet/Arrow on the pandas side) would be several times smaller than
either CSV.

## Rules for adding a row

- Add the mirror in the same directory (`fib.c`, `fib.cpp`, `fib.py`,
  `fib.rs`) and keep the workload identical.
- Time only the workload, not allocation or process startup, unless the row
  is explicitly a startup row.
- Print a checksum or the result, so a fast wrong answer is visible.
- Record the date, device, compiler version, and any non-default flag.
- Do not add a "faster than X" claim from a single run. State the ratio and
  the condition; the gate (`tools/bench_gate.sh`) is the regression check,
  not a marketing table.
