#!/usr/bin/env bash
# Prism MVP exact-byte golden harness. Every fixture has a .dump file; a new
# fixture fails the gate until its dump is added. Perceptual frames are future
# work.
# Usage: bash prism/tests/golden.sh [path/to/prism]
set -u

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
PRISM="${1:-$ROOT/prism/prism}"
TMP="$(mktemp -d)" || { echo "FAIL: mktemp failed"; exit 1; }
trap 'rm -rf "$TMP"' EXIT

fail=0
checked=0
for fixture in "$ROOT"/prism/tests/fixtures/*.html; do
    name="$(basename "$fixture" .html)"
    expected="$ROOT/prism/tests/golden/$name.dump"
    if [ ! -f "$expected" ]; then
        echo "FAIL: missing golden for $name"
        fail=$((fail + 1))
        continue
    fi
    checked=$((checked + 1))
    out="$TMP/$name.out"
    if ! "$PRISM" dump "$fixture" > "$out" 2> "$TMP/$name.err"; then
        echo "FAIL: dump $name failed"
        fail=$((fail + 1))
    elif cmp -s "$expected" "$out"; then
        echo "ok: golden $name"
    else
        echo "FAIL: golden $name"
        diff -u "$expected" "$out" || true
        fail=$((fail + 1))
    fi
done

if [ "$checked" -eq 0 ]; then
    echo "FAIL: no golden fixtures checked"
    fail=$((fail + 1))
fi

echo "prism-golden: checked=$checked failures=$fail"
[ "$fail" -eq 0 ]
