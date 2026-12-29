// flint_metal.c - Keryx Metal bridge (Batch 3). See flint_metal.h.
//
// Resident-handle cache: f32 operand buffers are uploaded to Metal once
// and reused across matmuls (weights in inference/training loops), keyed
// by tensor pointer. Correctness rests on invalidation discipline owned
// by flint_tensor.c: every host-side mutator (set/fill/copy/rand/data
// access/in-place ops) and flt_destroy drops the entry, and optimizer
// steps drop all entries. Raw writes through a stale flt_data pointer
// after further tensor calls are the caller's responsibility, exactly as
// with the grad buffers today.

#include "flint_metal.h"
#include "flint_tensor.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__)
#define FLINT_WEAK_IMPORT __attribute__((weak_import))
#else
#define FLINT_WEAK_IMPORT __attribute__((weak))
#endif

// Keryx C ABI (keryx/backends/metal/kx_metal.h), declared not defined.
// Weak: NULL when no Metal backend was linked/loaded into this process.
extern int         kx_metal_available(void) FLINT_WEAK_IMPORT;
extern const char* kx_metal_device_name(void) FLINT_WEAK_IMPORT;
extern double      kx_metal_last_gpu_ms(void) FLINT_WEAK_IMPORT;
extern size_t      kx_metal_pool_cached_bytes(void) FLINT_WEAK_IMPORT;
extern uint64_t    kx_buf_new(size_t bytes) FLINT_WEAK_IMPORT;
extern int         kx_buf_write(uint64_t h, const void* src, size_t bytes) FLINT_WEAK_IMPORT;
extern int         kx_buf_read(uint64_t h, void* dst, size_t bytes) FLINT_WEAK_IMPORT;
extern void        kx_buf_free(uint64_t h) FLINT_WEAK_IMPORT;
extern int         kx_metal_matmul_buf_ex(uint32_t M, uint32_t K, uint32_t N,
                                          uint64_t A, uint64_t B, const float* bias,
                                          uint64_t C, int transB, int act,
                                          int kernelVer) FLINT_WEAK_IMPORT;
extern int         kx_metal_matmul_op_f32(uint32_t M, uint32_t K, uint32_t N,
                                          const float* A, const float* B, float* C,
                                          int transA, int transB) FLINT_WEAK_IMPORT;
extern int         kx_metal_unary_bwd_f32(uint32_t n, const float* grad,
                                          const float* x, float* out,
                                          int mode) FLINT_WEAK_IMPORT;
extern int         kx_metal_mul_f32(uint32_t n, const float* a, const float* b,
                                    float* o) FLINT_WEAK_IMPORT;
extern int         kx_metal_div_f32(uint32_t n, const float* a, const float* b,
                                    float* o) FLINT_WEAK_IMPORT;
extern int         kx_metal_sdpa2d_f32(uint32_t Tq, uint32_t Tk, uint32_t Dq, uint32_t Dk, uint32_t hd,
                                          const float* Q, const float* K, const float* V,
                                          const float* Mask, float* O) FLINT_WEAK_IMPORT;
extern int         kx_metal_unary_bwd_ex(uint32_t n, const float* grad,
                                         const float* x, float* out,
                                         int mode, float aux) FLINT_WEAK_IMPORT;

#define CACHE_SLOTS 64

typedef struct {
    void* t;
    uint64_t h;
    size_t bytes;
    int valid;
} CacheEntry;

static CacheEntry     g_cache[CACHE_SLOTS];
static int            g_nextSlot = 0;
static int            g_probeTried = 0;
static int            g_probeOk = 0;
static int64_t        g_calls = 0;
static int64_t        g_fallbacks = 0;
static double         g_gpuMs = 0.0;
static int64_t        g_bwdCalls = 0;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static int _resolved(void) {
    if (!g_probeTried) {
        g_probeTried = 1;
#if defined(__APPLE__)
        g_probeOk = (kx_metal_available != NULL) && kx_metal_available();
#else
        g_probeOk = (kx_metal_available != NULL) && kx_metal_available();
#endif
    }
    return g_probeOk;
}

int flint_metal_available(void) { return _resolved(); }

