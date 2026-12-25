// batch9_check.c - Batch 9 repeat-execution memory-growth + budget test.
// NOT built with sanitizers (RSS must reflect the real allocator):
// loads/runs the tiny ViT and UNet fixtures many times and asserts
// resident-set growth stays within a generous bound (catches gross
// per-iteration leaks; precise leak-freedom is the ASan gate's job
// with detect_leaks=0 for intentional process caches). Also checks
// the model weight-budget load wrapper.
#include "flint_data.h"
#include "flint_infer.h"
#include "flint_models.h"
#include "flint_tensor.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>

static int failures = 0;
#define CHECK(cond, label) do { \
    if (!(cond)) { printf("FAIL %s\n", label); failures++; } \
} while (0)

static double rss_mb(void) {
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) != 0) return 0.0;
#ifdef __APPLE__
    return (double)ru.ru_maxrss / (1024.0 * 1024.0); // bytes on macOS
#else
    return (double)ru.ru_maxrss / 1024.0; // KiB on Linux
#endif
}

static char* read_whole2(const char* path, size_t* n_out) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return NULL; }
    rewind(f);
    char* buf = (char*)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    if (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return NULL; }
    fclose(f);
    buf[sz] = '\0';
    if (n_out) *n_out = (size_t)sz;
    return buf;
}
static int exists(const char* path) {
    FILE* f = fopen(path, "rb");
    if (f) { fclose(f); return 1; }
    return 0;
}

int main(int argc, char** argv) {
    if (argc < 2) { printf("usage: batch9_check <fixtures-dir>\n"); return 2; }
    const char* dir = argv[1];
    char p[1024];

    // Weight-budget wrapper (tiny_llama fixture from gen_infer).
    snprintf(p, sizeof(p), "%s/tiny_llama", dir);
    if (exists(p)) {
        void* m = kx_model_load_budget(p, "none", "auto", 1);
        CHECK(m == NULL, "load_budget rejects 1-byte budget");
        CHECK(strstr(kx_last_error(), "budget") != NULL, "budget error mentions budget");
        m = kx_model_load_budget(p, "none", "auto", (int64_t)1 << 40);
        CHECK(m != NULL, "load_budget accepts huge budget");
        if (m) kx_model_free((KxModel*)m);
    } else {
        printf("skip budget (tiny_llama absent)\n");
    }

    // ViT load/classify/free churn.
    snprintf(p, sizeof(p), "%s/tiny_vit", dir);
    char ip[1024];
    snprintf(ip, sizeof(ip), "%s/vit_image.bin", dir);
    size_t inb = 0;
    char* iraw = read_whole2(ip, &inb);
    CHECK(iraw && inb == 48 * 4, "vit image fixture present");
    if (iraw) {
        int64_t shape[3] = {4, 4, 3};
        double before = rss_mb();
        for (int iter = 0; iter < 12; iter++) {
            KxVitModel* vit = kx_vit_load(p);
            CHECK(vit != NULL, "vit reload in churn");
            if (!vit) break;
            FlintTensor* img = (FlintTensor*)flt_empty(3, shape, 1);
            if (img) memcpy(img->data32, iraw, inb);
            void* lg = kx_vit_classify(vit, img);
            CHECK(lg != NULL, "vit classify in churn");
            if (lg) flt_destroy((FlintTensor*)lg);
            if (img) flt_destroy(img);
            kx_vit_free(vit);
        }
        double after = rss_mb();
        printf("vit churn rss: %.1f -> %.1f MB (delta %.1f)\n", before, after, after - before);
        CHECK(after - before < 64.0, "vit churn RSS growth < 64MB");
        free(iraw);
    }

    // UNet forward churn on one resident model.
    snprintf(p, sizeof(p), "%s/tiny_unet", dir);
    char lp[1024], cp[1024];
    snprintf(lp, sizeof(lp), "%s/unet_latent.bin", dir);
    snprintf(cp, sizeof(cp), "%s/unet_ctx.bin", dir);
    size_t ln = 0, cn = 0;
    char* lraw = read_whole2(lp, &ln);
    char* craw = read_whole2(cp, &cn);
    KxUnetModel* un = (lraw && craw) ? kx_unet_load(p) : NULL;
    CHECK(un != NULL, "unet load for churn");
    if (un && lraw && craw) {
        int64_t lsh[3] = {2, 4, 4};
        int64_t csh[2] = {3, 3};
        FlintTensor* lat = (FlintTensor*)flt_empty(3, lsh, 1);
        FlintTensor* ctx = (FlintTensor*)flt_empty(2, csh, 1);
        if (lat) memcpy(lat->data32, lraw, ln);
        if (ctx) memcpy(ctx->data32, craw, cn);
        double before = rss_mb();
        for (int iter = 0; iter < 15; iter++) {
            void* out = kx_unet_forward(un, lat, 3, ctx);
            CHECK(out != NULL, "unet forward in churn");
            if (out) flt_destroy((FlintTensor*)out);
        }
        double after = rss_mb();
        printf("unet churn rss: %.1f -> %.1f MB (delta %.1f)\n", before, after, after - before);
        CHECK(after - before < 64.0, "unet churn RSS growth < 64MB");
        if (lat) flt_destroy(lat);
        if (ctx) flt_destroy(ctx);
    }
    if (un) kx_unet_free(un);
    free(lraw);
    free(craw);

    if (failures == 0) printf("batch9-check: ok\n");
    else printf("batch9-check: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
