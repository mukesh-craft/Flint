#!/usr/bin/env bash
# Keryx Batch 5 gate: end-to-end Flint training (classifier example).
# Usage: bash tests/test_metal_train.sh [path/to/flintc]
set -u
FLINTC=""
if [ "$#" -ge 1 ]; then FLINTC="$1"; fi
if [ -z "$FLINTC" ]; then FLINTC="./flintc"; fi
fail=0
out=$("$FLINTC" keryx/examples/metal_classifier.fl 2>&1) || { echo "FAIL classifier crashed"; echo "$out"; exit 1; }
echo "$out"
correct=$(printf '%s\n' "$out" | grep -A1 '^correct$' | tail -n 1)
if [ "$correct" -ge 240 ] 2>/dev/null; then echo "ok accuracy $correct/256"; else echo "FAIL accuracy '$correct' < 240"; fail=1; fi
first_loss=$(printf '%s\n' "$out" | sed -n '1p')
last_loss=$(printf '%s\n' "$out" | sed -n '4p')
awk -v a="$first_loss" -v b="$last_loss" 'BEGIN{ if (b < a && b < 0.2) { print "ok loss decreased "a" -> "b } else { print "FAIL loss first="a" last="b; exit 1 } }' || fail=1
echo "metal-train gate: fail=$fail"
[ "$fail" = 0 ]
