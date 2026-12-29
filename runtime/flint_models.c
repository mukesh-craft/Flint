// flint_models.c - ViT / Whisper / UNet inference (Batch 8 follow-up).
// See flint_models.h. All compute is single-sample over owned f32
// buffers converted from the Batch 7 tensor source at load; every
// shape is validated against the derived config before use and
// every allocation is checked (NULL + kx_models_last_error).

#include "flint_models.h"
#include "flint_data.h"
#include "flint_formats.h"
#include "flint_infer.h"
#include "flint_json.h"
#include "flint_nn.h"
#include "flint_tensor.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char g_models_err[512] = "";
static void _mm_err(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_models_err, sizeof(g_models_err), fmt ? fmt : "", ap);
    va_end(ap);
}
const char* kx_models_last_error(void) { return g_models_err; }

#define MM_MAX_ELEMS ((int64_t)1 << 28)

static int _mm_mul(int64_t a, int64_t b, int64_t* out) {
    return !__builtin_mul_overflow(a, b, out);
}
static int _mm_elems_ok(int64_t a, int64_t b, int64_t c) {
    int64_t t = 0;
    if (a <= 0 || b <= 0 || c <= 0) return 0;
    if (!_mm_mul(a, b, &t) || !_mm_mul(t, c, &t)) return 0;
    return t <= MM_MAX_ELEMS;
}

static int _mm_tensor_ok(const FlintTensor* t) {
    if (!t || !t->shape || t->ndim < 1 || t->ndim > 5) return 0;
    if (t->dtype != FLT_F32 && t->dtype != FLT_F64) return 0;
    __int128 p = 1;
    for (int64_t i = 0; i < t->ndim; i++) {
        if (t->shape[i] < 0) return 0;
        p *= (__int128)t->shape[i];
        if (p > (__int128)INT64_MAX) return 0;
    }
    if ((int64_t)p != t->size || t->size < 0) return 0;
    if (t->size > 0) {
        if (t->dtype == FLT_F32 && !t->data32) return 0;
        if (t->dtype == FLT_F64 && !t->data) return 0;
    }
    return 1;
}
static double _mm_tget(const FlintTensor* t, int64_t i) {
    return t->dtype == FLT_F32 ? (double)t->data32[i] : t->data[i];
}
static FlintTensor* _mm_out_f32(int64_t ndim, const int64_t* shape) {
    return (FlintTensor*)flt_empty(ndim, (int64_t*)shape, 1);
}

// ---- weight conversion (mirrors flint_infer.c semantics) --------------------------

static int _mm_info_to_f32(const KxTensorInfo* ti, float** out, int64_t* numel_out) {
    __uint128_t numel = 1;
    for (int64_t d = 0; d < ti->ndim; d++) {
        if (ti->shape[d] < 0) return 0;
        numel *= (uint64_t)ti->shape[d];
    }
    if (ti->ndim == 0) numel = 1;
    if (numel > ((__uint128_t)1 << 40)) return 0;
    float* buf = (float*)malloc((size_t)(numel > 0 ? numel : 1) * sizeof(float));
    if (!buf) return 0;
    const void* s = ti->data;
    switch (ti->dtype) {
        case KXDT_F32: memcpy(buf, s, (size_t)numel * 4); break;
        case KXDT_F16: case KXDT_BF16: case KXDT_Q8_0: case KXDT_Q4_0: case KXDT_Q4_1:
        case KXDT_Q2_K: case KXDT_Q3_K: case KXDT_Q4_K: case KXDT_Q5_K: case KXDT_Q6_K:
            if (!kx_dequant_gguf(s, ti->dtype, buf, (int64_t)numel)) { free(buf); return 0; }
            break;
        case KXDT_I8: { const int8_t* p = (const int8_t*)s; for (uint64_t i = 0; i < numel; i++) buf[i] = (float)p[i]; break; }
        case KXDT_U8: { const uint8_t* p = (const uint8_t*)s; for (uint64_t i = 0; i < numel; i++) buf[i] = (float)p[i]; break; }
        case KXDT_I32: { const int32_t* p = (const int32_t*)s; for (uint64_t i = 0; i < numel; i++) buf[i] = (float)p[i]; break; }
        case KXDT_I64: { const int64_t* p = (const int64_t*)s; for (uint64_t i = 0; i < numel; i++) buf[i] = (float)p[i]; break; }
        case KXDT_F64: { const double* p = (const double*)s; for (uint64_t i = 0; i < numel; i++) buf[i] = (float)p[i]; break; }
        default: free(buf); return 0;
    }
    *out = buf;
    if (numel_out) *numel_out = (int64_t)numel;
    return 1;
}

static int _mm_load_first(KxTensorSource* src, const char* const* names, int nnames,
                          float** out, int64_t* shape, int64_t* ndim_out, int64_t* n_out) {
    *out = NULL;
    for (int i = 0; i < nnames; i++) {
        int idx = kx_source_find(src, names[i]);
        if (idx < 0) continue;
        const KxTensorInfo* ti = kx_source_tensor(src, idx);
        int64_t n = 0;
        if (!_mm_info_to_f32(ti, out, &n)) {
            _mm_err("cannot convert tensor %s to f32", ti->name);
            return 0;
        }
        if (shape) { for (int d = 0; d < 4; d++) shape[d] = d < ti->ndim ? ti->shape[d] : 0; }
        if (ndim_out) *ndim_out = ti->ndim;
        if (n_out) *n_out = n;
        return 1;
    }
    _mm_err("missing tensor: %s", nnames > 0 ? names[0] : "?");
    return 0;
}

static int _mm_load_opt(KxTensorSource* src, const char* const* names, int nnames,
                        float** out, int64_t expect_n) {
    *out = NULL;
    for (int i = 0; i < nnames; i++) {
        int idx = kx_source_find(src, names[i]);
        if (idx < 0) continue;
        const KxTensorInfo* ti = kx_source_tensor(src, idx);
        int64_t n = 0;
        if (!_mm_info_to_f32(ti, out, &n)) {
            _mm_err("cannot convert tensor %s to f32", ti->name);
            return 0;
        }
        if (expect_n > 0 && n != expect_n) {
            _mm_err("tensor %s has wrong length (want %lld)", ti->name, (long long)expect_n);
            free(*out);
            *out = NULL;
            return 0;
        }
        return 1;
    }
    return 1; // absent is fine
}

static int _mm_endswith(const char* s, const char* suf) {
    size_t ls = strlen(s), lf = strlen(suf);
    if (ls < lf) return 0;
    if (strcmp(s + ls - lf, suf) != 0) return 0;
    if (ls == lf) return 1;
    char prev = s[ls - lf - 1];
    return prev == '.' || prev == '/';
}

static int _mm_find_suffix(KxTensorSource* src, const char* suffix) {
    int cnt = kx_source_count(src);
    for (int i = 0; i < cnt; i++) {
        const KxTensorInfo* ti = kx_source_tensor(src, i);
        if (ti && ti->name && _mm_endswith(ti->name, suffix)) return i;
    }
    return -1;
}

static JVal* _mm_read_config(const char* path) {
    char cand0[4096], cand1[4096];
    const char* tries[2];
    snprintf(cand0, sizeof(cand0), "%s/config.json", path);
    tries[0] = cand0;
    const char* slash = strrchr(path, '/');
    if (slash) {
        size_t dn = (size_t)(slash - path);
        if (dn >= sizeof(cand1)) dn = sizeof(cand1) - 1;
        memcpy(cand1, path, dn);
        cand1[dn] = '\0';
        // cand1 currently holds the parent dir; append via snprintf into cand0-independent buffer
        char parent[4096];
        memcpy(parent, cand1, dn + 1);
        snprintf(cand1, sizeof(cand1), "%s/config.json", parent);
        tries[1] = cand1;
    } else {
        tries[1] = "config.json";
    }
    for (int t = 0; t < 2; t++) {
        FILE* f = fopen(tries[t], "rb");
        if (!f) continue;
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        if (sz <= 0 || sz > (1 << 26)) { fclose(f); continue; }
        fseek(f, 0, SEEK_SET);
        char* buf = (char*)malloc((size_t)sz);
        if (!buf) { fclose(f); return NULL; }
        if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); continue; }
        fclose(f);
        JVal* dom = flint_json_parse_dom(buf, (size_t)sz);
        free(buf);
        if (dom) return dom;
    }
    return NULL;
}
static int64_t _mm_cfg_i64(const JVal* cfg, const char* key, int64_t dflt) {
    if (!cfg) return dflt;
    const JVal* v = json_obj_get(cfg, key);
    if (v && v->type == J_NUM) return (int64_t)v->num;
    return dflt;
}
static double _mm_cfg_f64(const JVal* cfg, const char* key, double dflt) {
    if (!cfg) return dflt;
    const JVal* v = json_obj_get(cfg, key);
    if (v && v->type == J_NUM) return v->num;
    return dflt;
}

// ---- small dense ops on flat f32 buffers -------------------------------------------

static void _mm_linear(const float* x, int64_t rows, int64_t in,
                       const float* w, const float* bias, int64_t outd, float* out) {
    for (int64_t r = 0; r < rows; r++) {
        const float* xr = x + r * in;
        float* orow = out + r * outd;
        for (int64_t o = 0; o < outd; o++) {
            const float* wr = w + o * in;
            double acc = bias ? (double)bias[o] : 0.0;
            for (int64_t i = 0; i < in; i++) acc += (double)xr[i] * (double)wr[i];
            orow[o] = (float)acc;
        }
    }
}

static void _mm_layernorm(float* x, int64_t rows, int64_t dim,
                          const float* g, const float* b, double eps) {
    for (int64_t r = 0; r < rows; r++) {
        float* row = x + r * dim;
        double mean = 0.0;
        for (int64_t i = 0; i < dim; i++) mean += row[i];
        mean /= (double)dim;
        double var = 0.0;
        for (int64_t i = 0; i < dim; i++) { double d = row[i] - mean; var += d * d; }
        var /= (double)dim;
        double inv = 1.0 / sqrt(var + eps);
        for (int64_t i = 0; i < dim; i++) {
            double v = (row[i] - mean) * inv;
            row[i] = (float)(v * (g ? g[i] : 1.0) + (b ? b[i] : 0.0));
        }
    }
}

static float _mm_gelu(float v) {
    double x = v;
    return (float)(0.5 * x * (1.0 + erf(x / sqrt(2.0))));
}
static float _mm_silu(float v) {
    double x = v;
    return (float)(x / (1.0 + exp(-x)));
}
static void _mm_softmax_row(float* row, int64_t n) {
    float mx = row[0];
    for (int64_t i = 1; i < n; i++) if (row[i] > mx) mx = row[i];
    double sum = 0.0;
    for (int64_t i = 0; i < n; i++) { row[i] = (float)exp((double)row[i] - mx); sum += row[i]; }
    if (sum > 0.0) for (int64_t i = 0; i < n; i++) row[i] = (float)(row[i] / sum);
}

// Scaled dot-product attention over one head slice.
// qsrc/ksrc/vsrc point at head 0's first column; row strides are the
// full projection widths. Output [S, heads*hd] written contiguously.
static int _mm_attention(const float* qsrc, int64_t qstride,
                         const float* ksrc, int64_t kstride,
                         const float* vsrc, int64_t vstride,
                         int64_t S, int64_t S2, int64_t heads, int64_t hd,
                         int causal, float* out) {
    if (S <= 0 || S2 <= 0 || heads <= 0 || hd <= 0) return 0;
    float* scores = (float*)malloc((size_t)S2 * sizeof(float));
    if (!scores) return 0;
    double scale = 1.0 / sqrt((double)hd);
    for (int64_t h = 0; h < heads; h++) {
        const float* qh = qsrc + h * hd;
        const float* kh = ksrc + h * hd;
        const float* vh = vsrc + h * hd;
        for (int64_t i = 0; i < S; i++) {
            const float* qr = qh + i * qstride;
            for (int64_t j = 0; j < S2; j++) {
                if (causal && j > i) { scores[j] = -1e30f; continue; }
                const float* kr = kh + j * kstride;
                double acc = 0.0;
                for (int64_t d = 0; d < hd; d++) acc += (double)qr[d] * (double)kr[d];
                scores[j] = (float)(acc * scale);
            }
            _mm_softmax_row(scores, S2);
            float* orow = out + i * (heads * hd) + h * hd;
            for (int64_t d = 0; d < hd; d++) {
                double acc = 0.0;
                for (int64_t j = 0; j < S2; j++) acc += (double)scores[j] * (double)(vh[j * vstride + d]);
                orow[d] = (float)acc;
            }
        }
    }
    free(scores);
    return 1;
}


// ---- shared pre-norm transformer block (ViT) ---------------------------------------

typedef struct {
    float *ln1w, *ln1b, *wq, *wk, *wv, *wo, *bq, *bk, *bv, *bo;
    float *ln2w, *ln2b, *w1, *b1, *w2, *b2;
} MBlock;

static void _mm_block_free(MBlock* b) {
    if (!b) return;
    free(b->ln1w); free(b->ln1b); free(b->wq); free(b->wk); free(b->wv); free(b->wo);
    free(b->bq); free(b->bk); free(b->bv); free(b->bo);
    free(b->ln2w); free(b->ln2b); free(b->w1); free(b->b1); free(b->w2); free(b->b2);
    memset(b, 0, sizeof(*b));
}

static float* _mm_buf(int64_t n) {
    if (n <= 0 || n > MM_MAX_ELEMS) { _mm_err("tensor too large"); return NULL; }
    float* p = (float*)malloc((size_t)n * sizeof(float));
    if (!p) _mm_err("out of memory");
    return p;
}

static int _mm_block_pre_eps(MBlock* b, float* x, int64_t S, int64_t D,
                             int64_t heads, int64_t hd, int64_t inter, double eps) {
    float* h = _mm_buf(S * D);
    float* q = _mm_buf(S * D);
    float* k = _mm_buf(S * D);
    float* v = _mm_buf(S * D);
    float* att = _mm_buf(S * D);
    float* tmp = _mm_buf(S * D);
    float* ff = _mm_buf(S * inter);
    if (!h || !q || !k || !v || !att || !tmp || !ff) {
        free(h); free(q); free(k); free(v); free(att); free(tmp); free(ff);
        return 0;
    }
    memcpy(h, x, (size_t)(S * D) * sizeof(float));
    _mm_layernorm(h, S, D, b->ln1w, b->ln1b, eps);
    _mm_linear(h, S, D, b->wq, b->bq, D, q);
    _mm_linear(h, S, D, b->wk, b->bk, D, k);
    _mm_linear(h, S, D, b->wv, b->bv, D, v);
    int ok = _mm_attention(q, D, k, D, v, D, S, S, heads, hd, 0, att);
    if (ok) {
        _mm_linear(att, S, D, b->wo, b->bo, D, tmp);
        for (int64_t i = 0; i < S * D; i++) x[i] += tmp[i];
        memcpy(h, x, (size_t)(S * D) * sizeof(float));
        _mm_layernorm(h, S, D, b->ln2w, b->ln2b, eps);
        _mm_linear(h, S, D, b->w1, b->b1, inter, ff);
        for (int64_t i = 0; i < S * inter; i++) ff[i] = _mm_gelu(ff[i]);
        _mm_linear(ff, S, inter, b->w2, b->b2, D, tmp);
        for (int64_t i = 0; i < S * D; i++) x[i] += tmp[i];
    }
    free(h); free(q); free(k); free(v); free(att); free(tmp); free(ff);
    if (!ok) _mm_err("attention failed");
    return ok;
}

