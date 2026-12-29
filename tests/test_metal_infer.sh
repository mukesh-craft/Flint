#!/usr/bin/env bash
# Keryx Batch 7 gate: safetensors + GGUF loading, numeric logits vs numpy
# reference, deterministic generation, ONNX import, serve endpoint, and
# clean failures on bad inputs. Usage: bash tests/test_metal_infer.sh [flintc]
set -u
FLINTC=""
if [ "$#" -ge 1 ]; then FLINTC="$1"; fi
if [ -z "$FLINTC" ]; then FLINTC="./flintc"; fi
fail=0
python3 tests/fixtures/gen_infer_fixtures.py tests/fixtures || { echo "FAIL fixture generation"; exit 1; }

cmp_logits() { # cmp_logits <actual-file> <expected-file> <label>
  awk -v ef="$2" 'BEGIN{
    n=0; while ((getline line < ef) > 0 && n < 3) { exv[++n] = line + 0 }
    close(ef)
  }
  /^logits$/{f=1; c=0; next}
  f && c < 3 { got[++c] = $1 + 0 }
  END{
    if (c != 3) { print "FAIL "label": expected 3 logits"; exit 1 }
    for (i = 1; i <= 3; i++) {
      d = exv[i] - got[i]; if (d < 0) d = -d
      tol = 0.002 + 0.005 * (exv[i] < 0 ? -exv[i] : exv[i])
      if (d > tol) { printf "FAIL %s logit[%d] got=%.6g want=%.6g tol=%.3g\n", label, i, got[i], exv[i], tol; exit 1 }
    }
    print "ok "label" logits match reference"
  }' "$1" || fail=1
}

# ---- safetensors demo ----
out1=$("$FLINTC" keryx/examples/metal_infer_demo.fl 2>&1) || { echo "FAIL safetensors demo crashed"; echo "$out1"; exit 1; }
printf '%s\n' "$out1" > /tmp/kx_infer_out1.txt
echo "$out1"
printf '%s\n' "$out1" | grep -qi "llama" && echo "ok safetensors info" || { echo "FAIL safetensors info"; fail=1; }
cmp_logits /tmp/kx_infer_out1.txt tests/fixtures/expected_logits.txt "safetensors"
gen1=$(printf '%s\n' "$out1" | grep -A1 '^gen$' | tail -n 1)
out2=$("$FLINTC" keryx/examples/metal_infer_demo.fl 2>&1)
gen2=$(printf '%s\n' "$out2" | grep -A1 '^gen$' | tail -n 1)
if [ -n "$gen1" ] && [ "$gen1" = "$gen2" ]; then echo "ok deterministic generation: '$gen1'"; else echo "FAIL generation mismatch '$gen1' vs '$gen2'"; fail=1; fi

# ---- GGUF demo (inline program) ----
cat > /tmp/kx_gguf_demo.fl <<'EOF'
fn main() -> i64 {
    m = kx_load("tests/fixtures/tiny_llama_gguf/model.gguf", "none")
    if m == 0 {
        println("load failed")
        println(kx_last_error())
        return 1
    }
    println(kx_info(m))
    lg = kx_logits(m, "A")
    println("logits")
    print(flt_get(lg, 0))
    print(flt_get(lg, 1))
    print(flt_get(lg, 2))
    kx_model_free(m)
    0
}
EOF
outg=$("$FLINTC" /tmp/kx_gguf_demo.fl 2>&1) || { echo "FAIL gguf demo crashed"; echo "$outg"; exit 1; }
printf '%s\n' "$outg" > /tmp/kx_infer_gguf.txt
echo "$outg"
printf '%s\n' "$outg" | grep -q "format=gguf" && echo "ok gguf info" || { echo "FAIL gguf info"; fail=1; }
cmp_logits /tmp/kx_infer_gguf.txt tests/fixtures/expected_logits_gguf.txt "gguf-q8_0"

