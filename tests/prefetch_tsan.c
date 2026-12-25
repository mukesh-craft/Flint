// prefetch_tsan.c - Batch 9 thread-safety test for the data layer.
// Runs the prefetch/shuffle readers under ThreadSanitizer: 4 worker
// threads each drain their own prefetch-wrapped reader (order +
// checksum verified), plus repeated early-close churn. Tensor
// stubs below satisfy flt_* references from flint_data.c only;
// the test never calls batch paths that do real tensor work.
#include "flint_data.h"
#include "flint_tensor.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void* flt_empty(int64_t ndim, int64_t* shape, int32_t is_f32) {
    FlintTensor* t = (FlintTensor*)calloc(1, sizeof(FlintTensor));
    if (!t) return NULL;
    t->ndim = ndim;
    t->shape = (int64_t*)malloc((size_t)ndim * sizeof(int64_t));
    int64_t n = 1;
    for (int64_t i = 0; i < ndim; i++) { t->shape[i] = shape[i]; n *= shape[i]; }
    t->size = n;
    t->dtype = is_f32 ? FLT_F32 : FLT_F64;
    if (is_f32) t->data32 = (float*)calloc((size_t)(n > 0 ? n : 1), sizeof(float));
    else t->data = (double*)calloc((size_t)(n > 0 ? n : 1), sizeof(double));
    t->grad_id = -1;
    return t;
}
void* flt_create_f32_1d(int64_t n0) { int64_t s[1] = {n0}; return flt_empty(1, s, 1); }
void* flt_create_1d(int64_t n0) { int64_t s[1] = {n0}; return flt_empty(1, s, 0); }
void* flt_create_f32_2d(int64_t n0, int64_t n1) { int64_t s[2] = {n0, n1}; return flt_empty(2, s, 1); }
void flt_destroy(void* t_) {
    FlintTensor* t = (FlintTensor*)t_;
    if (!t) return;
    free(t->data);
    free(t->data32);
    free(t->shape);
    free(t->grad);
    free(t);
}

static const char* g_path = NULL;
static int g_failures = 0;

typedef struct { int64_t sum; int64_t count; int64_t expect_first; } WorkerRes;

static void* drain_worker(void* arg) {
    WorkerRes* res = (WorkerRes*)arg;
    KxReader* base = kx_open_csv(g_path, 0);
    if (!base) { res->sum = -1; return NULL; }
    KxReader* pf = kx_reader_prefetch_wrap(base, 4);
    if (!pf) { res->sum = -1; return NULL; }
    int64_t expect = res->expect_first;
    int rc;
    while ((rc = kx_read_next(pf)) == 1) {
        int64_t id = kx_record_i64(pf, 0);
        if (id != expect) res->sum = -2;
        else res->sum += id;
        expect++;
        res->count++;
    }
    if (rc != 0) res->sum = -3;
    kx_close_reader(pf);
    return NULL;
}

static void* churn_worker(void* arg) {
    (void)arg;
    for (int i = 0; i < 25; i++) {
        KxReader* base = kx_open_csv(g_path, 0);
        if (!base) continue;
        KxReader* pf = kx_reader_prefetch_wrap(base, 2);
        if (!pf) { kx_close_reader(base); continue; }
        (void)kx_read_next(pf);
        kx_close_reader(pf); // early close: worker blocked on full queue
    }
    return NULL;
}

int main(void) {
    char tmpl[] = "/tmp/kx_tsan_XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd < 0) { printf("mkstemp failed\n"); return 2; }
    FILE* f = fdopen(fd, "w");
    fputs("id,name,score\n", f);
    for (int i = 1; i <= 200; i++) fprintf(f, "%d,row%d,%d.5\n", i, i, i);
    fclose(f);
    g_path = strdup(tmpl);

    enum { NW = 4 };
    pthread_t th[NW + 1];
    WorkerRes res[NW];
    memset(res, 0, sizeof(res));
    for (int i = 0; i < NW; i++) {
        res[i].expect_first = 1;
        if (pthread_create(&th[i], NULL, drain_worker, &res[i]) != 0) {
            printf("FAIL thread create\n");
            return 1;
        }
    }
    if (pthread_create(&th[NW], NULL, churn_worker, NULL) != 0) {
        printf("FAIL churn create\n");
        return 1;
    }
    for (int i = 0; i <= NW; i++) pthread_join(th[i], NULL);
    const int64_t want_sum = 200 * 201 / 2;
    for (int i = 0; i < NW; i++) {
        if (res[i].sum != want_sum || res[i].count != 200) {
            printf("FAIL worker %d sum=%lld count=%lld\n", i,
                   (long long)res[i].sum, (long long)res[i].count);
            g_failures++;
        }
    }
    // shuffle reader single-threaded sanity in the same binary
    {
        KxReader* base = kx_open_csv(g_path, 0);
        KxReader* sh = base ? kx_reader_shuffle_wrap(base, 8, 99) : NULL;
        int64_t seen = 0;
        if (sh) {
            while (kx_read_next(sh) == 1) seen++;
            kx_close_reader(sh);
        }
        if (seen != 200) { printf("FAIL shuffle count %lld\n", (long long)seen); g_failures++; }
    }
    unlink(g_path);
    free((char*)g_path);
    if (g_failures == 0) printf("prefetch-tsan: ok\n");
    return g_failures ? 1 : 0;
}
