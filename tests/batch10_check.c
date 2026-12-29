// Batch 10 C-level check: PyTorch .pt source (stored/deflated/strided),
// KXCF native serialization round-trip (item 8), malformed-file clean
// failures. Run under ASan+UBSan by tests/test_batch10.sh.
// Usage: batch10_check <fixtures_dir> <kxcf_out_path>
#include "flint_tensor.h"
#include "flint_formats.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;
#define CHECK(cond, msg) do { \
    if (cond) printf("ok %s\n", msg); \
    else { printf("FAIL %s\n", msg); failures++; } \
} while (0)

static void join(char* buf, size_t cap, const char* dir, const char* leaf) {
    snprintf(buf, cap, "%s/%s", dir, leaf);
}
static const KxTensorInfo* find_t(KxTensorSource* s, const char* name) {
    int i = kx_source_find(s, name);
    return i >= 0 ? kx_source_tensor(s, i) : NULL;
}
static int feq(float a, double b) { return fabs((double)a - b) < 1e-6; }

int main(int argc, char** argv) {
    if (argc < 3) { printf("usage: batch10_check <fixtures> <kx_out>\n"); return 2; }
    const char* fx = argv[1];
    const char* kx_out = argv[2];
    char path[4096];
    char err[512];
    // ---- .pt small (stored) ----
    join(path, sizeof path, fx, "tiny_pt_small.pt");
    KxTensorSource* s = NULL;
    err[0] = 0;
    int ok = kx_source_open(path, &s, err, sizeof err);
    CHECK(ok && s && strcmp(kx_source_format(s), "pytorch") == 0, "pt stored opens as pytorch");
    if (ok) {
        CHECK(kx_source_count(s) == 4, "pt small count=4");
        const KxTensorInfo* w = find_t(s, "w");
        CHECK(w && w->dtype == KXDT_F32 && w->ndim == 2 && w->shape[0] == 2 && w->shape[1] == 3, "pt w shape/dtype");
        if (w) {
            const float* d = (const float*)w->data;
            CHECK(feq(d[0], 1) && feq(d[5], 6), "pt w values");
        }
        const KxTensorInfo* idx = find_t(s, "idx");
        CHECK(idx && idx->dtype == KXDT_I64, "pt idx dtype i64");
        if (idx) {
            const int64_t* d = (const int64_t*)idx->data;
            CHECK(d[0] == 7 && d[1] == -8, "pt idx values");
        }
        const KxTensorInfo* t = find_t(s, "t");
        static const float want_t[6] = {0, 2, 4, 1, 3, 5};
        int tok = t != NULL;
        if (t) {
            const float* d = (const float*)t->data;
            for (int i = 0; i < 6; i++) if (!feq(d[i], want_t[i])) tok = 0;
        }
        CHECK(tok, "pt strided tensor de-interleaved [0 2 4 1 3 5]");
        kx_source_close(s);
        s = NULL;
    }
    // ---- .pt small (deflated) ----
    join(path, sizeof path, fx, "tiny_pt_small_deflated.pt");
    err[0] = 0;
    ok = kx_source_open(path, &s, err, sizeof err);
    CHECK(ok, "pt deflated opens");
    if (ok) {
        const KxTensorInfo* w = find_t(s, "w");
        const KxTensorInfo* t = find_t(s, "t");
        int tok = w && t && feq(((const float*)w->data)[5], 6) && feq(((const float*)t->data)[3], 1);
        CHECK(tok, "pt deflated values");
        kx_source_close(s);
        s = NULL;
    }
    // ---- .pt llama: convert to KXCF (item 8) and round-trip ----
    join(path, sizeof path, fx, "tiny_llama_pt/model.pt");
    err[0] = 0;
    ok = kx_source_open(path, &s, err, sizeof err);
    CHECK(ok && kx_source_count(s) == 21, "pt llama opens, 21 tensors");
    float embed_v0 = 0.0f;
    if (ok) {
        const KxTensorInfo* e = find_t(s, "model.embed_tokens.weight");
        CHECK(e && e->shape[0] == 259 && e->shape[1] == 32, "pt llama embed shape");
        if (e) embed_v0 = ((const float*)e->data)[0];
        // read config.json text
        char cfgpath[4096];
        join(cfgpath, sizeof cfgpath, fx, "tiny_llama_pt/config.json");
        FILE* cf = fopen(cfgpath, "rb");
        char* cfg = NULL;
        long cfglen = 0;
        if (cf) {
            fseek(cf, 0, SEEK_END);
            cfglen = ftell(cf);
            fseek(cf, 0, SEEK_SET);
            cfg = (char*)malloc((size_t)cfglen + 1);
            if (cfg && fread(cfg, 1, (size_t)cfglen, cf) == (size_t)cfglen) cfg[cfglen] = 0;
            else { free(cfg); cfg = NULL; }
            fclose(cf);
        }
        CHECK(cfg != NULL, "llama-pt config readable");
        int n = kx_source_count(s);
        KxWriteTensor* wt = (KxWriteTensor*)calloc((size_t)n, sizeof(KxWriteTensor));
        for (int i = 0; i < n; i++) {
            const KxTensorInfo* ti = kx_source_tensor(s, i);
            wt[i].name = ti->name;
            wt[i].dtype = ti->dtype;
            wt[i].shape = ti->shape;
            wt[i].ndim = ti->ndim;
            wt[i].data = ti->data;
        }
        err[0] = 0;
        int wok = cfg && kx_write_native(kx_out, cfg, wt, n, err, sizeof err) == 1;
        CHECK(wok, "kxcf write from pt tensors");
        free(wt);
        free(cfg);
        kx_source_close(s);
        s = NULL;
        if (wok) {
            err[0] = 0;
            ok = kx_source_open(kx_out, &s, err, sizeof err);
            CHECK(ok && strcmp(kx_source_format(s), "kx") == 0, "kxcf round-trip opens as kx");
            if (ok) {
                CHECK(kx_source_count(s) == 21, "kxcf round-trip count");
                int64_t alen = kx_source_meta_arr_len(s, "architectures");
                const char* arch = alen > 0 ? kx_source_meta_str_at(s, "architectures", 0) : NULL;
                CHECK(arch && strstr(arch, "Llama") != NULL, "kxcf embedded config architectures");
                const KxTensorInfo* e2 = find_t(s, "model.embed_tokens.weight");
                CHECK(e2 && feq(((const float*)e2->data)[0], embed_v0), "kxcf embed value preserved");
                kx_source_close(s);
                s = NULL;
            }
        }
    }
    // ---- kx_save_native4 (Flint-facing native serialization) ----
    {
        void* ta = flt_create_f32_2d(2, 2);
        flt_fill(ta, 0.0);
        flt_set(ta, 0, 1.5); flt_set(ta, 3, -2.5);
        void* tb = flt_create_1d(3);
        flt_set(tb, 0, 3.0); flt_set(tb, 1, 4.0); flt_set(tb, 2, 5.0);
        char p2[4096];
        snprintf(p2, sizeof p2, "%s.native4", kx_out);
        int r1 = kx_save_native4(p2, "{\"arch\":\"test\"}", "a", ta, "b", tb, "", NULL, "", NULL);
        CHECK(r1 == 1, "native4 save ok");
        int r2 = kx_save_native4(p2, "", "a", ta, "a", tb, "", NULL, "", NULL);
        CHECK(r2 == 0, "native4 duplicate name rejected");
        int r3 = kx_save_native4(p2, "", "a", NULL, "", NULL, "", NULL, "", NULL);
        CHECK(r3 == 0, "native4 null tensor rejected");
        err[0] = 0;
        ok = kx_source_open(p2, &s, err, sizeof err);
        CHECK(ok && kx_source_count(s) == 2, "native4 round-trip count");
        if (ok) {
            const KxTensorInfo* a = find_t(s, "a");
            const KxTensorInfo* b = find_t(s, "b");
            CHECK(a && a->dtype == KXDT_F32 && feq(((const float*)a->data)[3], -2.5), "native4 a f32 values");
            CHECK(b && b->dtype == KXDT_F64 && ((const double*)b->data)[1] == 4.0, "native4 b f64 values");
            kx_source_close(s);
            s = NULL;
        }
        flt_destroy(ta);
        flt_destroy(tb);
        remove(p2);
    }
    // ---- malformed .pt files fail clean ----
    {
        const char* bad1 = "kx_b10_bad1.pt";
        FILE* f = fopen(bad1, "wb");
        fputs("this is not a zip archive at all, just text padding padding", f);
        fclose(f);
        err[0] = 0;
        CHECK(kx_source_open(bad1, &s, err, sizeof err) == 0 && s == NULL, "pt non-zip rejected clean");
        remove(bad1);
        const char* bad2 = "kx_b10_bad2.pt";
        f = fopen(bad2, "wb");
        unsigned char junk[128];
        memset(junk, 0x5a, sizeof junk);
        memcpy(junk, "PK\x03\x04", 4);
        fwrite(junk, 1, sizeof junk, f);
        fclose(f);
        err[0] = 0;
        CHECK(kx_source_open(bad2, &s, err, sizeof err) == 0 && s == NULL, "pt corrupt zip rejected clean");
        remove(bad2);
    }
    if (failures) { printf("batch10-check: %d FAILURES\n", failures); return 1; }
    printf("batch10-check: ok\n");
    return 0;
}
