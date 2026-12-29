// kernels.metal — Keryx Metal kernels, Batch 1 (spec sections 4D, 5, 10, 13).
//
// Layout contract (row-major everywhere, validated host-side in kx_metal.mm):
//   A: [M, K]   B: [K, N] (transB=0) or [N, K] (transB=1)   C: [M, N]
// Weights for Linear layers are stored transposed ([out, in]) so no
// transpose copy is ever needed (spec section 5, optimization rules).
// All indexing is bounds-checked; epilogues (bias + activation) are fused
// into GEMM so the intermediate tensor never reaches memory.
//
// Loaded two ways (see kx_metal.mm): precompiled metallib in production,
// runtime source compilation during development (no Xcode required).

#include <metal_stdlib>
using namespace metal;

// ---- shared helpers -------------------------------------------------------

struct GemmParams {
    uint M;
    uint K;
    uint N;
    int act;          // 0 none, 1 relu, 2 gelu, 3 silu, 4 sigmoid, 5 tanh
    uint has_bias;
};

struct BatchParams {
    uint M;
    uint K;
    uint N;
    int act;
    uint has_bias;
    uint strideA;     // elements per batch in A
    uint strideB;     // elements per batch in B
    uint strideC;     // elements per batch in C
};

inline float apply_act(float x, int mode) {
    switch (mode) {
        case 1: return max(x, 0.0f);
        case 2: { // GELU, tanh approximation
            float t = 0.7978845608028654f * (x + 0.044715f * x * x * x);
            return 0.5f * x * (1.0f + tanh(t));
        }
        case 3: return x / (1.0f + exp(-x));            // SiLU / Swish
        case 4: return 1.0f / (1.0f + exp(-x));         // sigmoid
        case 5: return tanh(x);
        default: return x;
    }
}

// ---- tiled GEMM -----------------------------------------------------------
// Threadgroup 16x16, each thread owns a 4x4 micro-tile => 64x64 output tile.
// K is walked in steps of 16 through threadgroup tiles (both operands).
// Edge tiles are zero-padded on load, so any M/N/K works (incl. odd sizes).