# ---- ONNX demo (inline program) ----
cat > /tmp/kx_onnx_demo.fl <<'EOF'
fn main() -> i64 {
    m = kx_onnx_load("tests/fixtures/tiny_gemm.onnx")
    if m == 0 {
        println("onnx load failed")
        println(kx_last_error())
        return 1
    }
    x = flt_create_f32_2d(2, 3)
    flt_set(x, 0, 1.0)
    flt_set(x, 1, 2.0)
    flt_set(x, 2, 3.0)
    flt_set(x, 3, 0.5)
    flt_set(x, 4, -1.0)
    flt_set(x, 5, 2.0)
    y = kx_onnx_run(m, x)
    println("y")
    print(flt_get(y, 0))
    print(flt_get(y, 1))
    print(flt_get(y, 2))
    print(flt_get(y, 3))
    kx_onnx_free(m)
    0
}
EOF
outo=$("$FLINTC" /tmp/kx_onnx_demo.fl 2>&1) || { echo "FAIL onnx demo crashed"; echo "$outo"; exit 1; }
echo "$outo"
printf '%s\n' "$outo" | grep -A4 '^y$' | tail -n 4 > /tmp/kx_onnx_vals.txt
awk 'BEGIN{ split("4.5 0 3 0", e, " "); i=0 } { i++; d=$1-e[i]; if(d<0)d=-d; if(d>0.0001){printf "FAIL onnx y[%d]=%s want %s\n", i, $1, e[i]; exit 1} } END{ if(i!=4){print "FAIL onnx value count "i; exit 1} print "ok onnx gemm+relu exact" }' /tmp/kx_onnx_vals.txt || fail=1


# ---- BERT encoder embed (inline program) ----
cat > /tmp/kx_bert_demo.fl <<'EOF2'
fn main() -> i64 {
    m = kx_load("tests/fixtures/tiny_bert", "none")
    if m == 0 {
        println("load failed")
        println(kx_last_error())
        return 1
    }
    println(kx_info(m))
    e = kx_embed(m, "AB")
    println("embed")
    print(flt_get(e, 0))
    print(flt_get(e, 1))
    print(flt_get(e, 2))
    kx_model_free(m)
    0
}
EOF2
outbe=$("$FLINTC" /tmp/kx_bert_demo.fl 2>&1) || { echo "FAIL bert demo crashed"; echo "$outbe"; exit 1; }
printf '%s\n' "$outbe" > /tmp/kx_infer_bert.txt
echo "$outbe"
printf '%s\n' "$outbe" | grep -qi "bert" && echo "ok bert info" || { echo "FAIL bert info"; fail=1; }
awk -v ef="tests/fixtures/expected_embed.txt" 'BEGIN{
  n=0; while ((getline line < ef) > 0 && n < 3) { exv[++n] = line + 0 }
  close(ef)
}
/^embed$/{f=1; c=0; next}
f && c < 3 { got[++c] = $1 + 0 }
END{
  if (c != 3) { print "FAIL bert embed count"; exit 1 }
  for (i = 1; i <= 3; i++) {
    d = exv[i] - got[i]; if (d < 0) d = -d
    tol = 0.002 + 0.005 * (exv[i] < 0 ? -exv[i] : exv[i])
    if (d > tol) { printf "FAIL bert embed[%d] got=%.6g want=%.6g tol=%.3g\n", i, got[i], exv[i], tol; exit 1 }
  }
  print "ok bert embed matches reference"
}' /tmp/kx_infer_bert.txt || fail=1


# ---- BF16 + Qwen fixtures (inline programs) ----
cat > /tmp/kx_bf16_demo.fl <<'EOF3'
fn main() -> i64 {
    m = kx_load("tests/fixtures/tiny_llama_bf16", "none")
    if m == 0 {
        println("load failed")
        println(kx_last_error())
        return 1
    }
    println(kx_info(m))
    lg = kx_logits(m, "A")
    println("logits")
    print(flt_get(lg, 0))
    print(flt_get(lg, 1))
    print(flt_get(lg, 2))
    kx_model_free(m)
    0
}
EOF3
outbf=$("$FLINTC" /tmp/kx_bf16_demo.fl 2>&1) || { echo "FAIL bf16 demo crashed"; echo "$outbf"; exit 1; }
printf '%s\n' "$outbf" > /tmp/kx_infer_bf16.txt
echo "$outbf"
cmp_logits /tmp/kx_infer_bf16.txt tests/fixtures/expected_logits_bf16.txt "bf16"

cat > /tmp/kx_qwen_demo.fl <<'EOF4'
fn main() -> i64 {
    m = kx_load("tests/fixtures/tiny_qwen", "none")
    if m == 0 {
        println("load failed")
        println(kx_last_error())
        return 1
    }
    println(kx_info(m))
    lg = kx_logits(m, "AB")
    println("logits")
    print(flt_get(lg, 0))
    print(flt_get(lg, 1))
    print(flt_get(lg, 2))
    kx_model_free(m)
    0
}
EOF4
outqw=$("$FLINTC" /tmp/kx_qwen_demo.fl 2>&1) || { echo "FAIL qwen demo crashed"; echo "$outqw"; exit 1; }
printf '%s\n' "$outqw" > /tmp/kx_infer_qwen.txt
echo "$outqw"
cmp_logits /tmp/kx_infer_qwen.txt tests/fixtures/expected_logits_qwen2.txt "qwen2-qknorm"


