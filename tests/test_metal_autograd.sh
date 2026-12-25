#!/usr/bin/env bash
# Keryx Batch 4 gate: Metal autograd backward == CPU tape backward.
# Same deterministic program run with FLINT_METAL_AUTOGRAD=0 and =1;
# gradient samples must agree numerically and the Metal run must
# report backward dispatches. Usage: bash tests/test_metal_autograd.sh [flintc]
set -u
FLINTC=""
if [ "$#" -ge 1 ]; then FLINTC="$1"; fi
if [ -z "$FLINTC" ]; then FLINTC="./flintc"; fi
fail=0
FLINT_METAL_AUTOGRAD=0 "$FLINTC" keryx/examples/metal_autograd.fl > /tmp/kx_ag_cpu.txt 2>&1 || { echo "FAIL cpu run crashed"; cat /tmp/kx_ag_cpu.txt; exit 1; }
"$FLINTC" keryx/examples/metal_autograd.fl > /tmp/kx_ag_metal.txt 2>&1 || { echo "FAIL metal run crashed"; cat /tmp/kx_ag_metal.txt; exit 1; }
echo "cpu:   $(tr '\n' ' ' < /tmp/kx_ag_cpu.txt)"
echo "metal: $(tr '\n' ' ' < /tmp/kx_ag_metal.txt)"
cpu_calls=$(tail -n 1 /tmp/kx_ag_cpu.txt)
metal_calls=$(tail -n 1 /tmp/kx_ag_metal.txt)
if [ "$cpu_calls" = "0" ]; then echo "ok autograd off: no metal backward dispatches"; else echo "FAIL cpu run dispatched $cpu_calls metal backwards"; fail=1; fi
if [ "$metal_calls" -gt 0 ] 2>/dev/null; then echo "ok autograd on: $metal_calls metal backward dispatches"; else echo "FAIL metal run dispatched no backwards (got '$metal_calls')"; fail=1; fi
sed -n '2,7p' /tmp/kx_ag_cpu.txt > /tmp/kx_ag_cpu_vals.txt
sed -n '2,7p' /tmp/kx_ag_metal.txt > /tmp/kx_ag_metal_vals.txt
awk 'NR==FNR{c[++n]=$1+0; next} {m[++k]=$1+0} END{
  if (n != k || n == 0) { print "FAIL value count cpu="n" metal="k; exit 1 }
  for (i = 1; i <= n; i++) {
    d = c[i] - m[i]; if (d < 0) d = -d
    tol = 0.001 + 0.002 * (c[i] < 0 ? -c[i] : c[i])
    if (d > tol) { printf "FAIL grad[%d] cpu=%.6g metal=%.6g tol=%.3g\n", i, c[i], m[i], tol; exit 1 }
  }
  print "ok gradients agree within tolerance"
}' /tmp/kx_ag_cpu_vals.txt /tmp/kx_ag_metal_vals.txt || fail=1
echo "metal-autograd gate: fail=$fail"
[ "$fail" = 0 ]
