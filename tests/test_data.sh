#!/usr/bin/env bash
# Keryx Batch 8 gate: streaming CSV/JSONL/text/TSV/Parquet readers,
# batch/shuffle/pad/mask, PPM/BMP/PNG/JPEG images + transforms, WAV/
# resample/log-mel, ffmpeg video, Flint end-to-end surface, and an
# ASan harness over every path. Usage: bash tests/test_data.sh [flintc]
set -u
FLINTC="./flintc"
if [ "$#" -ge 1 ]; then FLINTC="$1"; fi
fail=0
python3 tests/fixtures/gen_data_fixtures.py tests/fixtures || { echo "FAIL fixture generation"; exit 1; }
python3 tests/fixtures/gen_models_fixtures.py tests/fixtures || { echo "FAIL models fixture generation"; exit 1; }

# ---- Flint end-to-end demo ----
cat > /tmp/kx_data_demo.fl <<'EOF'
fn main() -> i64 {
    r = kx_open_csv("tests/fixtures/data.csv", 0)
    if r == 0 {
        println(kx_data_last_error())
        return 1
    }
    b = kx_read_batch(r, 3, 10)
    if b == 0 {
        println("FAIL batch null")
        return 1
    }
    if flt_size(b) != 9 {
        println("FAIL batch size")
        return 1
    }
    if flt_get(b, 0) != 1.0 {
        println("FAIL batch v00")
        return 1
    }
    if flt_get(b, 2) != 1.5 {
        println("FAIL batch v02")
        return 1
    }
    if flt_get(b, 8) != 3.5 {
        println("FAIL batch v22")
        return 1
    }
    kx_close_reader(r)
    flt_destroy(b)
    img = kx_load_image("tests/fixtures/tiny.ppm")
    if img == 0 {
        println("FAIL ppm null")
        return 1
    }
    if flt_size(img) != 12 {
        println("FAIL ppm size")
        return 1
    }
    if flt_get(img, 0) != 255.0 {
        println("FAIL ppm red")
        return 1
    }
    fl = kx_flip_image_h(img)
    if fl == 0 {
        println("FAIL flip null")
        return 1
    }
    if flt_get(fl, 1) != 255.0 {
        println("FAIL flip green")
        return 1
    }
    flt_destroy(img)
    flt_destroy(fl)
    wav = kx_load_wav_tensor("tests/fixtures/tone.wav")
    if wav == 0 {
        println("FAIL wav null")
        return 1
    }
    if flt_size(wav) != 8 {
        println("FAIL wav size")
        return 1
    }
    if flt_get(wav, 1) != 0.5 {
        println("FAIL wav v1")
        return 1
    }
    rs = kx_resample_audio(wav, 8000, 16000)
    if rs == 0 {
        println("FAIL resample null")
        return 1
    }
    if flt_size(rs) != 15 {
        println("FAIL resample size")
        return 1
    }
    mel = kx_mel_spectrogram(wav, 8000, 16, 8, 4)
    if mel == 0 {
        println("FAIL mel null")
        return 1
    }
    if flt_size(mel) != 4 {
        println("FAIL mel size")
        return 1
    }
    flt_destroy(wav)
    flt_destroy(rs)
    flt_destroy(mel)
    println("data-fl-ok")
    0
}
EOF
outd=$("$FLINTC" /tmp/kx_data_demo.fl 2>&1) || { echo "FAIL data demo crashed"; echo "$outd"; exit 1; }
echo "$outd"
printf '%s\n' "$outd" | grep -q "data-fl-ok" && echo "ok flint data surface (csv/batch/image/flip/wav/resample/mel)" || { echo "FAIL flint data demo"; fail=1; }

# ---- ASan harness over every reader/media path ----
ASAN_DIR=$(mktemp -d)
for f in runtime/flint_tensor.c runtime/flint_blas.c runtime/flint_metal.c runtime/flint_graph.c runtime/flint_nn.c runtime/runtime.c runtime/flint_aegis.c runtime/flint_json.c runtime/flint_data.c runtime/flint_media.c runtime/flint_parquet.c runtime/flint_bpe.c runtime/flint_sched.c runtime/flint_crypto.c runtime/flint_models.c runtime/flint_formats.c runtime/flint_value.c runtime/flint_infer.c tests/data_check.c; do
  clang -g -fsanitize=address -O1 -c "$f" -Iruntime -o "$ASAN_DIR/$(basename "$f" .c).o" || { echo "FAIL asan compile $f"; exit 1; }
done
clang++ -g -fsanitize=address -O1 -std=c++17 -c keryx/backends/metal/kx_metal.mm -o "$ASAN_DIR/kx_metal.o" || { echo "FAIL asan compile kx_metal.mm"; exit 1; }
clang++ -fsanitize=address "$ASAN_DIR"/*.o -framework Metal -framework Foundation -framework Accelerate -lm -o "$ASAN_DIR/data_check" || { echo "FAIL asan link"; exit 1; }
KX_METAL_SOURCE="$PWD/keryx/backends/metal/kernels.metal" ASAN_OPTIONS=detect_leaks=0 "$ASAN_DIR/data_check" tests/fixtures > /tmp/kx_data_asan.txt 2>&1 || { echo "FAIL asan run"; cat /tmp/kx_data_asan.txt; exit 1; }
cat /tmp/kx_data_asan.txt
grep -q "data-check: ok" /tmp/kx_data_asan.txt && echo "ok asan data harness clean" || { echo "FAIL asan harness output"; fail=1; }
rm -rf "$ASAN_DIR"

if [ "$fail" != 0 ]; then echo "test_data: FAIL"; exit 1; fi
echo "test_data: PASS"