# ---- GGUF K-quant fixture (inline program) ----
cat > /tmp/kx_ggufk_demo.fl <<'EOF5'
fn main() -> i64 {
    m = kx_load("tests/fixtures/tiny_llama_ggufk/model.gguf", "none")
    if m == 0 {
        println("load failed")
        println(kx_last_error())
        return 1
    }
    println(kx_info(m))
    lg = kx_logits(m, "A")
    println("logits")
    print(flt_get(lg, 0))
    print(flt_get(lg, 1))
    print(flt_get(lg, 2))
    kx_model_free(m)
    0
}
EOF5
outk=$("$FLINTC" /tmp/kx_ggufk_demo.fl 2>&1) || { echo "FAIL ggufk demo crashed"; echo "$outk"; exit 1; }
printf '%s\n' "$outk" > /tmp/kx_infer_ggufk.txt
echo "$outk"
cmp_logits /tmp/kx_infer_ggufk.txt tests/fixtures/expected_logits_ggufk.txt "ggufk"

# ---- Mixtral MoE fixture (inline program) ----
cat > /tmp/kx_mixtral_demo.fl <<'EOF6'
fn main() -> i64 {
    m = kx_load("tests/fixtures/tiny_mixtral", "none")
    if m == 0 {
        println("load failed")
        println(kx_last_error())
        return 1
    }
    println(kx_info(m))
    lg = kx_logits(m, "A")
    println("logits")
    print(flt_get(lg, 0))
    print(flt_get(lg, 1))
    print(flt_get(lg, 2))
    kx_model_free(m)
    0
}
EOF6
outm=$("$FLINTC" /tmp/kx_mixtral_demo.fl 2>&1) || { echo "FAIL mixtral demo crashed"; echo "$outm"; exit 1; }
printf '%s\n' "$outm" > /tmp/kx_infer_mixtral.txt
echo "$outm"
cmp_logits /tmp/kx_infer_mixtral.txt tests/fixtures/expected_logits_mixtral.txt "mixtral"

# ---- SentencePiece tokenizer fixture ----
cat > /tmp/kx_sp_demo.fl <<'EOF7'
fn main() -> i64 {
    m = kx_load("tests/fixtures/tiny_llama_sp/model.gguf", "none")
    if m == 0 {
        println("load failed")
        println(kx_last_error())
        return 1
    }
    println(kx_info(m))
    ids = kx_encode(m, "hello world")
    println("ids")
    mut i: i64 = 0
    while i < flt_size(ids) {
        print(flt_get(ids, i))
        i = i + 1
    }
    kx_model_free(m)
    0
}
EOF7
outsp=$("$FLINTC" /tmp/kx_sp_demo.fl 2>&1) || { echo "FAIL sp demo crashed"; echo "$outsp"; exit 1; }
printf '%s\n' "$outsp" > /tmp/kx_infer_sp.txt
echo "$outsp"
sp_got=$(printf '%s\n' "$outsp" | grep -A4 '^ids$' | tail -n 2 | tr '\n' ' ' | sed 's/ *$//')
sp_want=$(cat tests/fixtures/expected_ids_sp.txt)
if [ "$sp_got" = "$sp_want" ]; then echo "ok sp encode: $sp_got"; else echo "FAIL sp encode got '$sp_got' want '$sp_want'"; fail=1; fi

# ---- WordPiece tokenizer fixture ----
cat > /tmp/kx_wp_demo.fl <<'EOF8'
fn main() -> i64 {
    m = kx_load("tests/fixtures/tiny_bert_wp", "none")
    if m == 0 {
        println("load failed")
        println(kx_last_error())
        return 1
    }
    println(kx_info(m))
    ids = kx_encode(m, "hellos world")
    println("ids")
    mut i: i64 = 0
    while i < flt_size(ids) {
        print(flt_get(ids, i))
        i = i + 1
    }
    e = kx_embed(m, "AB")
    println("embed")
    print(flt_get(e, 0))
    print(flt_get(e, 1))
    print(flt_get(e, 2))
    kx_model_free(m)
    0
}
EOF8
outwp=$("$FLINTC" /tmp/kx_wp_demo.fl 2>&1) || { echo "FAIL wp demo crashed"; echo "$outwp"; exit 1; }
printf '%s\n' "$outwp" > /tmp/kx_infer_wp.txt
echo "$outwp"
wp_got=$(printf '%s\n' "$outwp" | grep -A3 '^ids$' | tail -n 3 | tr '\n' ' ' | sed 's/ *$//')
if [ "$wp_got" = "65 66 67" ]; then echo "ok wp encode: $wp_got"; else echo "FAIL wp encode got '$wp_got' want '65 66 67'"; fail=1; fi
awk -v ef="tests/fixtures/expected_embed_wp.txt" 'BEGIN{
  n=0; while ((getline line < ef) > 0 && n < 3) { exv[++n] = line + 0 }
  close(ef)
}
/^embed$/{f=1; c=0; next}
f && c < 3 { got[++c] = $1 + 0 }
END{
  if (c != 3) { print "FAIL wp embed count"; exit 1 }
  for (i = 1; i <= 3; i++) {
    d = exv[i] - got[i]; if (d < 0) d = -d
    tol = 0.002 + 0.005 * (exv[i] < 0 ? -exv[i] : exv[i])
    if (d > tol) { printf "FAIL wp embed[%d] got=%.6g want=%.6g\n", i, got[i], exv[i]; exit 1 }
  }
  print "ok wp embed matches reference"
}' /tmp/kx_infer_wp.txt || fail=1