template <bool TRANSB>
inline void matmul_tiled_impl(
        device const float* A, device const float* B, device const float* bias,
        device float* C, GemmParams p,
        threadgroup float* As, threadgroup float* Bs,
        uint2 tid, uint2 tg) {
    constexpr uint TM = 4, TN = 4, TK = 16;
    const uint bx = tg.x * 64;
    const uint by = tg.y * 64;
    const uint gx = bx + tid.x * TN;
    const uint gy = by + tid.y * TM;

    float acc[TM][TN];
    for (uint i = 0; i < TM; i++)
        for (uint j = 0; j < TN; j++) acc[i][j] = 0.0f;

    const uint lid = tid.y * 16 + tid.x; // 0..255

    for (uint k0 = 0; k0 < p.K; k0 += TK) {
        // Load A tile [64 rowsM x 16 colsK], 1024 elems / 256 threads.
        for (uint u = 0; u < 4; u++) {
            uint e = lid * 4 + u;
            uint r = e / TK, c = e % TK;
            uint gr = by + r, gk = k0 + c;
            As[e] = (gr < p.M && gk < p.K) ? A[gr * p.K + gk] : 0.0f;
        }
        // Load B tile [16 rowsK x 64 colsN].
        for (uint u = 0; u < 4; u++) {
            uint e = lid * 4 + u;
            uint r = e / 64, c = e % 64;
            uint gk = k0 + r, gn = bx + c;
            float v = 0.0f;
            if (gk < p.K && gn < p.N) {
                v = TRANSB ? B[gn * p.K + gk] : B[gk * p.N + gn];
            }
            Bs[e] = v;
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
        for (uint kk = 0; kk < TK; kk++) {
            for (uint i = 0; i < TM; i++) {
                float a = As[(tid.y * TM + i) * TK + kk];
                for (uint j = 0; j < TN; j++) {
                    acc[i][j] += a * Bs[kk * 64 + tid.x * TN + j];
                }
            }
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }

    for (uint i = 0; i < TM; i++) {
        uint r = gy + i;
        if (r >= p.M) continue;
        for (uint j = 0; j < TN; j++) {
            uint c = gx + j;
            if (c >= p.N) continue;
            float v = acc[i][j];
            if (p.has_bias) v += bias[c];
            C[r * p.N + c] = apply_act(v, p.act);
        }
    }
}

kernel void kx_matmul_tiled_f32(
        device const float* A [[buffer(0)]],
        device const float* B [[buffer(1)]],
        device const float* bias [[buffer(2)]],
        device float* C [[buffer(3)]],
        constant GemmParams& p [[buffer(4)]],
        uint2 tid [[thread_position_in_threadgroup]],
        uint2 tg [[threadgroup_position_in_grid]]) {
    threadgroup float As[64 * 16];
    threadgroup float Bs[16 * 64];
    matmul_tiled_impl<false>(A, B, bias, C, p, As, Bs, tid, tg);
}

kernel void kx_matmul_tiled_transb_f32(
        device const float* A [[buffer(0)]],
        device const float* B [[buffer(1)]],
        device const float* bias [[buffer(2)]],
        device float* C [[buffer(3)]],
        constant GemmParams& p [[buffer(4)]],
        uint2 tid [[thread_position_in_threadgroup]],
        uint2 tg [[threadgroup_position_in_grid]]) {
    threadgroup float As[64 * 16];
    threadgroup float Bs[16 * 64];
    matmul_tiled_impl<true>(A, B, bias, C, p, As, Bs, tid, tg);
}

// Batched GEMM: threadgroup z selects the batch, strides come from params.
template <bool TRANSB>
inline void batched_impl(
        device const float* A, device const float* B, device const float* bias,
        device float* C, BatchParams p,
        threadgroup float* As, threadgroup float* Bs,
        uint2 tid, uint3 tg) {
    GemmParams gp;
    gp.M = p.M; gp.K = p.K; gp.N = p.N; gp.act = p.act; gp.has_bias = p.has_bias;
    uint b = tg.z;
    matmul_tiled_impl<TRANSB>(A + b * p.strideA, B + b * p.strideB, bias,
                              C + b * p.strideC, gp, As, Bs, tid, uint2(tg.x, tg.y));
}

kernel void kx_batched_matmul_f32(
        device const float* A [[buffer(0)]],
        device const float* B [[buffer(1)]],
        device const float* bias [[buffer(2)]],
        device float* C [[buffer(3)]],
        constant BatchParams& p [[buffer(4)]],
        uint3 tid3 [[thread_position_in_threadgroup]],
        uint3 tg [[threadgroup_position_in_grid]]) {
    threadgroup float As[64 * 16];
    threadgroup float Bs[16 * 64];
    batched_impl<false>(A, B, bias, C, p, As, Bs, uint2(tid3.x, tid3.y), tg);
}

kernel void kx_batched_matmul_transb_f32(
        device const float* A [[buffer(0)]],
        device const float* B [[buffer(1)]],
        device const float* bias [[buffer(2)]],
        device float* C [[buffer(3)]],
        constant BatchParams& p [[buffer(4)]],
        uint3 tid3 [[thread_position_in_threadgroup]],
        uint3 tg [[threadgroup_position_in_grid]]) {
    threadgroup float As[64 * 16];
    threadgroup float Bs[16 * 64];
    batched_impl<true>(A, B, bias, C, p, As, Bs, uint2(tid3.x, tid3.y), tg);
}

// ---- GEMV (decode path: M small, memory-bound) ----------------------------
// One simdgroup (32 lanes) per output row. y[r] = act(dot(W[r,:], x) + b[r])
// W is [rows, K] row-major (the transposed-weight layout). float4 loads when
// the host guarantees K % 4 == 0 (dispatch choice in kx_metal.mm).

struct GemvParams { uint K; int act; uint has_bias; uint vec4; uint pad; };

kernel void kx_gemv_f32(
        device const float* W [[buffer(0)]],
        device const float* x [[buffer(1)]],
        device const float* bias [[buffer(2)]],
        device float* y [[buffer(3)]],
        constant GemvParams& p [[buffer(4)]],
        uint lane [[thread_position_in_threadgroup]],
        uint row [[threadgroup_position_in_grid]]) {
    float partial = 0.0f;
    if (p.vec4) {
        device const float4* w4 = (device const float4*)(W + (size_t)row * p.K);
        device const float4* x4 = (device const float4*)x;
        uint k4 = p.K / 4;
        float p0 = 0, p1 = 0, p2 = 0, p3 = 0;
        uint k = lane;
        for (; k + 96 < k4; k += 128) {
            float4 a0 = w4[k];      float4 b0 = x4[k];      p0 += a0.x*b0.x + a0.y*b0.y + a0.z*b0.z + a0.w*b0.w;
            float4 a1 = w4[k + 32]; float4 b1 = x4[k + 32]; p1 += a1.x*b1.x + a1.y*b1.y + a1.z*b1.z + a1.w*b1.w;
            float4 a2 = w4[k + 64]; float4 b2 = x4[k + 64]; p2 += a2.x*b2.x + a2.y*b2.y + a2.z*b2.z + a2.w*b2.w;
            float4 a3 = w4[k + 96]; float4 b3 = x4[k + 96]; p3 += a3.x*b3.x + a3.y*b3.y + a3.z*b3.z + a3.w*b3.w;
        }
        partial = p0 + p1 + p2 + p3;
        for (; k < k4; k += 32) {
            float4 wv = w4[k];
            float4 xv = x4[k];
            partial += wv.x * xv.x + wv.y * xv.y + wv.z * xv.z + wv.w * xv.w;
        }
    } else {
        device const float* w = W + (size_t)row * p.K;
        for (uint k = lane; k < p.K; k += 32) partial += w[k] * x[k];
    }
    float total = simd_sum(partial);
    if (lane == 0) {
        if (p.has_bias) total += bias[row];
        y[row] = apply_act(total, p.act);
    }
}

// ---- weight-only quantized GEMM (W transposed: [N, K]) --------------------
// A f32 [M,K] x dequant(W)^T -> C f32 [M,N]. Per-output-channel scales.
// INT8: W int8 [N,K], scale[N]. INT4: W packed uint8 [N, ceil(K/2)],
// low nibble = even k, signed symmetric (-8..7), scale[N].

struct QuantParams { uint M; uint K; uint N; int act; uint has_bias; uint kHalf; uint pad0; uint pad1; };

template <typename WTYPE>
inline void quant_tiled_impl(
        device const float* A, device const WTYPE* W, device const float* scale,
        device const float* bias, device float* C, QuantParams p,
        threadgroup float* As, threadgroup float* Bs,
        uint2 tid, uint2 tg, int mode) {
    constexpr uint TM = 4, TN = 4, TK = 16;
    const uint bx = tg.x * 64;
    const uint by = tg.y * 64;
    const uint gx = bx + tid.x * TN;
    const uint gy = by + tid.y * TM;

    float acc[TM][TN];
    for (uint i = 0; i < TM; i++)
        for (uint j = 0; j < TN; j++) acc[i][j] = 0.0f;

    const uint lid = tid.y * 16 + tid.x;
    for (uint k0 = 0; k0 < p.K; k0 += TK) {
        for (uint u = 0; u < 4; u++) {
            uint e = lid * 4 + u;
            uint r = e / TK, c = e % TK;
            uint gr = by + r, gk = k0 + c;
            As[e] = (gr < p.M && gk < p.K) ? A[gr * p.K + gk] : 0.0f;
        }
        for (uint u = 0; u < 4; u++) {
            uint e = lid * 4 + u;
            uint r = e / 64, c = e % 64;       // r = k offset, c = n offset
            uint gk = k0 + r, gn = bx + c;
            float v = 0.0f;
            if (gk < p.K && gn < p.N) {
                float wv;
                if (mode == 8) {
                    wv = (float)((device const int8_t*)W)[(size_t)gn * p.K + gk];
                } else {
                    uint8_t byte = ((device const uint8_t*)W)[(size_t)gn * p.kHalf + (gk >> 1)];
                    int nib = (gk & 1) ? (int)(byte >> 4) : (int)(byte & 0xFu);
                    wv = (float)(nib >= 8 ? nib - 16 : nib);
                }
                v = wv * scale[gn];
            }
            Bs[e] = v;
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
        for (uint kk = 0; kk < TK; kk++) {
            for (uint i = 0; i < TM; i++) {
                float a = As[(tid.y * TM + i) * TK + kk];
                for (uint j = 0; j < TN; j++)
                    acc[i][j] += a * Bs[kk * 64 + tid.x * TN + j];
            }
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }

    for (uint i = 0; i < TM; i++) {
        uint r = gy + i;
        if (r >= p.M) continue;
        for (uint j = 0; j < TN; j++) {
            uint c = gx + j;
            if (c >= p.N) continue;
            float v = acc[i][j];
            if (p.has_bias) v += bias[c];
            C[r * p.N + c] = apply_act(v, p.act);
        }
    }
}

kernel void kx_matmul_w8a32_f32(
        device const float* A [[buffer(0)]],
        device const int8_t* W [[buffer(1)]],
        device const float* scale [[buffer(2)]],
        device const float* bias [[buffer(3)]],
        device float* C [[buffer(4)]],
        constant QuantParams& p [[buffer(5)]],
        uint2 tid [[thread_position_in_threadgroup]],
        uint2 tg [[threadgroup_position_in_grid]]) {
    threadgroup float As[64 * 16];
    threadgroup float Bs[16 * 64];
    quant_tiled_impl<int8_t>(A, W, scale, bias, C, p, As, Bs, tid, tg, 8);
}

kernel void kx_matmul_w4a32_f32(
        device const float* A [[buffer(0)]],
        device const uint8_t* W [[buffer(1)]],
        device const float* scale [[buffer(2)]],
        device const float* bias [[buffer(3)]],
        device float* C [[buffer(4)]],
        constant QuantParams& p [[buffer(5)]],
        uint2 tid [[thread_position_in_threadgroup]],
        uint2 tg [[threadgroup_position_in_grid]]) {
    threadgroup float As[64 * 16];
    threadgroup float Bs[16 * 64];
    quant_tiled_impl<uint8_t>(A, W, scale, bias, C, p, As, Bs, tid, tg, 4);
}

// ---- elementwise ------------------------------------------------------------

struct VecParams { uint n; };

kernel void kx_add_f32(device const float* a [[buffer(0)]], device const float* b [[buffer(1)]],
                       device float* o [[buffer(2)]], constant VecParams& p [[buffer(3)]],
                       uint i [[thread_position_in_grid]]) {
    if (i < p.n) o[i] = a[i] + b[i];
}
kernel void kx_sub_f32(device const float* a [[buffer(0)]], device const float* b [[buffer(1)]],
                       device float* o [[buffer(2)]], constant VecParams& p [[buffer(3)]],
                       uint i [[thread_position_in_grid]]) {
    if (i < p.n) o[i] = a[i] - b[i];
}
kernel void kx_mul_f32(device const float* a [[buffer(0)]], device const float* b [[buffer(1)]],
                       device float* o [[buffer(2)]], constant VecParams& p [[buffer(3)]],
                       uint i [[thread_position_in_grid]]) {
    if (i < p.n) o[i] = a[i] * b[i];
}
kernel void kx_div_f32(device const float* a [[buffer(0)]], device const float* b [[buffer(1)]],
                       device float* o [[buffer(2)]], constant VecParams& p [[buffer(3)]],
                       uint i [[thread_position_in_grid]]) {
    if (i < p.n) o[i] = a[i] / b[i];
}

struct ActParams { uint n; int mode; uint pad0; uint pad1; };

kernel void kx_act_f32(device const float* a [[buffer(0)]], device float* o [[buffer(1)]],
                       constant ActParams& p [[buffer(2)]],
                       uint i [[thread_position_in_grid]]) {
    if (i < p.n) o[i] = apply_act(a[i], p.mode);
}

// Fused row-broadcast bias + activation: o[m,n] = act(x[m,n] + bias[n]).
struct BiasActParams { uint M; uint N; int act; uint pad; };

kernel void kx_add_bias_act_f32(
        device const float* x [[buffer(0)]], device const float* bias [[buffer(1)]],
        device float* o [[buffer(2)]], constant BiasActParams& p [[buffer(3)]],
        uint2 pos [[thread_position_in_grid]]) {
    if (pos.x < p.N && pos.y < p.M) {
        uint idx = pos.y * p.N + pos.x;
        o[idx] = apply_act(x[idx] + bias[pos.x], p.act);
    }
}

// ---- reductions -------------------------------------------------------------
// Global sum in two dispatches: block partials, then one group reduces them.

struct SumParams { uint n; uint nGroups; uint stride; uint pad; };

kernel void kx_sum_partial_f32(
        device const float* a [[buffer(0)]], device float* partials [[buffer(1)]],
        constant SumParams& p [[buffer(2)]],
        uint lane [[thread_position_in_threadgroup]],
        uint group [[threadgroup_position_in_grid]]) {
    float s = 0.0f;
    uint base = group * p.stride;
    for (uint i = lane; i < p.stride; i += 256) {
        uint idx = base + i;
        if (idx < p.n) s += a[idx];
    }
    // threadgroup tree via shared memory + simdgroup-friendly layout:
    // lane here spans 256 threads = 8 simdgroups; reduce within + across.
    float g = simd_sum(s);
    threadgroup float red[8];
    uint sg = lane >> 5;
    if ((lane & 31) == 0) red[sg] = g;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lane == 0) {
        float t = 0.0f;
        for (uint i = 0; i < 8; i++) t += red[i];
        partials[group] = t;
    }
}

kernel void kx_sum_final_f32(
        device const float* partials [[buffer(0)]], device float* out [[buffer(1)]],
        constant SumParams& p [[buffer(2)]],
        uint lane [[thread_position_in_threadgroup]]) {
    float s = 0.0f;
    for (uint i = lane; i < p.nGroups; i += 32) s += partials[i];
    float t = simd_sum(s);
    if (lane == 0) out[0] = t;
}

// ---- softmax / normalization (one simdgroup per row) ------------------------

struct RowParams { uint cols; float scale; float eps; uint has_second; uint pad; };

kernel void kx_softmax_rows_f32(
        device const float* x [[buffer(0)]], device float* o [[buffer(1)]],
        constant RowParams& p [[buffer(2)]],
        uint lane [[thread_position_in_threadgroup]],
        uint row [[threadgroup_position_in_grid]]) {
    device const float* r = x + (size_t)row * p.cols;
    device float* orow = o + (size_t)row * p.cols;
    float local_max = -INFINITY;
    for (uint c = lane; c < p.cols; c += 32) local_max = max(local_max, r[c] * p.scale);
    float mx = simd_max(local_max);
    float local_sum = 0.0f;
    for (uint c = lane; c < p.cols; c += 32) local_sum += exp(r[c] * p.scale - mx);
    float sum = simd_sum(local_sum);
    float inv = (sum > 0.0f) ? (1.0f / sum) : 0.0f;
    for (uint c = lane; c < p.cols; c += 32) orow[c] = exp(r[c] * p.scale - mx) * inv;
}

kernel void kx_layernorm_f32(
        device const float* x [[buffer(0)]], device const float* gain [[buffer(1)]],
        device const float* bias [[buffer(2)]], device float* o [[buffer(3)]],
        constant RowParams& p [[buffer(4)]],
        uint lane [[thread_position_in_threadgroup]],
        uint row [[threadgroup_position_in_grid]]) {
    device const float* r = x + (size_t)row * p.cols;
    float s = 0.0f;
    for (uint c = lane; c < p.cols; c += 32) s += r[c];
    float mean = simd_sum(s) / (float)p.cols;
    float vs = 0.0f;
    for (uint c = lane; c < p.cols; c += 32) { float d = r[c] - mean; vs += d * d; }
    float var = simd_sum(vs) / (float)p.cols;
    float inv = 1.0f / sqrt(var + p.eps);
    device float* orow = o + (size_t)row * p.cols;
    for (uint c = lane; c < p.cols; c += 32) {
        float v = (r[c] - mean) * inv;
        if (p.has_second) v = v * gain[c] + bias[c];
        orow[c] = v;
    }
}

kernel void kx_rmsnorm_f32(
        device const float* x [[buffer(0)]], device const float* gain [[buffer(1)]],
        device float* o [[buffer(2)]], constant RowParams& p [[buffer(3)]],
        uint lane [[thread_position_in_threadgroup]],
        uint row [[threadgroup_position_in_grid]]) {
    device const float* r = x + (size_t)row * p.cols;
    float ss = 0.0f;
    for (uint c = lane; c < p.cols; c += 32) ss += r[c] * r[c];
    float ms = simd_sum(ss) / (float)p.cols;
    float inv = 1.0f / sqrt(ms + p.eps);
    device float* orow = o + (size_t)row * p.cols;
    for (uint c = lane; c < p.cols; c += 32) {
        float v = r[c] * inv;
        if (p.has_second) v *= gain[c];
        orow[c] = v;
    }
}

// ---- embedding lookup ---------------------------------------------------------

struct EmbParams { uint num; uint dim; uint pad0; uint pad1; };

kernel void kx_embedding_f32(
        device const float* table [[buffer(0)]], device const uint* idx [[buffer(1)]],
        device float* o [[buffer(2)]], constant EmbParams& p [[buffer(3)]],
        uint2 pos [[thread_position_in_grid]]) {
    if (pos.x < p.dim && pos.y < p.num) {
        o[pos.y * p.dim + pos.x] = table[idx[pos.y] * p.dim + pos.x];
    }
}

// =========================================================================
// Batch 2 kernels
// =========================================================================

// ---- GEMM v2: 128x64 output tile, 8x4 register blocking -------------------
// Threadgroup 16x16, each thread owns 8 rows x 4 cols. Larger M-tile than
// v1 (64x64) => B tile loads amortized over twice the rows. Selection
// between v1/v2 is by measured shapes in the host (see kx_metal.mm).

template <bool TRANSB>
inline void matmul_128x64_impl(
        device const float* A, device const float* B, device const float* bias,
        device float* C, GemmParams p,
        threadgroup float* As, threadgroup float* Bs,
        uint2 tid, uint2 tg) {
    constexpr uint TM = 8, TN = 4, TK = 16;
    const uint bx = tg.x * 64;
    const uint by = tg.y * 128;
    const uint gx = bx + tid.x * TN;
    const uint gy = by + tid.y * TM;

    float acc[TM][TN];
    for (uint i = 0; i < TM; i++)
        for (uint j = 0; j < TN; j++) acc[i][j] = 0.0f;

    const uint lid = tid.y * 16 + tid.x;

    for (uint k0 = 0; k0 < p.K; k0 += TK) {
        for (uint u = 0; u < 8; u++) {
            uint e = lid * 8 + u;
            uint r = e / TK, c = e % TK;
            uint gr = by + r, gk = k0 + c;
            As[e] = (gr < p.M && gk < p.K) ? A[gr * p.K + gk] : 0.0f;
        }
        for (uint u = 0; u < 4; u++) {
            uint e = lid * 4 + u;
            uint r = e / 64, c = e % 64;
            uint gk = k0 + r, gn = bx + c;
            float v = 0.0f;
            if (gk < p.K && gn < p.N) v = TRANSB ? B[gn * p.K + gk] : B[gk * p.N + gn];
            Bs[e] = v;
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
        for (uint kk = 0; kk < TK; kk++) {
            for (uint i = 0; i < TM; i++) {
                float a = As[(tid.y * TM + i) * TK + kk];
                for (uint j = 0; j < TN; j++)
                    acc[i][j] += a * Bs[kk * 64 + tid.x * TN + j];
            }
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }

    for (uint i = 0; i < TM; i++) {
        uint r = gy + i;
        if (r >= p.M) continue;
        for (uint j = 0; j < TN; j++) {
            uint c = gx + j;
            if (c >= p.N) continue;
            float v = acc[i][j];
            if (p.has_bias) v += bias[c];
            C[r * p.N + c] = apply_act(v, p.act);
        }
    }
}

kernel void kx_matmul_128x64_f32(
        device const float* A [[buffer(0)]],
        device const float* B [[buffer(1)]],
        device const float* bias [[buffer(2)]],
        device float* C [[buffer(3)]],
        constant GemmParams& p [[buffer(4)]],
        uint2 tid [[thread_position_in_threadgroup]],
        uint2 tg [[threadgroup_position_in_grid]]) {
    threadgroup float As[128 * 16];
    threadgroup float Bs[16 * 64];
    matmul_128x64_impl<false>(A, B, bias, C, p, As, Bs, tid, tg);
}

kernel void kx_matmul_128x64_transb_f32(
        device const float* A [[buffer(0)]],
        device const float* B [[buffer(1)]],
        device const float* bias [[buffer(2)]],
        device float* C [[buffer(3)]],
        constant GemmParams& p [[buffer(4)]],
        uint2 tid [[thread_position_in_threadgroup]],
        uint2 tg [[threadgroup_position_in_grid]]) {
    threadgroup float As[128 * 16];
    threadgroup float Bs[16 * 64];
    matmul_128x64_impl<true>(A, B, bias, C, p, As, Bs, tid, tg);
}

// ---- FP16-input GEMM (half storage, fp32 accumulate) -------------------------
// Same 64x64 tiled geometry as v1; threadgroup tiles hold dequantized
// (converted) floats. Input halves are IEEE fp16 bit patterns.

template <bool TRANSB>
inline void matmul_f16_impl(
        device const half* A, device const half* B, device const float* bias,
        device float* C, GemmParams p,
        threadgroup float* As, threadgroup float* Bs,
        uint2 tid, uint2 tg) {
    constexpr uint TM = 4, TN = 4, TK = 16;
    const uint bx = tg.x * 64;
    const uint by = tg.y * 64;
    const uint gx = bx + tid.x * TN;
    const uint gy = by + tid.y * TM;

    float acc[TM][TN];
    for (uint i = 0; i < TM; i++)
        for (uint j = 0; j < TN; j++) acc[i][j] = 0.0f;

    const uint lid = tid.y * 16 + tid.x;
    for (uint k0 = 0; k0 < p.K; k0 += TK) {
        for (uint u = 0; u < 4; u++) {
            uint e = lid * 4 + u;
            uint r = e / TK, c = e % TK;
            uint gr = by + r, gk = k0 + c;
            As[e] = (gr < p.M && gk < p.K) ? (float)A[gr * p.K + gk] : 0.0f;
        }
        for (uint u = 0; u < 4; u++) {
            uint e = lid * 4 + u;
            uint r = e / 64, c = e % 64;
            uint gk = k0 + r, gn = bx + c;
            float v = 0.0f;
            if (gk < p.K && gn < p.N) v = TRANSB ? (float)B[gn * p.K + gk] : (float)B[gk * p.N + gn];
            Bs[e] = v;
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
        for (uint kk = 0; kk < TK; kk++) {
            for (uint i = 0; i < TM; i++) {
                float a = As[(tid.y * TM + i) * TK + kk];
                for (uint j = 0; j < TN; j++)
                    acc[i][j] += a * Bs[kk * 64 + tid.x * TN + j];
            }
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    for (uint i = 0; i < TM; i++) {
        uint r = gy + i;
        if (r >= p.M) continue;
        for (uint j = 0; j < TN; j++) {
            uint c = gx + j;
            if (c >= p.N) continue;
            float v = acc[i][j];
            if (p.has_bias) v += bias[c];
            C[r * p.N + c] = apply_act(v, p.act);
        }
    }
}

kernel void kx_matmul_tiled_f16in_f32out(
        device const half* A [[buffer(0)]],
        device const half* B [[buffer(1)]],
        device const float* bias [[buffer(2)]],
        device float* C [[buffer(3)]],
        constant GemmParams& p [[buffer(4)]],
        uint2 tid [[thread_position_in_threadgroup]],
        uint2 tg [[threadgroup_position_in_grid]]) {
    threadgroup float As[64 * 16];
    threadgroup float Bs[16 * 64];
    matmul_f16_impl<false>(A, B, bias, C, p, As, Bs, tid, tg);
}

kernel void kx_matmul_tiled_f16in_transb_f32out(
        device const half* A [[buffer(0)]],
        device const half* B [[buffer(1)]],
        device const float* bias [[buffer(2)]],
        device float* C [[buffer(3)]],
        constant GemmParams& p [[buffer(4)]],
        uint2 tid [[thread_position_in_threadgroup]],
        uint2 tg [[threadgroup_position_in_grid]]) {
    threadgroup float As[64 * 16];
    threadgroup float Bs[16 * 64];
    matmul_f16_impl<true>(A, B, bias, C, p, As, Bs, tid, tg);
}

// ---- Flash-style attention (one threadgroup per query row) -------------------
// Q,K,V,O: [BH, S, D] contiguous per head. Online softmax in blocks of 64
// keys; the S x S matrix is never materialized. Requires D <= 128 (host
// validates and falls back otherwise). Causal flag masks key > query.

struct AttnParams { uint S; uint D; float scale; uint causal; uint pad0; uint pad1; uint pad2; };

// Batch 12: 2-D SDPA for the tape attention op. Q/O are (Tq,Dq), K/V
// are (Tk,Dk) with head_dim splitting both (GQA: rep = Hq/Hk kv-head
// repeat). Optional additive mask (Tq,Tk). One threadgroup per
// (query row, head); online softmax over 64-key blocks.
struct Sdpa2dParams { uint Tq; uint Tk; uint Dq; uint Dk; uint hd; uint rep; float scale; uint has_mask; };

kernel void kx_sdpa2d_f32(
        device const float* Q [[buffer(0)]],
        device const float* K [[buffer(1)]],
        device const float* V [[buffer(2)]],
        device const float* Mask [[buffer(3)]],
        device float* O [[buffer(4)]],
        constant Sdpa2dParams& p [[buffer(5)]],
        uint2 tid [[thread_position_in_threadgroup]],
        uint2 tg [[threadgroup_position_in_grid]]) {
    const uint lane = tid.x;
    const uint qpos = tg.x;
    const uint h = tg.y;
    const uint hk = h / p.rep;
    device const float* qrow = Q + (size_t)qpos * p.Dq + h * p.hd;
    device const float* kbase = K + hk * p.hd;
    device const float* vbase = V + hk * p.hd;

    threadgroup float scores[64];

    float acc0 = 0, acc1 = 0, acc2 = 0, acc3 = 0;
    float m = -INFINITY;
    float l = 0.0f;

    for (uint k0 = 0; k0 < p.Tk; k0 += 64) {
        uint kend = min(k0 + 64, p.Tk);
        uint blk = kend - k0;
        for (uint idx = lane; idx < blk; idx += 32) {
            uint key = k0 + idx;
            device const float* krow = kbase + (size_t)key * p.Dk;
            float s = 0;
            for (uint d = 0; d < p.hd; d++) s += qrow[d] * krow[d];
            s *= p.scale;
            if (p.has_mask) s += Mask[(size_t)qpos * p.Tk + key];
            scores[idx] = s;
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);

        float localMax = -INFINITY;
        for (uint idx = lane; idx < blk; idx += 32) localMax = max(localMax, scores[idx]);
        float blockMax = simd_max(localMax);
        float mNew = max(m, blockMax);
        float alpha = (m == -INFINITY) ? 0.0f : exp(m - mNew);
        acc0 *= alpha; acc1 *= alpha; acc2 *= alpha; acc3 *= alpha;

        float localSum = 0;
        for (uint idx = lane; idx < blk; idx += 32) localSum += exp(scores[idx] - mNew);
        float blockSum = simd_sum(localSum);
        l = l * alpha + blockSum;

        for (uint idx = 0; idx < blk; idx++) {
            float w = exp(scores[idx] - mNew);
            device const float* vrow = vbase + (size_t)(k0 + idx) * p.Dk;
            uint d0 = lane;
            if (d0 < p.hd) acc0 += w * vrow[d0];
            if (d0 + 32 < p.hd) acc1 += w * vrow[d0 + 32];
            if (d0 + 64 < p.hd) acc2 += w * vrow[d0 + 64];
            if (d0 + 96 < p.hd) acc3 += w * vrow[d0 + 96];
        }
        m = mNew;
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }

    device float* orow = O + (size_t)qpos * p.Dq + h * p.hd;
    float inv = (l > 0.0f) ? (1.0f / l) : 0.0f;
    uint d0 = lane;
    if (d0 < p.hd) orow[d0] = acc0 * inv;
    if (d0 + 32 < p.hd) orow[d0 + 32] = acc1 * inv;
    if (d0 + 64 < p.hd) orow[d0 + 64] = acc2 * inv;
    if (d0 + 96 < p.hd) orow[d0 + 96] = acc3 * inv;
}


kernel void kx_attention_f32(
        device const float* Q [[buffer(0)]],
        device const float* K [[buffer(1)]],
        device const float* V [[buffer(2)]],
        device float* O [[buffer(3)]],
        constant AttnParams& p [[buffer(4)]],
        uint2 tid [[thread_position_in_threadgroup]],
        uint2 tg [[threadgroup_position_in_grid]]) {
    const uint lane = tid.x;
    const uint qpos = tg.x;
    const uint bh = tg.y;
    device const float* qrow = Q + ((size_t)bh * p.S + qpos) * p.D;
    device const float* kbase = K + (size_t)bh * p.S * p.D;
    device const float* vbase = V + (size_t)bh * p.S * p.D;

    threadgroup float scores[64];

    float acc0 = 0, acc1 = 0, acc2 = 0, acc3 = 0;
    float m = -INFINITY;
    float l = 0.0f;

    for (uint k0 = 0; k0 < p.S; k0 += 64) {
        uint kend = min(k0 + 64, p.S);
        uint blk = kend - k0;
        for (uint idx = lane; idx < blk; idx += 32) {
            uint key = k0 + idx;
            device const float* krow = kbase + (size_t)key * p.D;
            float s = 0;
            for (uint d = 0; d < p.D; d++) s += qrow[d] * krow[d];
            s *= p.scale;
            if (p.causal && key > qpos) s = -INFINITY;
            scores[idx] = s;
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);

        float localMax = -INFINITY;
        for (uint idx = lane; idx < blk; idx += 32) localMax = max(localMax, scores[idx]);
        float blockMax = simd_max(localMax);
        float mNew = max(m, blockMax);
        float alpha = (m == -INFINITY) ? 0.0f : exp(m - mNew);
        acc0 *= alpha; acc1 *= alpha; acc2 *= alpha; acc3 *= alpha;

        float localSum = 0;
        for (uint idx = lane; idx < blk; idx += 32) localSum += exp(scores[idx] - mNew);
        float blockSum = simd_sum(localSum);
        l = l * alpha + blockSum;

        // PV: lanes own output dims (lane, lane+32, ...), loop over keys.
        for (uint idx = 0; idx < blk; idx++) {
            float w = exp(scores[idx] - mNew);
            device const float* vrow = vbase + (size_t)(k0 + idx) * p.D;
            uint d0 = lane;
            if (d0 < p.D) acc0 += w * vrow[d0];
            if (d0 + 32 < p.D) acc1 += w * vrow[d0 + 32];
            if (d0 + 64 < p.D) acc2 += w * vrow[d0 + 64];
            if (d0 + 96 < p.D) acc3 += w * vrow[d0 + 96];
        }
        m = mNew;
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }

    device float* orow = O + ((size_t)bh * p.S + qpos) * p.D;
    float inv = (l > 0.0f) ? (1.0f / l) : 0.0f;
    uint d0 = lane;
    if (d0 < p.D) orow[d0] = acc0 * inv;
    if (d0 + 32 < p.D) orow[d0 + 32] = acc1 * inv;
    if (d0 + 64 < p.D) orow[d0 + 64] = acc2 * inv;
    if (d0 + 96 < p.D) orow[d0 + 96] = acc3 * inv;
}

// ---- Conv2D direct (NCHW) -------------------------------------------------------
// X: [N, Cin, H, W]  Wt: [Cout, Cin, KH, KW]  bias: [Cout] or none
// O: [N, Cout, Ho, Wo], Ho = (H + 2*pad - KH)/stride + 1 (same for Wo).
// One thread per output element; im2col+GEMM selection is a later batch
// concern (measured), direct keeps bounds trivially correct.

struct ConvParams {
    uint N, Cin, H, W, Cout, KH, KW, Ho, Wo;
    uint stride, pad, act, has_bias;
};

kernel void kx_conv2d_f32(
        device const float* X [[buffer(0)]],
        device const float* Wt [[buffer(1)]],
        device const float* bias [[buffer(2)]],
        device float* O [[buffer(3)]],
        constant ConvParams& p [[buffer(4)]],
        uint3 pos [[thread_position_in_grid]]) {
    uint ow = pos.x, oh = pos.y, nc = pos.z;
    if (ow >= p.Wo || oh >= p.Ho) return;
    uint oc = nc % p.Cout;
    uint n = nc / p.Cout;
    float acc = 0;
    for (uint ci = 0; ci < p.Cin; ci++) {
        for (uint kh = 0; kh < p.KH; kh++) {
            int ih = (int)(oh * p.stride) + (int)kh - (int)p.pad;
            if (ih < 0 || ih >= (int)p.H) continue;
            for (uint kw = 0; kw < p.KW; kw++) {
                int iw = (int)(ow * p.stride) + (int)kw - (int)p.pad;
                if (iw < 0 || iw >= (int)p.W) continue;
                float xv = X[((size_t)n * p.Cin + ci) * p.H * p.W + (size_t)ih * p.W + iw];
                float wv = Wt[(((size_t)oc * p.Cin + ci) * p.KH + kh) * p.KW + kw];
                acc += xv * wv;
            }
        }
    }
    if (p.has_bias) acc += bias[oc];
    O[((size_t)n * p.Cout + oc) * p.Ho * p.Wo + (size_t)oh * p.Wo + ow] = apply_act(acc, (int)p.act);
}


// =========================================================================
// Batch 4 kernels: transpose-mode GEMM, vec4 GEMM v3, backward primitives
// =========================================================================

// ---- GEMM with optional operand transposition ------------------------------
// Logical C[M,N] = A[M,K] @ B[K,N]. transA: A stored [K,M] (transposed).
// transB: B stored [N,K] (transposed). This is what backward needs:
//   dA = grad[M,N] @ B[K,N]^T   -> transA=0, transB=1, inner=N, Nout=K
//   dB = A[M,K]^T @ grad[M,N]   -> transA=1, transB=0, Mout=K, inner=M
// Same 64x64 tiled geometry as v1; loads fetch through the storage layout.

template <bool TRANSA, bool TRANSB>
inline void matmul_op_impl(
        device const float* A, device const float* B, device const float* bias,
        device float* C, GemmParams p,
        threadgroup float* As, threadgroup float* Bs,
        uint2 tid, uint2 tg) {
    constexpr uint TM = 4, TN = 4, TK = 16;
    const uint bx = tg.x * 64;
    const uint by = tg.y * 64;
    const uint gx = bx + tid.x * TN;
    const uint gy = by + tid.y * TM;

    float acc[TM][TN];
    for (uint i = 0; i < TM; i++)
        for (uint j = 0; j < TN; j++) acc[i][j] = 0.0f;

    const uint lid = tid.y * 16 + tid.x;
    for (uint k0 = 0; k0 < p.K; k0 += TK) {
        for (uint u = 0; u < 4; u++) {
            uint e = lid * 4 + u;
            uint r = e / TK, c = e % TK;
            uint gr = by + r, gk = k0 + c;
            float v = 0.0f;
            if (gr < p.M && gk < p.K) v = TRANSA ? A[gk * p.M + gr] : A[gr * p.K + gk];
            As[e] = v;
        }
        for (uint u = 0; u < 4; u++) {
            uint e = lid * 4 + u;
            uint r = e / 64, c = e % 64;
            uint gk = k0 + r, gn = bx + c;
            float v = 0.0f;
            if (gk < p.K && gn < p.N) v = TRANSB ? B[gn * p.K + gk] : B[gk * p.N + gn];
            Bs[e] = v;
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
        for (uint kk = 0; kk < TK; kk++) {
            for (uint i = 0; i < TM; i++) {
                float a = As[(tid.y * TM + i) * TK + kk];
                for (uint j = 0; j < TN; j++)
                    acc[i][j] += a * Bs[kk * 64 + tid.x * TN + j];
            }
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    for (uint i = 0; i < TM; i++) {
        uint r = gy + i;
        if (r >= p.M) continue;
        for (uint j = 0; j < TN; j++) {
            uint c = gx + j;
            if (c >= p.N) continue;
            float v = acc[i][j];
            if (p.has_bias) v += bias[c];
            C[r * p.N + c] = apply_act(v, p.act);
        }
    }
}

kernel void kx_matmul_op_nn_f32(
        device const float* A [[buffer(0)]], device const float* B [[buffer(1)]],
        device const float* bias [[buffer(2)]], device float* C [[buffer(3)]],
        constant GemmParams& p [[buffer(4)]],
        uint2 tid [[thread_position_in_threadgroup]], uint2 tg [[threadgroup_position_in_grid]]) {
    threadgroup float As[64 * 16];
    threadgroup float Bs[16 * 64];
    matmul_op_impl<false, false>(A, B, bias, C, p, As, Bs, tid, tg);
}
kernel void kx_matmul_op_nt_f32(
        device const float* A [[buffer(0)]], device const float* B [[buffer(1)]],
        device const float* bias [[buffer(2)]], device float* C [[buffer(3)]],
        constant GemmParams& p [[buffer(4)]],
        uint2 tid [[thread_position_in_threadgroup]], uint2 tg [[threadgroup_position_in_grid]]) {
    threadgroup float As[64 * 16];
    threadgroup float Bs[16 * 64];
    matmul_op_impl<false, true>(A, B, bias, C, p, As, Bs, tid, tg);
}
kernel void kx_matmul_op_tn_f32(
        device const float* A [[buffer(0)]], device const float* B [[buffer(1)]],
        device const float* bias [[buffer(2)]], device float* C [[buffer(3)]],
        constant GemmParams& p [[buffer(4)]],
        uint2 tid [[thread_position_in_threadgroup]], uint2 tg [[threadgroup_position_in_grid]]) {
    threadgroup float As[64 * 16];
    threadgroup float Bs[16 * 64];
    matmul_op_impl<true, false>(A, B, bias, C, p, As, Bs, tid, tg);
}
kernel void kx_matmul_op_tt_f32(
        device const float* A [[buffer(0)]], device const float* B [[buffer(1)]],
        device const float* bias [[buffer(2)]], device float* C [[buffer(3)]],
        constant GemmParams& p [[buffer(4)]],
        uint2 tid [[thread_position_in_threadgroup]], uint2 tg [[threadgroup_position_in_grid]]) {
    threadgroup float As[64 * 16];
    threadgroup float Bs[16 * 64];
    matmul_op_impl<true, true>(A, B, bias, C, p, As, Bs, tid, tg);
}

// ---- GEMM v3: float4-vectorized tile loads -----------------------------------
// Requires K % 4 == 0 and (transB or N % 4 == 0); host dispatch guarantees
// this (kx_metal.mm falls back to v1 otherwise). One float4 per thread per
// tile load instead of four scalars: fewer load instructions, wider reuse.

template <bool TRANSB>
inline void matmul_vec4_impl(
        device const float* A, device const float* B, device const float* bias,
        device float* C, GemmParams p,
        threadgroup float* As, threadgroup float* Bs,
        uint2 tid, uint2 tg) {
    constexpr uint TM = 4, TN = 4, TK = 16;
    const uint bx = tg.x * 64;
    const uint by = tg.y * 64;
    const uint gx = bx + tid.x * TN;
    const uint gy = by + tid.y * TM;

    float acc[TM][TN];
    for (uint i = 0; i < TM; i++)
        for (uint j = 0; j < TN; j++) acc[i][j] = 0.0f;

    const uint lid = tid.y * 16 + tid.x; // 0..255, one vec4 unit per thread
    threadgroup float4* As4 = (threadgroup float4*)As;
    threadgroup float4* Bs4 = (threadgroup float4*)Bs;

    for (uint k0 = 0; k0 < p.K; k0 += TK) {
        {
            uint r = lid >> 2;        // 0..63 rows of A tile
            uint c4 = lid & 3;        // 0..3 vec4 along K
            uint gr = by + r;
            float4 v = float4(0.0f);
            if (gr < p.M) {
                device const float4* src = (device const float4*)(A + gr * p.K + k0);
                v = src[c4];
            }
            As4[r * 4 + c4] = v;
        }
        if (!TRANSB) {
            uint r = lid >> 4;        // 0..15 rows (K) of B tile
            uint c4 = lid & 15;       // 0..15 vec4 along N
            uint gk = k0 + r;
            uint gn = bx + c4 * 4;
            float4 v = float4(0.0f);
            if (gk < p.K && gn < p.N) {
                device const float4* src = (device const float4*)(B + gk * p.N + bx);
                v = src[c4];
            }
            Bs4[r * 16 + c4] = v;
        } else {
            uint r = lid >> 2;        // 0..63 cols (N) of B tile
            uint c4 = lid & 3;        // vec4 along K (stored layout)
            uint gn = bx + r;
            float4 v = float4(0.0f);
            if (gn < p.N) {
                device const float4* src = (device const float4*)(B + gn * p.K + k0);
                v = src[c4];
            }
            Bs[(c4 * 4 + 0) * 64 + r] = v.x;
            Bs[(c4 * 4 + 1) * 64 + r] = v.y;
            Bs[(c4 * 4 + 2) * 64 + r] = v.z;
            Bs[(c4 * 4 + 3) * 64 + r] = v.w;
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
        for (uint kk = 0; kk < TK; kk++) {
            for (uint i = 0; i < TM; i++) {
                float a = As[(tid.y * TM + i) * TK + kk];
                for (uint j = 0; j < TN; j++)
                    acc[i][j] += a * Bs[kk * 64 + tid.x * TN + j];
            }
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    for (uint i = 0; i < TM; i++) {
        uint r = gy + i;
        if (r >= p.M) continue;
        for (uint j = 0; j < TN; j++) {
            uint c = gx + j;
            if (c >= p.N) continue;
            float v = acc[i][j];
            if (p.has_bias) v += bias[c];
            C[r * p.N + c] = apply_act(v, p.act);
        }
    }
}

kernel void kx_matmul_tiled_vec4_f32(
        device const float* A [[buffer(0)]], device const float* B [[buffer(1)]],
        device const float* bias [[buffer(2)]], device float* C [[buffer(3)]],
        constant GemmParams& p [[buffer(4)]],
        uint2 tid [[thread_position_in_threadgroup]], uint2 tg [[threadgroup_position_in_grid]]) {
    threadgroup float As[64 * 16];
    threadgroup float Bs[16 * 64];
    matmul_vec4_impl<false>(A, B, bias, C, p, As, Bs, tid, tg);
}
kernel void kx_matmul_tiled_vec4_transb_f32(
        device const float* A [[buffer(0)]], device const float* B [[buffer(1)]],
        device const float* bias [[buffer(2)]], device float* C [[buffer(3)]],
        constant GemmParams& p [[buffer(4)]],
        uint2 tid [[thread_position_in_threadgroup]], uint2 tg [[threadgroup_position_in_grid]]) {
    threadgroup float As[64 * 16];
    threadgroup float Bs[16 * 64];
    matmul_vec4_impl<true>(A, B, bias, C, p, As, Bs, tid, tg);
}

// ---- unary backward -------------------------------------------------------------
// out[i] = grad[i] * f'(x[i]) for elementwise f. Modes:
// 0 relu, 1 sigmoid, 2 tanh, 3 exp, 4 log (x!=0), 5 neg (x ignored).

struct UnaryBwdParams { uint n; int mode; uint pad0; uint pad1; float aux; };

// erf via Abramowitz-Stegun 7.1.26 rational approximation (|error| <= 1.5e-7);
// this SDK's Metal stdlib declares no erf.
inline float kx_erf(float x) {
    float s = x < 0.0f ? -1.0f : 1.0f;
    float ax = fabs(x);
    float t = 1.0f / (1.0f + 0.3275911f * ax);
    float y = 1.0f - (((((1.061405429f * t - 1.453152027f) * t) + 1.421413741f) * t - 0.284496736f) * t + 0.254829592f) * t * exp(-ax * ax);
    return s * y;
}

kernel void kx_unary_bwd_f32(
        device const float* grad [[buffer(0)]],
        device const float* x [[buffer(1)]],
        device float* out [[buffer(2)]],
        constant UnaryBwdParams& p [[buffer(3)]],
        uint i [[thread_position_in_grid]]) {
    if (i >= p.n) return;
    float g = grad[i];
    float v;
    switch (p.mode) {
        case 0: v = (x[i] > 0.0f) ? g : 0.0f; break;
        case 1: { float s = 1.0f / (1.0f + exp(-x[i])); v = g * s * (1.0f - s); break; }
        case 2: { float t = tanh(x[i]); v = g * (1.0f - t * t); break; }
        case 3: v = g * exp(x[i]); break;
        case 4: v = (x[i] != 0.0f) ? g / x[i] : 0.0f; break;
        case 6: v = (x[i] > 0.0f) ? g * 0.5f / sqrt(x[i]) : 0.0f; break;
        case 7: { float e = p.aux; v = (x[i] == 0.0f) ? ((e > 1.0f) ? 0.0f : g * e * ((e == 1.0f) ? 1.0f : 0.0f)) : g * e * pow(x[i], e - 1.0f); break; }
        case 8: { float Phi = 0.5f * (1.0f + kx_erf(x[i] * 0.70710678118654752f)); float phi = exp(-0.5f * x[i] * x[i]) * 0.3989422804014327f; v = g * (Phi + x[i] * phi); break; }
        case 9: { float s = 1.0f / (1.0f + exp(-x[i])); v = g * s * (1.0f + x[i] * (1.0f - s)); break; }
        default: v = -g; break;
    }
    out[i] = v;
}

// ---- column-sum reduction (bias gradient) ----------------------------------------
// out[j] = sum_i in[i*N + j]. One simdgroup per column.

struct ColSumParams { uint M; uint N; uint pad0; uint pad1; };

kernel void kx_colsum_f32(
        device const float* in [[buffer(0)]],
        device float* out [[buffer(1)]],
        constant ColSumParams& p [[buffer(2)]],
        uint lane [[thread_position_in_threadgroup]],
        uint col [[threadgroup_position_in_grid]]) {
    float s = 0.0f;
    for (uint i = lane; i < p.M; i += 32) s += in[(size_t)i * p.N + col];
    float total = simd_sum(s);
    if (lane == 0) out[col] = total;
}


// ---- GEMM v4: simdgroup_matrix FP16 mma (production core path) -----------------
// Half storage, fp32 accumulation. Measured fastest path on M5 (see bench:
// ~1600 GFLOPS at 4096^3 vs ~720 for scalar tiled fp32). Threadgroup-staged
// tiles with zero padding; fully-interior tiles store fragments directly to
// device, edge tiles round-trip through a threadgroup scratch tile with a
// bounds-checked scalar copy - so arbitrary shapes are safe.

template <bool TRANSB>
inline void matmul_sg16_impl(
        device const half* A, device const half* B, device float* C, GemmParams p,
        threadgroup half* As, threadgroup half* Bs, threadgroup float* Cs,
        uint tidx, uint2 tg) {
    constexpr uint TK = 16;
    const uint sg = tidx / 32;
    const uint sgx = sg % 2, sgy = sg / 2;
    const uint orow = tg.y * 64 + sgy * 32;
    const uint ocol = tg.x * 64 + sgx * 32;
    const uint lrow = sgy * 32, lcol = sgx * 32;

    simdgroup_matrix<float, 8, 8> c[4][4];
    for (uint i = 0; i < 4; i++)
        for (uint j = 0; j < 4; j++) c[i][j] = simdgroup_matrix<float, 8, 8>(0.0f);

    for (uint k0 = 0; k0 < p.K; k0 += TK) {
        for (uint e = tidx; e < 64 * TK; e += 128) {
            uint r = e / TK, c = e % TK;
            uint gr = tg.y * 64 + r, gk = k0 + c;
            As[e] = (gr < p.M && gk < p.K) ? A[gr * p.K + gk] : half(0.0f);
        }
        for (uint e = tidx; e < TK * 64; e += 128) {
            uint r = e / 64, c = e % 64;
            uint gk = k0 + r, gn = tg.x * 64 + c;
            half v = half(0.0f);
            if (gk < p.K && gn < p.N) v = TRANSB ? B[gn * p.K + gk] : B[gk * p.N + gn];
            Bs[e] = v;
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
        #pragma unroll
        for (uint ks = 0; ks < TK; ks += 8) {
            simdgroup_matrix<half, 8, 8> a[4];
            simdgroup_matrix<half, 8, 8> b[4];
            #pragma unroll
            for (uint i = 0; i < 4; i++)
                simdgroup_load(a[i], As, TK, ulong2(ks, lrow + i * 8), false);
            #pragma unroll
            for (uint j = 0; j < 4; j++)
                simdgroup_load(b[j], Bs, 64, ulong2(lcol + j * 8, ks), false);
            #pragma unroll
            for (uint i = 0; i < 4; i++)
                #pragma unroll
                for (uint j = 0; j < 4; j++)
                    simdgroup_multiply_accumulate(c[i][j], a[i], b[j], c[i][j]);
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }

    bool tileFull = (tg.y * 64 + 64 <= p.M) && (tg.x * 64 + 64 <= p.N);
    if (tileFull) {
        #pragma unroll
        for (uint i = 0; i < 4; i++)
            #pragma unroll
            for (uint j = 0; j < 4; j++)
                simdgroup_store(c[i][j], C, p.N, ulong2(ocol + j * 8, orow + i * 8), false);
    } else {
        #pragma unroll
        for (uint i = 0; i < 4; i++)
            #pragma unroll
            for (uint j = 0; j < 4; j++)
                simdgroup_store(c[i][j], Cs, 64, ulong2(lcol + j * 8, lrow + i * 8), false);
        threadgroup_barrier(mem_flags::mem_threadgroup);
        for (uint e = tidx; e < 64 * 64; e += 128) {
            uint r = e / 64, c = e % 64;
            uint gr = tg.y * 64 + r, gc = tg.x * 64 + c;
            if (gr < p.M && gc < p.N) C[gr * p.N + gc] = Cs[e];
        }
    }
}

kernel void kx_matmul_sg16_f32(
        device const half* A [[buffer(0)]],
        device const half* B [[buffer(1)]],
        device const float* bias [[buffer(2)]],
        device float* C [[buffer(3)]],
        constant GemmParams& p [[buffer(4)]],
        uint2 tid2 [[thread_position_in_threadgroup]],
        uint2 tg [[threadgroup_position_in_grid]]) {
    threadgroup half As[64 * 16];
    threadgroup half Bs[16 * 64];
    threadgroup float Cs[64 * 64];
    matmul_sg16_impl<false>(A, B, C, p, As, Bs, Cs, tid2.x, tg);
}

kernel void kx_matmul_sg16_transb_f32(
        device const half* A [[buffer(0)]],
        device const half* B [[buffer(1)]],
        device const float* bias [[buffer(2)]],
        device float* C [[buffer(3)]],
        constant GemmParams& p [[buffer(4)]],
        uint2 tid2 [[thread_position_in_threadgroup]],
        uint2 tg [[threadgroup_position_in_grid]]) {
    threadgroup half As[64 * 16];
    threadgroup half Bs[16 * 64];
    threadgroup float Cs[64 * 64];
    matmul_sg16_impl<true>(A, B, C, p, As, Bs, Cs, tid2.x, tg);
}


// ---- GGUF quantized GEMM (block dequant in-kernel) -------------------------------
// W rows are output channels [N, K/32 blocks]; block sizes: Q8_0=34B
// (fp16 scale + 32 int8), Q4_0=18B (fp16 scale + 16 packed), Q4_1=20B
// (fp16 scale + fp16 min + 16 packed). QuantParams reuses kHalf as
// blocks-per-row and pad0 as block bytes. K must be a multiple of 32
// (host validates, CPU dequant fallback lives in the loader).

template <int MODE>
inline void matmul_ggufq_impl(
        device const float* A, device const uint8_t* W, device const float* scale_unused,
        device const float* bias, device float* C, QuantParams p,
        threadgroup float* As, threadgroup float* Bs,
        uint2 tid, uint2 tg) {
    (void)scale_unused;
    constexpr uint TM = 4, TN = 4, TK = 16;
    const uint bx = tg.x * 64;
    const uint by = tg.y * 64;
    const uint gx = bx + tid.x * TN;
    const uint gy = by + tid.y * TM;
    const uint blocks_per_row = p.kHalf;
    const uint block_bytes = p.pad0;

    float acc[TM][TN];
    for (uint i = 0; i < TM; i++)
        for (uint j = 0; j < TN; j++) acc[i][j] = 0.0f;

    const uint lid = tid.y * 16 + tid.x;
    for (uint k0 = 0; k0 < p.K; k0 += TK) {
        for (uint u = 0; u < 4; u++) {
            uint e = lid * 4 + u;
            uint r = e / TK, c = e % TK;
            uint gr = by + r, gk = k0 + c;
            As[e] = (gr < p.M && gk < p.K) ? A[gr * p.K + gk] : 0.0f;
        }
        for (uint u = 0; u < 4; u++) {
            uint e = lid * 4 + u;
            uint r = e / 64, c = e % 64;
            uint gk = k0 + r, gn = bx + c;
            float v = 0.0f;
            if (gk < p.K && gn < p.N) {
                uint blk = gk >> 5;
                uint within = gk & 31;
                const uint8_t* bp = W + ((size_t)gn * blocks_per_row + blk) * block_bytes;
                if (MODE == 0) {
                    float sc = (float)(*(device const half*)bp);
                    v = (float)((device const int8_t*)(bp + 2))[within] * sc;
                } else if (MODE == 1) {
                    float sc = (float)(*(device const half*)bp);
                    uint8_t byte = bp[2 + (within & 15)];
                    int nib = (within < 16) ? (byte & 0xF) : (byte >> 4);
                    v = (float)(nib - 8) * sc;
                } else {
                    float d = (float)(*(device const half*)bp);
                    float m = (float)(*(device const half*)(bp + 2));
                    uint8_t byte = bp[4 + (within & 15)];
                    int nib = (within < 16) ? (byte & 0xF) : (byte >> 4);
                    v = (float)nib * d + m;
                }
            }
            Bs[e] = v;
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
        for (uint kk = 0; kk < TK; kk++) {
            for (uint i = 0; i < TM; i++) {
                float a = As[(tid.y * TM + i) * TK + kk];
                for (uint j = 0; j < TN; j++)
                    acc[i][j] += a * Bs[kk * 64 + tid.x * TN + j];
            }
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    for (uint i = 0; i < TM; i++) {
        uint r = gy + i;
        if (r >= p.M) continue;
        for (uint j = 0; j < TN; j++) {
            uint c = gx + j;
            if (c >= p.N) continue;
            float v = acc[i][j];
            if (p.has_bias) v += bias[c];
            C[r * p.N + c] = apply_act(v, p.act);
        }
    }
}

kernel void kx_matmul_ggufq8_f32(
        device const float* A [[buffer(0)]],
        device const uint8_t* W [[buffer(1)]],
        device const float* bias [[buffer(2)]],
        device float* C [[buffer(3)]],
        constant QuantParams& p [[buffer(4)]],
        uint2 tid [[thread_position_in_threadgroup]],
        uint2 tg [[threadgroup_position_in_grid]]) {
    threadgroup float As[64 * 16];
    threadgroup float Bs[16 * 64];
    matmul_ggufq_impl<0>(A, W, nullptr, bias, C, p, As, Bs, tid, tg);
}
kernel void kx_matmul_ggufq4_f32(
        device const float* A [[buffer(0)]],
        device const uint8_t* W [[buffer(1)]],
        device const float* bias [[buffer(2)]],
        device float* C [[buffer(3)]],
        constant QuantParams& p [[buffer(4)]],
        uint2 tid [[thread_position_in_threadgroup]],
        uint2 tg [[threadgroup_position_in_grid]]) {
    threadgroup float As[64 * 16];
    threadgroup float Bs[16 * 64];
    matmul_ggufq_impl<1>(A, W, nullptr, bias, C, p, As, Bs, tid, tg);
}
kernel void kx_matmul_ggufq41_f32(
        device const float* A [[buffer(0)]],
        device const uint8_t* W [[buffer(1)]],
        device const float* bias [[buffer(2)]],
        device float* C [[buffer(3)]],
        constant QuantParams& p [[buffer(4)]],
        uint2 tid [[thread_position_in_threadgroup]],
        uint2 tg [[threadgroup_position_in_grid]]) {
    threadgroup float As[64 * 16];
    threadgroup float Bs[16 * 64];
    matmul_ggufq_impl<2>(A, W, nullptr, bias, C, p, As, Bs, tid, tg);
}




