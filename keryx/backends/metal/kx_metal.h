// kx_metal.h — Keryx Metal backend C ABI (Batch 1).
//
// Design (spec sections 3, 4D, 5, 10, 13):
//  - One narrow, audited C interface between Flint/C callers and Metal.
//    Every entry point validates pointers, dimensions and overflow before
//    dispatch and returns 0 (with kx_metal_last_error()) on failure, so the
//    caller falls back to the CPU backend instead of crashing.
//  - Buffers are unified-memory (MTLStorageModeShared): one copy, no
//    CPU<->GPU transfer copies on Apple Silicon. Host-pointer calls copy
//    through the reusable pool; handle calls (kx_buf_*) keep weights
//    resident across calls — use handles for anything in a hot loop.
//  - Kernels are cached pipelines; buffers come from a size-class pool so
//    repeated calls do not allocate (spec section 4A/B).
//  - Row-major throughout. transB != 0 means B is [N,K] (weight layout),
//    which is how Linear weights are stored: no transpose copies.
#ifndef KX_METAL_H
#define KX_METAL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Activation modes (shared with kernels.metal apply_act).
enum {
    KX_ACT_NONE = 0, KX_ACT_RELU = 1, KX_ACT_GELU = 2,
    KX_ACT_SILU = 3, KX_ACT_SIGMOID = 4, KX_ACT_TANH = 5
};

int         kx_metal_available(void);       // 1 if device + library ready
int         kx_metal_init(void);            // explicit init; 1 on success
const char* kx_metal_device_name(void);     // "Apple M5" etc., "" if none
const char* kx_metal_backend_info(void);    // device + library source + pool
const char* kx_metal_last_error(void);      // last validation/compile error
double      kx_metal_last_gpu_ms(void);     // GPU time of last dispatch
void        kx_metal_synchronize(void);
size_t      kx_metal_pool_cached_bytes(void);
void        kx_metal_clear_pool(void);      // drop pooled + handle buffers

// GGUF block-quantized GEMM: C[M,N] = A[M,K] @ dequant(W)^T, W is GGUF
// block data [N, K/32 blocks]. kind: 0=Q8_0 (34B), 1=Q4_0 (18B),
// 2=Q4_1 (20B). K must be a multiple of 32 (returns 0 otherwise).
int kx_metal_matmul_ggufq_f32(uint32_t M, uint32_t K, uint32_t N,
                              const float* A, const uint8_t* W,
                              const float* bias, float* C, int act, int kind);

// ---- Batch 4: transpose-mode GEMM + backward primitives -----------------------

// Unary backward modes for kx_metal_unary_bwd_f32: out = grad * f'(x).
enum {
    KX_BWD_RELU = 0, KX_BWD_SIGMOID = 1, KX_BWD_TANH = 2,
    KX_BWD_EXP = 3, KX_BWD_LOG = 4, KX_BWD_NEG = 5, KX_BWD_SQRT = 6
};
// Extended modes (use kx_metal_unary_bwd_ex): sqrt=6 alias above,
// pow=7 (aux=exponent), gelu=8, silu=9.

// GEMM with operand storage transposition (the backward workhorse):
// logical C[M,N] = A[M,K] @ B[K,N]; transA!=0 means A is stored [K,M],
// transB!=0 means B is stored [N,K]. dA = grad @ B^T is (transA=0,
// transB=1, K<->N swapped); dB = A^T @ grad is (transA=1, transB=0).
int kx_metal_matmul_op_f32(uint32_t M, uint32_t K, uint32_t N,
                           const float* A, const float* B, float* C,
                           int transA, int transB);
// Elementwise backward: out[i] = grad[i] * f'(x[i]). x may be NULL iff
// mode == KX_BWD_NEG.
int kx_metal_unary_bwd_f32(uint32_t n, const float* grad, const float* x,
                           float* out, int mode);
// As above with all modes (6 sqrt, 7 pow, 8 gelu, 9 silu); aux is the
// exponent for pow, ignored otherwise.
int kx_metal_unary_bwd_ex(uint32_t n, const float* grad, const float* x,
                          float* out, int mode, float aux);
// out[j] = sum_i in[i*N+j] (bias gradient reduction).
int kx_metal_colsum_f32(uint32_t M, uint32_t N, const float* in, float* out);

// ---- Batch 2: variant selection, fp16, attention, conv, batching -------------

// Kernel version for kx_metal_matmul_buf_ex: 0=auto (measured heuristic),
// 1=v1 64x64 tile, 2=v2 128x64 tile, 3=v3 vec4 tile (auto-falls back to v1 when unaligned).
int kx_metal_matmul_buf_ex(uint32_t M, uint32_t K, uint32_t N,
                           uint64_t A, uint64_t B, const float* bias, uint64_t C,
                           int transB, int act, int kernelVer);

// FP16-input GEMM: A/B are IEEE fp16 bit patterns (uint16_t storage),
// accumulation and output are fp32. TransB layout as usual.
int kx_metal_matmul_f16(uint32_t M, uint32_t K, uint32_t N,
                        const uint16_t* A, const uint16_t* B, float* C, int transB);

// Flash-style attention. Q/K/V/O: [BH, S, D] contiguous. scale<=0 means
// 1/sqrt(D). D must be <= 128 (returns 0 otherwise, caller falls back).
// Batch 12: 2-D SDPA matching the tape attention op. Q/O (Tq,Dq),
// K/V (Tk,Dk), head_dim splits both (GQA repeat), optional additive
// mask (Tq,Tk) or NULL. head_dim <= 128. Fused flash-style online
// softmax in a single dispatch (vs the CPU multi-loop forward).
int kx_metal_sdpa2d_f32(uint32_t Tq, uint32_t Tk, uint32_t Dq, uint32_t Dk, uint32_t hd,
                        const float* Q, const float* K, const float* V,
                        const float* Mask, float* O);
