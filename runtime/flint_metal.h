// flint_metal.h - Keryx Metal bridge for the Flint tensor runtime (Batch 3).
//
// Mirrors flint_blas: the kx_* symbols are WEAK references. A build whose
// link line includes kx_metal (macOS AOT) or whose JIT loaded
// libkx_metal.dylib resolves them and f32 matmul runs on Metal; every
// other build probes NULL and falls back to BLAS/portable exactly as
// before. One source file, both behaviours, no #ifdef.
#ifndef FLINT_METAL_H
#define FLINT_METAL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// 1 when the Metal backend resolved and initialised, 0 otherwise.
int flint_metal_available(void);
// "Apple M5" (device name) when live, "cpu" when unavailable.
const char* flint_metal_backend(void);
// Profiler counters (spec section 3/13): matmuls served by Metal,
// calls that fell back to CPU, cumulative GPU ms, pooled buffer bytes.
int64_t flint_metal_calls(void);
int64_t flint_metal_fallbacks(void);
double  flint_metal_gpu_ms(void);
int64_t flint_metal_pool_bytes(void);

// Attempt C = A @ B (all f32 2D, shapes already validated by flt_matmul)
// on Metal. Returns 1 when done, 0 to fall back to the CPU path.
// Selection: explicit DEVICE_METAL on either operand always uses Metal;
// explicit DEVICE_CPU never does; DEVICE_AUTO uses it above a FLOP
// threshold (env FLINT_METAL_MIN_FLOPS, FLINT_DEVICE=cpu|metal overrides).
int flint_metal_matmul_f32(void* ta, void* tb, void* tc);

// ---- Batch 4: autograd backward on Metal -------------------------------------
// Tape values are f64 snapshots (exact widenings of f32 operands). These
// helpers convert to f32 scratch, dispatch the Metal backward kernels,
// and convert gradients back to f64, so semantics match the CPU tape
// rules exactly (within f32 rounding) while the O(n^3)/O(n) heavy loops
// run on GPU. Return 1 when served, 0 to run the CPU rule.
// Gating: FLINT_METAL_AUTOGRAD=0 disables; element/FLOP thresholds via
// FLINT_METAL_AUTOGRAD_MIN (default 65536 elements / 2^22 MACs).

enum {
    FLINT_BWD_RELU = 0, FLINT_BWD_SIGMOID = 1, FLINT_BWD_TANH = 2,
    FLINT_BWD_EXP = 3, FLINT_BWD_LOG = 4, FLINT_BWD_NEG = 5,
    FLINT_BWD_GELU = 6, FLINT_BWD_SILU = 7, FLINT_BWD_SQRT = 8
};

// out[i] = grad[i] * f'(x[i]); x may be NULL for FLINT_BWD_NEG.
int flint_metal_unary_bwd(int mode, const double* grad, const double* x,
                          double* out, int64_t n);
// out[i] = grad[i] * other[i]
int flint_metal_mul_bwd(const double* grad, const double* other,
                        double* out, int64_t n);
// out[i] = grad[i] * e * x[i]^(e-1)
int flint_metal_pow_bwd(const double* grad, const double* x, double e,
                        double* out, int64_t n);
// Division backward chains (operands already broadcast-expanded by caller):
// dA = grad / b ; dB = -(grad * a) / (b * b)
int flint_metal_div_bwd_a(const double* grad, const double* b,
                          double* out, int64_t n);
int flint_metal_div_bwd_b(const double* grad, const double* a,
                          const double* b, double* out, int64_t n);
// dA[M,K] = grad[M,N] @ B[K,N]^T  (B given by its f64 snapshot bv)
int flint_metal_matmul_gradA(const double* grad, const double* bv,
                             double* dA, int64_t M, int64_t K, int64_t N);
// dB[K,N] = A[M,K]^T @ grad[M,N]  (A given by its f64 snapshot av)
int flint_metal_matmul_gradB(const double* grad, const double* av,
                             double* dB, int64_t M, int64_t K, int64_t N);
// Backward dispatches served by Metal (profiler / test gate).
int64_t flint_metal_bwd_calls(void);

// Batch 12: fused SDPA forward (all-f32 2-D projections, optional f32
// additive mask). Returns 1 when served by Metal, 0 for CPU fallback.
int flint_metal_attention(void* q, void* k, void* v, void* mask, void* out, int64_t hd);

// Cache maintenance: drop the resident handle for a tensor (mutation or
// free). Called from flint_tensor.c mutators; safe to call any time.
void flint_metal_invalidate(void* t);
void flint_metal_invalidate_all(void);
void flint_metal_on_free(void* t);

#ifdef __cplusplus
}
#endif
#endif // FLINT_METAL_H
