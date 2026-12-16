#!/usr/bin/env bash
# Prism MVP baseline: measure the fetch path against the local fixture server.
# Usage: bash prism/bench/run.sh [path/to/prism] [iterations]
# Output: JSONL on stdout (redirect to prism/bench/baseline.jsonl).
set -u

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
PRISM="${1:-$ROOT/prism/prism}"
ITER="${2:-5}"

now_ns() {
    local v
    v="$(date +%s%N 2>/dev/null || true)"
    case "$v" in
        ''|*[!0-9]*) python3 -c 'import time; print(time.time_ns())' ;;
        *) printf '%s\n' "$v" ;;
    esac
}

TMP="$(mktemp -d)" || { echo "prism-bench: mktemp failed" >&2; exit 1; }
PORT_FILE="$TMP/port"
BODY_FILE="$TMP/body"
SERVER_PID=""
cleanup() {
    [ -n "$SERVER_PID" ] && kill "$SERVER_PID" 2>/dev/null
    rm -rf "$TMP"
}
trap cleanup EXIT

python3 "$ROOT/prism/tests/server.py" --port 0 --port-file "$PORT_FILE" &
SERVER_PID=$!
i=0
while [ "$i" -lt 100 ]; do
    [ -s "$PORT_FILE" ] && break
    sleep 0.05
    i=$((i + 1))
done
[ -s "$PORT_FILE" ] || { echo "prism-bench: server did not start" >&2; exit 1; }
PORT="$(cat "$PORT_FILE")"
BASE="http://127.0.0.1:$PORT"

for i in $(seq 1 "$ITER"); do
    start="$(now_ns)"
    if ! "$PRISM" fetch "$BASE/hello" > "$BODY_FILE"; then
        echo "prism-bench: fetch failed on iteration $i" >&2
        exit 1
    fi
    end="$(now_ns)"
    ms=$(( (end - start) / 1000000 ))
    bytes=$(wc -c < "$BODY_FILE" | tr -d ' ')
    ts="$(date -u +%Y-%m-%dT%H:%M:%SZ)"
    printf '{"ts":"%s","command":"fetch","fixture":"hello","iteration":%d,"ms":%d,"bytes":%d}\n' \
        "$ts" "$i" "$ms" "$bytes"
done
