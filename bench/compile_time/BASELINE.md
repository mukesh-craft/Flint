# Compile-time baselines — v2 (2026-12-16, macOS arm64, Homebrew LLVM/Clang 20.1.8, Flint 0.0.23 at f68131d + dirty bench tree)

Full method: `bench.py` docstring. In short: 1 discarded warmup + median
of N measured reps (default 3), wall time via monotonic clock plus CPU
time, cache-miss discipline via same-directory nonce copies, and every
run verified (exit 0 + non-empty, well-formed artifact — a broken
compiler fails loudly instead of posting a fast time). Full corpus:
7 Flint workloads (`hello`, `lexer`, `parser`, `emitter`, `driver`,
`dataframe`, `prism`), 3 clang controls, and optional self-hosted
parse/emit rows when a trusted directory containing `parse.0`/`emit.0`
is selected with `--selfhost-dir` or `SELF_DIR` (merged sexp, as in
`tests/test_selfhost.sh` Phase B).

## Baselines (median of 3, this run)

| Workload | Input | Flintc emit ms | Selfhost parse+emit ms | flint_norm | selfhost_ratio |
|---|---|---:|---:|---:|---:|
| hello | examples/hello.fl (47 B, 4 lines) | 23.3 | — | 0.0027 | — |
| lexer | stage1/lexer.fl (76,267 B, 958 lines) | 92.2 | 17.7 | 0.0107 | 0.1920 |
| parser | stage2/parser.fl (232,289 B, 8,211 lines) | 376.5 | 69.6 | 0.0436 | 0.1849 |
| emitter | stage3/emitter.fl (421,218 B, 12,025 lines) | 755.7 | 122.1 | 0.0876 | 0.1616 |
| driver | driver/flintc.fl (13,188 B, 392 lines) | 44.6 | — | 0.0052 | — |
| dataframe | std/dataframe.fl (296,537 B, 10,750 lines) | 763.9 | — | 0.0885 | — |
| prism | prism/main.fl (73,629 B, 2,590 lines) | 211.7 | — | 0.0245 | — |

Controls this run (same session): `src/main.cpp` clang++ -O0 -emit-llvm
**8,629.6 ms** (the flint_norm denominator), clang++ -O2 -c 24,033.1 ms;
`runtime/runtime.c` clang -O2 -c 296.6 ms.

- `flint_norm[w] = flintc_emit_ms[w] / clang_maincpp_O0_ms` — runner speed
  cancels; compare across devices/sessions.
- `selfhost_ratio[w] = (parse + emit)_ms[w] / flintc_emit_ms[w]` — the v1
  series, continued. On this device the self-hosted stages run ~5x faster
  than the C++ compiler's full emit path on the same inputs.

Machine: Darwin 27.2.0 arm64, 10 cores, loadavg 2.25 at measurement,
Python 3.9.6. Reproduce:

```bash
selfhost_tmp="$(mktemp -d)" || exit 1
TMPDIR="$selfhost_tmp" bash tests/test_selfhost.sh A &&
  bash bench/compile_time/bench.sh ./flintc 3 --selfhost-dir "$selfhost_tmp/slipstream/self" --out bench_result.csv --json bench_result.json
python3 bench/compile_time/perf_gate.py bench_result.csv
```

## Gate rules (`perf_gate.py`)

- ratio > baseline × 1.10 → **FAIL** (exit 1); > baseline × 1.05 → **WARN**
  (exit 0). Override with `PERF_GATE_WARN` / `PERF_GATE_FAIL`.
- A baselined workload that ran and FAILED fails the gate; a workload
  without a baseline (or a missing optional tool) is reported and skipped.
- Re-baseline: run the bench on the target device class, then
  `python3 bench/compile_time/perf_gate.py --write-baseline bench_result.csv`
  and paste the printed dict into `perf_gate.py` plus the table above
  (with device/date). Ratios are fairly device-stable, absolute ms are not.

## Portability ("any device")

`bench.py` is Python-3-stdlib-only: no GNU `timeout`/`date %s%N`/`seq`,
no Termux paths. Clang include dirs come from `llvm-config --includedir`
(`llvm-config-20` … `-17` also probed — Termux finds headers by default,
macOS does not). Missing clang/selfhost binaries produce skip rows, not
crashes. CPU time is empty where `getrusage` is unavailable (Windows).
`bench.sh` is a POSIX-sh shim, so `sh` and `bash` both work.

## History (v1, superseded — not comparable)

2026-09-13 P1.1 (Termux AArch64, means of 3, no cache-busting):
`common.fl` self-total 42 ms vs flintc 242 ms (ratio 0.1736); `lexer.fl`
(56,990 B then) self-total 349 ms vs flintc 280 ms (ratio 1.2464), after
the bulk-scan work cut lex emit 1,411 → 35 ms. The v1 corpus (2 inputs),
mean timing, GNU-only shell, and unverified artifacts were replaced by
v2 on 2026-12-16; absolute numbers across versions must not be compared.