static int _mm_vec(KxTensorSource* src, const char* name, int64_t expect, float** out) {
    const char* names[1] = {name};
    int64_t shape[4] = {0, 0, 0, 0};
    int64_t nd = 0, n = 0;
    if (!_mm_load_first(src, names, 1, out, shape, &nd, &n)) return 0;
    if (expect > 0 && n != expect) {
        _mm_err("tensor %s has wrong length (want %lld)", name, (long long)expect);
        free(*out);
        *out = NULL;
        return 0;
    }
    return 1;
}

static int _mm_lin_named(KxTensorSource* src, const char* wname, int64_t expect_in, int64_t expect_out,
                         float** w_out, float** b_out) {
    *w_out = NULL;
    *b_out = NULL;
    const char* names[1] = {wname};
    int64_t shape[4] = {0, 0, 0, 0};
    int64_t nd = 0, n = 0;
    if (!_mm_load_first(src, names, 1, w_out, shape, &nd, &n)) return 0;
    if (nd != 2 || (expect_in > 0 && shape[1] != expect_in) || (expect_out > 0 && shape[0] != expect_out)) {
        _mm_err("tensor %s shape mismatch (want [%lld,%lld])", wname,
                (long long)expect_out, (long long)expect_in);
        free(*w_out);
        *w_out = NULL;
        return 0;
    }
    char bname[640];
    size_t wl = strlen(wname);
    if (wl + 1 >= sizeof(bname)) return 1;
    memcpy(bname, wname, wl + 1);
    if (wl >= 7 && strcmp(wname + wl - 7, ".weight") == 0) {
        memcpy(bname + wl - 7, ".bias", 6);
        const char* bn[1] = {bname};
        if (!_mm_load_opt(src, bn, 1, b_out, shape[0])) {
            free(*w_out);
            *w_out = NULL;
            return 0;
        }
    }
    return 1;
}

static int _mm_lin_try(KxTensorSource* src, const char* const* names, int nn,
                       int64_t expect_in, int64_t expect_out, float** w_out, float** b_out) {
    for (int i = 0; i < nn; i++) {
        if (kx_source_find(src, names[i]) < 0) continue;
        return _mm_lin_named(src, names[i], expect_in, expect_out, w_out, b_out);
    }
    _mm_err("missing tensor: %s", nn > 0 ? names[0] : "?");
    return 0;
}

// ---- ViT ----------------------------------------------------------------------------

struct KxVitModel {
    MBlock* blocks;
    int64_t nlayer, D, heads, inter, patch, in_ch, classes, prefix, head_in;
    int64_t grid_h, grid_w, pos_len;
    float *patch_w, *patch_b, *cls, *dist, *pos, *lnw, *lnb, *head_w, *head_b;
    char* dir;
};

static int64_t _mm_detect_layers(KxTensorSource* src, const char* marker) {
    int64_t mx = -1;
    size_t ml = strlen(marker);
    int cnt = kx_source_count(src);
    for (int i = 0; i < cnt; i++) {
        const KxTensorInfo* ti = kx_source_tensor(src, i);
        if (!ti || !ti->name) continue;
        const char* p = strstr(ti->name, marker);
        if (!p) continue;
        p += ml;
        char* end = NULL;
        long long v = strtoll(p, &end, 10);
        if (end != p && v > mx) mx = v;
    }
    return mx + 1;
}

static int _mm_vit_load_block(KxTensorSource* src, int64_t li, int timm,
                              int64_t D, int64_t* inter_io, MBlock* blk) {
    char nm[640];
    char cand[4][640];
    const char* suffs[4];
    memset(blk, 0, sizeof(*blk));
    if (!timm) {
        snprintf(nm, sizeof(nm), "encoder.layer.%lld.layernorm_before.weight", (long long)li);
        if (!_mm_vec(src, nm, D, &blk->ln1w)) return 0;
        snprintf(nm, sizeof(nm), "encoder.layer.%lld.layernorm_before.bias", (long long)li);
        if (!_mm_vec(src, nm, D, &blk->ln1b)) return 0;
        snprintf(nm, sizeof(nm), "encoder.layer.%lld.attention.attention.query.weight", (long long)li);
        if (!_mm_lin_named(src, nm, D, D, &blk->wq, &blk->bq)) return 0;
        snprintf(nm, sizeof(nm), "encoder.layer.%lld.attention.attention.key.weight", (long long)li);
        if (!_mm_lin_named(src, nm, D, D, &blk->wk, &blk->bk)) return 0;
        snprintf(nm, sizeof(nm), "encoder.layer.%lld.attention.attention.value.weight", (long long)li);
        if (!_mm_lin_named(src, nm, D, D, &blk->wv, &blk->bv)) return 0;
        snprintf(nm, sizeof(nm), "encoder.layer.%lld.attention.output.dense.weight", (long long)li);
        if (!_mm_lin_named(src, nm, D, D, &blk->wo, &blk->bo)) return 0;
        snprintf(nm, sizeof(nm), "encoder.layer.%lld.layernorm_after.weight", (long long)li);
        if (!_mm_vec(src, nm, D, &blk->ln2w)) return 0;
        snprintf(nm, sizeof(nm), "encoder.layer.%lld.layernorm_after.bias", (long long)li);
        if (!_mm_vec(src, nm, D, &blk->ln2b)) return 0;
        snprintf(cand[0], sizeof(cand[0]), "encoder.layer.%lld.output.dense.weight", (long long)li);
        snprintf(cand[1], sizeof(cand[1]), "encoder.layer.%lld.mlp.fc1.weight", (long long)li);
        snprintf(cand[2], sizeof(cand[2]), "encoder.layer.%lld.mlp.dense.weight", (long long)li);
        suffs[0] = cand[0]; suffs[1] = cand[1]; suffs[2] = cand[2];
        int64_t inter = *inter_io;
        if (!_mm_lin_try(src, suffs, 3, D, inter, &blk->w1, &blk->b1)) return 0;
        if (inter < 0) {
            // inter was unknown: load_first already validated shape[0] freely;
            // recover it from the loaded weight row count via a re-find.
            int idx = -1;
            for (int t = 0; t < 3; t++) { idx = kx_source_find(src, suffs[t]); if (idx >= 0) break; }
            if (idx < 0) return 0;
            inter = kx_source_tensor(src, idx)->shape[0];
            *inter_io = inter;
        }
        snprintf(cand[0], sizeof(cand[0]), "encoder.layer.%lld.output_dense.weight", (long long)li);
        snprintf(cand[1], sizeof(cand[1]), "encoder.layer.%lld.mlp.fc2.weight", (long long)li);
        snprintf(cand[2], sizeof(cand[2]), "encoder.layer.%lld.mlp.output_dense.weight", (long long)li);
        suffs[0] = cand[0]; suffs[1] = cand[1]; suffs[2] = cand[2];
        return _mm_lin_try(src, suffs, 3, inter, D, &blk->w2, &blk->b2);
    }
    // timm layout
    snprintf(nm, sizeof(nm), "blocks.%lld.norm1.weight", (long long)li);
    if (!_mm_vec(src, nm, D, &blk->ln1w)) return 0;
    snprintf(nm, sizeof(nm), "blocks.%lld.norm1.bias", (long long)li);
    if (!_mm_vec(src, nm, D, &blk->ln1b)) return 0;
    float* qkv = NULL;
    float* qkvb = NULL;
    snprintf(nm, sizeof(nm), "blocks.%lld.attn.qkv.weight", (long long)li);
    if (!_mm_lin_named(src, nm, D, 3 * D, &qkv, &qkvb)) return 0;
    blk->wq = _mm_buf(D * D);
    blk->wk = _mm_buf(D * D);
    blk->wv = _mm_buf(D * D);
    if (qkvb) {
        blk->bq = _mm_buf(D); blk->bk = _mm_buf(D); blk->bv = _mm_buf(D);
    }
    if (!blk->wq || !blk->wk || !blk->wv || (qkvb && (!blk->bq || !blk->bk || !blk->bv))) {
        free(qkv); free(qkvb);
        return 0;
    }
    memcpy(blk->wq, qkv, (size_t)(D * D) * sizeof(float));
    memcpy(blk->wk, qkv + (size_t)(D * D), (size_t)(D * D) * sizeof(float));
    memcpy(blk->wv, qkv + (size_t)(2 * D * D), (size_t)(D * D) * sizeof(float));
    if (qkvb) {
        memcpy(blk->bq, qkvb, (size_t)D * sizeof(float));
        memcpy(blk->bk, qkvb + D, (size_t)D * sizeof(float));
        memcpy(blk->bv, qkvb + 2 * D, (size_t)D * sizeof(float));
    }
    free(qkv); free(qkvb);
    snprintf(nm, sizeof(nm), "blocks.%lld.attn.proj.weight", (long long)li);
    if (!_mm_lin_named(src, nm, D, D, &blk->wo, &blk->bo)) return 0;
    snprintf(nm, sizeof(nm), "blocks.%lld.norm2.weight", (long long)li);
    if (!_mm_vec(src, nm, D, &blk->ln2w)) return 0;
    snprintf(nm, sizeof(nm), "blocks.%lld.norm2.bias", (long long)li);
    if (!_mm_vec(src, nm, D, &blk->ln2b)) return 0;
    int64_t inter = *inter_io;
    snprintf(nm, sizeof(nm), "blocks.%lld.mlp.fc1.weight", (long long)li);
    {
        float** w1p = &blk->w1;
        if (!_mm_lin_named(src, nm, D, inter, w1p, &blk->b1)) return 0;
        if (inter < 0) {
            int idx = kx_source_find(src, nm);
            if (idx < 0) return 0;
            inter = kx_source_tensor(src, idx)->shape[0];
            *inter_io = inter;
        }
    }
    snprintf(nm, sizeof(nm), "blocks.%lld.mlp.fc2.weight", (long long)li);
    return _mm_lin_named(src, nm, inter, D, &blk->w2, &blk->b2);
}


void kx_vit_free(KxVitModel* m) {
    if (!m) return;
    if (m->blocks) {
        for (int64_t i = 0; i < m->nlayer; i++) _mm_block_free(&m->blocks[i]);
        free(m->blocks);
    }
    free(m->patch_w); free(m->patch_b); free(m->cls); free(m->dist); free(m->pos);
    free(m->lnw); free(m->lnb); free(m->head_w); free(m->head_b);
    free(m->dir);
    free(m);
}

