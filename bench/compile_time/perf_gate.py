#!/usr/bin/env python3
"""Perf-ratio gate: compare bench.py CSV ratios against BASELINE.md baselines.

Absolute ms varies +/-2x on shared runners and throttled devices, so the
gate compares RATIOS measured in the same run (runner speed cancels):
  * flint_norm[w]    = flintc_emit_ms[w] / clang_maincpp_O0_ms   (per workload w)
  * selfhost_ratio[w]= (selfhost_parse_ms[w] + selfhost_emit_ms[w]) / flintc_emit_ms[w]
                       (the v1 self-vs-C++ ratio, kept for continuity)

Tiers: ratio > baseline*1.10 -> FAIL (exit 1); ratio > baseline*1.05 -> WARN
(exit 0). Override with PERF_GATE_WARN / PERF_GATE_FAIL env vars.
Rows with status != ok, or workloads without a baseline, are reported and
SKIPPED (not failures) — except a baselined workload that ran and FAILED,
which fails the gate: a broken compiler must not pass by being fast.

Usage:
  python3 bench/compile_time/perf_gate.py bench_result.csv
  python3 bench/compile_time/perf_gate.py --write-baseline bench_result.csv
      Print a fresh BASELINE dict (paste into this file + BASELINE.md).
"""
import csv
import os
import sys

# Baselines measured 2026-12-16, macOS arm64, LLVM 20.1.8 (see BASELINE.md).
# Regenerate with --write-baseline; keep BASELINE.md in sync.
BASELINE = {
    "flint_norm": {"dataframe": 0.0885, "driver": 0.0052, "emitter": 0.0876, "hello": 0.0027, "lexer": 0.0107, "parser": 0.0436, "prism": 0.0245},
    "selfhost_ratio": {"emitter": 0.1616, "lexer": 0.1920, "parser": 0.1849},
}
WARN_TOL = float(os.environ.get("PERF_GATE_WARN", "1.05"))
FAIL_TOL = float(os.environ.get("PERF_GATE_FAIL", "1.10"))
CONTROL = "maincpp-clangO0"


def load_rows(path):
    with open(path, newline="") as f:
        rows = list(csv.DictReader(f))
    if not rows:
        raise ValueError("empty CSV")
    need = {"workload", "tool", "phase", "wall_median_ms", "status"}
    if not need.issubset(rows[0].keys()):
        raise ValueError("CSV missing columns %s (is this a v2 bench_result.csv?)"
                         % sorted(need - set(rows[0].keys())))
    return rows


def medians(rows):
    """(workload, tool, phase) -> (median_ms, status)."""
    out = {}
    for r in rows:
        try:
            med = float(r["wall_median_ms"]) if r["wall_median_ms"] else None
        except ValueError:
            med = None
        out[(r["workload"], r["tool"], r["phase"])] = (med, r["status"])
    return out


def compute_ratios(rows):
    m = medians(rows)
    flint = {w: v[0] for (w, t, p), v in m.items() if t == "flintc" and v[0]}
    control = m.get((CONTROL, "clang", "O0-emitllvm"), (None, ""))[0]
    norms = {}
    if control:
        for w, med in flint.items():
            norms[w] = med / control
    self_ratios = {}
    for w in flint:
        parse = m.get((w, "selfhost", "parse"), (None, ""))[0]
        emit = m.get((w, "selfhost", "emit"), (None, ""))[0]
        if parse and emit:
            self_ratios[w] = (parse + emit) / flint[w]
    return norms, self_ratios, m


def check_series(name, ratios, baseline, med, tool_phase):
    failed = warned = 0
    for w in sorted(baseline):
        base = baseline[w]
        got = ratios.get(w)
        if got is None:
            # Baselined but not measured as ok: if it ran and failed, FAIL.
            st = med.get((w,) + tool_phase, (None, "missing"))[1]
            if st not in ("ok", "missing", "", None):
                print("perf-gate: %s/%s status=%s FAIL (baselined workload did not produce a number)"
                      % (name, w, st))
                failed += 1
            else:
                print("perf-gate: %s/%s no measurement%s, skip" % (name, w, ", status=" + st if st and st != "missing" else ""))
            continue
        ratio = got
        if ratio > base * FAIL_TOL:
            print("perf-gate: %s/%s ratio=%.4f baseline=%.4f (+%.1f%%) FAIL"
                  % (name, w, ratio, base, (ratio / base - 1) * 100))
            failed += 1
        elif ratio > base * WARN_TOL:
            print("perf-gate: %s/%s ratio=%.4f baseline=%.4f (+%.1f%%) WARN"
                  % (name, w, ratio, base, (ratio / base - 1) * 100))
            warned += 1
        else:
            print("perf-gate: %s/%s ratio=%.4f baseline=%.4f PASS" % (name, w, ratio, base))
    return failed, warned


def main(argv):
    write_baseline = "--write-baseline" in argv
    paths = [a for a in argv if not a.startswith("--")]
    path = paths[0] if paths else "bench_result.csv"
    try:
        rows = load_rows(path)
    except (OSError, ValueError) as e:
        print("perf-gate: cannot read %s: %s" % (path, e))
        return 2
    norms, self_ratios, med = compute_ratios(rows)
    if write_baseline:
        def fmt(d):
            return "{%s}" % ", ".join('"%s": %.4f' % (k, d[k]) for k in sorted(d))
        print("BASELINE = {")
        print('    "flint_norm": %s,' % fmt(norms))
        print('    "selfhost_ratio": %s,' % fmt(self_ratios))
        print("}")
        if not norms:
            print("# note: no flint_norm ratios (clang control missing?)", file=sys.stderr)
        return 0
    failed = warned = 0
    f1, w1 = check_series("flint_norm", norms, BASELINE.get("flint_norm", {}), med, ("flintc", "emit"))
    f2, w2 = check_series("selfhost", self_ratios, BASELINE.get("selfhost_ratio", {}), med, ("selfhost", "parse"))
    failed += f1 + f2
    warned += w1 + w2
    if failed:
        print("perf-gate: %d ratio(s) regressed >%.0f%% vs baseline (FAIL)" % (failed, (FAIL_TOL - 1) * 100))
        return 1
    if warned:
        print("perf-gate: all ratios within +%.0f%% of baseline (%d WARN)" % ((FAIL_TOL - 1) * 100, warned))
    else:
        print("perf-gate: all ratios within +%.0f%% of baseline" % ((FAIL_TOL - 1) * 100))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))