const char* flint_metal_backend(void) {
    if (!_resolved()) return "cpu";
    const char* n = kx_metal_device_name ? kx_metal_device_name() : NULL;
    return (n && *n) ? n : "metal";
}

int64_t flint_metal_calls(void) { return g_calls; }
int64_t flint_metal_fallbacks(void) { return g_fallbacks; }
double flint_metal_gpu_ms(void) { return g_gpuMs; }
int64_t flint_metal_pool_bytes(void) {
    return (kx_metal_pool_cached_bytes != NULL) ? (int64_t)kx_metal_pool_cached_bytes() : 0;
}

static int64_t _minFlops(void) {
    static int64_t cached = -1;
    if (cached < 0) {
        const char* e = getenv("FLINT_METAL_MIN_FLOPS");
        cached = e ? strtoll(e, NULL, 10) : ((int64_t)1 << 34); // 2048^3 scale: measured Metal-vs-BLAS crossover
        const char* dev = getenv("FLINT_DEVICE");
        if (dev && strcmp(dev, "metal") == 0) cached = 0;
    }
    return cached;
}

static int _deviceForcedOff(void) {
    static int cached = -1;
    if (cached < 0) {
        const char* dev = getenv("FLINT_DEVICE");
        cached = (dev && strcmp(dev, "cpu") == 0) ? 1 : 0;
    }
    return cached;
}

// Caller holds g_lock. Returns handle or 0.
static uint64_t _handleFor(FlintTensor* t) {
    size_t bytes = (size_t)t->size * sizeof(float);
    if (bytes == 0) return 0;
    for (int i = 0; i < CACHE_SLOTS; i++) {
        if (g_cache[i].valid && g_cache[i].t == (void*)t && g_cache[i].bytes == bytes)
            return g_cache[i].h;
    }
    uint64_t h = kx_buf_new(bytes);
    if (!h) return 0;
    if (!kx_buf_write(h, t->data32, bytes)) { kx_buf_free(h); return 0; }
    int slot = g_nextSlot;
    g_nextSlot = (g_nextSlot + 1) % CACHE_SLOTS;
    if (g_cache[slot].valid && g_cache[slot].h) kx_buf_free(g_cache[slot].h);
    g_cache[slot].t = (void*)t;
    g_cache[slot].h = h;
    g_cache[slot].bytes = bytes;
    g_cache[slot].valid = 1;
    return h;
}

void flint_metal_invalidate(void* t) {
    if (!t || !_resolved()) return;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < CACHE_SLOTS; i++) {
        if (g_cache[i].valid && g_cache[i].t == t) {
            if (g_cache[i].h) kx_buf_free(g_cache[i].h);
            g_cache[i].valid = 0;
            g_cache[i].h = 0;
        }
    }
    pthread_mutex_unlock(&g_lock);
}

void flint_metal_invalidate_all(void) {
    if (!_resolved()) return;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < CACHE_SLOTS; i++) {
        if (g_cache[i].valid && g_cache[i].h) kx_buf_free(g_cache[i].h);
        g_cache[i].valid = 0;
        g_cache[i].h = 0;
    }
    pthread_mutex_unlock(&g_lock);
}

void flint_metal_on_free(void* t) { flint_metal_invalidate(t); }