KxVitModel* kx_vit_load(const char* path) {
    if (!path || !*path) { _mm_err("vit load: empty path"); return NULL; }
    char errbuf[512];
    errbuf[0] = '\0';
    KxTensorSource* src = NULL;
    if (!kx_source_open(path, &src, errbuf, sizeof(errbuf))) {
        _mm_err("vit load: %s", errbuf[0] ? errbuf : "cannot open weights");
        return NULL;
    }
    JVal* cfg = _mm_read_config(path);
    KxVitModel* m = (KxVitModel*)calloc(1, sizeof(KxVitModel));
    if (!m) { _mm_err("vit load: out of memory"); }
    int ok = m != NULL;
    int64_t shape[4] = {0, 0, 0, 0};
    int64_t nd = 0, pn = 0;
    float* pw = NULL;
    const char* patch_cands[] = {
        "embeddings.patch_embeddings.projection.weight",
        "embeddings.patch_embeddings.weight",
        "patch_embed.proj.weight",
        "patch_embeddings.projection.weight",
        "patch_embed.weight"
    };
    if (ok && !_mm_load_first(src, patch_cands, 5, &pw, shape, &nd, &pn)) {
        int idx = -1;
        int cnt = kx_source_count(src);
        for (int i = 0; i < cnt; i++) {
            const KxTensorInfo* ti = kx_source_tensor(src, i);
            if (ti && ti->name && strstr(ti->name, "patch") && ti->ndim == 4) { idx = i; break; }
        }
        if (idx < 0) { _mm_err("vit load: no patch-embedding convolution found"); ok = 0; }
        else {
            const KxTensorInfo* ti = kx_source_tensor(src, idx);
            float* buf = NULL;
            int64_t n = 0;
            if (!_mm_info_to_f32(ti, &buf, &n)) { _mm_err("vit load: patch weight conversion failed"); ok = 0; }
            else {
                pw = buf; pn = n; nd = ti->ndim;
                for (int d = 0; d < 4; d++) shape[d] = d < nd ? ti->shape[d] : 0;
            }
        }
    }
    if (ok) {
        if (nd != 4 || shape[2] != shape[3] || shape[0] <= 0 || shape[1] <= 0 || shape[2] <= 0) {
            _mm_err("vit load: patch weight must be [D,C,P,P] with square P");
            ok = 0;
        } else {
            m->patch_w = pw;
            pw = NULL;
            m->D = shape[0];
            m->in_ch = shape[1];
            m->patch = shape[2];
        }
    }
    int64_t D = ok ? m->D : 0;
    float* pb = NULL;
    if (ok) {
        const char* pc[] = {"embeddings.patch_embeddings.projection.bias", "embeddings.patch_embeddings.bias",
                            "patch_embed.proj.bias", "patch_embed.bias"};
        if (!_mm_load_opt(src, pc, 4, &pb, D)) ok = 0;
        else m->patch_b = pb;
    }
    float* pos = NULL;
    int64_t pos_len = 0;
    if (ok) {
        const char* pc[] = {"embeddings.position_embeddings", "pos_embed", "position_embeddings"};
        int64_t pshape[4] = {0, 0, 0, 0};
        int64_t pnd = 0, posn = 0;
        if (!_mm_load_first(src, pc, 3, &pos, pshape, &pnd, &posn)) ok = 0;
        else if (D <= 0 || posn % D != 0) {
            _mm_err("vit load: position embedding size not a multiple of hidden dim");
            free(pos);
            ok = 0;
        } else {
            pos_len = posn / D;
            m->pos = pos;
            m->pos_len = pos_len;
        }
    }
    float* cls = NULL;
    float* dist = NULL;
    int64_t prefix = 0;
    if (ok) {
        const char* cc[] = {"embeddings.cls_token", "cls_token"};
        float* tmp = NULL;
        int64_t tn = 0;
        int present = 0;
        for (size_t i = 0; i < 2 && !present; i++) {
            int idx = kx_source_find(src, cc[i]);
            if (idx >= 0) {
                const KxTensorInfo* ti = kx_source_tensor(src, idx);
                if (_mm_info_to_f32(ti, &tmp, &tn) && tn == D) present = 1;
                else { free(tmp); tmp = NULL; }
            }
        }
        if (present) { cls = tmp; m->cls = cls; prefix++; }
        int didx = kx_source_find(src, "dist_token");
        if (didx >= 0) {
            const KxTensorInfo* ti = kx_source_tensor(src, didx);
            float* dt = NULL;
            int64_t dn = 0;
            if (_mm_info_to_f32(ti, &dt, &dn) && dn == D) { dist = dt; m->dist = dist; prefix++; }
            else free(dt);
        }
        m->prefix = prefix;
    }
    int64_t npatch_trained = pos_len - prefix;
    if (ok) {
        if (npatch_trained <= 0) {
            _mm_err("vit load: position length %lld inconsistent with prefix tokens", (long long)pos_len);
            ok = 0;
        } else {
            int64_t img = _mm_cfg_i64(cfg, "image_size", 0);
            if (img > 0 && m->patch > 0 && img % m->patch == 0) {
                m->grid_h = img / m->patch;
                m->grid_w = m->grid_h;
            } else {
                int64_t g = (int64_t)sqrt((double)npatch_trained);
                while ((g + 1) * (g + 1) <= npatch_trained) g++;
                if (g * g != npatch_trained) {
                    _mm_err("vit load: non-square trained position grid needs config image_size");
                    ok = 0;
                } else {
                    m->grid_h = g;
                    m->grid_w = g;
                }
            }
            if (ok && m->grid_h * m->grid_w != npatch_trained) {
                _mm_err("vit load: position grid mismatch (pos_len=%lld prefix=%lld grid=%lldx%lld)",
                        (long long)pos_len, (long long)prefix,
                        (long long)m->grid_h, (long long)m->grid_w);
                ok = 0;
            }
        }
    }
    int64_t nlayer = 0;
    if (ok) {
        nlayer = _mm_cfg_i64(cfg, "num_hidden_layers", 0);
        if (nlayer <= 0) nlayer = _mm_cfg_i64(cfg, "depth", 0);
        if (nlayer <= 0) {
            nlayer = _mm_detect_layers(src, ".layer.");
            if (nlayer <= 0) nlayer = _mm_detect_layers(src, ".blocks.");
        }
        if (nlayer <= 0) {
            _mm_err("vit load: cannot determine layer count");
            ok = 0;
        }
    }
    int timm = 0;
    if (ok) {
        char probe[128];
        snprintf(probe, sizeof(probe), "encoder.layer.0.layernorm_before.weight");
        if (kx_source_find(src, probe) >= 0) timm = 0;
        else {
            snprintf(probe, sizeof(probe), "blocks.0.norm1.weight");
            if (kx_source_find(src, probe) >= 0) timm = 1;
            else {
                _mm_err("vit load: unsupported block naming (expected HF encoder.layer.* or timm blocks.*)");
                ok = 0;
            }
        }
    }
    if (ok) {
        m->nlayer = nlayer;
        m->blocks = (MBlock*)calloc((size_t)nlayer, sizeof(MBlock));
        if (!m->blocks) { _mm_err("vit load: out of memory"); ok = 0; }
    }
    int64_t inter = _mm_cfg_i64(cfg, "intermediate_size", -1);
    for (int64_t li = 0; ok && li < nlayer; li++) {
        if (!_mm_vit_load_block(src, li, timm, D, &inter, &m->blocks[li])) ok = 0;
    }
    if (ok) m->inter = inter;
    int64_t heads = _mm_cfg_i64(cfg, "num_attention_heads", 0);
    if (heads <= 0) heads = _mm_cfg_i64(cfg, "num_heads", 0);
    if (ok) {
        if (heads <= 0) {
            if (D > 0 && D % 64 == 0) heads = D / 64;
            else {
                _mm_err("vit load: num_attention_heads not in config and hidden not divisible by 64");
                ok = 0;
            }
        }
        if (ok && (heads <= 0 || D % heads != 0)) {
            _mm_err("vit load: hidden dim not divisible by number of heads");
            ok = 0;
        }
        m->heads = heads;
    }
    if (ok) {
        const char* lc[] = {"layernorm.weight", "norm.weight"};
        if (!_mm_load_first(src, lc, 2, &m->lnw, shape, &nd, &pn) || pn != D) ok = 0;
        else {
            const char* lbc[] = {"layernorm.bias", "norm.bias"};
            if (!_mm_load_opt(src, lbc, 2, &m->lnb, D)) ok = 0;
            else if (!m->lnb) {
                m->lnb = _mm_buf(D);
                if (!m->lnb) ok = 0;
                else memset(m->lnb, 0, (size_t)D * sizeof(float));
            }
        }
    }
    if (ok) {
        const char* hc[] = {"classifier.weight", "head.weight"};
        int64_t hshape[4] = {0, 0, 0, 0};
        int64_t hnd = 0, hn = 0;
        if (!_mm_load_first(src, hc, 2, &m->head_w, hshape, &hnd, &hn)) ok = 0;
        else if (hnd != 2 || (hshape[1] != D && !(m->prefix >= 2 && hshape[1] == 2 * D))) {
            _mm_err("vit load: classifier head shape mismatch");
            free(m->head_w);
            m->head_w = NULL;
            ok = 0;
        } else {
            m->classes = hshape[0];
            m->head_in = hshape[1];
            const char* hbc[] = {"classifier.bias", "head.bias"};
            if (!_mm_load_opt(src, hbc, 2, &m->head_b, m->classes)) ok = 0;
        }
    }
    if (cfg) json_free(cfg);
    kx_source_close(src);
    if (!ok) {
        kx_vit_free(m);
        return NULL;
    }
    m->dir = strdup(path);
    return m;
}

static int _mm_vit_run(KxVitModel* m, FlintTensor* img, int embed_mode, FlintTensor** out) {
    *out = NULL;
    if (!m || !_mm_tensor_ok(img) || img->ndim != 3) {
        _mm_err("vit: image must be an [H,W,C] tensor");
        return 0;
    }
    int64_t H = img->shape[0], W = img->shape[1], C = img->shape[2];
    if (C != m->in_ch || H <= 0 || W <= 0 || H % m->patch != 0 || W % m->patch != 0) {
        _mm_err("vit: image shape [%lld,%lld,%lld] incompatible with patch %lld x %lld channels %lld",
                (long long)H, (long long)W, (long long)C, (long long)m->patch, (long long)m->patch, (long long)m->in_ch);
        return 0;
    }
    int64_t nph = H / m->patch, npw = W / m->patch;
    int64_t npatch = nph * npw;
    int64_t S = npatch + m->prefix;
    int64_t D = m->D, P = m->patch;
    if (!_mm_elems_ok(S, D, 1)) { _mm_err("vit: token grid too large"); return 0; }
    float* x = _mm_buf(S * D);
    if (!x) return 0;
    int64_t row = 0;
    if (m->prefix >= 1 && m->cls) memcpy(x + row * D, m->cls, (size_t)D * sizeof(float)), row++;
    if (m->prefix >= 2 && m->dist) memcpy(x + row * D, m->dist, (size_t)D * sizeof(float)), row++;
    for (int64_t py = 0; py < nph; py++) {
        for (int64_t px = 0; px < npw; px++) {
            float* dst = x + row * D;
            for (int64_t oc = 0; oc < D; oc++) {
                double acc = m->patch_b ? m->patch_b[oc] : 0.0;
                const float* wbase = m->patch_w + oc * C * P * P;
                for (int64_t ic = 0; ic < C; ic++) {
                    for (int64_t kh = 0; kh < P; kh++) {
                        int64_t iy = py * P + kh;
                        for (int64_t kw = 0; kw < P; kw++) {
                            int64_t ix = px * P + kw;
                            double v = _mm_tget(img, (iy * W + ix) * C + ic);
                            acc += v * (double)wbase[(ic * P + kh) * P + kw];
                        }
                    }
                }
                dst[oc] = (float)acc;
            }
            row++;
        }
    }
    // positional embedding (bilinear interpolation on grid mismatch)
    if (nph == m->grid_h && npw == m->grid_w) {
        for (int64_t t = 0; t < S; t++) {
            const float* pr = m->pos + t * D;
            float* xr = x + t * D;
            for (int64_t d = 0; d < D; d++) xr[d] += pr[d];
        }
    } else {
        for (int64_t py = 0; py < nph; py++) {
            for (int64_t px = 0; px < npw; px++) {
                int64_t t = m->prefix + py * npw + px;
                double sy = ((double)py + 0.5) * (double)m->grid_h / (double)nph - 0.5;
                double sx = ((double)px + 0.5) * (double)m->grid_w / (double)npw - 0.5;
                if (sy < 0) sy = 0; if (sy > m->grid_h - 1) sy = m->grid_h - 1;
                if (sx < 0) sx = 0; if (sx > m->grid_w - 1) sx = m->grid_w - 1;
                int64_t y0 = (int64_t)sy, x0 = (int64_t)sx;
                int64_t y1 = y0 + 1 < m->grid_h ? y0 + 1 : m->grid_h - 1;
                int64_t x1 = x0 + 1 < m->grid_w ? x0 + 1 : m->grid_w - 1;
                double fy = sy - y0, fx = sx - x0;
                float* xr = x + t * D;
                for (int64_t d = 0; d < D; d++) {
                    int64_t base = m->prefix;
                    double v00 = m->pos[(base + y0 * m->grid_w + x0) * D + d];
                    double v01 = m->pos[(base + y0 * m->grid_w + x1) * D + d];
                    double v10 = m->pos[(base + y1 * m->grid_w + x0) * D + d];
                    double v11 = m->pos[(base + y1 * m->grid_w + x1) * D + d];
                    xr[d] += (float)((v00 * (1 - fx) + v01 * fx) * (1 - fy) + (v10 * (1 - fx) + v11 * fx) * fy);
                }
            }
            // prefix rows keep their trained positions on mismatch
            for (int64_t t = 0; t < m->prefix; t++) {
                float* xr = x + t * D;
                const float* pr = m->pos + t * D;
                for (int64_t d = 0; d < D; d++) xr[d] += pr[d];
            }
        }
    }
    int64_t hd = D / m->heads;
    for (int64_t li = 0; li < m->nlayer; li++) {
        if (!_mm_block_pre_eps(&m->blocks[li], x, S, D, m->heads, hd, m->inter, 1e-6)) {
            free(x);
            return 0;
        }
    }
    _mm_layernorm(x, S, D, m->lnw, m->lnb, 1e-6);
    FlintTensor* res = NULL;
    if (embed_mode) {
        int64_t shape[1] = {D};
        res = _mm_out_f32(1, shape);
        if (!res) { _mm_err("vit: out of memory"); free(x); return 0; }
        if (m->prefix >= 1) memcpy(res->data32, x, (size_t)D * sizeof(float));
        else {
            for (int64_t d = 0; d < D; d++) {
                double s = 0;
                for (int64_t t = 0; t < S; t++) s += x[t * D + d];
                res->data32[d] = (float)(s / (double)S);
            }
        }
    } else {
        int64_t classes = m->classes;
        int64_t hdim = m->head_in;
        float* vec = NULL;
        if (m->prefix == 0) {
            vec = _mm_buf(D);
            if (!vec) { free(x); return 0; }
            for (int64_t d = 0; d < D; d++) {
                double s = 0;
                for (int64_t t = 0; t < S; t++) s += x[t * D + d];
                vec[d] = (float)(s / (double)S);
            }
        } else if (m->prefix >= 2 && hdim == 2 * D) {
            vec = _mm_buf(2 * D);
            if (!vec) { free(x); return 0; }
            memcpy(vec, x, (size_t)D * sizeof(float));
            memcpy(vec + D, x + D, (size_t)D * sizeof(float));
        } else {
            vec = x;
            if (m->prefix >= 2) {
                vec = _mm_buf(D);
                if (!vec) { free(x); return 0; }
                for (int64_t d = 0; d < D; d++) vec[d] = 0.5f * (x[d] + x[D + d]);
            }
        }
        int64_t shape[1] = {classes};
        res = _mm_out_f32(1, shape);
        if (!res) {
            _mm_err("vit: out of memory");
            if (vec != x) free(vec);
            free(x);
            return 0;
        }
        _mm_linear(vec, 1, hdim, m->head_w, m->head_b, classes, res->data32);
        if (vec != x) free(vec);
    }
    free(x);
    *out = res;
    return 1;
}

void* kx_vit_classify(KxVitModel* m, void* image_hwc) {
    FlintTensor* out = NULL;
    if (!_mm_vit_run(m, (FlintTensor*)image_hwc, 0, &out)) return NULL;
    return out;
}
void* kx_vit_cls_embedding(KxVitModel* m, void* image_hwc) {
    FlintTensor* out = NULL;
    if (!_mm_vit_run(m, (FlintTensor*)image_hwc, 1, &out)) return NULL;
    return out;
}


// ---- Whisper -------------------------------------------------------------------------

typedef struct {
    float *ln1w, *ln1b, *wq, *wk, *wv, *wo, *bq, *bk, *bv, *bo;
    float *ln2w, *ln2b;                                // pre-MLP (enc) / pre-cross (dec)
    float *cq, *ck, *cv, *co, *bcq, *bck, *bcv, *bco;  // decoder cross-attention
    float *ln3w, *ln3b;                                // decoder pre-MLP
    float *w1, *b1, *w2, *b2;
} WBlock;

struct KxWhisperModel {
    WBlock *enc, *dec;
    int64_t nenc, ndec, D, heads_enc, heads_dec, inter_enc, inter_dec;
    int64_t vocab, mel_bins, enc_pos_rows, dec_pos_rows, start_id, eos_id;
    float *conv1w, *conv1b, *conv2w, *conv2b;
    float *enc_pos, *dec_embed, *dec_pos, *proj_w, *proj_b;
    int proj_tied;
    float *enc_lnw, *enc_lnb, *dec_lnw, *dec_lnb;
    double eps;
    char* dir;
};

static void _mm_wblock_free(WBlock* b) {
    if (!b) return;
    free(b->ln1w); free(b->ln1b); free(b->wq); free(b->wk); free(b->wv); free(b->wo);
    free(b->bq); free(b->bk); free(b->bv); free(b->bo);
    free(b->ln2w); free(b->ln2b);
    free(b->cq); free(b->ck); free(b->cv); free(b->co);
    free(b->bcq); free(b->bck); free(b->bcv); free(b->bco);
    free(b->ln3w); free(b->ln3b);
    free(b->w1); free(b->b1); free(b->w2); free(b->b2);
    memset(b, 0, sizeof(*b));
}

