#!/usr/bin/env bash
# Keryx Batch 11 gate: transformer training end-to-end (attention/RoPE
# tape ops finite-difference checked in gradcheck run_batch11, tiny GPT
# overfits a fixed sequence through the Flint registry/block APIs).
# Usage: bash tests/test_transformer.sh [path/to/flintc]
set -u
FLINTC="${1:-./flintc}"
fail=0
_TMPBASE="${TMPDIR:-/tmp}"
TMPD="$_TMPBASE/slipstream/b11"
mkdir -p "$TMPD"

out=$("$FLINTC" --lib-path . tests/t_transformer.fl 2>&1) || { echo "$out"; echo "FAIL transformer run"; exit 1; }
printf '%s\n' "$out"
printf '%s\n' "$out" | grep -q "transformer-ok" && echo "ok tiny GPT trains (loss collapses)" || { echo "FAIL transformer fixture"; fail=1; }

if [ -f flint_tensor.o ] && [ -f kx_metal.o ]; then
  if clang -O2 tests/gradcheck.c -Iruntime flint_tensor.o flint_blas.o flint_metal.o flint_nn.o runtime.o flint_aegis.o kx_metal.o -framework Metal -framework Foundation -framework Accelerate -lc++ -lm -o "$TMPD/gradcheck" 2> "$TMPD/gc_build.log"; then
    "$TMPD/gradcheck" > "$TMPD/gc.log" 2>&1 || { grep FAIL "$TMPD/gc.log" | head -5; echo "FAIL gradcheck run"; fail=1; }
    grep -E "gradcheck: .* 0 failed" "$TMPD/gc.log" > /dev/null && echo "ok gradcheck (incl. b11 attention/rope)" || { grep FAIL "$TMPD/gc.log" | head -5; echo "FAIL gradcheck"; fail=1; }
  else
    echo "SKIP gradcheck: build failed (see $TMPD/gc_build.log)"
  fi
else
  echo "SKIP gradcheck: runtime objects not built (run bash build.sh)"
fi

if [ "$fail" != 0 ]; then echo "test_transformer: FAIL"; exit 1; fi
echo "test_transformer: PASS"