int flint_metal_matmul_f32(void* ta_, void* tb_, void* tc_) {
    FlintTensor* ta = (FlintTensor*)ta_;
    FlintTensor* tb = (FlintTensor*)tb_;
    FlintTensor* tc = (FlintTensor*)tc_;
    if (!_resolved() || _deviceForcedOff()) { g_fallbacks++; return 0; }
    if (!ta || !tb || !tc || !ta->data32 || !tb->data32 || !tc->data32) { g_fallbacks++; return 0; }

    int64_t M = ta->shape[0], K = ta->shape[1], N = tb->shape[1];
    int explicitMetal = (ta->device == DEVICE_METAL || tb->device == DEVICE_METAL);
    int explicitCpu = (ta->device == DEVICE_CPU || tb->device == DEVICE_CPU);
    __int128 work = (__int128)M * K * N * 2;
    if (!explicitMetal) {
        if (explicitCpu) { g_fallbacks++; return 0; }
        if (work < _minFlops()) { g_fallbacks++; return 0; }
    }
    if (kx_buf_new == NULL || kx_metal_matmul_buf_ex == NULL) { g_fallbacks++; return 0; }

    pthread_mutex_lock(&g_lock);
    uint64_t hA = _handleFor(ta);
    uint64_t hB = hA ? _handleFor(tb) : 0;
    uint64_t hC = (hA && hB) ? kx_buf_new((size_t)(M * N) * sizeof(float)) : 0;
    int ok = 0;
    if (hA && hB && hC) {
        ok = kx_metal_matmul_buf_ex((uint32_t)M, (uint32_t)K, (uint32_t)N,
                                     hA, hB, NULL, hC, 0, 0, 0);
        if (ok) ok = kx_buf_read(hC, tc->data32, (size_t)(M * N) * sizeof(float));
    }
    if (hC) kx_buf_free(hC);
    pthread_mutex_unlock(&g_lock);

    if (!ok) { g_fallbacks++; return 0; }
    g_calls++;
    if (kx_metal_last_gpu_ms) g_gpuMs += kx_metal_last_gpu_ms();
    return 1;
}


// ---- Batch 4: autograd backward ------------------------------------------------

static int _bwdEnabled(void) {
    static int cached = -1;
    if (cached < 0) {
        const char* e = getenv("FLINT_METAL_AUTOGRAD");
        cached = (e && strcmp(e, "0") == 0) ? 0 : 1;
    }
    return cached && _resolved() && !_deviceForcedOff();
}

static int64_t _bwdMinElems(void) {
    static int64_t cached = -1;
    if (cached < 0) {
        const char* e = getenv("FLINT_METAL_AUTOGRAD_MIN");
        cached = e ? strtoll(e, NULL, 10) : 65536;
    }
    return cached;
}

int64_t flint_metal_bwd_calls(void) { return g_bwdCalls; }

static float* _toF(const double* src, int64_t n) {
    float* f = (float*)malloc((size_t)n * sizeof(float));
    if (!f) return NULL;
    for (int64_t i = 0; i < n; i++) f[i] = (float)src[i];
    return f;
}

static void _toD(const float* src, double* dst, int64_t n) {
    for (int64_t i = 0; i < n; i++) dst[i] = (double)src[i];
}

int flint_metal_unary_bwd(int mode, const double* grad, const double* x,
                          double* out, int64_t n) {
    if (!_bwdEnabled() || kx_metal_unary_bwd_f32 == NULL) return 0;
    if (!grad || !out || n < _bwdMinElems()) return 0;
    if (mode != FLINT_BWD_NEG && !x) return 0;
    float* gf = _toF(grad, n);
    float* xf = (mode != FLINT_BWD_NEG) ? _toF(x, n) : NULL;
    float* of = (float*)malloc((size_t)n * sizeof(float));
    if (!gf || !of || (mode != FLINT_BWD_NEG && !xf)) {
        free(gf); free(xf); free(of);
        return 0;
    }
    int kxmode = (mode == FLINT_BWD_GELU) ? 8 : (mode == FLINT_BWD_SILU) ? 9 : (mode == FLINT_BWD_SQRT) ? 6 : mode;
    int ok = (kx_metal_unary_bwd_ex != NULL)
        ? kx_metal_unary_bwd_ex((uint32_t)n, gf, xf, of, kxmode, 0.0f)
        : kx_metal_unary_bwd_f32((uint32_t)n, gf, xf, of, kxmode);
    if (ok) {
        _toD(of, out, n);
        g_bwdCalls++;
        if (kx_metal_last_gpu_ms) g_gpuMs += kx_metal_last_gpu_ms();
    }
    free(gf); free(xf); free(of);
    return ok;
}