static int _mm_name2(char* buf, size_t cap, const char* base, const char* suf) {
    int n = snprintf(buf, cap, "%s%s", base, suf);
    return n >= 0 && (size_t)n < cap;
}

static int _mm_w_block(KxTensorSource* src, const char* base, int is_dec,
                       int64_t D, int64_t* inter_io, WBlock* blk) {
    char nm[768];
    memset(blk, 0, sizeof(*blk));
    if (!_mm_name2(nm, sizeof(nm), base, ".self_attn_layer_norm.weight")) return 0;
    if (!_mm_vec(src, nm, D, &blk->ln1w)) return 0;
    if (!_mm_name2(nm, sizeof(nm), base, ".self_attn_layer_norm.bias")) return 0;
    if (!_mm_vec(src, nm, D, &blk->ln1b)) return 0;
    struct { const char* suf; float** w; float** b; } selfp[4] = {
        {".self_attn.q_proj.weight", &blk->wq, &blk->bq},
        {".self_attn.k_proj.weight", &blk->wk, &blk->bk},
        {".self_attn.v_proj.weight", &blk->wv, &blk->bv},
        {".self_attn.out_proj.weight", &blk->wo, &blk->bo},
    };
    for (int i = 0; i < 4; i++) {
        if (!_mm_name2(nm, sizeof(nm), base, selfp[i].suf)) return 0;
        if (!_mm_lin_named(src, nm, D, D, selfp[i].w, selfp[i].b)) return 0;
    }
    if (!_mm_name2(nm, sizeof(nm), base, ".encoder_attn_layer_norm.weight")) return 0;
    if (!_mm_vec(src, nm, D, &blk->ln2w)) return 0;
    if (!_mm_name2(nm, sizeof(nm), base, ".encoder_attn_layer_norm.bias")) return 0;
    if (!_mm_vec(src, nm, D, &blk->ln2b)) return 0;
    if (is_dec) {
        struct { const char* suf; float** w; float** b; } crossp[4] = {
            {".encoder_attn.q_proj.weight", &blk->cq, &blk->bcq},
            {".encoder_attn.k_proj.weight", &blk->ck, &blk->bck},
            {".encoder_attn.v_proj.weight", &blk->cv, &blk->bcv},
            {".encoder_attn.out_proj.weight", &blk->co, &blk->bco},
        };
        for (int i = 0; i < 4; i++) {
            if (!_mm_name2(nm, sizeof(nm), base, crossp[i].suf)) return 0;
            if (!_mm_lin_named(src, nm, D, D, crossp[i].w, crossp[i].b)) return 0;
        }
        if (!_mm_name2(nm, sizeof(nm), base, ".final_layer_norm.weight")) return 0;
        if (!_mm_vec(src, nm, D, &blk->ln3w)) return 0;
        if (!_mm_name2(nm, sizeof(nm), base, ".final_layer_norm.bias")) return 0;
        if (!_mm_vec(src, nm, D, &blk->ln3b)) return 0;
    }
    int64_t inter = *inter_io;
    if (!_mm_name2(nm, sizeof(nm), base, ".mlp.fc1.weight")) return 0;
    if (!_mm_lin_named(src, nm, D, inter, &blk->w1, &blk->b1)) return 0;
    if (inter < 0) {
        int idx = kx_source_find(src, nm);
        if (idx < 0) return 0;
        inter = kx_source_tensor(src, idx)->shape[0];
        *inter_io = inter;
    }
    if (!_mm_name2(nm, sizeof(nm), base, ".mlp.fc2.weight")) return 0;
    return _mm_lin_named(src, nm, inter, D, &blk->w2, &blk->b2);
}

static float* _mm_sinusoidal(int64_t rows, int64_t D) {
    float* pe = _mm_buf(rows * D);
    if (!pe) return NULL;
    for (int64_t pos = 0; pos < rows; pos++) {
        for (int64_t i = 0; i < D; i += 2) {
            double ang = (double)pos * pow(10000.0, -(double)i / (double)D);
            pe[pos * D + i] = (float)sin(ang);
            if (i + 1 < D) pe[pos * D + i + 1] = (float)cos(ang);
        }
    }
    return pe;
}

void kx_whisper_free(KxWhisperModel* m) {
    if (!m) return;
    if (m->enc) { for (int64_t i = 0; i < m->nenc; i++) _mm_wblock_free(&m->enc[i]); free(m->enc); }
    if (m->dec) { for (int64_t i = 0; i < m->ndec; i++) _mm_wblock_free(&m->dec[i]); free(m->dec); }
    free(m->conv1w); free(m->conv1b); free(m->conv2w); free(m->conv2b);
    free(m->enc_pos); free(m->dec_embed); free(m->dec_pos);
    if (!m->proj_tied) { free(m->proj_w); free(m->proj_b); }
    free(m->enc_lnw); free(m->enc_lnb); free(m->dec_lnw); free(m->dec_lnb);
    free(m->dir);
    free(m);
}

KxWhisperModel* kx_whisper_load(const char* path) {
    if (!path || !*path) { _mm_err("whisper load: empty path"); return NULL; }
    char errbuf[512];
    errbuf[0] = '\0';
    KxTensorSource* src = NULL;
    if (!kx_source_open(path, &src, errbuf, sizeof(errbuf))) {
        _mm_err("whisper load: %s", errbuf[0] ? errbuf : "cannot open weights");
        return NULL;
    }
    JVal* cfg = _mm_read_config(path);
    KxWhisperModel* m = (KxWhisperModel*)calloc(1, sizeof(KxWhisperModel));
    if (!m) { _mm_err("whisper load: out of memory"); json_free(cfg); kx_source_close(src); return NULL; }
    m->eps = _mm_cfg_f64(cfg, "layer_norm_eps", 1e-5);
    int ok = 1;
    int64_t shape[4] = {0, 0, 0, 0};
    int64_t nd = 0, cn = 0;
    const char* c1n[] = {"model.encoder.conv1.weight", "encoder.conv1.weight"};
    if (!_mm_load_first(src, c1n, 2, &m->conv1w, shape, &nd, &cn)) {
        int idx = _mm_find_suffix(src, ".conv1.weight");
        const KxTensorInfo* ti = idx >= 0 ? kx_source_tensor(src, idx) : NULL;
        if (!ti || ti->ndim != 3 || !_mm_info_to_f32(ti, &m->conv1w, &cn)) {
            _mm_err("whisper load: encoder conv1 weight not found");
            ok = 0;
        } else {
            nd = ti->ndim;
            for (int d = 0; d < 4; d++) shape[d] = d < nd ? ti->shape[d] : 0;
        }
    }
    if (ok) {
        if (nd != 3 || shape[2] != 3 || shape[0] <= 0 || shape[1] <= 0) {
            _mm_err("whisper load: conv1 must be [d_model, n_mel, 3]");
            ok = 0;
        } else {
            m->D = shape[0];
            m->mel_bins = shape[1];
        }
    }
    int64_t D = ok ? m->D : 0;
    if (ok) {
        const char* c1b[] = {"model.encoder.conv1.bias", "encoder.conv1.bias"};
        if (!_mm_load_opt(src, c1b, 2, &m->conv1b, D)) ok = 0;
    }
    if (ok) {
        const char* c2n[] = {"model.encoder.conv2.weight", "encoder.conv2.weight"};
        int64_t s2[4] = {0, 0, 0, 0};
        int64_t nd2 = 0, n2 = 0;
        if (!_mm_load_first(src, c2n, 2, &m->conv2w, s2, &nd2, &n2)) ok = 0;
        else if (nd2 != 3 || s2[0] != D || s2[1] != D || s2[2] != 3) {
            _mm_err("whisper load: conv2 must be [d_model, d_model, 3]");
            ok = 0;
        }
        if (ok) {
            const char* c2b[] = {"model.encoder.conv2.bias", "encoder.conv2.bias"};
            if (!_mm_load_opt(src, c2b, 2, &m->conv2b, D)) ok = 0;
        }
    }
    if (ok) {
        const char* pn[] = {"model.encoder.embed_positions.weight", "encoder.embed_positions.weight"};
        int64_t pshape[4] = {0, 0, 0, 0};
        int64_t pnd = 0, pn2 = 0;
        if (kx_source_find(src, pn[0]) >= 0 || kx_source_find(src, pn[1]) >= 0) {
            if (!_mm_load_first(src, pn, 2, &m->enc_pos, pshape, &pnd, &pn2)) ok = 0;
            else if (pnd != 2 || pshape[1] != D) { _mm_err("whisper load: encoder positions shape mismatch"); ok = 0; }
            else m->enc_pos_rows = pshape[0];
        } else {
            int64_t rows = _mm_cfg_i64(cfg, "max_source_positions", 1500);
            if (rows <= 0 || rows > 100000) { _mm_err("whisper load: bad max_source_positions"); ok = 0; }
            else {
                m->enc_pos = _mm_sinusoidal(rows, D);
                if (!m->enc_pos) ok = 0;
                else m->enc_pos_rows = rows;
            }
        }
    }
    if (ok) {
        const char* dn[] = {"model.decoder.embed_tokens.weight", "decoder.embed_tokens.weight"};
        int64_t dshape[4] = {0, 0, 0, 0};
        int64_t dnd = 0, dn2 = 0;
        if (!_mm_load_first(src, dn, 2, &m->dec_embed, dshape, &dnd, &dn2)) ok = 0;
        else if (dnd != 2 || dshape[1] != D) { _mm_err("whisper load: decoder embedding shape mismatch"); ok = 0; }
        else m->vocab = dshape[0];
    }
    if (ok) {
        const char* pn[] = {"model.decoder.embed_positions.weight", "decoder.embed_positions.weight"};
        int64_t pshape[4] = {0, 0, 0, 0};
        int64_t pnd = 0, pn2 = 0;
        if (kx_source_find(src, pn[0]) >= 0 || kx_source_find(src, pn[1]) >= 0) {
            if (!_mm_load_first(src, pn, 2, &m->dec_pos, pshape, &pnd, &pn2)) ok = 0;
            else if (pnd != 2 || pshape[1] != D) { _mm_err("whisper load: decoder positions shape mismatch"); ok = 0; }
            else m->dec_pos_rows = pshape[0];
        } else {
            int64_t rows = _mm_cfg_i64(cfg, "max_target_positions", 448);
            if (rows <= 0 || rows > 100000) { _mm_err("whisper load: bad max_target_positions"); ok = 0; }
            else {
                m->dec_pos = _mm_sinusoidal(rows, D);
                if (!m->dec_pos) ok = 0;
                else m->dec_pos_rows = rows;
            }
        }
    }
    if (ok) {
        const char* pon[] = {"model.proj_out.weight", "proj_out.weight"};
        int pidx = kx_source_find(src, pon[0]) >= 0 ? kx_source_find(src, pon[0]) : kx_source_find(src, pon[1]);
        if (pidx >= 0) {
            const KxTensorInfo* ti = kx_source_tensor(src, pidx);
            int64_t n = 0;
            if (ti->ndim != 2 || ti->shape[0] != m->vocab || ti->shape[1] != D ||
                !_mm_info_to_f32(ti, &m->proj_w, &n)) {
                _mm_err("whisper load: proj_out shape mismatch");
                ok = 0;
            } else {
                m->proj_tied = 0;
                const char* pob[] = {"model.proj_out.bias", "proj_out.bias"};
                if (!_mm_load_opt(src, pob, 2, &m->proj_b, m->vocab)) ok = 0;
            }
        } else {
            m->proj_w = m->dec_embed;
            m->proj_tied = 1;
        }
    }
    int64_t nenc = 0, ndec = 0;
    if (ok) {
        nenc = _mm_cfg_i64(cfg, "encoder_layers", 0);
        if (nenc <= 0) nenc = _mm_detect_layers(src, ".encoder.layers.");
        ndec = _mm_cfg_i64(cfg, "decoder_layers", 0);
        if (ndec <= 0) ndec = _mm_detect_layers(src, ".decoder.layers.");
        if (nenc <= 0 || ndec <= 0) {
            _mm_err("whisper load: cannot determine encoder/decoder layer counts");
            ok = 0;
        }
    }
    if (ok) {
        m->nenc = nenc;
        m->ndec = ndec;
        m->enc = (WBlock*)calloc((size_t)nenc, sizeof(WBlock));
        m->dec = (WBlock*)calloc((size_t)ndec, sizeof(WBlock));
        if (!m->enc || !m->dec) { _mm_err("whisper load: out of memory"); ok = 0; }
    }
    int64_t inter_enc = _mm_cfg_i64(cfg, "encoder_ffn_dim", -1);
    int64_t inter_dec = _mm_cfg_i64(cfg, "decoder_ffn_dim", -1);
    for (int64_t i = 0; ok && i < nenc; i++) {
        char base[128];
        int done = 0;
        const char* fmts[2] = {"model.encoder.layers.%lld", "encoder.layers.%lld"};
        for (int f = 0; f < 2 && !done; f++) {
            snprintf(base, sizeof(base), fmts[f], (long long)i);
            char probe[768];
            if (!_mm_name2(probe, sizeof(probe), base, ".self_attn.q_proj.weight")) { ok = 0; break; }
            if (kx_source_find(src, probe) < 0) continue;
            if (!_mm_w_block(src, base, 0, D, &inter_enc, &m->enc[i])) ok = 0;
            done = 1;
        }
        if (ok && !done) { _mm_err("whisper load: encoder layer %lld weights not found", (long long)i); ok = 0; }
    }
    for (int64_t i = 0; ok && i < ndec; i++) {
        char base[128];
        int done = 0;
        const char* fmts[2] = {"model.decoder.layers.%lld", "decoder.layers.%lld"};
        for (int f = 0; f < 2 && !done; f++) {
            snprintf(base, sizeof(base), fmts[f], (long long)i);
            char probe[768];
            if (!_mm_name2(probe, sizeof(probe), base, ".self_attn.q_proj.weight")) { ok = 0; break; }
            if (kx_source_find(src, probe) < 0) continue;
            if (!_mm_w_block(src, base, 1, D, &inter_dec, &m->dec[i])) ok = 0;
            done = 1;
        }
        if (ok && !done) { _mm_err("whisper load: decoder layer %lld weights not found", (long long)i); ok = 0; }
    }
    if (ok) {
        m->inter_enc = inter_enc;
        m->inter_dec = inter_dec;
        int64_t he = _mm_cfg_i64(cfg, "encoder_attention_heads", 0);
        int64_t hd2 = _mm_cfg_i64(cfg, "decoder_attention_heads", 0);
        if (he <= 0) he = (D > 0 && D % 64 == 0) ? D / 64 : 0;
        if (hd2 <= 0) hd2 = he;
        if (he <= 0 || D % he != 0 || hd2 <= 0 || D % hd2 != 0) {
            _mm_err("whisper load: attention heads incompatible with d_model (set in config)");
            ok = 0;
        } else {
            m->heads_enc = he;
            m->heads_dec = hd2;
        }
    }
    if (ok) {
        const char* eln[] = {"model.encoder.layer_norm.weight", "encoder.layer_norm.weight"};
        if (!_mm_load_first(src, eln, 2, &m->enc_lnw, shape, &nd, &cn) || cn != D) ok = 0;
        else {
            const char* elb[] = {"model.encoder.layer_norm.bias", "encoder.layer_norm.bias"};
            if (!_mm_load_opt(src, elb, 2, &m->enc_lnb, D)) ok = 0;
        }
    }
    if (ok) {
        const char* dln[] = {"model.decoder.layer_norm.weight", "decoder.layer_norm.weight"};
        if (!_mm_load_first(src, dln, 2, &m->dec_lnw, shape, &nd, &cn) || cn != D) ok = 0;
        else {
            const char* dlb[] = {"model.decoder.layer_norm.bias", "decoder.layer_norm.bias"};
            if (!_mm_load_opt(src, dlb, 2, &m->dec_lnb, D)) ok = 0;
        }
    }
    if (ok) {
        m->start_id = _mm_cfg_i64(cfg, "decoder_start_token_id", 50258);
        m->eos_id = _mm_cfg_i64(cfg, "eos_token_id", 50257);
        if (m->start_id < 0 || m->start_id >= m->vocab || m->eos_id < 0 || m->eos_id >= m->vocab) {
            _mm_err("whisper load: start/eos token id outside vocab");
            ok = 0;
        }
    }
    if (cfg) json_free(cfg);
    kx_source_close(src);
    if (!ok) {
        kx_whisper_free(m);
        return NULL;
    }
    m->dir = strdup(path);
    return m;
}

