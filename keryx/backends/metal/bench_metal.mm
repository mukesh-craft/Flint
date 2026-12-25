// bench_metal.mm - Keryx Batch 1 correctness gate + Metal vs Accelerate bench
// (spec section 13: measured against established implementations, same
// shapes/precision; CPU and Metal must agree within tolerance).
// Usage: bench_metal [--quick]

#import <Foundation/Foundation.h>
#import <Accelerate/Accelerate.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#include <array>
#include "kx_metal.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>

static int g_fail = 0;
static volatile float g_sink = 0; // defeats dead-code elimination in CPU timings
static int g_pass = 0;
static void report(const char* name, bool ok, double maxErr) {
    printf("[%s] %-44s max_err=%.3g\n", ok ? "PASS" : "FAIL", name, maxErr);
    if (ok) g_pass++; else g_fail++;
}
static double maxErrVs(const std::vector<float>& got, const std::vector<float>& ref) {
    double m = 0;
    for (size_t i = 0; i < ref.size(); i++) m = std::max(m, (double)std::fabs(got[i] - ref[i]));
    return m;
}
static bool closeEnough(double err, const std::vector<float>& ref, double atol, double rtol) {
    double scale = 0;
    for (float v : ref) scale = std::max(scale, (double)std::fabs(v));
    return err <= atol + rtol * scale;
}
static std::vector<float> rnd(size_t n, float lo, float hi, uint32_t seed) {
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> d(lo, hi);
    std::vector<float> v(n);
    for (auto& x : v) x = d(rng);
    return v;
}
static void refMatmul(uint32_t M, uint32_t K, uint32_t N, const float* A, const float* B,
                      bool transB, std::vector<float>& C) {
    C.assign((size_t)M * N, 0);
    for (uint32_t i = 0; i < M; i++)
        for (uint32_t j = 0; j < N; j++) {
            double s = 0;
            for (uint32_t k = 0; k < K; k++)
                s += (double)A[(size_t)i * K + k] * (double)(transB ? B[(size_t)j * K + k] : B[(size_t)k * N + j]);
            C[(size_t)i * N + j] = (float)s;
        }
}
static float actRef(float x, int act) {
    switch (act) {
        case 1: return std::max(x, 0.0f);
        case 2: { float t = 0.7978845608028654f * (x + 0.044715f * x * x * x); return 0.5f * x * (1.0f + tanhf(t)); }
        case 3: return x / (1.0f + expf(-x));
        case 4: return 1.0f / (1.0f + expf(-x));
        case 5: return tanhf(x);
        default: return x;
    }
}
static double medianMs(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}
using Clock = std::chrono::steady_clock;

static void testMatmul(uint32_t M, uint32_t K, uint32_t N, bool transB) {
    auto A = rnd((size_t)M * K, -1, 1, 11);
    auto B = rnd(transB ? (size_t)N * K : (size_t)K * N, -1, 1, 22);
    std::vector<float> C((size_t)M * N), ref;
    refMatmul(M, K, N, A.data(), B.data(), transB, ref);
    int ok = kx_metal_matmul_f32(M, K, N, A.data(), B.data(), C.data(), transB ? 1 : 0);
    double err = ok ? maxErrVs(C, ref) : 1e30;
    char name[96];
    snprintf(name, sizeof(name), "matmul %ux%ux%u transB=%d", M, K, N, transB ? 1 : 0);
    report(name, ok && closeEnough(err, ref, 1e-3, 2e-3), err);
}