int flint_metal_mul_bwd(const double* grad, const double* other,
                        double* out, int64_t n) {
    if (!_bwdEnabled() || kx_metal_mul_f32 == NULL) return 0;
    if (!grad || !other || !out || n < _bwdMinElems()) return 0;
    float* gf = _toF(grad, n);
    float* bf = _toF(other, n);
    float* of = (float*)malloc((size_t)n * sizeof(float));
    if (!gf || !bf || !of) { free(gf); free(bf); free(of); return 0; }
    int ok = kx_metal_mul_f32((uint32_t)n, gf, bf, of);
    if (ok) {
        _toD(of, out, n);
        g_bwdCalls++;
        if (kx_metal_last_gpu_ms) g_gpuMs += kx_metal_last_gpu_ms();
    }
    free(gf); free(bf); free(of);
    return ok;
}

int flint_metal_matmul_gradA(const double* grad, const double* bv,
                             double* dA, int64_t M, int64_t K, int64_t N) {
    if (!_bwdEnabled() || kx_metal_matmul_op_f32 == NULL) return 0;
    if (!grad || !bv || !dA) return 0;
    __int128 work = (__int128)M * K * N;
    if (work < ((__int128)1 << 22)) return 0;
    float* gf = _toF(grad, M * N);
    float* bf = _toF(bv, K * N);
    float* of = (float*)malloc((size_t)(M * K) * sizeof(float));
    if (!gf || !bf || !of) { free(gf); free(bf); free(of); return 0; }
    // dA[M,K] = grad[M,N] @ B[K,N]^T: transA=0, transB=1, inner=N, out=K.
    int ok = kx_metal_matmul_op_f32((uint32_t)M, (uint32_t)N, (uint32_t)K,
                                     gf, bf, of, 0, 1);
    if (ok) {
        _toD(of, dA, M * K);
        g_bwdCalls++;
        if (kx_metal_last_gpu_ms) g_gpuMs += kx_metal_last_gpu_ms();
    }
    free(gf); free(bf); free(of);
    return ok;
}

int flint_metal_matmul_gradB(const double* grad, const double* av,
                             double* dB, int64_t M, int64_t K, int64_t N) {
    if (!_bwdEnabled() || kx_metal_matmul_op_f32 == NULL) return 0;
    if (!grad || !av || !dB) return 0;
    __int128 work = (__int128)M * K * N;
    if (work < ((__int128)1 << 22)) return 0;
    float* gf = _toF(grad, M * N);
    float* af = _toF(av, M * K);
    float* of = (float*)malloc((size_t)(K * N) * sizeof(float));
    if (!gf || !af || !of) { free(gf); free(af); free(of); return 0; }
    // dB[K,N] = A[M,K]^T @ grad[M,N]: transA=1, transB=0, rows=K, inner=M.
    int ok = kx_metal_matmul_op_f32((uint32_t)K, (uint32_t)M, (uint32_t)N,
                                     af, gf, of, 1, 0);
    if (ok) {
        _toD(of, dB, K * N);
        g_bwdCalls++;
        if (kx_metal_last_gpu_ms) g_gpuMs += kx_metal_last_gpu_ms();
    }
    free(gf); free(af); free(of);
    return ok;
}

// Batch 12: fused SDPA forward on Metal for all-f32 tape attention
// (2-D projections, optional f32 mask). Returns 1 when served.
// Backward stays on the CPU tape rules (snapshots are f64).
int flint_metal_attention(void* q_, void* k_, void* v_, void* mask_, void* out_, int64_t hd) {
    FlintTensor* q = (FlintTensor*)q_;
    FlintTensor* k = (FlintTensor*)k_;
    FlintTensor* v = (FlintTensor*)v_;
    FlintTensor* mask = (FlintTensor*)mask_;
    FlintTensor* out = (FlintTensor*)out_;
    if (!_resolved() || kx_metal_sdpa2d_f32 == NULL) return 0;
    if (!q || !k || !v || !out) return 0;
    if (q->dtype != FLT_F32 || k->dtype != FLT_F32 || v->dtype != FLT_F32 || out->dtype != FLT_F32) return 0;
    if (q->ndim != 2 || k->ndim != 2 || v->ndim != 2 || out->ndim != 2) return 0;
    if (hd <= 0 || hd > 128) return 0;
    int64_t Tq = q->shape[0], Dq = q->shape[1];
    int64_t Tk = k->shape[0], Dk = k->shape[1];
    if (v->shape[0] != Tk || v->shape[1] != Dk) return 0;
    if (out->shape[0] != Tq || out->shape[1] != Dq) return 0;
    if ((Dq % hd) != 0 || (Dk % hd) != 0) return 0;
    int64_t Hq = Dq / hd, Hk = Dk / hd;
    if (Hk <= 0 || (Hq % Hk) != 0) return 0;
    if (mask) {
        if (mask->dtype != FLT_F32 || mask->ndim != 2 || mask->shape[0] != Tq || mask->shape[1] != Tk) return 0;
    }
    __int128 work = (__int128)Tq * Tk * Dq;
    if (work < _bwdMinElems()) return 0;
    int ok = kx_metal_sdpa2d_f32((uint32_t)Tq, (uint32_t)Tk, (uint32_t)Dq, (uint32_t)Dk, (uint32_t)hd,
                                  q->data32, k->data32, v->data32,
                                  mask ? mask->data32 : NULL, out->data32);
    if (ok) {
        g_calls++;
        if (kx_metal_last_gpu_ms) g_gpuMs += kx_metal_last_gpu_ms();
    }
    return ok;
}