# ---- ASan harness over every load/generate/embed/onnx path ----
ASAN_DIR=$(mktemp -d)
for f in runtime/flint_tensor.c runtime/flint_blas.c runtime/flint_metal.c runtime/flint_graph.c runtime/flint_nn.c runtime/runtime.c runtime/flint_aegis.c runtime/flint_json.c runtime/flint_formats.c runtime/flint_value.c runtime/flint_infer.c tests/infer_check.c; do
  clang -g -fsanitize=address -O1 -c "$f" -Iruntime -o "$ASAN_DIR/$(basename "$f" .c).o" || { echo "FAIL asan compile $f"; exit 1; }
done
clang++ -g -fsanitize=address -O1 -std=c++17 -c keryx/backends/metal/kx_metal.mm -o "$ASAN_DIR/kx_metal.o" || { echo "FAIL asan compile kx_metal.mm"; exit 1; }
clang++ -fsanitize=address "$ASAN_DIR"/*.o -framework Metal -framework Foundation -framework Accelerate -lm -o "$ASAN_DIR/infer_check" || { echo "FAIL asan link"; exit 1; }
KX_METAL_SOURCE="$PWD/keryx/backends/metal/kernels.metal" ASAN_OPTIONS=detect_leaks=0 "$ASAN_DIR/infer_check" tests/fixtures > /tmp/kx_asan_final.txt 2>&1 || { echo "FAIL asan run"; cat /tmp/kx_asan_final.txt; exit 1; }
grep -q "infer-check: ok" /tmp/kx_asan_final.txt && echo "ok asan infer harness clean" || { echo "FAIL asan harness output"; cat /tmp/kx_asan_final.txt; fail=1; }
rm -rf "$ASAN_DIR"

# ---- bad inputs must fail cleanly ----
cat > /tmp/kx_bad_demo.fl <<'EOF'
fn main() -> i64 {
    m1 = kx_load("tests/fixtures/does-not-exist", "none")
    if m1 != 0 {
        println("FAIL nonexistent path loaded")
        return 1
    }
    println(kx_last_error())
    m2 = kx_load("tests/fixtures/tiny_gemm.onnx", "none")
    if m2 != 0 {
        println("FAIL onnx bytes loaded as weights")
        return 1
    }
    println(kx_last_error())
    println("bad-inputs-ok")
    0
}
EOF
outb=$("$FLINTC" /tmp/kx_bad_demo.fl 2>&1) || { echo "FAIL bad-input demo crashed"; echo "$outb"; exit 1; }
printf '%s\n' "$outb" | grep -q "bad-inputs-ok" && echo "ok bad inputs rejected cleanly" || { echo "FAIL bad inputs: $outb"; fail=1; }

# ---- serve endpoint ----
"$FLINTC" keryx/examples/metal_serve.fl > /tmp/kx_serve.log 2>&1 &
SRVPID=$!
resp=""
for try in 1 2 3 4 5 6 7 8 9 10; do
  sleep 1
  resp=$(curl -s -m 3 -X POST http://127.0.0.1:18741/generate -H 'Content-Type: application/json' -d '{"prompt":"A","max_tokens":4}' 2>/dev/null || true)
  if [ -n "$resp" ]; then break; fi
done
kill $SRVPID 2>/dev/null
wait $SRVPID 2>/dev/null
echo "serve response: $resp"
printf '%s' "$resp" | grep -q '"text"' && echo "ok serve POST /generate" || { echo "FAIL serve response"; cat /tmp/kx_serve.log; fail=1; }

echo "metal-infer gate: fail=$fail"
[ "$fail" = 0 ]