static void testAll() {
    testMatmul(1, 1, 1, false);
    testMatmul(3, 5, 7, false);
    testMatmul(3, 5, 7, true);
    testMatmul(127, 63, 129, false);
    testMatmul(127, 63, 129, true);
    testMatmul(128, 128, 128, false);
    testMatmul(256, 512, 256, true);
    {
        uint32_t M = 17, K = 31, N = 13;
        auto A = rnd((size_t)M * K, -1, 1, 5);
        auto W = rnd((size_t)N * K, -1, 1, 6);
        auto bias = rnd(N, -0.5f, 0.5f, 7);
        std::vector<float> C((size_t)M * N), ref;
        refMatmul(M, K, N, A.data(), W.data(), true, ref);
        for (size_t i = 0; i < ref.size(); i++) ref[i] = actRef(ref[i] + bias[i % N], KX_ACT_GELU);
        int ok = kx_metal_matmul_bias_act_f32(M, K, N, A.data(), W.data(), bias.data(), C.data(), 1, KX_ACT_GELU);
        double err = ok ? maxErrVs(C, ref) : 1e30;
        report("matmul+bias+gelu transB", ok && closeEnough(err, ref, 1e-3, 2e-3), err);
    }
    {
        uint32_t B = 3, M = 7, K = 5, N = 9;
        auto A = rnd((size_t)B * M * K, -1, 1, 31);
        auto W = rnd((size_t)B * N * K, -1, 1, 32);
        std::vector<float> C((size_t)B * M * N), refAll;
        for (uint32_t b = 0; b < B; b++) {
            std::vector<float> r;
            refMatmul(M, K, N, A.data() + (size_t)b * M * K, W.data() + (size_t)b * N * K, true, r);
            refAll.insert(refAll.end(), r.begin(), r.end());
        }
        int ok = kx_metal_batched_matmul_f32(B, M, K, N, A.data(), W.data(), C.data(), M * K, N * K, M * N, 1);
        double err = ok ? maxErrVs(C, refAll) : 1e-3 * 0 + 1e30;
        report("batched matmul transB x3", ok && closeEnough(err, refAll, 1e-3, 2e-3), err);
    }
    for (auto [rows, K] : std::vector<std::pair<uint32_t, uint32_t>>{{5, 7}, {128, 256}, {64, 1023}}) {
        auto W = rnd((size_t)rows * K, -1, 1, 41);
        auto x = rnd(K, -1, 1, 42);
        auto bias = rnd(rows, -0.5f, 0.5f, 43);
        std::vector<float> y(rows), ref(rows);
        for (uint32_t i = 0; i < rows; i++) {
            double s = 0;
            for (uint32_t k = 0; k < K; k++) s += (double)W[(size_t)i * K + k] * x[k];
            ref[i] = actRef((float)s + bias[i], KX_ACT_RELU);
        }
        int ok = kx_metal_gemv_f32(rows, K, W.data(), x.data(), bias.data(), y.data(), KX_ACT_RELU);
        double err = ok ? maxErrVs(y, ref) : 1e30;
        char name[96];
        snprintf(name, sizeof(name), "gemv %ux%u bias+relu", rows, K);
        report(name, ok && closeEnough(err, ref, 1e-3, 2e-3), err);
    }
    {
        uint32_t M = 9, K = 65, N = 11;
        auto A = rnd((size_t)M * K, -1, 1, 51);
        std::mt19937 rng(52);
        std::uniform_int_distribution<int> wi(-7, 7);
        std::vector<int8_t> W((size_t)N * K);
        for (auto& v : W) v = (int8_t)wi(rng);
        auto scale = rnd(N, 0.005f, 0.02f, 53);
        std::vector<float> C((size_t)M * N), ref((size_t)M * N, 0);
        for (uint32_t i = 0; i < M; i++)
            for (uint32_t j = 0; j < N; j++) {
                double s = 0;
                for (uint32_t k = 0; k < K; k++) s += (double)A[(size_t)i * K + k] * W[(size_t)j * K + k] * scale[j];
                ref[(size_t)i * N + j] = (float)s;
            }
        int ok = kx_metal_matmul_w8_f32(M, K, N, A.data(), W.data(), scale.data(), nullptr, C.data(), KX_ACT_NONE);
        double err = ok ? maxErrVs(C, ref) : 1e30;
        report("matmul w8a32 (odd K)", ok && closeEnough(err, ref, 1e-3, 2e-3), err);
    }
    {
        uint32_t M = 9, K = 63, N = 11, kHalf = (K + 1) / 2;
        auto A = rnd((size_t)M * K, -1, 1, 61);
        std::mt19937 rng(62);
        std::uniform_int_distribution<int> wi(-8, 7);
        std::vector<int> wv((size_t)N * K);
        for (auto& v : wv) v = wi(rng);
        std::vector<uint8_t> W((size_t)N * kHalf, 0);
        for (uint32_t j = 0; j < N; j++)
            for (uint32_t k = 0; k < K; k++) {
                uint32_t nib = (uint32_t)(wv[(size_t)j * K + k] & 0xF);
                if (k & 1) W[(size_t)j * kHalf + (k >> 1)] |= (uint8_t)(nib << 4);
                else W[(size_t)j * kHalf + (k >> 1)] |= (uint8_t)nib;
            }
        auto scale = rnd(N, 0.01f, 0.05f, 63);
        std::vector<float> C((size_t)M * N), ref((size_t)M * N, 0);
        for (uint32_t i = 0; i < M; i++)
            for (uint32_t j = 0; j < N; j++) {
                double s = 0;
                for (uint32_t k = 0; k < K; k++) s += (double)A[(size_t)i * K + k] * wv[(size_t)j * K + k] * scale[j];
                ref[(size_t)i * N + j] = (float)s;
            }
        int ok = kx_metal_matmul_w4_f32(M, K, N, A.data(), W.data(), scale.data(), nullptr, C.data(), KX_ACT_NONE);
        double err = ok ? maxErrVs(C, ref) : 1e30;
        report("matmul w4a32 (odd K)", ok && closeEnough(err, ref, 1e-3, 2e-3), err);
    }
    {
        uint32_t n = 100003;
        auto a = rnd(n, -2, 2, 71), b = rnd(n, 0.5f, 1.5f, 72);
        std::vector<float> o(n), ref(n);
        int ok = kx_metal_mul_f32(n, a.data(), b.data(), o.data());
        for (uint32_t i = 0; i < n; i++) ref[i] = a[i] * b[i];
        double err = ok ? maxErrVs(o, ref) : 1e30;
        report("mul 100003", ok && closeEnough(err, ref, 1e-4, 1e-4), err);
        ok = kx_metal_act_f32(n, a.data(), o.data(), KX_ACT_SILU);
        for (uint32_t i = 0; i < n; i++) ref[i] = actRef(a[i], KX_ACT_SILU);
        err = ok ? maxErrVs(o, ref) : 1e30;
        report("silu 100003", ok && closeEnough(err, ref, 1e-4, 1e-4), err);
    }
    for (uint32_t N : {1u, 3u, 64u, 1000u}) {
        uint32_t M = 8;
        auto x = rnd((size_t)M * N, -3, 3, 81);
        std::vector<float> o = x, ref((size_t)M * N);
        float scale = 0.5f;
        int ok = kx_metal_softmax_rows_f32(M, N, x.data(), o.data(), scale);
        for (uint32_t i = 0; i < M; i++) {
            float mx = -1e30f;
            for (uint32_t j = 0; j < N; j++) mx = std::max(mx, x[(size_t)i * N + j] * scale);
            double s = 0;
            for (uint32_t j = 0; j < N; j++) { ref[(size_t)i * N + j] = expf(x[(size_t)i * N + j] * scale - mx); s += ref[(size_t)i * N + j]; }
            for (uint32_t j = 0; j < N; j++) ref[(size_t)i * N + j] = (float)(ref[(size_t)i * N + j] / s);
        }
        double err = ok ? maxErrVs(o, ref) : 1e30;
        char name[96];
        snprintf(name, sizeof(name), "softmax rows N=%u", N);
        report(name, ok && closeEnough(err, ref, 1e-5, 1e-4), err);
    }
    {
        uint32_t M = 6, N = 37;
        auto x = rnd((size_t)M * N, -2, 2, 91);
        auto g = rnd(N, 0.5f, 1.5f, 92), b = rnd(N, -0.3f, 0.3f, 93);
        float eps = 1e-5f;
        std::vector<float> o((size_t)M * N), ref((size_t)M * N);
        int ok = kx_metal_layernorm_f32(M, N, x.data(), g.data(), b.data(), eps, o.data());
        for (uint32_t i = 0; i < M; i++) {
            double mean = 0, var = 0;
            for (uint32_t j = 0; j < N; j++) mean += x[(size_t)i * N + j];
            mean /= N;
            for (uint32_t j = 0; j < N; j++) { double d = x[(size_t)i * N + j] - mean; var += d * d; }
            var /= N;
            for (uint32_t j = 0; j < N; j++)
                ref[(size_t)i * N + j] = (float)(((x[(size_t)i * N + j] - mean) / sqrt(var + eps)) * g[j] + b[j]);
        }
        double err = ok ? maxErrVs(o, ref) : 1e30;
        report("layernorm 6x37 (odd N)", ok && closeEnough(err, ref, 1e-4, 1e-3), err);
        ok = kx_metal_rmsnorm_f32(M, N, x.data(), g.data(), eps, o.data());
        for (uint32_t i = 0; i < M; i++) {
            double ss = 0;
            for (uint32_t j = 0; j < N; j++) ss += (double)x[(size_t)i * N + j] * x[(size_t)i * N + j];
            double inv = 1.0 / sqrt(ss / N + eps);
            for (uint32_t j = 0; j < N; j++) ref[(size_t)i * N + j] = (float)(x[(size_t)i * N + j] * inv * g[j]);
        }
        err = ok ? maxErrVs(o, ref) : 1e30;
        report("rmsnorm 6x37 (odd N)", ok && closeEnough(err, ref, 1e-4, 1e-3), err);
    }
    {
        uint32_t n = 100000;
        auto a = rnd(n, -1, 1, 101);
        float s = 0;
        double ref = 0;
        for (float v : a) ref += v;
        int ok = kx_metal_sum_f32(n, a.data(), &s);
        report("sum 100000", ok && std::fabs(s - ref) < 0.05, std::fabs(s - ref));
    }
    {
        uint32_t rows = 10, dim = 5, num = 4;
        auto table = rnd((size_t)rows * dim, -1, 1, 111);
        int32_t idx[4] = {0, 9, 3, 3};
        std::vector<float> o((size_t)num * dim);
        int ok = kx_metal_embedding_f32(num, dim, rows, table.data(), idx, o.data());
        bool good = ok != 0;
        for (uint32_t i = 0; i < num && good; i++)
            for (uint32_t j = 0; j < dim; j++)
                good = good && o[(size_t)i * dim + j] == table[(size_t)idx[i] * dim + j];
        report("embedding lookup", good, 0);
        int32_t bad[1] = {10};
        int rejected = kx_metal_embedding_f32(1, dim, rows, table.data(), bad, o.data());
        report("embedding rejects OOB index", rejected == 0, rejected == 0 ? 0 : 1);
    }
    {
        auto A = rnd(64 * 64, -1, 1, 121), B = rnd(64 * 64, -1, 1, 122);
        std::vector<float> C(64 * 64);
        kx_metal_matmul_f32(64, 64, 64, A.data(), B.data(), C.data(), 0);
        size_t before = kx_metal_pool_cached_bytes();
        for (int i = 0; i < 20; i++) kx_metal_matmul_f32(64, 64, 64, A.data(), B.data(), C.data(), 0);
        size_t after = kx_metal_pool_cached_bytes();
        char name[128];
        snprintf(name, sizeof(name), "pool reuse stable (%zu -> %zu B)", before, after);
        report(name, after <= before + 64 * 64 * 4 * 3, (double)(after > before ? after - before : 0));
    }
    {
        float dummy = 0;
        int ok = kx_metal_matmul_f32(0, 4, 4, &dummy, &dummy, &dummy, 0);
        report("rejects zero-dimension matmul", ok == 0, ok);
        ok = kx_metal_matmul_f32(4, 4, 4, nullptr, &dummy, &dummy, 0);
        report("rejects NULL matmul input", ok == 0, ok);
    }
}


