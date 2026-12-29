// Batch 12 C-level check: fused Metal SDPA forward vs CPU oracle,
// Metal session batching, KXCF state_dict save/load round-trip.
// Usage: batch12_check <tmp_prefix>
#include "flint_tensor.h"
#include "flint_metal.h"
#include "flint_formats.h"
// FlintValue API declared manually: flint_value.h's FLT_F64 enumerator
// collides with flint_tensor.h's FlintDType in one TU (same workaround
// as runtime/flint_formats.c).
typedef struct FlintValue FlintValue;
FlintValue* flint_value_arr(void);
FlintValue* flint_value_str(const char* s);
FlintValue* flint_value_i64(int64_t v);
void flint_value_arr_add(FlintValue* arr, FlintValue* v);
void flint_value_free(FlintValue* v);
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

extern int kx_metal_available(void);
extern int kx_metal_matmul_f32(uint32_t M, uint32_t K, uint32_t N,
                               const float* A, const float* B, float* C, int transB);
extern int kx_metal_batch_begin(void);
extern int kx_metal_batch_end(void);

static int failures = 0;
#define CHECK(cond, msg) do { \
    if (cond) printf("ok %s\n", msg); \
    else { printf("FAIL %s\n", msg); failures++; } \
} while (0)

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

int main(int argc, char** argv) {
    if (argc < 2) { printf("usage: batch12_check <tmp_prefix>\n"); return 2; }
    const char* tmp = argv[1];
    char path[1024];
    // ---- fused Metal SDPA vs CPU oracle (f32) ----
    if (flint_metal_available()) {
        const int64_t T = 96, D = 16, HD = 4;
        float* qv = (float*)malloc((size_t)T * D * sizeof(float));
        float* kv = (float*)malloc((size_t)T * D * sizeof(float));
        float* vv = (float*)malloc((size_t)T * D * sizeof(float));
        float* mv = (float*)malloc((size_t)T * T * sizeof(float));
        uint32_t st = 2222;
        for (int64_t i = 0; i < T * D; i++) {
            st = st * 1664525u + 1013904223u; qv[i] = ((st >> 8) & 0xffff) / 32768.0f - 1.0f;
            st = st * 1664525u + 1013904223u; kv[i] = ((st >> 8) & 0xffff) / 32768.0f - 1.0f;
            st = st * 1664525u + 1013904223u; vv[i] = ((st >> 8) & 0xffff) / 32768.0f - 1.0f;
        }
        for (int64_t i = 0; i < T; i++)
            for (int64_t j = 0; j < T; j++)
                mv[i * T + j] = (j > i) ? -1e9f : 0.0f;
        void* tq = flt_create_f32_2d((int)T, (int)D);
        void* tk = flt_create_f32_2d((int)T, (int)D);
        void* tv = flt_create_f32_2d((int)T, (int)D);
        void* tm = flt_create_f32_2d((int)T, (int)T);
        for (int64_t i = 0; i < T * D; i++) { flt_set(tq, i, qv[i]); flt_set(tk, i, kv[i]); flt_set(tv, i, vv[i]); }
        for (int64_t i = 0; i < T * T; i++) flt_set(tm, i, mv[i]);
        int64_t before = flint_metal_calls();
        double t0 = now_ms();
        void* out = ag_attention(tq, tk, tv, tm, HD);
        double t_attn_ms = now_ms() - t0;
        int64_t after = flint_metal_calls();
        CHECK(out != NULL, "sdpa forward produced output");
        CHECK(after > before, "sdpa forward served by Metal (fused kernel)");
        // CPU oracle in double
        double maxerr = 0.0;
        double scale = 1.0 / sqrt((double)HD);
        for (int64_t h = 0; h < D / HD; h++) {
            for (int64_t i = 0; i < T; i++) {
                double mx = -1e300;
                double sc[128];
                for (int64_t j = 0; j < T; j++) {
                    double acc = mv[i * T + j];
                    for (int64_t d = 0; d < HD; d++) acc += (double)qv[i * D + h * HD + d] * kv[j * D + h * HD + d] * scale;
                    sc[j] = acc;
                    if (acc > mx) mx = acc;
                }
                double se = 0.0;
                for (int64_t j = 0; j < T; j++) { sc[j] = exp(sc[j] - mx); se += sc[j]; }
                for (int64_t d = 0; d < HD; d++) {
                    double acc = 0.0;
                    for (int64_t j = 0; j < T; j++) acc += (sc[j] / se) * vv[j * D + h * HD + d];
                    double got = flt_get(out, i * D + h * HD + d);
                    double e = fabs(got - acc);
                    if (e > maxerr) maxerr = e;
                }
            }
        }
        printf("sdpa metal fwd %.2f ms, maxerr vs cpu oracle %.3g\n", t_attn_ms, maxerr);
        CHECK(maxerr < 2e-3, "sdpa metal matches cpu oracle");
        flt_destroy(tq); flt_destroy(tk); flt_destroy(tv); flt_destroy(tm);
        if (out) flt_destroy(out);
        free(qv); free(kv); free(vv); free(mv);
    } else {
        printf("skip sdpa metal (unavailable)\n");
    }
    // ---- Metal session batching: independent matmuls ----
    if (kx_metal_available()) {
        enum { N = 64, REPS = 16 };
        float A[N * N], B[N * N];
        float* outs = (float*)calloc((size_t)REPS * N * N, sizeof(float));
        for (int i = 0; i < N * N; i++) { A[i] = ((i * 37) % 11 - 5) * 0.1f; B[i] = ((i * 41) % 9 - 4) * 0.13f; }
        double t0 = now_ms();
        for (int r = 0; r < REPS; r++)
            kx_metal_matmul_f32(N, N, N, A, B, outs + (size_t)r * N * N, 0);
        double seq_ms = now_ms() - t0;
        memset(outs, 0, (size_t)REPS * N * N * sizeof(float));
        t0 = now_ms();
        int begun = kx_metal_batch_begin();
        int nested = kx_metal_batch_begin();
        int enq_ok = 1;
        for (int r = 0; r < REPS; r++)
            enq_ok = enq_ok && kx_metal_matmul_f32(N, N, N, A, B, outs + (size_t)r * N * N, 0);
        int ended = kx_metal_batch_end();
        int again = kx_metal_batch_end();
        double bat_ms = now_ms() - t0;
        CHECK(begun == 1 && nested == 0 && enq_ok && ended == 1 && again == 0, "session begin/end semantics");
        double maxerr = 0.0;
        for (int64_t i = 0; i < N; i++)
            for (int64_t j = 0; j < N; j++) {
                double acc = 0.0;
                for (int64_t kk = 0; kk < N; kk++) acc += (double)A[i * N + kk] * B[kk * N + j];
                double e = fabs((double)outs[i * N + j] - acc);
                if (e > maxerr) maxerr = e;
            }
        printf("session batch: seq %.2f ms vs batched %.2f ms (%d x %dx%d), maxerr %.3g\n",
               seq_ms, bat_ms, REPS, N, N, maxerr);
        CHECK(maxerr < 1e-2, "session batched results correct");
        free(outs);
    }
    // ---- state_dict save/load ----
    {
        snprintf(path, sizeof path, "%s_state_dict.kx", tmp);
        void* w1 = flt_create_f32_2d(2, 2);
        flt_set(w1, 0, 1.5); flt_set(w1, 3, -2.5);
        void* w2 = flt_create_1d(3);
        flt_set(w2, 0, 3.0); flt_set(w2, 1, 4.0); flt_set(w2, 2, 5.0);
        FlintValue* names = flint_value_arr();
        FlintValue* tensors = flint_value_arr();
        flint_value_arr_add(names, flint_value_str("w1"));
        flint_value_arr_add(names, flint_value_str("w2"));
        flint_value_arr_add(tensors, flint_value_i64((int64_t)(uintptr_t)w1));
        flint_value_arr_add(tensors, flint_value_i64((int64_t)(uintptr_t)w2));
        CHECK(kx_save_state_dict(path, "", names, tensors) == 1, "state_dict save");
        flt_fill(w1, 0.0);
        flt_fill(w2, 0.0);
        int64_t loaded = kx_load_state_dict(path, names, tensors);
        CHECK(loaded == 2, "state_dict load count");
        CHECK(flt_get(w1, 0) == 1.5 && flt_get(w1, 3) == -2.5 && flt_get(w2, 1) == 4.0, "state_dict values restored");
        // strict: wrong name -> -1
        FlintValue* badnames = flint_value_arr();
        flint_value_arr_add(badnames, flint_value_str("w1"));
        flint_value_arr_add(badnames, flint_value_str("nope"));
        CHECK(kx_load_state_dict(path, badnames, tensors) == -1, "state_dict strict name mismatch");
        // strict: wrong shape -> -1
        void* w3 = flt_create_f32_2d(3, 3);
        FlintValue* badt = flint_value_arr();
        flint_value_arr_add(badt, flint_value_i64((int64_t)(uintptr_t)w3));
        flint_value_arr_add(badt, flint_value_i64((int64_t)(uintptr_t)w2));
        CHECK(kx_load_state_dict(path, names, badt) == -1, "state_dict strict shape mismatch");
        // duplicate save name -> 0
        FlintValue* dupnames = flint_value_arr();
        flint_value_arr_add(dupnames, flint_value_str("w1"));
        flint_value_arr_add(dupnames, flint_value_str("w1"));
        CHECK(kx_save_state_dict(path, "", dupnames, tensors) == 0, "state_dict duplicate name rejected");
        flint_value_free(names);
        flint_value_free(tensors);
        flint_value_free(badnames);
        flint_value_free(badt);
        flint_value_free(dupnames);
        flt_destroy(w1); flt_destroy(w2); flt_destroy(w3);
        remove(path);
    }
    if (failures) { printf("batch12-check: %d FAILURES\n", failures); return 1; }
    printf("batch12-check: ok\n");
    return 0;
}