// conv1d over a single [Cin,T] buffer. W is [Cout,Cin,3].
static float* _mm_conv1d(const float* in, int64_t Cin, int64_t T,
                         const float* w, const float* b, int64_t Cout,
                         int64_t stride, int64_t* T_out) {
    int64_t T2 = (T - 1) / stride + 1;
    *T_out = T2;
    if (!_mm_elems_ok(Cout, T2, 1)) { _mm_err("whisper: conv output too large"); return NULL; }
    float* out = _mm_buf(Cout * T2);
    if (!out) return NULL;
    for (int64_t oc = 0; oc < Cout; oc++) {
        for (int64_t t = 0; t < T2; t++) {
            double acc = b ? b[oc] : 0.0;
            int64_t center = t * stride;
            for (int64_t ic = 0; ic < Cin; ic++) {
                const float* wr = w + (oc * Cin + ic) * 3;
                for (int64_t k = 0; k < 3; k++) {
                    int64_t it = center + (k - 1);
                    if (it < 0 || it >= T) continue;
                    acc += (double)in[ic * T + it] * (double)wr[k];
                }
            }
            out[oc * T2 + t] = _mm_gelu((float)acc);
        }
    }
    return out;
}

static int _mm_whisper_encode_buf(KxWhisperModel* m, FlintTensor* mel,
                                  float** out_hidden, int64_t* out_T2) {
    *out_hidden = NULL;
    *out_T2 = 0;
    if (!m || !_mm_tensor_ok(mel) || mel->ndim != 2) {
        _mm_err("whisper encode: mel must be a [n_mel, T] tensor");
        return 0;
    }
    int64_t M = mel->shape[0], T = mel->shape[1];
    if (M != m->mel_bins || T < 1) {
        _mm_err("whisper encode: mel bins %lld != model %lld", (long long)M, (long long)m->mel_bins);
        return 0;
    }
    float* in = _mm_buf(M * T);
    if (!in) return 0;
    for (int64_t i = 0; i < M * T; i++) in[i] = (float)_mm_tget(mel, i);
    int64_t T1 = 0, T2 = 0;
    float* h1 = _mm_conv1d(in, M, T, m->conv1w, m->conv1b, m->D, 1, &T1);
    free(in);
    if (!h1) return 0;
    float* h2 = _mm_conv1d(h1, m->D, T1, m->conv2w, m->conv2b, m->D, 2, &T2);
    free(h1);
    if (!h2) return 0;
    if (T2 > m->enc_pos_rows) {
        _mm_err("whisper encode: mel too long (%lld frames > %lld positions)", (long long)T2, (long long)m->enc_pos_rows);
        free(h2);
        return 0;
    }
    int64_t D = m->D;
    float* x = _mm_buf(T2 * D);
    if (!x) { free(h2); return 0; }
    for (int64_t t = 0; t < T2; t++) {
        for (int64_t c = 0; c < D; c++) x[t * D + c] = h2[c * T2 + t] + m->enc_pos[t * D + c];
    }
    free(h2);
    int64_t hd = D / m->heads_enc;
    float* h = _mm_buf(T2 * D);
    float* q = _mm_buf(T2 * D);
    float* k = _mm_buf(T2 * D);
    float* v = _mm_buf(T2 * D);
    float* att = _mm_buf(T2 * D);
    float* tmp = _mm_buf(T2 * D);
    float* ff = _mm_buf(T2 * m->inter_enc);
    if (!h || !q || !k || !v || !att || !tmp || !ff) {
        free(h); free(q); free(k); free(v); free(att); free(tmp); free(ff);
        free(x);
        return 0;
    }
    int ok = 1;
    for (int64_t li = 0; li < m->nenc && ok; li++) {
        WBlock* b = &m->enc[li];
        memcpy(h, x, (size_t)(T2 * D) * sizeof(float));
        _mm_layernorm(h, T2, D, b->ln1w, b->ln1b, m->eps);
        _mm_linear(h, T2, D, b->wq, b->bq, D, q);
        _mm_linear(h, T2, D, b->wk, b->bk, D, k);
        _mm_linear(h, T2, D, b->wv, b->bv, D, v);
        ok = _mm_attention(q, D, k, D, v, D, T2, T2, m->heads_enc, hd, 0, att);
        if (!ok) break;
        _mm_linear(att, T2, D, b->wo, b->bo, D, tmp);
        for (int64_t i = 0; i < T2 * D; i++) x[i] += tmp[i];
        memcpy(h, x, (size_t)(T2 * D) * sizeof(float));
        _mm_layernorm(h, T2, D, b->ln2w, b->ln2b, m->eps);
        _mm_linear(h, T2, D, b->w1, b->b1, m->inter_enc, ff);
        for (int64_t i = 0; i < T2 * m->inter_enc; i++) ff[i] = _mm_gelu(ff[i]);
        _mm_linear(ff, T2, m->inter_enc, b->w2, b->b2, D, tmp);
        for (int64_t i = 0; i < T2 * D; i++) x[i] += tmp[i];
    }
    free(h); free(q); free(k); free(v); free(att); free(tmp); free(ff);
    if (!ok) { _mm_err("whisper encode: attention failed"); free(x); return 0; }
    _mm_layernorm(x, T2, D, m->enc_lnw, m->enc_lnb, m->eps);
    *out_hidden = x;
    *out_T2 = T2;
    return 1;
}

void* kx_whisper_encode(KxWhisperModel* m, void* mel) {
    float* hidden = NULL;
    int64_t T2 = 0;
    if (!_mm_whisper_encode_buf(m, (FlintTensor*)mel, &hidden, &T2)) return NULL;
    int64_t shape[2] = {T2, m->D};
    FlintTensor* out = _mm_out_f32(2, shape);
    if (!out) { _mm_err("whisper encode: out of memory"); free(hidden); return NULL; }
    memcpy(out->data32, hidden, (size_t)(T2 * m->D) * sizeof(float));
    free(hidden);
    return out;
}

static int _mm_whisper_decode_logits(KxWhisperModel* m, const float* enc, int64_t T2,
                                     const int64_t* ids, int64_t L, float* logits) {
    int64_t D = m->D;
    int64_t hd = D / m->heads_dec;
    float* x = _mm_buf(L * D);
    float* h = _mm_buf(L * D);
    float* q = _mm_buf(L * D);
    float* k = _mm_buf(L * D);
    float* v = _mm_buf(L * D);
    float* att = _mm_buf(L * D);
    float* tmp = _mm_buf(L * D);
    float* cq = _mm_buf(L * D);
    float* ck = _mm_buf(T2 * D);
    float* cv = _mm_buf(T2 * D);
    float* ff = _mm_buf(L * m->inter_dec);
    if (!x || !h || !q || !k || !v || !att || !tmp || !cq || !ck || !cv || !ff) {
        free(x); free(h); free(q); free(k); free(v); free(att); free(tmp);
        free(cq); free(ck); free(cv); free(ff);
        return 0;
    }
    for (int64_t t = 0; t < L; t++) {
        int64_t id = ids[t];
        if (id < 0 || id >= m->vocab) id = 0;
        for (int64_t d = 0; d < D; d++)
            x[t * D + d] = m->dec_embed[id * D + d] + m->dec_pos[t * D + d];
    }
    int ok = 1;
    for (int64_t li = 0; li < m->ndec && ok; li++) {
        WBlock* b = &m->dec[li];
        memcpy(h, x, (size_t)(L * D) * sizeof(float));
        _mm_layernorm(h, L, D, b->ln1w, b->ln1b, m->eps);
        _mm_linear(h, L, D, b->wq, b->bq, D, q);
        _mm_linear(h, L, D, b->wk, b->bk, D, k);
        _mm_linear(h, L, D, b->wv, b->bv, D, v);
        ok = _mm_attention(q, D, k, D, v, D, L, L, m->heads_dec, hd, 1, att);
        if (!ok) break;
        _mm_linear(att, L, D, b->wo, b->bo, D, tmp);
        for (int64_t i = 0; i < L * D; i++) x[i] += tmp[i];
        memcpy(h, x, (size_t)(L * D) * sizeof(float));
        _mm_layernorm(h, L, D, b->ln2w, b->ln2b, m->eps);
        _mm_linear(h, L, D, b->cq, b->bcq, D, cq);
        _mm_linear(enc, T2, D, b->ck, b->bck, D, ck);
        _mm_linear(enc, T2, D, b->cv, b->bcv, D, cv);
        ok = _mm_attention(cq, D, ck, D, cv, D, L, T2, m->heads_dec, hd, 0, att);
        if (!ok) break;
        _mm_linear(att, L, D, b->co, b->bco, D, tmp);
        for (int64_t i = 0; i < L * D; i++) x[i] += tmp[i];
        memcpy(h, x, (size_t)(L * D) * sizeof(float));
        _mm_layernorm(h, L, D, b->ln3w, b->ln3b, m->eps);
        _mm_linear(h, L, D, b->w1, b->b1, m->inter_dec, ff);
        for (int64_t i = 0; i < L * m->inter_dec; i++) ff[i] = _mm_gelu(ff[i]);
        _mm_linear(ff, L, m->inter_dec, b->w2, b->b2, D, tmp);
        for (int64_t i = 0; i < L * D; i++) x[i] += tmp[i];
    }
    free(h); free(q); free(k); free(v); free(att); free(tmp);
    free(cq); free(ck); free(cv); free(ff);
    if (!ok) { free(x); _mm_err("whisper decode: attention failed"); return 0; }
    _mm_layernorm(x, L, D, m->dec_lnw, m->dec_lnb, m->eps);
    _mm_linear(x + (L - 1) * D, 1, D, m->proj_w, m->proj_b, m->vocab, logits);
    free(x);
    return 1;
}

static int _mm_whisper_gen_ids(KxWhisperModel* m, FlintTensor* mel, int64_t max_tokens,
                               int64_t** ids_out, int64_t* n_out) {
    *ids_out = NULL;
    *n_out = 0;
    if (!m || max_tokens < 1) { _mm_err("whisper generate: bad args"); return 0; }
    if (max_tokens + 1 > m->dec_pos_rows) {
        _mm_err("whisper generate: max_tokens exceeds decoder positions");
        return 0;
    }
    float* enc = NULL;
    int64_t T2 = 0;
    if (!_mm_whisper_encode_buf(m, mel, &enc, &T2)) return 0;
    int64_t cap = max_tokens + 1;
    int64_t* ids = (int64_t*)malloc((size_t)cap * sizeof(int64_t));
    float* logits = _mm_buf(m->vocab);
    if (!ids || !logits) {
        _mm_err("whisper generate: out of memory");
        free(ids); free(logits); free(enc);
        return 0;
    }
    ids[0] = m->start_id;
    int64_t L = 1;
    int ok = 1;
    for (int64_t step = 0; step < max_tokens; step++) {
        if (!_mm_whisper_decode_logits(m, enc, T2, ids, L, logits)) { ok = 0; break; }
        int64_t best = 0;
        for (int64_t v = 1; v < m->vocab; v++)
            if (logits[v] > logits[best]) best = v;
        ids[L++] = best;
        if (best == m->eos_id) break;
    }
    free(enc);
    free(logits);
    if (!ok) { free(ids); return 0; }
    int64_t n = L - 1;
    int64_t* out = (int64_t*)malloc((size_t)(n > 0 ? n : 1) * sizeof(int64_t));
    if (!out) { _mm_err("whisper generate: out of memory"); free(ids); return 0; }
    if (n > 0) memcpy(out, ids + 1, (size_t)n * sizeof(int64_t));
    free(ids);
    *ids_out = out;
    *n_out = n;
    return 1;
}

void* kx_whisper_generate_ids(KxWhisperModel* m, void* mel, int64_t max_tokens) {
    int64_t* ids = NULL;
    int64_t n = 0;
    if (!_mm_whisper_gen_ids(m, (FlintTensor*)mel, max_tokens, &ids, &n)) return NULL;
    int64_t shape[1] = {n > 0 ? n : 1};
    FlintTensor* out = _mm_out_f32(1, shape);
    if (!out) { _mm_err("whisper generate: out of memory"); free(ids); return NULL; }
    out->size = n;
    for (int64_t i = 0; i < n; i++) out->data32[i] = (float)ids[i];
    free(ids);
    return out;
}

char* kx_whisper_transcribe(KxWhisperModel* m, void* mel, int64_t max_tokens) {
    int64_t* ids = NULL;
    int64_t n = 0;
    if (!_mm_whisper_gen_ids(m, (FlintTensor*)mel, max_tokens, &ids, &n)) return NULL;
    char* text = kx_tokenizer_decode_dir(m->dir, ids, n);
    free(ids);
    if (!text) {
        _mm_err("whisper transcribe: %s", kx_last_error());
        return NULL;
    }
    return text;
}