// ---- Batch 2 tests -----------------------------------------------------------

static uint16_t f32ToHalf(float v) {
    _Float16 h = (_Float16)v;
    uint16_t bits;
    memcpy(&bits, &h, 2);
    return bits;
}
static float halfToF32(uint16_t bits) {
    _Float16 h;
    memcpy(&h, &bits, 2);
    return (float)h;
}

static void testBatch2() {
    // GEMM v2 (128x64 tile) via explicit kernel version, odd shapes
    for (auto [M, K, N, tB] : std::vector<std::array<uint32_t, 4>>{{127, 63, 129, 0}, {127, 63, 129, 1}, {128, 128, 128, 0}, {129, 65, 63, 1}}) {
        auto A = rnd((size_t)M * K, -1, 1, 601);
        auto B = rnd(tB ? (size_t)N * K : (size_t)K * N, -1, 1, 602);
        std::vector<float> ref;
        refMatmul(M, K, N, A.data(), B.data(), tB != 0, ref);
        uint64_t hA = kx_buf_new(A.size() * 4), hB = kx_buf_new(B.size() * 4), hC = kx_buf_new(ref.size() * 4);
        kx_buf_write(hA, A.data(), A.size() * 4);
        kx_buf_write(hB, B.data(), B.size() * 4);
        int ok = kx_metal_matmul_buf_ex(M, K, N, hA, hB, nullptr, hC, (int)tB, KX_ACT_NONE, 2);
        std::vector<float> C(ref.size());
        if (ok) kx_buf_read(hC, C.data(), C.size() * 4);
        kx_buf_free(hA); kx_buf_free(hB); kx_buf_free(hC);
        double err = ok ? maxErrVs(C, ref) : 1e30;
        char name[96];
        snprintf(name, sizeof(name), "gemm v2 %ux%ux%u transB=%u", M, K, N, tB);
        report(name, ok && closeEnough(err, ref, 1e-3, 2e-3), err);
    }

    // FP16-input GEMM
    for (int tB = 0; tB <= 1; tB++) {
        uint32_t M = 33, K = 65, N = 17;
        auto Af = rnd((size_t)M * K, -1, 1, 611);
        auto Bf = rnd(tB ? (size_t)N * K : (size_t)K * N, -1, 1, 612);
        std::vector<uint16_t> A(Af.size()), B(Bf.size());
        std::vector<float> Aref(Af.size()), Bref(Bf.size());
        for (size_t i = 0; i < Af.size(); i++) { A[i] = f32ToHalf(Af[i]); Aref[i] = halfToF32(A[i]); }
        for (size_t i = 0; i < Bf.size(); i++) { B[i] = f32ToHalf(Bf[i]); Bref[i] = halfToF32(B[i]); }
        std::vector<float> C((size_t)M * N), ref;
        refMatmul(M, K, N, Aref.data(), Bref.data(), tB != 0, ref);
        int ok = kx_metal_matmul_f16(M, K, N, A.data(), B.data(), C.data(), tB);
        double err = ok ? maxErrVs(C, ref) : 1e30;
        char name[96];
        snprintf(name, sizeof(name), "gemm f16in transB=%d", tB);
        report(name, ok && closeEnough(err, ref, 5e-3, 5e-3), err);
    }

    // Flash attention vs materialized reference, causal and not
    for (int causal = 0; causal <= 1; causal++) {
        uint32_t BH = 2, S = 13, D = 5;
        auto Q = rnd((size_t)BH * S * D, -1, 1, 621);
        auto K = rnd((size_t)BH * S * D, -1, 1, 622);
        auto V = rnd((size_t)BH * S * D, -1, 1, 623);
        std::vector<float> O((size_t)BH * S * D), ref((size_t)BH * S * D, 0);
        float scale = 1.0f / sqrtf((float)D);
        int ok = kx_metal_attention_f32(BH, S, D, Q.data(), K.data(), V.data(), O.data(), 0.0f, causal);
        for (uint32_t bh = 0; bh < BH; bh++)
            for (uint32_t i = 0; i < S; i++) {
                std::vector<double> sc(S, -1e30);
                double mx = -1e30;
                for (uint32_t j = 0; j < S; j++) {
                    if (causal && j > i) continue;
                    double s = 0;
                    for (uint32_t d = 0; d < D; d++)
                        s += (double)Q[((size_t)bh * S + i) * D + d] * K[((size_t)bh * S + j) * D + d];
                    sc[j] = s * scale;
                    mx = std::max(mx, sc[j]);
                }
                double sum = 0;
                for (uint32_t j = 0; j < S; j++) if (sc[j] > -1e29) { sc[j] = exp(sc[j] - mx); sum += sc[j]; }
                for (uint32_t d = 0; d < D; d++) {
                    double a = 0;
                    for (uint32_t j = 0; j < S; j++)
                        if (sc[j] > 0) a += (sc[j] / sum) * V[((size_t)bh * S + j) * D + d];
                    ref[((size_t)bh * S + i) * D + d] = (float)a;
                }
            }
        double err = ok ? maxErrVs(O, ref) : 1e30;
        char name[96];
        snprintf(name, sizeof(name), "attention BH2 S13 D5 causal=%d", causal);
        report(name, ok && closeEnough(err, ref, 1e-4, 1e-3), err);
    }
    {
        std::vector<float> big(129, 0);
        int ok = kx_metal_attention_f32(1, 1, 129, big.data(), big.data(), big.data(), big.data(), 0.0f, 0);
        report("attention rejects D>128", ok == 0, ok);
    }

    // Conv2D vs naive reference
    {
        uint32_t N = 2, Cin = 3, H = 7, W = 8, Cout = 4, KH = 3, KW = 3, stride = 2, pad = 1;
        uint32_t Ho = (H + 2 * pad - KH) / stride + 1, Wo = (W + 2 * pad - KW) / stride + 1;
        auto X = rnd((size_t)N * Cin * H * W, -1, 1, 641);
        auto Wt = rnd((size_t)Cout * Cin * KH * KW, -1, 1, 642);
        auto bias = rnd(Cout, -0.5f, 0.5f, 643);
        std::vector<float> O((size_t)N * Cout * Ho * Wo), ref((size_t)N * Cout * Ho * Wo, 0);
        int ok = kx_metal_conv2d_f32(N, Cin, H, W, Cout, KH, KW, stride, pad,
                                     X.data(), Wt.data(), bias.data(), O.data(), KX_ACT_RELU);
        for (uint32_t n = 0; n < N; n++)
            for (uint32_t oc = 0; oc < Cout; oc++)
                for (uint32_t oh = 0; oh < Ho; oh++)
                    for (uint32_t ow = 0; ow < Wo; ow++) {
                        double a = bias[oc];
                        for (uint32_t ci = 0; ci < Cin; ci++)
                            for (uint32_t kh = 0; kh < KH; kh++)
                                for (uint32_t kw = 0; kw < KW; kw++) {
                                    int ih = (int)(oh * stride) + (int)kh - (int)pad;
                                    int iw = (int)(ow * stride) + (int)kw - (int)pad;
                                    if (ih < 0 || ih >= (int)H || iw < 0 || iw >= (int)W) continue;
                                    a += (double)X[((size_t)n * Cin + ci) * H * W + ih * W + iw] *
                                         Wt[(((size_t)oc * Cin + ci) * KH + kh) * KW + kw];
                                }
                        ref[((size_t)n * Cout + oc) * Ho * Wo + oh * Wo + ow] = (float)std::max(a, 0.0);
                    }
        double err = ok ? maxErrVs(O, ref) : 1e30;
        report("conv2d 2x3x7x8->4 s2 p1 relu", ok && closeEnough(err, ref, 1e-3, 2e-3), err);
    }

    // Command batching: three independent ops, one commit
    {
        uint32_t M = 16, K = 24, N = 8;
        auto A = rnd((size_t)M * K, -1, 1, 651);
        auto B = rnd((size_t)K * N, -1, 1, 652);
        auto actIn = rnd(1000, -2, 2, 653);
        std::vector<float> C1((size_t)M * N), C2((size_t)M * N), actOut(1000), ref;
        refMatmul(M, K, N, A.data(), B.data(), false, ref);
        uint64_t batch = kx_batch_new();
        int ok = batch != 0;
        ok = ok && kx_batch_matmul(batch, M, K, N, A.data(), B.data(), nullptr, C1.data(), 0, KX_ACT_NONE);
        ok = ok && kx_batch_matmul(batch, M, K, N, A.data(), B.data(), nullptr, C2.data(), 0, KX_ACT_NONE);
        ok = ok && kx_batch_act(batch, 1000, actIn.data(), actOut.data(), KX_ACT_RELU);
        ok = ok && kx_batch_commit(batch);
        double err = ok ? maxErrVs(C1, ref) : 1e30;
        double err2 = ok ? maxErrVs(C2, ref) : 1e30;
        bool actGood = ok;
        for (size_t i = 0; i < actIn.size() && actGood; i++)
            actGood = actOut[i] == std::max(actIn[i], 0.0f);
        report("batch commit 2xmatmul+act", ok && closeEnough(err, ref, 1e-3, 2e-3) &&
               closeEnough(err2, ref, 1e-3, 2e-3) && actGood, err);
    }
}

