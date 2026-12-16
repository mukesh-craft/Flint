#!/usr/bin/env bash
# Flint agent benchmark: run each task's solution.fl (or reference.fl with
# --reference) and byte-compare its output against expected.txt.
# Tasks may ship input.txt, fed on stdin. Each run is capped at
# AGENT_BENCH_TIMEOUT seconds (default 30) when `timeout`/`gtimeout` exists.
# Usage: bash agent-bench/check.sh [--reference] [path/to/flintc]
#   (default flintc: ./flintc; a task without the mode's source file SKIPs)
# Exit 0 only when at least one task ran and none failed.
set -u
MODE=solution
FLINTC=./flintc
for arg in "$@"; do
    case "$arg" in
        --reference) MODE=reference ;;
        *) FLINTC="$arg" ;;
    esac
done
TIMEOUT_BIN=""
if command -v timeout >/dev/null 2>&1; then TIMEOUT_BIN=timeout
elif command -v gtimeout >/dev/null 2>&1; then TIMEOUT_BIN=gtimeout; fi
LIMIT="${AGENT_BENCH_TIMEOUT:-30}"
run_one() { # $1=source $2=input-file-or-empty $3=output-file
    if [ -n "$TIMEOUT_BIN" ]; then
        if [ -n "$2" ]; then "$TIMEOUT_BIN" "$LIMIT" "$FLINTC" "$1" < "$2" > "$3" 2>&1
        else "$TIMEOUT_BIN" "$LIMIT" "$FLINTC" "$1" > "$3" 2>&1; fi
    else
        if [ -n "$2" ]; then "$FLINTC" "$1" < "$2" > "$3" 2>&1
        else "$FLINTC" "$1" > "$3" 2>&1; fi
    fi
}
pass=0; fail=0; skipped=0; total_sec=0
got_file=$(mktemp)
trap 'rm -f "$got_file"' EXIT
for d in $(printf '%s\n' agent-bench/task-* | sort -t- -k3,3n); do
    [ -d "$d" ] || continue
    name="$(basename "$d")"
    src="$d/$MODE.fl"
    if [ ! -f "$src" ]; then echo "SKIP $name (no $MODE.fl)"; skipped=$((skipped+1)); continue; fi
    input=""
    [ -f "$d/input.txt" ] && input="$d/input.txt"
    start=$(date +%s)
    run_one "$src" "$input" "$got_file"; rc=$?
    end=$(date +%s); dur=$((end-start)); total_sec=$((total_sec+dur))
    if [ $rc -ne 0 ]; then
        echo "FAIL $name (exit $rc, ${dur}s)"; head -n 3 "$got_file"; fail=$((fail+1))
    elif cmp -s "$got_file" "$d/expected.txt"; then
        echo "PASS $name (${dur}s)"; pass=$((pass+1))
    else
        echo "FAIL $name (output mismatch, ${dur}s)"
        echo "--- want ($d/expected.txt) ---"; cat "$d/expected.txt"
        echo "--- got ---"; head -n 20 "$got_file"; fail=$((fail+1))
    fi
done
echo "agent-bench [$MODE]: $pass passed, $fail failed, $skipped skipped (${total_sec}s total)"
[ "$fail" -eq 0 ] && [ "$pass" -gt 0 ]