// ---- UNet (diffusers-shaped) ------------------------------------------------------------

typedef struct {
    float *n1w, *n1b, *c1w, *c1b, *tew, *teb, *n2w, *n2b, *c2w, *c2b, *scw, *scb;
    int has_attn, has_cross;
    float *an1w, *an1b, *aqw, *aqb, *akw, *akb, *avw, *avb, *aow, *aob;
    float *an2w, *an2b, *a2qw, *a2qb, *a2kw, *a2kb, *a2vw, *a2vb, *a2ow, *a2ob;
    float *an3w, *an3b, *ff1w, *ff1b, *ff2w, *ff2b;
    int64_t cin, cout, ff_dim, heads, head_dim;
} URes;

typedef struct {
    URes* units;
    int64_t nunits;
    float *cw, *cb;       // downsampler (down) or upsampler conv (up)
    int has_conv;
    int64_t conv_out;
} ULevel;

struct KxUnetModel {
    ULevel *down, *up;
    int64_t ndown, nup;
    ULevel mid;
    float *conv_in_w, *conv_in_b, *t1w, *t1b, *t2w, *t2b;
    float *norm_out_w, *norm_out_b, *conv_out_w, *conv_out_b;
    int64_t in_ch, out_ch, model_ch, sin_dim, temb_dim, temb_in, ctx_dim, head_dim;
};

static void _mm_ures_free(URes* u) {
    if (!u) return;
    free(u->n1w); free(u->n1b); free(u->c1w); free(u->c1b); free(u->tew); free(u->teb);
    free(u->n2w); free(u->n2b); free(u->c2w); free(u->c2b); free(u->scw); free(u->scb);
    free(u->an1w); free(u->an1b); free(u->aqw); free(u->aqb); free(u->akw); free(u->akb);
    free(u->avw); free(u->avb); free(u->aow); free(u->aob);
    free(u->an2w); free(u->an2b); free(u->a2qw); free(u->a2qb); free(u->a2kw); free(u->a2kb);
    free(u->a2vw); free(u->a2vb); free(u->a2ow); free(u->a2ob);
    free(u->an3w); free(u->an3b); free(u->ff1w); free(u->ff1b); free(u->ff2w); free(u->ff2b);
    memset(u, 0, sizeof(*u));
}
static void _mm_ulevel_free(ULevel* l) {
    if (!l) return;
    if (l->units) {
        for (int64_t i = 0; i < l->nunits; i++) _mm_ures_free(&l->units[i]);
        free(l->units);
    }
    free(l->cw); free(l->cb);
    memset(l, 0, sizeof(*l));
}

void kx_unet_free(KxUnetModel* m) {
    if (!m) return;
    if (m->down) { for (int64_t i = 0; i < m->ndown; i++) _mm_ulevel_free(&m->down[i]); free(m->down); }
    if (m->up) { for (int64_t i = 0; i < m->nup; i++) _mm_ulevel_free(&m->up[i]); free(m->up); }
    _mm_ulevel_free(&m->mid);
    free(m->conv_in_w); free(m->conv_in_b);
    free(m->t1w); free(m->t1b); free(m->t2w); free(m->t2b);
    free(m->norm_out_w); free(m->norm_out_b); free(m->conv_out_w); free(m->conv_out_b);
    free(m);
}

static int _mm_count_children(KxTensorSource* src, const char* prefix) {
    // prefix ends with '.'; parse the integer right after it.
    int64_t mx = -1;
    size_t pl = strlen(prefix);
    int cnt = kx_source_count(src);
    for (int i = 0; i < cnt; i++) {
        const KxTensorInfo* ti = kx_source_tensor(src, i);
        if (!ti || !ti->name) continue;
        const char* p = strstr(ti->name, prefix);
        if (!p) continue;
        const char* q = p + pl;
        char* end = NULL;
        long long v = strtoll(q, &end, 10);
        if (end != q && v > mx) mx = v;
    }
    return (int)(mx + 1);
}

static int _mm_unet_unit(KxTensorSource* src, const char* rbase, const char* abase,
                         int64_t head_dim_hint, int64_t* ctx_dim_io, URes* u) {
    char nm[768];
    memset(u, 0, sizeof(*u));
    if (!_mm_name2(nm, sizeof(nm), rbase, ".norm1.weight")) return 0;
    int64_t nshape[4] = {0, 0, 0, 0};
    int64_t nnd = 0, nn = 0;
    if (!_mm_load_first(src, (const char*[]){nm}, 1, &u->n1w, nshape, &nnd, &nn)) return 0;
    int64_t Cin = nn;
    if (!_mm_name2(nm, sizeof(nm), rbase, ".norm1.bias")) return 0;
    if (!_mm_vec(src, nm, Cin, &u->n1b)) return 0;
    if (!_mm_name2(nm, sizeof(nm), rbase, ".conv1.weight")) return 0;
    {
        int64_t s4[4] = {0, 0, 0, 0};
        int64_t nd4 = 0, n4 = 0;
        if (!_mm_load_first(src, (const char*[]){nm}, 1, &u->c1w, s4, &nd4, &n4)) return 0;
        if (nd4 != 4 || s4[2] != 3 || s4[3] != 3 || s4[1] != Cin) {
            _mm_err("unet: resnet conv1 shape mismatch at %s", rbase);
            return 0;
        }
        u->cout = s4[0];
        u->cin = Cin;
        if (!_mm_name2(nm, sizeof(nm), rbase, ".conv1.bias")) return 0;
        if (!_mm_load_opt(src, (const char*[]){nm}, 1, &u->c1b, u->cout)) return 0;
    }
    if (!_mm_name2(nm, sizeof(nm), rbase, ".time_emb_proj.weight")) return 0;
    if (!_mm_lin_named(src, nm, -1, u->cout, &u->tew, &u->teb)) return 0;
    if (!_mm_name2(nm, sizeof(nm), rbase, ".norm2.weight")) return 0;
    if (!_mm_vec(src, nm, u->cout, &u->n2w)) return 0;
    if (!_mm_name2(nm, sizeof(nm), rbase, ".norm2.bias")) return 0;
    if (!_mm_vec(src, nm, u->cout, &u->n2b)) return 0;
    if (!_mm_name2(nm, sizeof(nm), rbase, ".conv2.weight")) return 0;
    {
        int64_t s4[4] = {0, 0, 0, 0};
        int64_t nd4 = 0, n4 = 0;
        if (!_mm_load_first(src, (const char*[]){nm}, 1, &u->c2w, s4, &nd4, &n4)) return 0;
        if (nd4 != 4 || s4[0] != u->cout || s4[1] != u->cout || s4[2] != 3 || s4[3] != 3) {
            _mm_err("unet: resnet conv2 shape mismatch at %s", rbase);
            return 0;
        }
        if (!_mm_name2(nm, sizeof(nm), rbase, ".conv2.bias")) return 0;
        if (!_mm_load_opt(src, (const char*[]){nm}, 1, &u->c2b, u->cout)) return 0;
    }
    char scnm[768];
    if (_mm_name2(scnm, sizeof(scnm), rbase, ".conv_shortcut.weight")) {
        int idx = kx_source_find(src, scnm);
        if (idx >= 0) {
            const KxTensorInfo* ti = kx_source_tensor(src, idx);
            int64_t n = 0;
            if (ti->ndim != 4 || ti->shape[0] != u->cout || ti->shape[1] != Cin ||
                !_mm_info_to_f32(ti, &u->scw, &n)) {
                _mm_err("unet: shortcut shape mismatch at %s", rbase);
                return 0;
            }
            if (!_mm_name2(nm, sizeof(nm), rbase, ".conv_shortcut.bias")) return 0;
            if (!_mm_load_opt(src, (const char*[]){nm}, 1, &u->scb, u->cout)) return 0;
        } else if (u->cout != Cin) {
            _mm_err("unet: channel-changing resnet without shortcut at %s", rbase);
            return 0;
        }
    }
    // attention (optional per unit)
    char probe[768];
    if (!_mm_name2(probe, sizeof(probe), abase, ".transformer_blocks.0.attn1.to_q.weight")) return 0;
    if (kx_source_find(src, probe) < 0) return 1; // no attention in this unit
    u->has_attn = 1;
    int64_t C = u->cout;
    struct { const char* suf; float** w; float** b; } selfp[4] = {
        {".transformer_blocks.0.attn1.to_q.weight", &u->aqw, &u->aqb},
        {".transformer_blocks.0.attn1.to_k.weight", &u->akw, &u->akb},
        {".transformer_blocks.0.attn1.to_v.weight", &u->avw, &u->avb},
        {".transformer_blocks.0.attn1.to_out.0.weight", &u->aow, &u->aob},
    };
    if (!_mm_name2(nm, sizeof(nm), abase, ".norm1.weight")) return 0;
    if (!_mm_vec(src, nm, C, &u->an1w)) return 0;
    if (!_mm_name2(nm, sizeof(nm), abase, ".norm1.bias")) return 0;
    if (!_mm_vec(src, nm, C, &u->an1b)) return 0;
    for (int i = 0; i < 4; i++) {
        if (!_mm_name2(nm, sizeof(nm), abase, selfp[i].suf)) return 0;
        if (!_mm_lin_named(src, nm, C, C, selfp[i].w, selfp[i].b)) return 0;
    }
    char probe2[768];
    if (!_mm_name2(probe2, sizeof(probe2), abase, ".transformer_blocks.0.attn2.to_k.weight")) return 0;
    if (kx_source_find(src, probe2) >= 0) {
        u->has_cross = 1;
        if (!_mm_name2(nm, sizeof(nm), abase, ".norm2.weight")) return 0;
        if (!_mm_vec(src, nm, C, &u->an2w)) return 0;
        if (!_mm_name2(nm, sizeof(nm), abase, ".norm2.bias")) return 0;
        if (!_mm_vec(src, nm, C, &u->an2b)) return 0;
        struct { const char* suf; float** w; float** b; int64_t ein; } crossp[4] = {
            {".transformer_blocks.0.attn2.to_q.weight", &u->a2qw, &u->a2qb, C},
            {".transformer_blocks.0.attn2.to_k.weight", &u->a2kw, &u->a2kb, -1},
            {".transformer_blocks.0.attn2.to_v.weight", &u->a2vw, &u->a2vb, -1},
            {".transformer_blocks.0.attn2.to_out.0.weight", &u->a2ow, &u->a2ob, C},
        };
        int64_t this_ctx = *ctx_dim_io;
        for (int i = 0; i < 4; i++) {
            if (!_mm_name2(nm, sizeof(nm), abase, crossp[i].suf)) return 0;
            int64_t ein = crossp[i].ein;
            if (!_mm_lin_named(src, nm, ein, C, crossp[i].w, crossp[i].b)) return 0;
            if (ein < 0) {
                int idx = kx_source_find(src, nm);
                if (idx < 0) return 0;
                int64_t cd = kx_source_tensor(src, idx)->shape[1];
                if (this_ctx == 0) this_ctx = cd;
                else if (this_ctx != cd) {
                    _mm_err("unet: inconsistent context dims (SDXL-style dual context unsupported)");
                    return 0;
                }
            }
        }
        *ctx_dim_io = this_ctx;
        if (!_mm_name2(nm, sizeof(nm), abase, ".norm3.weight")) return 0;
        if (!_mm_vec(src, nm, C, &u->an3w)) return 0;
        if (!_mm_name2(nm, sizeof(nm), abase, ".norm3.bias")) return 0;
        if (!_mm_vec(src, nm, C, &u->an3b)) return 0;
    } else {
        if (!_mm_name2(nm, sizeof(nm), abase, ".norm2.weight")) return 0;
        if (!_mm_vec(src, nm, C, &u->an2w)) return 0;
        if (!_mm_name2(nm, sizeof(nm), abase, ".norm2.bias")) return 0;
        if (!_mm_vec(src, nm, C, &u->an2b)) return 0;
    }
    // feed-forward (either variant)
    if (!_mm_name2(nm, sizeof(nm), abase, ".transformer_blocks.0.ff.net.0.proj.weight")) return 0;
    {
        int64_t s4[4] = {0, 0, 0, 0};
        int64_t nd4 = 0, n4 = 0;
        if (!_mm_load_first(src, (const char*[]){nm}, 1, &u->ff1w, s4, &nd4, &n4)) return 0;
        if (nd4 != 2 || s4[1] != C) { _mm_err("unet: ff proj shape mismatch"); return 0; }
        u->ff_dim = s4[0];
        if (!_mm_name2(nm, sizeof(nm), abase, ".transformer_blocks.0.ff.net.0.proj.bias")) return 0;
        if (!_mm_load_opt(src, (const char*[]){nm}, 1, &u->ff1b, u->ff_dim)) return 0;
    }
    if (!_mm_name2(nm, sizeof(nm), abase, ".transformer_blocks.0.ff.net.2.weight")) return 0;
    if (!_mm_lin_named(src, nm, u->ff_dim, C, &u->ff2w, &u->ff2b)) return 0;
    if (head_dim_hint <= 0 || C % head_dim_hint != 0) {
        _mm_err("unet: attention head dim %lld does not divide channels %lld",
                (long long)head_dim_hint, (long long)C);
        return 0;
    }
    u->head_dim = head_dim_hint;
    u->heads = C / head_dim_hint;
    return 1;
}

static int _mm_unet_level(KxTensorSource* src, const char* lbase, int is_up,
                          int64_t head_dim, int64_t* ctx_dim_io, ULevel* lev) {
    memset(lev, 0, sizeof(*lev));
    char pfx[256];
    snprintf(pfx, sizeof(pfx), "%s.resnets.", lbase);
    int64_t nu = _mm_count_children(src, pfx);
    if (nu <= 0) {
        _mm_err("unet: no resnets under %s", lbase);
        return 0;
    }
    lev->nunits = nu;
    lev->units = (URes*)calloc((size_t)nu, sizeof(URes));
    if (!lev->units) { _mm_err("unet: out of memory"); lev->nunits = 0; return 0; }
    for (int64_t j = 0; j < nu; j++) {
        char rb[256], ab[256];
        snprintf(rb, sizeof(rb), "%s.resnets.%lld", lbase, (long long)j);
        snprintf(ab, sizeof(ab), "%s.attentions.%lld", lbase, (long long)j);
        if (!_mm_unet_unit(src, rb, ab, head_dim, ctx_dim_io, &lev->units[j])) {
            _mm_ures_free(&lev->units[j]);
            return 0;
        }
    }
    char nm[768];
    const char* suf = is_up ? ".upsamplers.0.conv.weight" : ".downsamplers.0.conv.weight";
    if (_mm_name2(nm, sizeof(nm), lbase, suf)) {
        int idx = kx_source_find(src, nm);
        if (idx >= 0) {
            const KxTensorInfo* ti = kx_source_tensor(src, idx);
            int64_t n = 0;
            if (ti->ndim != 4 || ti->shape[2] != 3 || ti->shape[3] != 3 ||
                !_mm_info_to_f32(ti, &lev->cw, &n)) {
                _mm_err("unet: %s shape mismatch", nm);
                return 0;
            }
            lev->has_conv = 1;
            lev->conv_out = ti->shape[0];
            char bn[768];
            if (_mm_name2(bn, sizeof(bn), lbase, is_up ? ".upsamplers.0.conv.bias" : ".downsamplers.0.conv.bias")) {
                if (!_mm_load_opt(src, (const char*[]){bn}, 1, &lev->cb, lev->conv_out)) return 0;
            }
        }
    }
    return 1;
}