// ---- Batch 2 benchmarks ----------------------------------------------------------

static void benchGemmVer(uint32_t n, int ver, int reps) {
    auto A = rnd((size_t)n * n, -1, 1, 701);
    auto B = rnd((size_t)n * n, -1, 1, 702);
    uint64_t hA = kx_buf_new((size_t)n * n * 4), hB = kx_buf_new((size_t)n * n * 4), hC = kx_buf_new((size_t)n * n * 4);
    kx_buf_write(hA, A.data(), (size_t)n * n * 4);
    kx_buf_write(hB, B.data(), (size_t)n * n * 4);
    kx_metal_matmul_buf_ex(n, n, n, hA, hB, nullptr, hC, 0, KX_ACT_NONE, ver);
    std::vector<double> t;
    for (int r = 0; r < reps; r++) {
        auto t0 = Clock::now();
        kx_metal_matmul_buf_ex(n, n, n, hA, hB, nullptr, hC, 0, KX_ACT_NONE, ver);
        auto t1 = Clock::now();
        t.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
    }
    kx_buf_free(hA); kx_buf_free(hB); kx_buf_free(hC);
    double ms = medianMs(t);
    double flops = 2.0 * (double)n * n * n;
    printf("gemm v%d %5u^3  %8.3f ms (%7.1f GFLOPS)\n", ver, n, ms, flops / ms / 1e6);
}

static void benchBatchVsSingles() {
    uint32_t n = 256;
    int reps = 20;
    auto A = rnd((size_t)n * n, -1, 1, 711);
    auto B = rnd((size_t)n * n, -1, 1, 712);
    std::vector<float> C((size_t)n * n);
    // singles (host API, commit+wait each)
    kx_metal_matmul_f32(n, n, n, A.data(), B.data(), C.data(), 1);
    auto t0 = Clock::now();
    for (int i = 0; i < reps; i++) kx_metal_matmul_f32(n, n, n, A.data(), B.data(), C.data(), 1);
    auto t1 = Clock::now();
    double singlesMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    // one batch, one commit, timed enqueue+commit end to end
    t0 = Clock::now();
    uint64_t batch = kx_batch_new();
    for (int i = 0; i < reps; i++) kx_batch_matmul(batch, n, n, n, A.data(), B.data(), nullptr, C.data(), 1, KX_ACT_NONE);
    kx_batch_commit(batch);
    t1 = Clock::now();
    double batchMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    printf("batch vs singles %dx gemm %u^3: singles %.3f ms, batch(e2e) %.3f ms\n",
           reps, n, singlesMs, batchMs);
    g_sink = C[0];
}

static bool benchMPS(uint32_t n, int reps) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) return false;
        id<MTLCommandQueue> q = [dev newCommandQueue];
        auto A = rnd((size_t)n * n, -1, 1, 721);
        auto B = rnd((size_t)n * n, -1, 1, 722);
        std::vector<float> C((size_t)n * n);
        id<MTLBuffer> bA = [dev newBufferWithBytes:A.data() length:A.size() * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithBytes:B.data() length:B.size() * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bC = [dev newBufferWithLength:C.size() * 4 options:MTLResourceStorageModeShared];
        MPSMatrixDescriptor* dA = [MPSMatrixDescriptor matrixDescriptorWithRows:n columns:n rowBytes:n * 4 dataType:MPSDataTypeFloat32];
        MPSMatrix* mA = [[MPSMatrix alloc] initWithBuffer:bA descriptor:dA];
        MPSMatrix* mB = [[MPSMatrix alloc] initWithBuffer:bB descriptor:dA];
        MPSMatrix* mC = [[MPSMatrix alloc] initWithBuffer:bC descriptor:dA];
        MPSMatrixMultiplication* kern = [[MPSMatrixMultiplication alloc] initWithDevice:dev resultRows:n resultColumns:n interiorColumns:n];
        if (!kern) return false;
        auto runOnce = [&]() {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            [kern encodeToCommandBuffer:cb leftMatrix:mA rightMatrix:mB resultMatrix:mC];
            [cb commit];
            [cb waitUntilCompleted];
        };
        runOnce();
        // correctness spot-check vs Accelerate result
        std::vector<float> refC((size_t)n * n);
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans, (int)n, (int)n, (int)n, 1.0f,
                    A.data(), (int)n, B.data(), (int)n, 0.0f, refC.data(), (int)n);
        memcpy(C.data(), [bC contents], C.size() * 4);
        double err = maxErrVs(C, refC);
        bool okc = closeEnough(err, refC, 1e-2, 1e-2);
        printf("mps-matrix %u^3 correctness vs sgemm: %s (err %.3g)\n", n, okc ? "PASS" : "FAIL", err);
        if (!okc) g_fail++;
        std::vector<double> t;
        for (int r = 0; r < reps; r++) {
            auto t0 = Clock::now();
            runOnce();
            auto t1 = Clock::now();
            t.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
        }
        double ms = medianMs(t);
        double flops = 2.0 * (double)n * n * n;
        printf("mps-matrix %5u^3  %8.3f ms (%7.1f GFLOPS)\n", n, ms, flops / ms / 1e6);
        return true;
    }
}