int kx_metal_attention_f32(uint32_t BH, uint32_t S, uint32_t D,
                           const float* Q, const float* K, const float* V,
                           float* O, float scale, int causal);

// Direct Conv2D, NCHW. bias may be NULL. Returns 0 on validation failure.
int kx_metal_conv2d_f32(uint32_t N, uint32_t Cin, uint32_t H, uint32_t W,
                        uint32_t Cout, uint32_t KH, uint32_t KW,
                        uint32_t stride, uint32_t pad,
                        const float* X, const float* Wt, const float* bias,
                        float* O, int act);

// Command-buffer batching: enqueue ops on one command buffer, one
// commit+wait at kx_batch_commit. Results of enqueued host-pointer ops
// are copied back at commit (not before). Amortizes launch overhead
// across a graph/step instead of paying commit+wait per op.
uint64_t kx_batch_new(void);   // 0 on failure
int kx_batch_matmul(uint64_t batch, uint32_t M, uint32_t K, uint32_t N,
                    const float* A, const float* B, const float* bias,
                    float* C, int transB, int act);
int kx_batch_act(uint64_t batch, uint32_t n, const float* a, float* o, int act);
int kx_batch_commit(uint64_t batch);  // waits, copies results back, frees batch
void kx_batch_cancel(uint64_t batch); // waits, discards results, frees batch

// Batch 12 session batching: routes subsequent host-pointer ops onto
// one retained command buffer (one commit+wait total). Results are
// not readable until kx_metal_batch_end returns 1 (copybacks defer).
// For runs of independent ops; do not mix with kx_batch_* handles.
int kx_metal_batch_begin(void);
int kx_metal_batch_end(void);

// ---- resident buffer handles -------------------------------------------------
uint64_t kx_buf_new(size_t bytes);                       // 0 on failure
int      kx_buf_write(uint64_t h, const void* src, size_t bytes);
int      kx_buf_read(uint64_t h, void* dst, size_t bytes);
void*    kx_buf_host_ptr(uint64_t h);                    // shared-memory ptr
void     kx_buf_free(uint64_t h);

// ---- GEMM family (host pointers; handles for hot loops below) ----------------
// C[MxN] = A[MxK] * B[KxN] (transB=0) or A[MxK] * B[NxK]^T (transB=1),
// plus optional fused bias[N] and activation.
int kx_metal_matmul_f32(uint32_t M, uint32_t K, uint32_t N,
                        const float* A, const float* B, float* C, int transB);
int kx_metal_matmul_bias_act_f32(uint32_t M, uint32_t K, uint32_t N,
                                 const float* A, const float* B,
                                 const float* bias, float* C,
                                 int transB, int act);
int kx_metal_batched_matmul_f32(uint32_t batch, uint32_t M, uint32_t K, uint32_t N,
                                const float* A, const float* B, float* C,
                                uint32_t strideA, uint32_t strideB, uint32_t strideC,
                                int transB);
// y[rows] = act(W[rows,K] * x[K] + bias[rows]) — the decode-step kernel.
int kx_metal_gemv_f32(uint32_t rows, uint32_t K, const float* W, const float* x,
                      const float* bias, float* y, int act);
// Weight-only quantization. W8: int8 [N,K] + scale[N]. W4: packed uint8
// [N, ceil(K/2)] (low nibble first, signed) + scale[N]. C = A * dequant(W)^T.
int kx_metal_matmul_w8_f32(uint32_t M, uint32_t K, uint32_t N,
                           const float* A, const int8_t* W, const float* scale,
                           const float* bias, float* C, int act);
int kx_metal_matmul_w4_f32(uint32_t M, uint32_t K, uint32_t N,
                           const float* A, const uint8_t* W, const float* scale,
                           const float* bias, float* C, int act);

// Handle variants (weights stay resident; no per-call copies).
int kx_metal_matmul_buf(uint32_t M, uint32_t K, uint32_t N,
                        uint64_t A, uint64_t B, const float* bias, uint64_t C,
                        int transB, int act);
int kx_metal_gemv_buf(uint32_t rows, uint32_t K, uint64_t W, uint64_t x,
                      const float* bias, uint64_t y, int act);

// ---- elementwise / reductions / rows ------------------------------------------
int kx_metal_add_f32(uint32_t n, const float* a, const float* b, float* o);
int kx_metal_sub_f32(uint32_t n, const float* a, const float* b, float* o);
int kx_metal_mul_f32(uint32_t n, const float* a, const float* b, float* o);
int kx_metal_div_f32(uint32_t n, const float* a, const float* b, float* o);
int kx_metal_act_f32(uint32_t n, const float* a, float* o, int act);
int kx_metal_add_bias_act_f32(uint32_t M, uint32_t N, const float* x,
                              const float* bias, float* o, int act);
int kx_metal_sum_f32(uint32_t n, const float* a, float* out);   // single value
int kx_metal_softmax_rows_f32(uint32_t M, uint32_t N, const float* x,
                              float* out, float scale);        // x may alias out
int kx_metal_layernorm_f32(uint32_t M, uint32_t N, const float* x,
                           const float* gain, const float* bias,
                           float eps, float* out);             // gain/bias may be NULL
int kx_metal_rmsnorm_f32(uint32_t M, uint32_t N, const float* x,
                         const float* gain, float eps, float* out);
int kx_metal_embedding_f32(uint32_t num, uint32_t dim, uint32_t tableRows,
                           const float* table, const int32_t* idx, float* out);

#ifdef __cplusplus
}
#endif
#endif // KX_METAL_H