KxUnetModel* kx_unet_load(const char* path) {
    if (!path || !*path) { _mm_err("unet load: empty path"); return NULL; }
    char errbuf[512];
    errbuf[0] = '\0';
    KxTensorSource* src = NULL;
    if (!kx_source_open(path, &src, errbuf, sizeof(errbuf))) {
        _mm_err("unet load: %s", errbuf[0] ? errbuf : "cannot open weights");
        return NULL;
    }
    // Reject SDXL / ControlNet-style checkpoints up front.
    {
        int cnt = kx_source_count(src);
        for (int i = 0; i < cnt; i++) {
            const KxTensorInfo* ti = kx_source_tensor(src, i);
            if (!ti || !ti->name) continue;
            if (strstr(ti->name, "add_embedding") || strstr(ti->name, "added_cond") ||
                strstr(ti->name, "controlnet") || strstr(ti->name, "num_class_embeds")) {
                _mm_err("unet load: SDXL/ControlNet/class-conditioned variants unsupported (%s)", ti->name);
                kx_source_close(src);
                return NULL;
            }
        }
    }
    JVal* cfg = _mm_read_config(path);
    KxUnetModel* m = (KxUnetModel*)calloc(1, sizeof(KxUnetModel));
    if (!m) { _mm_err("unet load: out of memory"); json_free(cfg); kx_source_close(src); return NULL; }
    int ok = 1;
    int64_t head_dim = _mm_cfg_i64(cfg, "attention_head_dim", 64);
    if (head_dim <= 0 || head_dim > 1024) head_dim = 64;
    m->head_dim = head_dim;
    if (ok) {
        int64_t s4[4] = {0, 0, 0, 0};
        int64_t nd4 = 0, n4 = 0;
        if (!_mm_load_first(src, (const char*[]){"conv_in.weight"}, 1, &m->conv_in_w, s4, &nd4, &n4)) ok = 0;
        else if (nd4 != 4 || s4[2] != 3 || s4[3] != 3) { _mm_err("unet load: conv_in must be [C,in,3,3]"); ok = 0; }
        else {
            m->model_ch = s4[0];
            int64_t in_ch_cfg = _mm_cfg_i64(cfg, "in_channels", 0);
            if (in_ch_cfg > 0 && in_ch_cfg != s4[1]) {
                _mm_err("unet load: in_channels config disagrees with conv_in");
                ok = 0;
            }
            m->in_ch = s4[1];
            if (!_mm_load_opt(src, (const char*[]){"conv_in.bias"}, 1, &m->conv_in_b, m->model_ch)) ok = 0;
        }
    }
    int64_t ctx_dim = 0;
    int64_t temb_dim = 0;
    if (ok) {
        int64_t s4[4] = {0, 0, 0, 0};
        int64_t nd4 = 0, n4 = 0;
        if (!_mm_load_first(src, (const char*[]){"time_embedding.linear_1.weight"}, 1, &m->t1w, s4, &nd4, &n4)) ok = 0;
        else if (nd4 != 2) { _mm_err("unet load: time linear_1 must be 2D"); ok = 0; }
        else {
            m->sin_dim = s4[1];
            temb_dim = s4[0];
            m->temb_in = temb_dim;
            if (!_mm_load_opt(src, (const char*[]){"time_embedding.linear_1.bias"}, 1, &m->t1b, temb_dim)) ok = 0;
        }
    }
    if (ok) {
        int64_t s4[4] = {0, 0, 0, 0};
        int64_t nd4 = 0, n4 = 0;
        if (!_mm_load_first(src, (const char*[]){"time_embedding.linear_2.weight"}, 1, &m->t2w, s4, &nd4, &n4)) ok = 0;
        else if (nd4 != 2 || s4[1] != temb_dim) { _mm_err("unet load: time linear_2 shape mismatch"); ok = 0; }
        else {
            m->temb_dim = s4[0];
            if (!_mm_load_opt(src, (const char*[]){"time_embedding.linear_2.bias"}, 1, &m->t2b, m->temb_dim)) ok = 0;
        }
    }
    int64_t ndown = 0, nup = 0;
    if (ok) {
        ndown = _mm_count_children(src, "down_blocks.");
        nup = _mm_count_children(src, "up_blocks.");
        if (ndown <= 0 || nup <= 0) {
            _mm_err("unet load: diffusers down_blocks/up_blocks not found");
            ok = 0;
        }
    }
    // Skip-channel simulation (also validates the whole channel chain).
    int64_t* skip_ch = NULL;
    int64_t skip_cap = 0, skip_n = 0;
    int64_t cur = 0;
    if (ok) {
        m->ndown = ndown;
        m->nup = nup;
        m->down = (ULevel*)calloc((size_t)ndown, sizeof(ULevel));
        m->up = (ULevel*)calloc((size_t)nup, sizeof(ULevel));
        if (!m->down || !m->up) { _mm_err("unet load: out of memory"); ok = 0; }
        cur = m->model_ch;
        for (int64_t li = 0; ok && li < ndown; li++) {
            char lb[128];
            snprintf(lb, sizeof(lb), "down_blocks.%lld", (long long)li);
            if (!_mm_unet_level(src, lb, 0, head_dim, &ctx_dim, &m->down[li])) { ok = 0; break; }
            for (int64_t j = 0; j < m->down[li].nunits; j++) {
                URes* u = &m->down[li].units[j];
                if (u->cin != cur) {
                    _mm_err("unet load: down channel mismatch at level %lld unit %lld", (long long)li, (long long)j);
                    ok = 0;
                    break;
                }
                cur = u->cout;
                if (skip_n >= skip_cap) {
                    int64_t nc = skip_cap ? skip_cap * 2 : 16;
                    int64_t* ns = (int64_t*)realloc(skip_ch, (size_t)nc * sizeof(int64_t));
                    if (!ns) { _mm_err("unet load: out of memory"); ok = 0; break; }
                    skip_ch = ns;
                    skip_cap = nc;
                }
                skip_ch[skip_n++] = cur;
            }
            if (!ok) break;
            if (m->down[li].has_conv) cur = m->down[li].conv_out;
        }
        if (ok) {
            if (!_mm_unet_level(src, "mid_block", 0, head_dim, &ctx_dim, &m->mid)) ok = 0;
            else {
                // mid level has no downsampler semantics; ignore its conv if present.
                for (int64_t j = 0; j < m->mid.nunits && ok; j++) {
                    URes* u = &m->mid.units[j];
                    if (u->cin != cur) {
                        _mm_err("unet load: mid channel mismatch");
                        ok = 0;
                        break;
                    }
                    cur = u->cout;
                }
            }
        }
        for (int64_t li = 0; ok && li < nup; li++) {
            char lb[128];
            snprintf(lb, sizeof(lb), "up_blocks.%lld", (long long)li);
            if (!_mm_unet_level(src, lb, 1, head_dim, &ctx_dim, &m->up[li])) { ok = 0; break; }
            for (int64_t j = 0; j < m->up[li].nunits && ok; j++) {
                URes* u = &m->up[li].units[j];
                if (skip_n <= 0) {
                    _mm_err("unet load: up block has more resnets than down skips");
                    ok = 0;
                    break;
                }
                int64_t expect = cur + skip_ch[--skip_n];
                if (u->cin != expect) {
                    _mm_err("unet load: up channel mismatch at level %lld unit %lld (want in=%lld got %lld)",
                            (long long)li, (long long)j, (long long)expect, (long long)u->cin);
                    ok = 0;
                    break;
                }
                cur = u->cout;
            }
            if (ok && m->up[li].has_conv) cur = m->up[li].conv_out;
        }
        if (ok && skip_n != 0) {
            _mm_err("unet load: %lld unconsumed skip connections", (long long)skip_n);
            ok = 0;
        }
        free(skip_ch);
        skip_ch = NULL;
    }
    m->ctx_dim = ctx_dim;
    if (ok) {
        if (!_mm_vec(src, "conv_norm_out.weight", cur, &m->norm_out_w)) ok = 0;
        else if (!_mm_load_opt(src, (const char*[]){"conv_norm_out.bias"}, 1, &m->norm_out_b, cur)) ok = 0;
    }
    if (ok) {
        int64_t s4[4] = {0, 0, 0, 0};
        int64_t nd4 = 0, n4 = 0;
        if (!_mm_load_first(src, (const char*[]){"conv_out.weight"}, 1, &m->conv_out_w, s4, &nd4, &n4)) ok = 0;
        else if (nd4 != 4 || s4[1] != cur || s4[2] != 3 || s4[3] != 3) {
            _mm_err("unet load: conv_out shape mismatch");
            ok = 0;
        } else {
            m->out_ch = s4[0];
            if (!_mm_load_opt(src, (const char*[]){"conv_out.bias"}, 1, &m->conv_out_b, m->out_ch)) ok = 0;
        }
    }
    if (cfg) json_free(cfg);
    kx_source_close(src);
    if (!ok) {
        kx_unet_free(m);
        return NULL;
    }
    return m;
}


// ---- UNet forward ---------------------------------------------------------------------

static FlintTensor* _mm_wtensor(int64_t ndim, const int64_t* shape, const float* data, int64_t n) {
    FlintTensor* t = _mm_out_f32(ndim, shape);
    if (!t) return NULL;
    if (n > 0 && data) memcpy(t->data32, data, (size_t)n * sizeof(float));
    return t;
}

static FlintTensor* _mm_conv_w(FlintTensor* x, const float* w, const float* b,
                               const int64_t wshape[4], int64_t stride, int64_t pad) {
    int64_t wn = wshape[0] * wshape[1] * wshape[2] * wshape[3];
    FlintTensor* wt = _mm_wtensor(4, wshape, w, wn);
    FlintTensor* bt = NULL;
    if (b) {
        int64_t bs[1] = {wshape[0]};
        bt = _mm_wtensor(1, bs, b, wshape[0]);
    }
    if (!wt || (b && !bt)) {
        if (wt) flt_destroy(wt);
        if (bt) flt_destroy(bt);
        _mm_err("unet: out of memory building conv weights");
        return NULL;
    }
    FlintTensor* out = (FlintTensor*)flt_conv2d(x, wt, bt, stride, pad);
    flt_destroy(wt);
    if (bt) flt_destroy(bt);
    if (!out) _mm_err("unet: convolution failed");
    return out;
}

static int64_t _mm_gn_groups(int64_t C) {
    int64_t g = 32;
    while (g > 1 && C % g != 0) g--;
    return g;
}

static void _mm_groupnorm_inplace(FlintTensor* t, const float* w, const float* b) {
    int64_t C = t->shape[1], HW = t->shape[2] * t->shape[3];
    int64_t groups = _mm_gn_groups(C);
    int64_t gc = C / groups;
    int64_t per = gc * HW;
    for (int64_t g = 0; g < groups; g++) {
        float* base = t->data32 + g * per;
        double mean = 0.0;
        for (int64_t i = 0; i < per; i++) mean += base[i];
        mean /= (double)per;
        double var = 0.0;
        for (int64_t i = 0; i < per; i++) { double d = base[i] - mean; var += d * d; }
        var /= (double)per;
        double inv = 1.0 / sqrt(var + 1e-6);
        for (int64_t c = 0; c < gc; c++) {
            int64_t ch = g * gc + c;
            double gw = w ? w[ch] : 1.0;
            double gb = b ? b[ch] : 0.0;
            float* row = base + c * HW;
            for (int64_t i = 0; i < HW; i++)
                row[i] = (float)(((row[i] - mean) * inv) * gw + gb);
        }
    }
}

static void _mm_silu_inplace(FlintTensor* t) {
    for (int64_t i = 0; i < t->size; i++) t->data32[i] = _mm_silu(t->data32[i]);
}
static void _mm_silu_buf(float* p, int64_t n) {
    for (int64_t i = 0; i < n; i++) p[i] = _mm_silu(p[i]);
}
static void _mm_gelu_buf(float* p, int64_t n) {
    for (int64_t i = 0; i < n; i++) p[i] = _mm_gelu(p[i]);
}

static FlintTensor* _mm_up2x(FlintTensor* x) {
    int64_t C = x->shape[1], H = x->shape[2], W = x->shape[3];
    int64_t shape[4] = {1, C, H * 2, W * 2};
    FlintTensor* out = _mm_out_f32(4, shape);
    if (!out) { _mm_err("unet: out of memory"); return NULL; }
    for (int64_t c = 0; c < C; c++) {
        const float* src = x->data32 + c * H * W;
        float* dst = out->data32 + c * H * W * 4;
        for (int64_t y = 0; y < H; y++)
            for (int64_t xx = 0; xx < W; xx++) {
                float v = src[y * W + xx];
                int64_t dy = y * 2, dx = xx * 2;
                dst[dy * (W * 2) + dx] = v;
                dst[dy * (W * 2) + dx + 1] = v;
                dst[(dy + 1) * (W * 2) + dx] = v;
                dst[(dy + 1) * (W * 2) + dx + 1] = v;
            }
    }
    return out;
}

