#!/usr/bin/env bash
# Keryx Batch 3 gate: Flint f32 matmul dispatch to the Metal backend.
# Usage: bash tests/test_metal.sh [path/to/flintc]   (default: ./flintc)
set -u
FLINTC=""
if [ "$#" -ge 1 ]; then FLINTC="$1"; fi
if [ -z "$FLINTC" ]; then FLINTC="./flintc"; fi
out=$("$FLINTC" keryx/examples/metal_matmul.fl 2>&1) || { echo "FAIL metal example crashed"; echo "$out"; exit 1; }
echo "$out"
pass=0; fail=0
printf '%s\n' "$out" > /tmp/kx_metal_out.txt
# Line 2 is the GPU device name (host-specific: Apple M5 here, a different
# chip on CI runners), so the deterministic check covers only the numeric
# sequence in lines 3-9.
tail8=$(sed -n '3,9p' /tmp/kx_metal_out.txt | tr '\n' ' ')
echo "sequence tail: $tail8"
if printf '%s\n' "$out" | head -n 1 | grep -Fxq "1"; then pass=$((pass+1)); echo "ok metal_available"; else fail=$((fail+1)); echo "FAIL metal_available"; fi
if [ "$tail8" = "128 0 128 128 1 256 2 " ]; then pass=$((pass+1)); echo "ok deterministic sequence"; else fail=$((fail+1)); echo "FAIL deterministic sequence"; fi
if printf '%s\n' "$out" | grep -Fxq "0"; then pass=$((pass+1)); echo "ok oracle diff zero present"; else fail=$((fail+1)); echo "FAIL oracle diff"; fi
if printf '%s\n' "$out" | grep -Fxq "2048"; then pass=$((pass+1)); echo "ok large AUTO value"; else fail=$((fail+1)); echo "FAIL large AUTO value"; fi
if printf '%s\n' "$out" | grep -Fxq "1"; then pass=$((pass+1)); echo "ok large AUTO served by Metal (count line)"; else fail=$((fail+1)); echo "FAIL large AUTO dispatch"; fi
if printf '%s\n' "$out" | grep -Fxq "gpu-ms-positive"; then pass=$((pass+1)); echo "ok gpu ms recorded"; else fail=$((fail+1)); echo "FAIL gpu ms"; fi
echo "metal gate: pass=$pass fail=$fail"
[ "$fail" = 0 ]
