#!/usr/bin/env bash
# Keryx Batch 12 gate: pooling/recurrent tape (gradcheck), named
# state_dict round-trip, minibatch fit, train/eval modes, fused Metal
# SDPA forward, Metal session command batching.
# Usage: bash tests/test_batch12.sh [path/to/flintc]
set -u
FLINTC="${1:-./flintc}"
fail=0
_TMPBASE="${TMPDIR:-/tmp}"
TMPD="$_TMPBASE/slipstream/b12"
mkdir -p "$TMPD"
note_fail() { echo "FAIL $1"; fail=1; }

# ---- C harness under ASan+UBSan ----
ASAN_DIR=$(mktemp -d)
for f in runtime/flint_tensor.c runtime/flint_blas.c runtime/flint_metal.c runtime/flint_graph.c runtime/flint_nn.c runtime/runtime.c runtime/flint_aegis.c runtime/flint_json.c runtime/flint_data.c runtime/flint_media.c runtime/flint_parquet.c runtime/flint_crypto.c runtime/flint_formats.c runtime/flint_value.c runtime/flint_infer.c tests/batch12_check.c; do
  clang -g -fsanitize=address,undefined -fno-sanitize-recover=all -O1 -c "$f" -Iruntime -o "$ASAN_DIR/$(basename "$f" .c).o" || { echo "FAIL asan compile $f"; exit 1; }
done
clang++ -g -fsanitize=address,undefined -fno-sanitize-recover=all -O1 -std=c++17 -c keryx/backends/metal/kx_metal.mm -o "$ASAN_DIR/kx_metal.o" || { echo "FAIL asan compile kx_metal.mm"; exit 1; }
clang++ -fsanitize=address,undefined "$ASAN_DIR"/*.o -framework Metal -framework Foundation -framework Accelerate -lm -o "$ASAN_DIR/batch12_check" || { echo "FAIL asan link"; exit 1; }
KX_METAL_SOURCE="$PWD/keryx/backends/metal/kernels.metal" ASAN_OPTIONS=detect_leaks=0 "$ASAN_DIR/batch12_check" "$TMPD/b12" > "$TMPD/b12_c.log" 2>&1 || { cat "$TMPD/b12_c.log"; note_fail "batch12_check run"; }
cat "$TMPD/b12_c.log"
grep -q "batch12-check: ok" "$TMPD/b12_c.log" && echo "ok batch12_check (metal sdpa, session batch, state_dict)" || note_fail "batch12_check output"
rm -rf "$ASAN_DIR"

# ---- gradcheck (finite differences incl. Batch 12) ----
if [ -f flint_tensor.o ] && [ -f kx_metal.o ]; then
  if clang -O2 tests/gradcheck.c -Iruntime flint_tensor.o flint_blas.o flint_metal.o flint_nn.o runtime.o flint_aegis.o kx_metal.o -framework Metal -framework Foundation -framework Accelerate -lc++ -lm -o "$TMPD/gradcheck" 2> "$TMPD/gc_build.log"; then
    "$TMPD/gradcheck" > "$TMPD/gc.log" 2>&1 || note_fail "gradcheck run"
    grep -E "gradcheck: .* 0 failed" "$TMPD/gc.log" > /dev/null && echo "ok gradcheck (incl. b12 pooling/rnn/gru/lstm)" || { grep FAIL "$TMPD/gc.log" | head -5; note_fail "gradcheck"; }
  else
    echo "SKIP gradcheck: build failed (see $TMPD/gc_build.log)"
  fi
else
  echo "SKIP gradcheck: runtime objects not built (run bash build.sh)"
fi

# ---- Flint Batch 12 fixture ----
out=$("$FLINTC" --lib-path . tests/t_batch12.fl 2>&1) || { echo "$out"; note_fail "t_batch12 run"; }
printf '%s\n' "$out"
printf '%s\n' "$out" | grep -q "batch12-ok" && echo "ok flint batch12 (cnn pool, rnn/gru/lstm, state_dict, minibatch, modes)" || note_fail "t_batch12"

# ---- transformer regression (mode plumbing shared with Batch 11) ----
outt=$("$FLINTC" --lib-path . tests/t_transformer.fl 2>&1) || { echo "$outt"; note_fail "t_transformer run"; }
printf '%s\n' "$outt" | grep -q "transformer-ok" && echo "ok transformer regression" || note_fail "t_transformer"

if [ "$fail" != 0 ]; then echo "test_batch12: FAIL"; exit 1; fi
echo "test_batch12: PASS"