static void benchAttention() {
    uint32_t BH = 8, S = 512, D = 64;
    auto Q = rnd((size_t)BH * S * D, -1, 1, 731);
    auto K = rnd((size_t)BH * S * D, -1, 1, 732);
    auto V = rnd((size_t)BH * S * D, -1, 1, 733);
    std::vector<float> O((size_t)BH * S * D);
    kx_metal_attention_f32(BH, S, D, Q.data(), K.data(), V.data(), O.data(), 0.0f, 1);
    std::vector<double> t;
    for (int r = 0; r < 5; r++) {
        auto t0 = Clock::now();
        kx_metal_attention_f32(BH, S, D, Q.data(), K.data(), V.data(), O.data(), 0.0f, 1);
        auto t1 = Clock::now();
        t.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
    }
    double ms = medianMs(t);
    double flops = 4.0 * (double)BH * S * S * D + 2.0 * (double)BH * S * S * D;
    printf("attention flash BH%u S%u D%u causal: %.3f ms host-API (%.1f GFLOPS incl. copies)\n", BH, S, D, ms, flops / ms / 1e6);
    g_sink = O[0];
}


// ---- Batch 4 tests + simdgroup prototype -----------------------------------------

static void testBatch4() {
    // Transpose-mode GEMM: all 4 storage combinations vs logical reference
    for (int ta = 0; ta <= 1; ta++)
        for (int tb = 0; tb <= 1; tb++) {
            uint32_t M = 13, K = 29, N = 7;
            auto Al = rnd((size_t)M * K, -1, 1, 801);
            auto Bl = rnd((size_t)K * N, -1, 1, 802);
            std::vector<float> sA((size_t)M * K), sB((size_t)K * N);
            for (uint32_t m = 0; m < M; m++)
                for (uint32_t k = 0; k < K; k++)
                    sA[ta ? (size_t)k * M + m : (size_t)m * K + k] = Al[(size_t)m * K + k];
            for (uint32_t k = 0; k < K; k++)
                for (uint32_t n = 0; n < N; n++)
                    sB[tb ? (size_t)n * K + k : (size_t)k * N + n] = Bl[(size_t)k * N + n];
            std::vector<float> C((size_t)M * N), ref;
            refMatmul(M, K, N, Al.data(), Bl.data(), false, ref);
            int ok = kx_metal_matmul_op_f32(M, K, N, sA.data(), sB.data(), C.data(), ta, tb);
            double err = ok ? maxErrVs(C, ref) : 1e30;
            char name[96];
            snprintf(name, sizeof(name), "matmul_op transA=%d transB=%d", ta, tb);
            report(name, ok && closeEnough(err, ref, 1e-3, 2e-3), err);
        }

    // Unary backward modes vs analytic reference
    {
        struct Case { int mode; float lo, hi; const char* name; };
        Case cases[] = {{KX_BWD_RELU, -2, 2, "relu"}, {KX_BWD_SIGMOID, -3, 3, "sigmoid"},
                        {KX_BWD_TANH, -2, 2, "tanh"}, {KX_BWD_EXP, -1, 1, "exp"},
                        {KX_BWD_LOG, 0.5f, 2.0f, "log"}, {KX_BWD_NEG, -2, 2, "neg"}};
        uint32_t n = 10007;
        for (auto cs : cases) {
            auto x = rnd(n, cs.lo, cs.hi, 811);
            auto g = rnd(n, -1, 1, 812);
            std::vector<float> o(n), ref(n);
            int ok = kx_metal_unary_bwd_f32(n, g.data(), cs.mode == KX_BWD_NEG ? nullptr : x.data(),
                                            o.data(), cs.mode);
            for (uint32_t i = 0; i < n; i++) {
                float xv = x[i], gv = g[i], r = 0;
                switch (cs.mode) {
                    case KX_BWD_RELU: r = xv > 0 ? gv : 0; break;
                    case KX_BWD_SIGMOID: { float s = 1.0f / (1.0f + expf(-xv)); r = gv * s * (1 - s); break; }
                    case KX_BWD_TANH: { float t = tanhf(xv); r = gv * (1 - t * t); break; }
                    case KX_BWD_EXP: r = gv * expf(xv); break;
                    case KX_BWD_LOG: r = gv / xv; break;
                    default: r = -gv; break;
                }
                ref[i] = r;
            }
            double err = ok ? maxErrVs(o, ref) : 1e30;
            char name[96];
            snprintf(name, sizeof(name), "unary_bwd %s", cs.name);
            report(name, ok && closeEnough(err, ref, 1e-4, 1e-3), err);
        }
    }

    // Extended unary backward modes (sqrt/pow/gelu/silu) via _ex API
    {
        struct ExCase { int mode; float lo, hi; float aux; const char* name; };
        ExCase excases[] = {{6, 0.5f, 2.0f, 0.0f, "sqrt"}, {7, 0.5f, 2.0f, 2.5f, "pow2.5"},
                            {8, -3.0f, 3.0f, 0.0f, "gelu"}, {9, -3.0f, 3.0f, 0.0f, "silu"}};
        uint32_t n = 10007;
        for (auto cs : excases) {
            auto x = rnd(n, cs.lo, cs.hi, 815);
            auto g = rnd(n, -1, 1, 816);
            std::vector<float> o(n), ref(n);
            int ok = kx_metal_unary_bwd_ex(n, g.data(), x.data(), o.data(), cs.mode, cs.aux);
            for (uint32_t i = 0; i < n; i++) {
                float xv = x[i], gv = g[i], r = 0;
                switch (cs.mode) {
                    case 6: r = gv * 0.5f / sqrtf(xv); break;
                    case 7: r = gv * cs.aux * powf(xv, cs.aux - 1.0f); break;
                    case 8: { float Phi = 0.5f * (1.0f + erff(xv * 0.70710678f)); float phi = expf(-0.5f * xv * xv) * 0.39894228f; r = gv * (Phi + xv * phi); break; }
                    default: { float s = 1.0f / (1.0f + expf(-xv)); r = gv * s * (1.0f + xv * (1.0f - s)); break; }
                }
                ref[i] = r;
            }
            double err = ok ? maxErrVs(o, ref) : 1e30;
            char name[96];
            snprintf(name, sizeof(name), "unary_bwd_ex %s", cs.name);
            report(name, ok && closeEnough(err, ref, 1e-4, 1e-3), err);
        }
    }

    // Column-sum reduction
    {
        uint32_t M = 37, N = 11;
        auto in = rnd((size_t)M * N, -1, 1, 821);
        std::vector<float> o(N), ref(N, 0);
        for (uint32_t i = 0; i < M; i++)
            for (uint32_t j = 0; j < N; j++) ref[j] += in[(size_t)i * N + j];
        int ok = kx_metal_colsum_f32(M, N, in.data(), o.data());
        double err = ok ? maxErrVs(o, ref) : 1e30;
        report("colsum 37x11", ok && closeEnough(err, ref, 1e-3, 1e-3), err);
    }

    // GEMM v3 vec4 via explicit kernel version (incl. odd-shape fallback)
    for (auto [M, K, N, tB] : std::vector<std::array<uint32_t, 4>>{{128, 256, 64, 0}, {128, 256, 64, 1}, {127, 63, 129, 0}}) {
        auto A = rnd((size_t)M * K, -1, 1, 831);
        auto B = rnd(tB ? (size_t)N * K : (size_t)K * N, -1, 1, 832);
        std::vector<float> ref;
        refMatmul(M, K, N, A.data(), B.data(), tB != 0, ref);
        uint64_t hA = kx_buf_new(A.size() * 4), hB = kx_buf_new(B.size() * 4), hC = kx_buf_new(ref.size() * 4);
        kx_buf_write(hA, A.data(), A.size() * 4);
        kx_buf_write(hB, B.data(), B.size() * 4);
        int ok = kx_metal_matmul_buf_ex(M, K, N, hA, hB, nullptr, hC, (int)tB, KX_ACT_NONE, 3);
        std::vector<float> C(ref.size());
        if (ok) kx_buf_read(hC, C.data(), C.size() * 4);
        kx_buf_free(hA); kx_buf_free(hB); kx_buf_free(hC);
        double err = ok ? maxErrVs(C, ref) : 1e30;
        char name[96];
        snprintf(name, sizeof(name), "gemm v3vec4 %ux%ux%u transB=%u", M, K, N, tB);
        report(name, ok && closeEnough(err, ref, 1e-3, 2e-3), err);
    }
}

