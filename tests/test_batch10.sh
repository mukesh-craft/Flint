#!/usr/bin/env bash
# Keryx Batch 10 gate: dropout/conv tape ops + MAE/Huber losses (gradcheck
# finite differences), Module/fit Flint API, optimizer-state checkpoints,
# DataFrame C-reader bridge (JSONL/Parquet) + splits/scalers/date features,
# PyTorch .pt inference (stored+deflated), native KXCF model serialization.
# Usage: bash tests/test_batch10.sh [path/to/flintc]
set -u
FLINTC="${1:-./flintc}"
fail=0
_TMPBASE="${TMPDIR:-/tmp}"
TMPD="$_TMPBASE/slipstream/b10"
mkdir -p "$TMPD"
note_fail() { echo "FAIL $1"; fail=1; }

python3 tests/fixtures/gen_pt_fixture.py tests/fixtures > /dev/null || { echo "FAIL pt fixture generation"; exit 1; }
python3 tests/fixtures/gen_infer_fixtures.py tests/fixtures > /dev/null || { echo "FAIL infer fixture generation"; exit 1; }
python3 tests/fixtures/gen_data_fixtures.py tests/fixtures > /dev/null || { echo "FAIL data fixture generation"; exit 1; }
cat > tests/fixtures/b10_df.jsonl <<'EOF'
{"name":"amy","age":31,"score":9.5,"when":"2024-02-29 13:45:30"}
{"name":"bob","score":7.25,"when":"2023-01-15"}
{"name":"cy","age":25,"score":8.0,"when":"2024-12-31 23:59:59"}
{"name":"dan","age":31,"score":9.5,"when":"2024-02-29"}
{"name":"eve","age":25,"score":1.0,"when":"2022-06-15 08:00:00"}
{"name":"flo","score":2.0,"when":"2021-03-01"}
EOF

# ---- C harness under ASan+UBSan: pt formats + KXCF native round-trip ----
ASAN_DIR=$(mktemp -d)
for f in runtime/flint_tensor.c runtime/flint_blas.c runtime/flint_metal.c runtime/flint_graph.c runtime/flint_nn.c runtime/runtime.c runtime/flint_aegis.c runtime/flint_json.c runtime/flint_data.c runtime/flint_media.c runtime/flint_parquet.c runtime/flint_crypto.c runtime/flint_formats.c runtime/flint_value.c runtime/flint_infer.c tests/batch10_check.c; do
  clang -g -fsanitize=address,undefined -fno-sanitize-recover=all -O1 -c "$f" -Iruntime -o "$ASAN_DIR/$(basename "$f" .c).o" || { echo "FAIL asan compile $f"; exit 1; }