int flint_metal_pow_bwd(const double* grad, const double* x, double e,
                        double* out, int64_t n) {
    if (!_bwdEnabled() || kx_metal_unary_bwd_ex == NULL) return 0;
    if (!grad || !x || !out || n < _bwdMinElems()) return 0;
    float* gf = _toF(grad, n);
    float* xf = _toF(x, n);
    float* of = (float*)malloc((size_t)n * sizeof(float));
    if (!gf || !xf || !of) { free(gf); free(xf); free(of); return 0; }
    int ok = kx_metal_unary_bwd_ex((uint32_t)n, gf, xf, of, 7, (float)e);
    if (ok) {
        _toD(of, out, n);
        g_bwdCalls++;
        if (kx_metal_last_gpu_ms) g_gpuMs += kx_metal_last_gpu_ms();
    }
    free(gf); free(xf); free(of);
    return ok;
}

int flint_metal_div_bwd_a(const double* grad, const double* b,
                          double* out, int64_t n) {
    if (!_bwdEnabled() || kx_metal_div_f32 == NULL) return 0;
    if (!grad || !b || !out || n < _bwdMinElems()) return 0;
    float* gf = _toF(grad, n);
    float* bf = _toF(b, n);
    float* of = (float*)malloc((size_t)n * sizeof(float));
    if (!gf || !bf || !of) { free(gf); free(bf); free(of); return 0; }
    int ok = kx_metal_div_f32((uint32_t)n, gf, bf, of);
    if (ok) {
        _toD(of, out, n);
        g_bwdCalls++;
        if (kx_metal_last_gpu_ms) g_gpuMs += kx_metal_last_gpu_ms();
    }
    free(gf); free(bf); free(of);
    return ok;
}

int flint_metal_div_bwd_b(const double* grad, const double* a,
                          const double* b, double* out, int64_t n) {
    if (!_bwdEnabled() || kx_metal_mul_f32 == NULL || kx_metal_div_f32 == NULL) return 0;
    if (!grad || !a || !b || !out || n < _bwdMinElems()) return 0;
    float* gf = _toF(grad, n);
    float* af = _toF(a, n);
    float* bf = _toF(b, n);
    float* t1 = (float*)malloc((size_t)n * sizeof(float));
    float* t2 = (float*)malloc((size_t)n * sizeof(float));
    float* of = (float*)malloc((size_t)n * sizeof(float));
    if (!gf || !af || !bf || !t1 || !t2 || !of) {
        free(gf); free(af); free(bf); free(t1); free(t2); free(of);
        return 0;
    }
    int ok = kx_metal_mul_f32((uint32_t)n, gf, af, t1)
          && kx_metal_mul_f32((uint32_t)n, bf, bf, t2)
          && kx_metal_div_f32((uint32_t)n, t1, t2, of);
    if (ok) {
        for (int64_t i = 0; i < n; i++) out[i] = -(double)of[i];
        g_bwdCalls++;
        if (kx_metal_last_gpu_ms) g_gpuMs += kx_metal_last_gpu_ms();
    }
    free(gf); free(af); free(bf); free(t1); free(t2); free(of);
    return ok;
}