static void benchSimdgroupPrototype(uint32_t n, int reps) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) return;
        id<MTLCommandQueue> q = [dev newCommandQueue];
        const char* src =
            "#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "struct P { uint M; uint K; uint N; };\n"
            "kernel void kx_sg_gemm(device const float* A [[buffer(0)]], device const float* B [[buffer(1)]],\n"
            "  device float* C [[buffer(2)]], constant P& p [[buffer(3)]],\n"
            "  uint2 tid2 [[thread_position_in_threadgroup]], uint2 tg [[threadgroup_position_in_grid]]) {\n"
            "  uint sg = tid2.x / 32; uint sgx = sg % 2; uint sgy = sg / 2;\n"
            "  uint orow = tg.y * 64 + sgy * 32; uint ocol = tg.x * 64 + sgx * 32;\n"
            "  simdgroup_matrix<float,8,8> c[4][4];\n"
            "  for (uint i = 0; i < 4; i++) for (uint j = 0; j < 4; j++) c[i][j] = simdgroup_matrix<float,8,8>(0.0f);\n"
            "  for (uint k0 = 0; k0 < p.K; k0 += 8) {\n"
            "    simdgroup_matrix<float,8,8> a[4]; simdgroup_matrix<float,8,8> b[4];\n"
            "    for (uint i = 0; i < 4; i++) simdgroup_load(a[i], A, p.K, ulong2(k0, orow + i * 8), false);\n"
            "    for (uint j = 0; j < 4; j++) simdgroup_load(b[j], B, p.N, ulong2(ocol + j * 8, k0), false);\n"
            "    for (uint i = 0; i < 4; i++) for (uint j = 0; j < 4; j++) simdgroup_multiply_accumulate(c[i][j], a[i], b[j], c[i][j]);\n"
            "  }\n"
            "  for (uint i = 0; i < 4; i++) for (uint j = 0; j < 4; j++) simdgroup_store(c[i][j], C, p.N, ulong2(ocol + j * 8, orow + i * 8), false);\n"
            "}\n";
        NSError* e = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:[NSString stringWithUTF8String:src] options:nil error:&e];
        if (!lib) {
            printf("simdgroup prototype: COMPILE FAIL %s\n", e ? [[e localizedDescription] UTF8String] : "?");
            g_fail++;
            return;
        }
        id<MTLComputePipelineState> ps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"kx_sg_gemm"] error:&e];
        if (!ps) { printf("simdgroup prototype: PIPELINE FAIL\n"); g_fail++; return; }
        auto A = rnd((size_t)n * n, -1, 1, 841);
        auto B = rnd((size_t)n * n, -1, 1, 842);
        std::vector<float> C((size_t)n * n);
        id<MTLBuffer> bA = [dev newBufferWithBytes:A.data() length:A.size() * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithBytes:B.data() length:B.size() * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bC = [dev newBufferWithLength:C.size() * 4 options:MTLResourceStorageModeShared];
        struct P { uint32_t M, K, N; };
        P prm{n, n, n};
        auto runOnce = [&]() {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:ps];
            [enc setBuffer:bA offset:0 atIndex:0];
            [enc setBuffer:bB offset:0 atIndex:1];
            [enc setBuffer:bC offset:0 atIndex:2];
            [enc setBytes:&prm length:sizeof(prm) atIndex:3];
            [enc dispatchThreadgroups:MTLSizeMake(n / 64, n / 64, 1) threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
        };
        runOnce();
        if (n == 1024) {
            std::vector<float> refC((size_t)n * n);
            cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans, (int)n, (int)n, (int)n, 1.0f,
                        A.data(), (int)n, B.data(), (int)n, 0.0f, refC.data(), (int)n);
            memcpy(C.data(), [bC contents], C.size() * 4);
            double err = maxErrVs(C, refC);
            report("simdgroup prototype correctness 1024", closeEnough(err, refC, 1e-2, 2e-3), err);
        }
        std::vector<double> t;
        for (int r = 0; r < reps; r++) {
            auto t0 = Clock::now();
            runOnce();
            auto t1 = Clock::now();
            t.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
        }
        double ms = medianMs(t);
        double flops = 2.0 * (double)n * n * n;
        printf("gemm v4-simdgroup %5u^3  %8.3f ms (%7.1f GFLOPS)\n", n, ms, flops / ms / 1e6);
    }
}


