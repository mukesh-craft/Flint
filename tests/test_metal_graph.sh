#!/usr/bin/env bash
# Keryx Batch 6 gate: compiled graph agrees with eager, is fused, not slower.
# Usage: bash tests/test_metal_graph.sh [path/to/flintc]
set -u
FLINTC=""
if [ "$#" -ge 1 ]; then FLINTC="$1"; fi
if [ -z "$FLINTC" ]; then FLINTC="./flintc"; fi
fail=0
out=$("$FLINTC" keryx/examples/metal_graph.fl 2>&1) || { echo "FAIL graph example crashed"; echo "$out"; exit 1; }
echo "$out"
getval() { printf '%s\n' "$out" | grep -A1 "^$1$" | tail -n 1; }
eager_ms=$(getval eager_ms); graph_ms=$(getval graph_ms)
eager_sum=$(getval eager_sum); graph_sum=$(getval graph_sum)
fused=$(getval fused); peak=$(getval peak)
if [ "$fused" -ge 1 ] 2>/dev/null; then echo "ok fused nodes: $fused"; else echo "FAIL fused='$fused'"; fail=1; fi
if [ "$peak" -gt 0 ] 2>/dev/null; then echo "ok peak bytes planned: $peak"; else echo "FAIL peak='$peak'"; fail=1; fi
awk -v a="$eager_sum" -v b="$graph_sum" 'BEGIN{ d=a-b; if(d<0)d=-d; tol=0.01+0.002*(a<0?-a:a); if(d<=tol){print "ok sums agree"} else {printf "FAIL sums eager=%s graph=%s tol=%g\n", a, b, tol; exit 1} }' || fail=1
awk -v e="$eager_ms" -v g="$graph_ms" 'BEGIN{ if (g <= e) { print "ok graph not slower: "g"ms <= "e"ms" } else { printf "FAIL graph slower: %sms > %sms\n", g, e; exit 1 } }' || fail=1
echo "metal-graph gate: fail=$fail"
[ "$fail" = 0 ]