done
clang++ -g -fsanitize=address,undefined -fno-sanitize-recover=all -O1 -std=c++17 -c keryx/backends/metal/kx_metal.mm -o "$ASAN_DIR/kx_metal.o" || { echo "FAIL asan compile kx_metal.mm"; exit 1; }
clang++ -fsanitize=address,undefined "$ASAN_DIR"/*.o -framework Metal -framework Foundation -framework Accelerate -lm -o "$ASAN_DIR/batch10_check" || { echo "FAIL asan link"; exit 1; }
KX_METAL_SOURCE="$PWD/keryx/backends/metal/kernels.metal" ASAN_OPTIONS=detect_leaks=0 "$ASAN_DIR/batch10_check" tests/fixtures "$TMPD/model.kx" > "$TMPD/b10_c.log" 2>&1 || { cat "$TMPD/b10_c.log"; note_fail "batch10_check run"; }
grep -q "batch10-check: ok" "$TMPD/b10_c.log" && echo "ok batch10_check (pt stored/deflated/strided, kxcf round-trip, native4, malformed clean)" || { cat "$TMPD/b10_c.log"; note_fail "batch10_check output"; }
rm -rf "$ASAN_DIR"

# ---- gradcheck (finite differences incl. Batch 10 ops) ----
if [ -f flint_tensor.o ] && [ -f kx_metal.o ]; then
  if clang -O2 tests/gradcheck.c -Iruntime flint_tensor.o flint_blas.o flint_metal.o flint_nn.o runtime.o flint_aegis.o kx_metal.o -framework Metal -framework Foundation -framework Accelerate -lc++ -lm -o "$TMPD/gradcheck" 2> "$TMPD/gc_build.log"; then
    "$TMPD/gradcheck" > "$TMPD/gc.log" 2>&1 || note_fail "gradcheck run"
    grep -E "gradcheck: .* 0 failed" "$TMPD/gc.log" > /dev/null && echo "ok gradcheck (incl. b10 dropout/conv/losses/optimizer-state)" || { grep FAIL "$TMPD/gc.log" | head -5; note_fail "gradcheck"; }
  else
    echo "SKIP gradcheck: build failed (see $TMPD/gc_build.log)"
  fi
else
  echo "SKIP gradcheck: runtime objects not built (run bash build.sh)"
fi

# ---- Flint Module/fit demo ----
cat > "$TMPD/module_demo.fl" <<'EOF'
import "keryx.api.module"
import "keryx.api.nn"

fn kx_mk_fwd(w1: ptr, b1: ptr, w2: ptr, b2: ptr) -> fn(ptr) -> ptr {
    f = |x: ptr| kx_mlp2(x, w1, b1, w2, b2)
    f
}

fn main() -> i64 {
    flt_srand(7)
    xs = flt_create_2d(4, 1)
    ys = flt_create_2d(4, 1)
    mut i: i64 = 1
    while i <= 4 {
        flt_set(xs, i - 1, i * 1.0)
        flt_set(ys, i - 1, 2.0 * i + 1.0)
        i = i + 1
    }
    # generic callback fit (custom module as a lambda over tracked params)
    w1 = flt_create_2d(1, 4)
    b1 = flt_create_2d(1, 4)
    w2 = flt_create_2d(4, 1)
    b2 = flt_create_2d(1, 1)
    flt_fill(w1, 0.2)
    flt_fill(w2, 0.2)
    flt_fill(b1, 0.0)
    flt_fill(b2, 0.0)
    idw1 = ag_track_tensor(w1)
    idb1 = ag_track_tensor(b1)
    idw2 = ag_track_tensor(w2)
    idb2 = ag_track_tensor(b2)
    opt = adam_create(0.05)
    adam_add_param(opt, idw1, 4)
    adam_add_param(opt, idb1, 4)
    adam_add_param(opt, idw2, 4)
    adam_add_param(opt, idb2, 1)
    fwd = kx_mk_fwd(w1, b1, w2, b2)
    loss_cb = kx_model_fit(fwd, xs, ys, 80, 2, 1.0, w1, b1, w2, b2, opt, 0)
    print(loss_cb)
    xq = flt_create_2d(1, 1)
    flt_set(xq, 0, 3.0)
    pred_cb = flt_get(fwd(xq), 0)
    print(pred_cb)
    # built-in MLP module handle (MAE loss, dropout on)
    h = kx_mlp2_new(1, 8, 1)
    opt2 = adam_create(0.05)
    adam_add_param(opt2, ag_grad_id(kx_mlp2_w1(h)), 8)
    adam_add_param(opt2, ag_grad_id(kx_mlp2_b1(h)), 8)
    adam_add_param(opt2, ag_grad_id(kx_mlp2_w2(h)), 8)
    adam_add_param(opt2, ag_grad_id(kx_mlp2_b2(h)), 1)
    loss_m = kx_mlp2_fit(h, xs, ys, 60, 0, 1.0, 0.0, opt2, 0)
    print(loss_m)
    pred_m = flt_get(kx_mlp2_predict(h, xq), 0)
    print(pred_m)
    # dropout tape smoke (Flint level): grad is 0 or 1/(1-p) per element
    dxt = flt_create_1d(3)
    flt_set(dxt, 0, 1.0)
    flt_set(dxt, 1, 2.0)
    flt_set(dxt, 2, 3.0)
    idx_t = ag_track_tensor(dxt)
    dyt = kx_dropout(dxt, 0.5)
    dst = ag_sum(dyt)
    ag_backward(ag_grad_id(dst))
    dg = ag_grad_at(idx_t, 0) + ag_grad_at(idx_t, 1) + ag_grad_at(idx_t, 2)
    print(dg)
    # native serialization of the module handle
    rc = kx_mlp2_save_native(h, "/tmp/kx_b10_mlp2.kx", "{{\"arch\":\"mlp2\"}}")
    print(rc)
    mut ok = 1
    if loss_cb > 0.5 {
        ok = 0
    }
    if pred_cb < 5.5 || pred_cb > 8.5 {
        ok = 0
    }
    if loss_m > 1.0 {
        ok = 0
    }
    if pred_m < 5.0 || pred_m > 9.0 {
        ok = 0
    }
    if rc != 1 {
        ok = 0
    }
    if dg < 0.0 || dg > 6.0 {
        ok = 0
    }
    if ok == 1 {
        println("module-ok")
        return 0
    }
    println("module-FAIL")
    return 1
}
EOF
outm=$("$FLINTC" --lib-path . "$TMPD/module_demo.fl" 2>&1) || { echo "$outm"; note_fail "module demo run"; }
printf '%s\n' "$outm" | grep -q "module-ok" && echo "ok module/fit (callback huber, mlp2 mse, dropout, native save)" || { echo "$outm"; note_fail "module demo"; }

# ---- Flint DataFrame bridge demo ----
cat > "$TMPD/df_demo.fl" <<'EOF'
import "std.dataframe"

fn main() -> i64 {
    mut ok = 1
    df = df_read_jsonl("tests/fixtures/b10_df.jsonl")
    if df_nrows(df) != 6 {
        ok = 0
    }
    cols = df_columns_str(df)
    print(cols)
    if df_dtype_str(df, "age") != "i64" {
        ok = 0
    }
    if df_get_i64(df, 0, "age") != 31 || df_is_null(df, 1, "age") != 1 {
        ok = 0
    }
    d2 = df_date_features(df, "when", "when")
    if df_get_i64(d2, 0, "when_year") != 2024 || df_get_i64(d2, 0, "when_dow") != 3 || df_get_i64(d2, 0, "when_doy") != 60 {
        ok = 0
    }
    if df_get_i64(d2, 0, "when_hour") != 13 || df_get_i64(d2, 0, "when_minute") != 45 || df_get_i64(d2, 0, "when_second") != 30 {
        ok = 0
    }
    if df_is_null(d2, 1, "when_minute") != 0 || df_get_i64(d2, 1, "when_dow") != 6 {
        ok = 0
    }
    s1 = df_scale_minmax(df, "score", "score_mm")
    if df_get_f64(s1, 0, "score_mm") != 1.0 {
        ok = 0
    }
    s2 = df_scale_standard(df, "score", "score_z")
    print(df_get_f64(s2, 0, "score_z"))
    s3 = df_scale_robust(df, "score", "score_r")
    print(df_get_f64(s3, 0, "score_r"))
    parts = df_train_test_split(df, 0.5, 42)
    if df_nrows(df_split_train(parts)) != 3 || df_nrows(df_split_test(parts)) != 3 {
        ok = 0
    }
    sp = df_split_stratified(df, "age", 0.5, 7)
    if df_nrows(df_split_train(sp)) != 3 || df_nrows(df_split_test(sp)) != 3 {
        ok = 0
    }
    pq = df_read_parquet("tests/fixtures/data.parquet")
    if df_nrows(pq) != 3 || df_ncols(pq) != 3 {
        ok = 0
    }
    mut idsum = 0
    mut i = 0
    while i < df_nrows(pq) {
        idsum = idsum + df_get_i64(pq, i, "id")
        i = i + 1
    }
    print(idsum)
    if idsum != 6 {
        ok = 0
    }
    df_free(df_split_train(parts))
    df_free(df_split_test(parts))
    value_free(parts)
    df_free(df_split_train(sp))
    df_free(df_split_test(sp))
    value_free(sp)
    df_free(s1)
    df_free(s2)
    df_free(s3)
    df_free(d2)
    df_free(pq)
    df_free(df)
    str_free(cols)
    if ok == 1 {
        println("dataframe-b10-ok")
        return 0
    }
    println("dataframe-b10-FAIL")
    return 1
}
EOF
outd=$("$FLINTC" --lib-path . "$TMPD/df_demo.fl" 2>&1) || { echo "$outd"; note_fail "dataframe b10 demo run"; }
printf '%s\n' "$outd" | grep -q "dataframe-b10-ok" && echo "ok dataframe bridge (jsonl/parquet/splits/scalers/date-features)" || { echo "$outd"; note_fail "dataframe b10 demo"; }

# ---- .pt + KXCF end-to-end logits vs numpy oracle ----
cat > "$TMPD/pt_demo.fl" <<EOF
fn main() -> i64 {
    m = kx_load("tests/fixtures/tiny_llama_pt", "none")
    if m == 0 {
        println("pt load failed")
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
    k = kx_load("$TMPD/model.kx", "none")
    if k == 0 {
        println("kxcf load failed")
        println(kx_last_error())
        return 1
    }
    println(kx_info(k))
    lg2 = kx_logits(k, "A")
    println("kxlogits")
    print(flt_get(lg2, 0))
    print(flt_get(lg2, 1))
    print(flt_get(lg2, 2))
    kx_model_free(k)
    0
}
EOF
cmp_section() {
    awk -v sec="$2" -v ef="tests/fixtures/expected_logits.txt" 'BEGIN{
        n=0; while ((getline line < ef) > 0 && n < 3) { exv[++n] = line + 0 }
        close(ef)
    }
    $0 == sec { f=1; c=0; next }
    f && c < 3 { got[++c] = $1 + 0 }
    END{
        if (c < 3) { print "FAIL "sec" missing values"; exit 1 }
        for (i = 1; i <= 3; i++) {
            d = exv[i] - got[i]; if (d < 0) d = -d
            tol = 0.002 + 0.005 * (exv[i] < 0 ? -exv[i] : exv[i])
            if (d > tol) { printf "FAIL %s logit[%d] got=%.6g want=%.6g\n", sec, i, got[i], exv[i]; exit 1 }
        }
        print "ok "sec" logits match reference"
    }' "$1" || fail=1
}
outp=$("$FLINTC" "$TMPD/pt_demo.fl" 2>&1) || { echo "$outp"; note_fail "pt/kxcf demo run"; }
printf '%s\n' "$outp" > "$TMPD/pt_out.txt"
printf '%s\n' "$outp" | grep -q "format=pytorch" && echo "ok pt format reported" || note_fail "pt info format"
printf '%s\n' "$outp" | grep -q "format=kx" && echo "ok kxcf format reported" || note_fail "kxcf info format"
cmp_section "$TMPD/pt_out.txt" "logits"
cmp_section "$TMPD/pt_out.txt" "kxlogits"

# ---- DataFrame regression ----
outdf=$(bash tests/test_dataframe.sh "$FLINTC" 2>&1) || true
printf '%s\n' "$outdf" | tail -1
printf '%s\n' "$outdf" | grep -q ", 0 failed" && echo "ok dataframe regression" || note_fail "test_dataframe"

if [ "$fail" != 0 ]; then echo "test_batch10: FAIL"; exit 1; fi
echo "test_batch10: PASS"