static void benchSimdgroupHalfPrototype(uint32_t n, int reps) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) return;
        id<MTLCommandQueue> q = [dev newCommandQueue];
        const char* src =
            "#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "struct P { uint M; uint K; uint N; };\n"
            "kernel void kx_sg16_gemm(device const half* A [[buffer(0)]], device const half* B [[buffer(1)]],\n"
            "  device float* C [[buffer(2)]], constant P& p [[buffer(3)]],\n"
            "  uint2 tid2 [[thread_position_in_threadgroup]], uint2 tg [[threadgroup_position_in_grid]]) {\n"
            "  uint sg = tid2.x / 32; uint sgx = sg % 2; uint sgy = sg / 2;\n"
            "  uint orow = tg.y * 64 + sgy * 32; uint ocol = tg.x * 64 + sgx * 32;\n"
            "  simdgroup_matrix<float,8,8> c[4][4];\n"
            "  for (uint i = 0; i < 4; i++) for (uint j = 0; j < 4; j++) c[i][j] = simdgroup_matrix<float,8,8>(0.0f);\n"
            "  for (uint k0 = 0; k0 < p.K; k0 += 8) {\n"
            "    simdgroup_matrix<half,8,8> a[4]; simdgroup_matrix<half,8,8> b[4];\n"
            "    for (uint i = 0; i < 4; i++) simdgroup_load(a[i], A, p.K, ulong2(k0, orow + i * 8), false);\n"
            "    for (uint j = 0; j < 4; j++) simdgroup_load(b[j], B, p.N, ulong2(ocol + j * 8, k0), false);\n"
            "    for (uint i = 0; i < 4; i++) for (uint j = 0; j < 4; j++) simdgroup_multiply_accumulate(c[i][j], a[i], b[j], c[i][j]);\n"
            "  }\n"
            "  for (uint i = 0; i < 4; i++) for (uint j = 0; j < 4; j++) simdgroup_store(c[i][j], C, p.N, ulong2(ocol + j * 8, orow + i * 8), false);\n"
            "}\n";
        NSError* e = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:[NSString stringWithUTF8String:src] options:nil error:&e];
        if (!lib) { printf("simdgroup-half prototype: COMPILE FAIL %s\n", e ? [[e localizedDescription] UTF8String] : "?"); g_fail++; return; }
        id<MTLComputePipelineState> ps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"kx_sg16_gemm"] error:&e];
        if (!ps) { printf("simdgroup-half prototype: PIPELINE FAIL\n"); g_fail++; return; }
        auto Af = rnd((size_t)n * n, -1, 1, 851);
        auto Bf = rnd((size_t)n * n, -1, 1, 852);
        std::vector<uint16_t> A16(Af.size()), B16(Bf.size());
        std::vector<float> Aref(Af.size()), Bref(Bf.size());
        for (size_t i = 0; i < Af.size(); i++) { A16[i] = f32ToHalf(Af[i]); Aref[i] = halfToF32(A16[i]); }
        for (size_t i = 0; i < Bf.size(); i++) { B16[i] = f32ToHalf(Bf[i]); Bref[i] = halfToF32(B16[i]); }
        std::vector<float> C((size_t)n * n);
        id<MTLBuffer> bA = [dev newBufferWithBytes:A16.data() length:A16.size() * 2 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithBytes:B16.data() length:B16.size() * 2 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bC = [dev newBufferWithLength:C.size() * 4 options:MTLResourceStorageModeShared];
        struct P { uint32_t M, K, N; };
        P prm{n, n, n};
        auto runOnce = [&]() {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:ps];
            [enc setBuffer:bA offset:0 atIndex:0];
            [enc setBuffer:bB offset:0 atIndex:1];
            [enc setBuffer:bC offset:0 atIndex:2];
            [enc setBytes:&prm length:sizeof(prm) atIndex:3];
            [enc dispatchThreadgroups:MTLSizeMake(n / 64, n / 64, 1) threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
        };
        runOnce();
        if (n == 1024) {
            std::vector<float> refC;
            refMatmul(n, n, n, Aref.data(), Bref.data(), false, refC);
            memcpy(C.data(), [bC contents], C.size() * 4);
            double err = maxErrVs(C, refC);
            report("simdgroup-half prototype correctness 1024", closeEnough(err, refC, 5e-3, 5e-3), err);
        }
        std::vector<double> t;
        for (int r = 0; r < reps; r++) {
            auto tt0 = Clock::now();
            runOnce();
            auto tt1 = Clock::now();
            t.push_back(std::chrono::duration<double, std::milli>(tt1 - tt0).count());
        }
        double ms = medianMs(t);
        double flops = 2.0 * (double)n * n * n;
        printf("gemm v4-simdgroup-half %5u^3  %8.3f ms (%7.1f GFLOPS)\n", n, ms, flops / ms / 1e6);
    }
}

static void benchF16Production(uint32_t n, int reps) {
    auto Af = rnd((size_t)n * n, -1, 1, 861);
    auto Bf = rnd((size_t)n * n, -1, 1, 862);
    std::vector<uint16_t> A16(Af.size()), B16(Bf.size());
    for (size_t i = 0; i < Af.size(); i++) A16[i] = f32ToHalf(Af[i]);
    for (size_t i = 0; i < Bf.size(); i++) B16[i] = f32ToHalf(Bf[i]);
    std::vector<float> C((size_t)n * n);
    kx_metal_matmul_f16(n, n, n, A16.data(), B16.data(), C.data(), 0);
    std::vector<double> t;
    for (int r = 0; r < reps; r++) {
        auto tt0 = Clock::now();
        kx_metal_matmul_f16(n, n, n, A16.data(), B16.data(), C.data(), 0);
        auto tt1 = Clock::now();
        t.push_back(std::chrono::duration<double, std::milli>(tt1 - tt0).count());
    }
    double ms = medianMs(t);
    double flops = 2.0 * (double)n * n * n;
    printf("gemm f16-production %5u^3  %8.3f ms (%7.1f GFLOPS, host-API incl copies)\n", n, ms, flops / ms / 1e6);
    g_sink = C[0];
}

static void testBatch7() {
    // GGUF block-quantized GEMM vs bench-local dequantizer (independent impl)
    uint32_t M = 13, K = 64, N = 11;
    auto A = rnd((size_t)M * K, -1, 1, 901);
    struct Case { int kind; int bb; const char* name; };
    Case cases[] = {{0, 34, "q8_0"}, {1, 18, "q4_0"}, {2, 20, "q4_1"}};
    for (auto cs : cases) {
        int bpr = (int)(K / 32);
        std::vector<uint8_t> W((size_t)N * bpr * cs.bb);
        std::mt19937 rng(902 + cs.kind);
        std::uniform_int_distribution<int> bd(0, 255);
        for (auto& byte : W) byte = (uint8_t)bd(rng);
        // sane per-block scales/mins
        for (uint32_t n = 0; n < N; n++)
            for (int b = 0; b < bpr; b++) {
                size_t off = ((size_t)n * bpr + b) * cs.bb;
                uint16_t sc = f32ToHalf(0.01f + 0.001f * (float)(b % 5));
                memcpy(&W[off], &sc, 2);
                if (cs.kind == 2) {
                    uint16_t mn = f32ToHalf(-0.02f);
                    memcpy(&W[off + 2], &mn, 2);
                }
            }
        // reference dequantized [N,K]
        std::vector<float> Wd((size_t)N * K);
        for (uint32_t n = 0; n < N; n++)
            for (uint32_t k = 0; k < K; k++) {
                size_t boff = ((size_t)n * bpr + (k >> 5)) * cs.bb;
                uint32_t within = k & 31;
                float v = 0;
                if (cs.kind == 0) {
                    uint16_t sh; memcpy(&sh, &W[boff], 2);
                    v = (float)(int8_t)W[boff + 2 + within] * halfToF32(sh);
                } else if (cs.kind == 1) {
                    uint16_t sh; memcpy(&sh, &W[boff], 2);
                    uint8_t byte = W[boff + 2 + (within & 15)];
                    int nib = (within < 16) ? (byte & 0xF) : (byte >> 4);
                    v = (float)(nib - 8) * halfToF32(sh);
                } else {
                    uint16_t dh, mh; memcpy(&dh, &W[boff], 2); memcpy(&mh, &W[boff + 2], 2);
                    uint8_t byte = W[boff + 4 + (within & 15)];
                    int nib = (within < 16) ? (byte & 0xF) : (byte >> 4);
                    v = (float)nib * halfToF32(dh) + halfToF32(mh);
                }
                Wd[(size_t)n * K + k] = v;
            }
        std::vector<float> C((size_t)M * N), ref;
        refMatmul(M, K, N, A.data(), Wd.data(), true, ref);
        int ok = kx_metal_matmul_ggufq_f32(M, K, N, A.data(), W.data(), nullptr, C.data(), KX_ACT_NONE, cs.kind);
        double err = ok ? maxErrVs(C, ref) : 1e30;
        char name[96];
        snprintf(name, sizeof(name), "ggufq %s gemm", cs.name);
        report(name, ok && closeEnough(err, ref, 1e-3, 2e-3), err);
    }
}

