#!/usr/bin/env bash
# DataFrame benchmark: pure-Flint std/dataframe.fl vs pandas, same data,
# same operations, same checksums. Usage:
#   bash benchmarks/run_df_bench.sh [rows] [bench]
# rows defaults to 20000; bench defaults to all (main suite). Scaling runs:
#   bash benchmarks/run_df_bench.sh 80000 groupby
# Data files are (re)generated deterministically into benchmarks/df_*.csv
# (prefix df<suffix> when rows != 20000 so runs don't clobber each other).
set -u
cd "$(dirname "$0")/.."
ROWS="${1:-20000}"
BENCH="${2:-all}"
SUFFIX=""
if [ "$ROWS" != "20000" ]; then SUFFIX="$ROWS"; fi
PREFIX="benchmarks/df$SUFFIX"
SALES="${PREFIX}_sales.csv"
USERS="${PREFIX}_users.csv"
TARGETS="${PREFIX}_targets.csv"

python3 benchmarks/gen_df_data.py "$ROWS" "$PREFIX"
T="$(mktemp -d "${TMPDIR:-/data/data/com.termux/files/usr/tmp}/dfbench.XXXXXX" 2>/dev/null || echo "${TMPDIR:-/tmp}/dfbench.$$")"
mkdir -p "$T"

echo "== building Flint benchmark (AOT) =="
if ! timeout -s KILL 600 ./flintc --lib-path . benchmarks/df_bench.fl -o "$T/df_bench.bin" --no-run 2>"$T/build.log"; then
    echo "FAIL: df_bench.fl did not compile"; cat "$T/build.log"; exit 1
fi

echo "== Flint (pure std/dataframe.fl, AOT, $ROWS rows, bench=$BENCH) =="
FLINT_THREADS_ARG=""
if [ -n "${DF_THREADS:-}" ]; then FLINT_THREADS_ARG="--threads=$DF_THREADS"; fi
timeout -s KILL 1800 "$T/df_bench.bin" --bench="$BENCH" $FLINT_THREADS_ARG "$SALES" "$USERS" "$TARGETS" > "$T/flint.txt" 2>"$T/flint.err" || {
    echo "FAIL: flint run"; cat "$T/flint.err"; }
cat "$T/flint.txt"

echo "== pandas =="
timeout -s KILL 600 python3 benchmarks/df_bench.py "$SALES" "$USERS" "$TARGETS" --bench="$BENCH" > "$T/pandas.txt" 2>"$T/pandas.err" || {
    echo "FAIL: pandas run"; cat "$T/pandas.err"; }
cat "$T/pandas.txt"

echo "== comparison (bench flint_ms pandas_ms ratio checksum-match) =="
python3 - "$T/flint.txt" "$T/pandas.txt" <<'PY'
import sys

def load(p):
    d = {}
    for line in open(p):
        parts = line.split()
        if len(parts) >= 4:
            try:
                d[parts[0]] = (float(parts[1]), parts[2], parts[3])
            except ValueError:
                continue  # e.g. profiler report lines: "load_csv calls=2 ..."
    return d

f = load(sys.argv[1])
pd_ = load(sys.argv[2])
for name in f:
    if name not in pd_:
        print(f"{name}: MISSING in pandas")
        continue
    fm, fc1, fc2 = f[name]
    pm, pc1, pc2 = pd_[name]
    match = "OK" if (fc1 == pc1 and fc2 == pc2) else "CHECKSUM-DIFF"
    ratio = fm / pm if pm > 0 else float("inf")
    print(f"{name}: flint={fm:.1f}ms pandas={pm:.3f}ms ratio={ratio:.1f}x [{match}]")
PY