static FlintTensor* _mm_uattn_forward(URes* u, FlintTensor* x, const float* ctx, int64_t ctx_len, int64_t ctx_dim) {
    int64_t C = x->shape[1], H = x->shape[2], W = x->shape[3];
    int64_t S = H * W;
    if (C != u->cout) { _mm_err("unet: attention channel mismatch"); return NULL; }
    // diffusers BasicTransformerBlock: GroupNorm on a copy of the
    // [C,H,W] stream (the residual adds to the UN-normed stream),
    // then token-space attention/FF, per sub-block.
    FlintTensor* cur = (FlintTensor*)flt_clone_f32(x);
    float* h = _mm_buf(S * C);
    float* q = _mm_buf(S * C);
    float* k = _mm_buf(S * C);
    float* v = _mm_buf(S * C);
    float* att = _mm_buf(S * C);
    float* tmp = _mm_buf(S * C);
    float* ff = NULL;
    float* ck = NULL;
    float* cv = NULL;
    FlintTensor* gt = NULL;
    int okflag = 0;
    if (!cur || !h || !q || !k || !v || !att || !tmp) goto done;
    // self-attention
    gt = (FlintTensor*)flt_clone_f32(cur);
    if (!gt) goto done;
    _mm_groupnorm_inplace(gt, u->an1w, u->an1b);
    for (int64_t c = 0; c < C; c++)
        for (int64_t s = 0; s < S; s++)
            h[s * C + c] = gt->data32[c * S + s];
    flt_destroy(gt); gt = NULL;
    _mm_linear(h, S, C, u->aqw, u->aqb, C, q);
    _mm_linear(h, S, C, u->akw, u->akb, C, k);
    _mm_linear(h, S, C, u->avw, u->avb, C, v);
    if (!_mm_attention(q, C, k, C, v, C, S, S, u->heads, u->head_dim, 0, att)) goto done;
    _mm_linear(att, S, C, u->aow, u->aob, C, tmp);
    for (int64_t c = 0; c < C; c++)
        for (int64_t s = 0; s < S; s++)
            cur->data32[c * S + s] += tmp[s * C + c];
    if (u->has_cross) {
        if (!ctx || ctx_len < 1) {
            _mm_err("unet: cross-attention requires a context tensor");
            goto done;
        }
        gt = (FlintTensor*)flt_clone_f32(cur);
        if (!gt) goto done;
        _mm_groupnorm_inplace(gt, u->an2w, u->an2b);
        for (int64_t c = 0; c < C; c++)
            for (int64_t s = 0; s < S; s++)
                h[s * C + c] = gt->data32[c * S + s];
        flt_destroy(gt); gt = NULL;
        ck = _mm_buf(ctx_len * C);
        cv = _mm_buf(ctx_len * C);
        if (!ck || !cv) goto done;
        _mm_linear(h, S, C, u->a2qw, u->a2qb, C, q);
        _mm_linear(ctx, ctx_len, ctx_dim, u->a2kw, u->a2kb, C, ck);
        _mm_linear(ctx, ctx_len, ctx_dim, u->a2vw, u->a2vb, C, cv);
        if (!_mm_attention(q, C, ck, C, cv, C, S, ctx_len, u->heads, u->head_dim, 0, att)) goto done;
        _mm_linear(att, S, C, u->a2ow, u->a2ob, C, tmp);
        for (int64_t c = 0; c < C; c++)
            for (int64_t s = 0; s < S; s++)
                cur->data32[c * S + s] += tmp[s * C + c];
        gt = (FlintTensor*)flt_clone_f32(cur);
        if (!gt) goto done;
        _mm_groupnorm_inplace(gt, u->an3w, u->an3b);
    } else {
        gt = (FlintTensor*)flt_clone_f32(cur);
        if (!gt) goto done;
        _mm_groupnorm_inplace(gt, u->an2w, u->an2b);
    }
    for (int64_t c = 0; c < C; c++)
        for (int64_t s = 0; s < S; s++)
            h[s * C + c] = gt->data32[c * S + s];
    flt_destroy(gt); gt = NULL;
    ff = _mm_buf(S * u->ff_dim);
    if (!ff) goto done;
    _mm_linear(h, S, C, u->ff1w, u->ff1b, u->ff_dim, ff);
    _mm_gelu_buf(ff, S * u->ff_dim);
    _mm_linear(ff, S, u->ff_dim, u->ff2w, u->ff2b, C, tmp);
    for (int64_t c = 0; c < C; c++)
        for (int64_t s = 0; s < S; s++)
            cur->data32[c * S + s] += tmp[s * C + c];
    okflag = 1;
done:
    free(h); free(q); free(k); free(v); free(att); free(tmp); free(ff);
    free(ck); free(cv);
    if (gt) flt_destroy(gt);
    if (!okflag) {
        if (cur) flt_destroy(cur);
        return NULL;
    }
    return cur;
}

static FlintTensor* _mm_ures_forward(KxUnetModel* m, URes* u, FlintTensor* x,
                                     const float* temb, const float* ctx, int64_t ctx_len) {
    FlintTensor* h = (FlintTensor*)flt_clone_f32(x);
    if (!h) { _mm_err("unet: out of memory"); return NULL; }
    _mm_groupnorm_inplace(h, u->n1w, u->n1b);
    _mm_silu_inplace(h);
    {
        int64_t s4[4] = {u->cout, u->cin, 3, 3};
        FlintTensor* t = _mm_conv_w(h, u->c1w, u->c1b, s4, 1, 1);
        flt_destroy(h);
        h = t;
        if (!h) return NULL;
    }
    {
        float* tv = _mm_buf(m->temb_dim);
        float* tvo = _mm_buf(u->cout);
        if (!tv || !tvo) { free(tv); free(tvo); flt_destroy(h); return NULL; }
        memcpy(tv, temb, (size_t)m->temb_dim * sizeof(float));
        _mm_silu_buf(tv, m->temb_dim);
        // time_emb_proj weight is [cout, temb_dim]
        _mm_linear(tv, 1, m->temb_dim, u->tew, u->teb, u->cout, tvo);
        int64_t HW = h->shape[2] * h->shape[3];
        for (int64_t c = 0; c < u->cout; c++) {
            float* row = h->data32 + c * HW;
            float add = tvo[c];
            for (int64_t i = 0; i < HW; i++) row[i] += add;
        }
        free(tv); free(tvo);
    }
    _mm_groupnorm_inplace(h, u->n2w, u->n2b);
    _mm_silu_inplace(h);
    {
        int64_t s4[4] = {u->cout, u->cout, 3, 3};
        FlintTensor* t = _mm_conv_w(h, u->c2w, u->c2b, s4, 1, 1);
        flt_destroy(h);
        h = t;
        if (!h) return NULL;
    }
    FlintTensor* res = NULL;
    int res_owned = 0;
    if (u->scw) {
        int64_t s4[4] = {u->cout, u->cin, 1, 1};
        res = _mm_conv_w(x, u->scw, u->scb, s4, 1, 0);
        if (!res) { flt_destroy(h); return NULL; }
        res_owned = 1;
    } else {
        res = x;
    }
    if (h->size != res->size) {
        _mm_err("unet: resnet residual size mismatch");
        if (res_owned) flt_destroy(res);
        flt_destroy(h);
        return NULL;
    }
    for (int64_t i = 0; i < h->size; i++) h->data32[i] += res->data32[i];
    if (res_owned) flt_destroy(res);
    if (u->has_attn) {
        FlintTensor* t = _mm_uattn_forward(u, h, ctx, ctx_len, m->ctx_dim);
        flt_destroy(h);
        h = t;
        if (!h) return NULL;
    }
    return h;
}

void* kx_unet_forward(KxUnetModel* m, void* latent_, int64_t timestep, void* context_) {
    FlintTensor* latent = (FlintTensor*)latent_;
    FlintTensor* context = (FlintTensor*)context_;
    if (!m || !_mm_tensor_ok(latent)) {
        _mm_err("unet forward: latent must be a valid tensor");
        return NULL;
    }
    if (timestep < 0) {
        _mm_err("unet forward: timestep must be >= 0");
        return NULL;
    }
    int64_t C = 0, H = 0, W = 0;
    int input_ndim = 0;
    if (latent->ndim == 3) {
        C = latent->shape[0]; H = latent->shape[1]; W = latent->shape[2];
        input_ndim = 3;
    } else if (latent->ndim == 4 && latent->shape[0] == 1) {
        C = latent->shape[1]; H = latent->shape[2]; W = latent->shape[3];
        input_ndim = 4;
    } else {
        _mm_err("unet forward: latent must be [C,H,W] or [1,C,H,W]");
        return NULL;
    }
    if (C != m->in_ch || H < 1 || W < 1 || !_mm_elems_ok(C, H, W)) {
        _mm_err("unet forward: latent channels/size incompatible with model");
        return NULL;
    }
    float* ctxbuf = NULL;
    int64_t ctx_len = 0;
    if (m->ctx_dim > 0) {
        if (!context || !_mm_tensor_ok(context) || context->ndim != 2 ||
            context->shape[1] != m->ctx_dim || context->shape[0] < 1) {
            _mm_err("unet forward: context [L,%lld] tensor required", (long long)m->ctx_dim);
            return NULL;
        }
        ctx_len = context->shape[0];
        if (!_mm_elems_ok(ctx_len, m->ctx_dim, 1)) { _mm_err("unet forward: context too large"); return NULL; }
        ctxbuf = _mm_buf(ctx_len * m->ctx_dim);
        if (!ctxbuf) return NULL;
        for (int64_t i = 0; i < ctx_len * m->ctx_dim; i++) ctxbuf[i] = (float)_mm_tget(context, i);
    } else if (context) {
        _mm_err("unet forward: model has no cross-attention but context was given");
        return NULL;
    }
    if (m->sin_dim < 2) {
        _mm_err("unet forward: invalid time embedding dimension");
        free(ctxbuf);
        return NULL;
    }
    float* sinvec = _mm_buf(m->sin_dim);
    float* temb = _mm_buf(m->temb_dim);
    float* t1o = _mm_buf(m->temb_in);
    if (!temb || !t1o) { free(temb); free(t1o); free(sinvec); free(ctxbuf); return NULL; }
    _mm_linear(sinvec, 1, m->sin_dim, m->t1w, m->t1b, m->temb_in, t1o);
    _mm_silu_buf(t1o, m->temb_in);
    _mm_linear(t1o, 1, m->temb_in, m->t2w, m->t2b, m->temb_dim, temb);
    free(t1o);
    free(sinvec);
    FlintTensor* h = NULL;
    FlintTensor** stack = NULL;
    int64_t stack_n = 0, stack_cap = 0;
    FlintTensor* latent_t = NULL;
    {
        int64_t shape[4] = {1, C, H, W};
        latent_t = _mm_out_f32(4, shape);
        if (!latent_t) goto fail;
        for (int64_t i = 0; i < C * H * W; i++) latent_t->data32[i] = (float)_mm_tget(latent, i);
        int64_t s4[4] = {m->model_ch, m->in_ch, 3, 3};
        h = _mm_conv_w(latent_t, m->conv_in_w, m->conv_in_b, s4, 1, 1);
        flt_destroy(latent_t);
        latent_t = NULL;
        if (!h) goto fail;
    }
    for (int64_t li = 0; li < m->ndown; li++) {
        ULevel* lev = &m->down[li];
        for (int64_t j = 0; j < lev->nunits; j++) {
            FlintTensor* t = _mm_ures_forward(m, &lev->units[j], h, temb, ctxbuf, ctx_len);
            flt_destroy(h);
            h = t;
            if (!h) goto fail;
            if (stack_n >= stack_cap) {
                int64_t nc = stack_cap ? stack_cap * 2 : 8;
                FlintTensor** ns = (FlintTensor**)realloc(stack, (size_t)nc * sizeof(FlintTensor*));
                if (!ns) { _mm_err("unet forward: out of memory"); goto fail; }
                stack = ns;
                stack_cap = nc;
            }
            stack[stack_n] = (FlintTensor*)flt_clone_f32(h);
            if (!stack[stack_n]) { _mm_err("unet forward: out of memory"); goto fail; }
            stack_n++;
        }
        if (lev->has_conv) {
            if (h->shape[2] % 2 != 0 || h->shape[3] % 2 != 0) {
                _mm_err("unet forward: spatial dims must be even before downsampling");
                goto fail;
            }
            int64_t s4[4] = {lev->conv_out, h->shape[1], 3, 3};
            FlintTensor* t = _mm_conv_w(h, lev->cw, lev->cb, s4, 2, 1);
            flt_destroy(h);
            h = t;
            if (!h) goto fail;
        }
    }
    for (int64_t j = 0; j < m->mid.nunits; j++) {
        FlintTensor* t = _mm_ures_forward(m, &m->mid.units[j], h, temb, ctxbuf, ctx_len);
        flt_destroy(h);
        h = t;
        if (!h) goto fail;
    }
    for (int64_t li = 0; li < m->nup; li++) {
        ULevel* lev = &m->up[li];
        for (int64_t j = 0; j < lev->nunits; j++) {
            if (stack_n <= 0) { _mm_err("unet forward: skip stack underflow"); goto fail; }
            FlintTensor* skip = stack[--stack_n];
            if (skip->shape[2] != h->shape[2] || skip->shape[3] != h->shape[3]) {
                _mm_err("unet forward: skip spatial mismatch");
                flt_destroy(skip);
                goto fail;
            }
            int64_t cshape[4] = {1, h->shape[1] + skip->shape[1], h->shape[2], h->shape[3]};
            FlintTensor* cat = _mm_out_f32(4, cshape);
            if (!cat) { flt_destroy(skip); goto fail; }
            memcpy(cat->data32, h->data32, (size_t)h->size * sizeof(float));
            memcpy(cat->data32 + h->size, skip->data32, (size_t)skip->size * sizeof(float));
            flt_destroy(h);
            flt_destroy(skip);
            FlintTensor* t = _mm_ures_forward(m, &lev->units[j], cat, temb, ctxbuf, ctx_len);
            flt_destroy(cat);
            h = t;
            if (!h) goto fail;
        }
        if (lev->has_conv) {
            FlintTensor* up = _mm_up2x(h);
            flt_destroy(h);
            h = up;
            if (!h) goto fail;
            int64_t s4[4] = {lev->conv_out, h->shape[1], 3, 3};
            FlintTensor* t = _mm_conv_w(h, lev->cw, lev->cb, s4, 1, 1);
            flt_destroy(h);
            h = t;
            if (!h) goto fail;
        }
    }
    if (stack_n != 0) {
        _mm_err("unet forward: unconsumed skips remain");
        goto fail;
    }
    _mm_groupnorm_inplace(h, m->norm_out_w, m->norm_out_b);
    _mm_silu_inplace(h);
    {
        int64_t s4[4] = {m->out_ch, h->shape[1], 3, 3};
        FlintTensor* t = _mm_conv_w(h, m->conv_out_w, m->conv_out_b, s4, 1, 1);
        flt_destroy(h);
        h = t;
        if (!h) goto fail;
    }
    free(stack);
    free(temb);
    free(ctxbuf);
    if (input_ndim == 3) {
        int64_t shape[3] = {m->out_ch, h->shape[2], h->shape[3]};
        FlintTensor* out = _mm_out_f32(3, shape);
        if (!out) { _mm_err("unet forward: out of memory"); flt_destroy(h); return NULL; }
        memcpy(out->data32, h->data32, (size_t)h->size * sizeof(float));
        flt_destroy(h);
        return out;
    }
    return h;
fail:
    if (latent_t) flt_destroy(latent_t);
    if (h) flt_destroy(h);
    if (stack) {
        for (int64_t i = 0; i < stack_n; i++) flt_destroy(stack[i]);
        free(stack);
    }
    free(temb);
    free(ctxbuf);
    return NULL;
}