static void benchGemm(uint32_t n, int reps) {
    auto A = rnd((size_t)n * n, -1, 1, 201);
    auto B = rnd((size_t)n * n, -1, 1, 202);
    std::vector<float> C((size_t)n * n);
    uint64_t hA = kx_buf_new((size_t)n * n * 4), hB = kx_buf_new((size_t)n * n * 4), hC = kx_buf_new((size_t)n * n * 4);
    kx_buf_write(hA, A.data(), (size_t)n * n * 4);
    kx_buf_write(hB, B.data(), (size_t)n * n * 4);
    kx_metal_matmul_buf(n, n, n, hA, hB, nullptr, hC, 0, KX_ACT_NONE);
    std::vector<double> tm;
    for (int r = 0; r < reps; r++) {
        auto t0 = Clock::now();
        kx_metal_matmul_buf(n, n, n, hA, hB, nullptr, hC, 0, KX_ACT_NONE);
        auto t1 = Clock::now();
        tm.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
    }
    double gpuMs = kx_metal_last_gpu_ms();
    kx_buf_free(hA); kx_buf_free(hB); kx_buf_free(hC);
    auto sgemmOnce = [&]() {
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans, (int)n, (int)n, (int)n,
                    1.0f, A.data(), (int)n, B.data(), (int)n, 0.0f, C.data(), (int)n);
    };
    sgemmOnce();
    std::vector<double> ta;
    for (int r = 0; r < reps; r++) {
        auto t0 = Clock::now();
        sgemmOnce();
        auto t1 = Clock::now();
        ta.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
    }
    double flops = 2.0 * (double)n * n * n;
    double mMs = medianMs(tm), aMs = medianMs(ta);
    printf("gemm %5u^3  metal %8.3f ms (%7.1f GFLOPS, gpu %.3f ms)  accel %8.3f ms (%7.1f GFLOPS)  speedup %.2fx\n",
           n, mMs, flops / mMs / 1e6, gpuMs, aMs, flops / aMs / 1e6, aMs / mMs);
}

static void benchGemv(uint32_t rows, uint32_t K, int reps) {
    auto W = rnd((size_t)rows * K, -1, 1, 301);
    auto x = rnd(K, -1, 1, 302);
    std::vector<float> y(rows);
    uint64_t hW = kx_buf_new((size_t)rows * K * 4), hx = kx_buf_new((size_t)K * 4), hy = kx_buf_new((size_t)rows * 4);
    kx_buf_write(hW, W.data(), (size_t)rows * K * 4);
    kx_buf_write(hx, x.data(), (size_t)K * 4);
    kx_metal_gemv_buf(rows, K, hW, hx, nullptr, hy, KX_ACT_NONE);
    std::vector<double> tm;
    for (int r = 0; r < reps; r++) {
        auto t0 = Clock::now();
        kx_metal_gemv_buf(rows, K, hW, hx, nullptr, hy, KX_ACT_NONE);
        auto t1 = Clock::now();
        tm.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
    }
    std::vector<double> tc;
    for (int r = 0; r < reps; r++) {
        auto t0 = Clock::now();
        for (uint32_t i = 0; i < rows; i++) {
            double s = 0;
            const float* w = &W[(size_t)i * K];
            for (uint32_t k = 0; k < K; k++) s += (double)w[k] * x[k];
            y[i] = (float)s;
        }
        g_sink = y[rows - 1];
        auto t1 = Clock::now();
        tc.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
    }
    kx_buf_free(hW); kx_buf_free(hx); kx_buf_free(hy);
    double bytes = (double)rows * K * 4;
    double mMs = medianMs(tm), cMs = medianMs(tc);
    printf("gemv %ux%u  metal %8.3f ms (%6.1f GB/s)  cpu-naive %8.3f ms (%6.1f GB/s)  speedup %.2fx\n",
           rows, K, mMs, bytes / mMs / 1e6, cMs, bytes / cMs / 1e6, cMs / mMs);
}

static void benchSmallLaunch() {
    uint32_t n = 32;
    auto A = rnd((size_t)n * n, -1, 1, 401), B = rnd((size_t)n * n, -1, 1, 402);
    std::vector<float> C((size_t)n * n);
    kx_metal_matmul_f32(n, n, n, A.data(), B.data(), C.data(), 0);
    std::vector<double> t;
    int reps = 200;
    for (int r = 0; r < reps; r++) {
        auto t0 = Clock::now();
        kx_metal_matmul_f32(n, n, n, A.data(), B.data(), C.data(), 0);
        auto t1 = Clock::now();
        t.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
    }
    printf("small 32^3 host-API (incl. copies) median %.4f ms/call (launch-overhead floor)\n", medianMs(t));
}

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    @autoreleasepool {
        bool quick = argc > 1 && std::string(argv[1]) == "--quick";
        if (!kx_metal_available()) {
            printf("FAIL metal unavailable: %s\n", kx_metal_last_error());
            return 2;
        }
        printf("backend: %s\n", kx_metal_backend_info());
        testAll();
        testBatch2();
        testBatch4();
        testBatch7();
        printf("--- benchmarks (median of reps) ---\n");
        benchSmallLaunch();
        benchGemm(256, 20);
        benchGemm(512, 10);
        benchGemm(1024, 10);
        if (!quick) {
            benchGemm(2048, 5);
            benchGemm(4096, 3);
        }
        benchGemmVer(1024, 1, 10);
        benchGemmVer(1024, 2, 10);
        benchGemmVer(2048, 1, 5);
        benchGemmVer(2048, 2, 5);
        benchGemmVer(4096, 1, 3);
        benchGemmVer(4096, 2, 3);
        benchGemmVer(1024, 3, 10);
        benchGemmVer(2048, 3, 5);
        benchGemmVer(4096, 3, 3);
        benchSimdgroupPrototype(1024, 10);
        benchSimdgroupPrototype(2048, 5);
        benchSimdgroupPrototype(4096, 3);
        benchSimdgroupHalfPrototype(1024, 10);
        benchSimdgroupHalfPrototype(2048, 5);
        benchSimdgroupHalfPrototype(4096, 3);
        benchF16Production(1024, 10);
        benchF16Production(2048, 5);
        benchF16Production(4096, 3);
        benchBatchVsSingles();
        if (!benchMPS(1024, 10)) { printf("mps-matrix: unavailable on this OS\n"); }
        if (!quick) benchAttention();
        benchGemv(4096, 4096, 10);
        benchGemv(2048, 8192, 10);
        printf("backend: %s\n", kx_metal_backend_info());
        printf("RESULT pass=%d fail=%d\n", g_pass, g_fail);
        return g_fail ? 1 : 0;
    }
}
