// data_check.c - ASan harness for Batch 8 data/media paths.
// Exercises every reader, transform and loader against generated
// fixtures and frees everything; run under AddressSanitizer by
// tests/test_data.sh (detect_leaks=0: process-lifetime caches in the
// Metal backend are intentional, same as the infer harness).
#include "flint_data.h"
#include "flint_tensor.h"
#include "flint_bpe.h"
#include "flint_sched.h"
#include "flint_models.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures = 0;
#define CHECK(cond, label) do { \
    if (!(cond)) { printf("FAIL %s\n", label); failures++; } \
} while (0)

static int approx(double a, double b, double tol) {
    double d = a - b; if (d < 0) d = -d; return d <= tol;
}
static char* read_whole(const char* path, size_t* n_out) {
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
static float* read_f32_bin(const char* path, int64_t* n_out) {
    size_t nbytes = 0;
    char* raw = read_whole(path, &nbytes);
    if (!raw || nbytes % 4 != 0) { free(raw); return NULL; }
    *n_out = (int64_t)(nbytes / 4);
    return (float*)raw;
}
static double* read_expected(const char* path, int64_t* n_out) {
    size_t nbytes = 0;
    char* txt = read_whole(path, &nbytes);
    if (!txt) return NULL;
    int64_t cap = 64, n = 0;
    double* vals = (double*)malloc((size_t)cap * sizeof(double));
    if (!vals) { free(txt); return NULL; }
    char* p = txt;
    while (*p) {
        char* end = NULL;
        double v = strtod(p, &end);
        if (end == p) break;
        if (n >= cap) {
            cap *= 2;
            double* nv = (double*)realloc(vals, (size_t)cap * sizeof(double));
            if (!nv) { free(vals); free(txt); return NULL; }
            vals = nv;
        }
        vals[n++] = v;
        p = end;
    }
    free(txt);
    *n_out = n;
    return vals;
}
static FlintTensor* tensor_from_f32(const float* src, int64_t ndim, const int64_t* shape) {
    FlintTensor* t = (FlintTensor*)flt_empty(ndim, (int64_t*)shape, 1);
    if (!t) return NULL;
    if (t->size > 0) memcpy(t->data32, src, (size_t)t->size * sizeof(float));
    return t;
}
static int file_exists(const char* path) {
    FILE* f = fopen(path, "rb");
    if (f) { fclose(f); return 1; }
    return 0;
}
static void join(char* dst, size_t cap, const char* dir, const char* name) {
    snprintf(dst, cap, "%s/%s", dir, name);
}

int main(int argc, char** argv) {
    if (argc < 2) { printf("usage: data_check <fixtures-dir>\n"); return 2; }
    const char* dir = argv[1];
    char p[1024];

    // ---- CSV: header, rows, typed access ----
    join(p, sizeof(p), dir, "data.csv");
    KxReader* r = kx_open_csv(p, 0);
    CHECK(r != NULL, "csv open");
    if (r) {
        const KxRecord* hdr = kx_reader_header(r);
        CHECK(hdr && hdr->ncols == 3 && strcmp(hdr->cols[0], "id") == 0, "csv header");
        int64_t count = 0; double sum = 0;
        int rc;
        while ((rc = kx_read_next(r)) == 1) {
            count++;
            double v = 0;
            if (kx_record_get_f64(kx_reader_record(r), 2, &v)) sum += v;
            if (count == 1) {
                CHECK(kx_record_i64(r, 0) == 1, "csv i64 col0");
                CHECK(strcmp(kx_record_str(r, 1), "alice") == 0, "csv str col1");
            }
        }
        CHECK(rc == 0 && count == 3 && approx(sum, 7.5, 1e-9), "csv rows/sum");
        kx_close_reader(r);
    }

    // ---- TSV: tab delimiter via extension auto-detect ----
    join(p, sizeof(p), dir, "data.tsv");
    r = kx_reader_open(p, NULL, 0, 0);
    CHECK(r != NULL, "tsv open");
    if (r) {
        int n = 0;
        while (kx_read_next(r) == 1) n++;
        CHECK(n == 3 && kx_reader_ncols(r) == 2, "tsv rows/cols"); // no header flag: header line is row 1
        kx_close_reader(r);
    }

    // ---- JSONL ----
    join(p, sizeof(p), dir, "data.jsonl");
    r = kx_open_jsonl(p, 0);
    CHECK(r != NULL, "jsonl open");
    if (r) {
        int n = 0;
        while (kx_read_next(r) == 1) {
            n++;
            if (n == 1) {
                CHECK(kx_record_i64(r, 0) == 1, "jsonl id");
                CHECK(strcmp(kx_record_str(r, 1), "alice") == 0, "jsonl name");
                CHECK(approx(kx_record_f64(r, 2), 1.5, 1e-12), "jsonl score");
            }
        }
        CHECK(n == 3, "jsonl rows");
        kx_close_reader(r);
    }

    // ---- text ----
    join(p, sizeof(p), dir, "data.txt");
    r = kx_open_text(p);
    CHECK(r != NULL, "text open");
    if (r) {
        int n = 0;
        while (kx_read_next(r) == 1) {
            if (n == 0) CHECK(strcmp(kx_record_str(r, 0), "hello") == 0, "text row0");
            n++;
        }
        CHECK(n == 2, "text rows");
        kx_close_reader(r);
    }

    // ---- malformed CSV: error vs skip_bad counting ----
    join(p, sizeof(p), dir, "data_bad.csv");
    r = kx_open_csv(p, 0);
    CHECK(r != NULL, "bad csv open (header ok)");
    if (r) {
        CHECK(kx_read_next(r) == -1, "bad csv errors without skip");
        CHECK(kx_data_last_error()[0] != '\0', "bad csv error message");
        kx_close_reader(r);
    }
    r = kx_open_csv(p, 1);
    CHECK(r != NULL, "bad csv open skip");
    if (r) {
        int rc = kx_read_next(r);
        CHECK(rc == 0 && kx_reader_bad(r) == 1, "bad csv skipped+counted");
        kx_close_reader(r);
    }

    // ---- shuffle window: every row exactly once ----
    join(p, sizeof(p), dir, "data.csv");
    r = kx_open_csv(p, 0);
    CHECK(r != NULL, "shuffle base open");
    if (r) {
        KxReader* sh = kx_reader_shuffle_wrap(r, 2, 42);
        CHECK(sh != NULL, "shuffle wrap");
        int seen[4] = {0, 0, 0, 0};
        int n = 0, rc;
        while (sh && (rc = kx_read_next(sh)) == 1) {
            int64_t id = kx_record_i64(sh, 0);
            if (id >= 1 && id <= 3) seen[id]++;
            n++;
        }
        CHECK(rc == 0 && n == 3 && seen[1] == 1 && seen[2] == 1 && seen[3] == 1, "shuffle emits each row once");
        if (sh) kx_close_reader(sh);
    }

    // ---- prefetch: order preserved, early close joins worker ----
    join(p, sizeof(p), dir, "data.csv");
    r = kx_open_csv(p, 0);
    CHECK(r != NULL, "prefetch base open");
    if (r) {
        KxReader* pf = kx_reader_prefetch_wrap(r, 2);
        CHECK(pf != NULL, "prefetch wrap");
        int64_t expect_id = 1; int n = 0, rc;
        while (pf && (rc = kx_read_next(pf)) == 1) {
            CHECK(kx_record_i64(pf, 0) == expect_id, "prefetch preserves order");
            expect_id++; n++;
        }
        CHECK(rc == 0 && n == 3, "prefetch drains fully");
        if (pf) kx_close_reader(pf);
    }
    r = kx_open_csv(p, 0);
    if (r) {
        KxReader* pf = kx_reader_prefetch_wrap(r, 1);
        CHECK(pf != NULL && kx_read_next(pf) == 1, "prefetch early row");
        if (pf) kx_close_reader(pf); // worker blocked on full queue must join cleanly
    }
    r = kx_open_csv(p, 0);
    if (r) {
        CHECK(kx_reader_prefetch(r, 0) == NULL, "prefetch bad capacity rejected");
        kx_close_reader(r); // base not consumed on failure
    }

    // ---- batch streaming + pad/mask/rows ----
    join(p, sizeof(p), dir, "data.csv");
    r = kx_open_csv(p, 0);
    CHECK(r != NULL, "batch open");
    FlintTensor* batch = NULL;
    if (r) {
        batch = (FlintTensor*)kx_read_batch(r, 3, 2);
        CHECK(batch && batch->ndim == 2 && batch->shape[0] == 2 && batch->shape[1] == 3, "batch shape");
        if (batch) {
            CHECK(approx(batch->data32[0], 1.0, 1e-6) && approx(batch->data32[2], 1.5, 1e-6) &&
                  approx(batch->data32[3], 2.0, 1e-6), "batch values");
            FlintTensor* rows = (FlintTensor*)kx_tensor_rows(batch, 1, 2);
            CHECK(rows && rows->shape[0] == 1 && approx(rows->data32[2], 2.5, 1e-6), "tensor_rows");
            if (rows) flt_destroy(rows);
            FlintTensor* clamped = (FlintTensor*)kx_tensor_rows(batch, 0, 99);
            CHECK(clamped && clamped->shape[0] == 2 && approx(clamped->data32[5], 2.5, 1e-6), "rows clamp end");
            if (clamped) flt_destroy(clamped);
        }
        kx_close_reader(r);
    }
    FlintTensor* ids = (FlintTensor*)flt_create_1d(2);
    if (ids) {
        flt_set(ids, 0, 5); flt_set(ids, 1, 7);
        FlintTensor* pad = (FlintTensor*)kx_pad_ids(ids, 4, 0);
        CHECK(pad && pad->size == 4 && pad->data[0] == 5 && pad->data[1] == 7 &&
              pad->data[2] == 0 && pad->data[3] == 0, "pad_ids");
        if (pad) flt_destroy(pad);
        FlintTensor* mask = (FlintTensor*)kx_attention_mask(ids, 4);
        CHECK(mask && mask->data32[0] == 1.0f && mask->data32[1] == 1.0f &&
              mask->data32[2] == 0.0f && mask->data32[3] == 0.0f, "attention_mask");
        if (mask) flt_destroy(mask);
        flt_destroy(ids);
    }
    if (batch) flt_destroy(batch);

    // ---- parquet (pyarrow-generated fixture; skipped when absent) ----
    join(p, sizeof(p), dir, "data.parquet");
    if (file_exists(p)) {
        r = kx_open_parquet(p, 0);
        CHECK(r != NULL, "parquet open");
        if (r) {
            const KxRecord* hdr = kx_reader_header(r);
            CHECK(hdr && hdr->ncols == 3 && strcmp(hdr->cols[0], "id") == 0, "parquet header");
            int64_t sum = 0; int n = 0;
            while (kx_read_next(r) == 1) { sum += kx_record_i64(r, 0); n++; }
            CHECK(n == 3 && sum == 6, "parquet rows");
            kx_close_reader(r);
        }
    } else {
        printf("skip parquet (fixture absent)\n");
    }

    // ---- native parquet variants: PLAIN+UNCOMPRESSED, PLAIN+SNAPPY,
    // typed columns, NULL def levels, unsupported codec, truncation ----
    const char* pq_variants[2] = {"data_plain.parquet", "data_snappy.parquet"};
    for (int vi = 0; vi < 2; vi++) {
        join(p, sizeof(p), dir, pq_variants[vi]);
        if (!file_exists(p)) { printf("skip %s (fixture absent)\n", pq_variants[vi]); continue; }
        r = kx_open_parquet(p, 0);
        CHECK(r != NULL, "parquet variant open");
        if (r) {
            int64_t sum = 0; int n = 0;
            while (kx_read_next(r) == 1) { sum += kx_record_i64(r, 0); n++; }
            CHECK(n == 3 && sum == 6, "parquet variant rows");
            kx_close_reader(r);
        }
    }
    join(p, sizeof(p), dir, "data_types.parquet");
    if (file_exists(p)) {
        r = kx_open_parquet(p, 0);
        CHECK(r != NULL, "parquet types open");
        if (r) {
            int n = 0;
            while (kx_read_next(r) == 1) {
                n++;
                if (n == 1) {
                    CHECK(strcmp(kx_record_str(r, 0), "true") == 0, "parquet bool true");
                    CHECK(kx_record_i64(r, 1) == 10, "parquet i32");
                    CHECK(kx_record_i64(r, 2) == 10000000000LL, "parquet i64");
                    CHECK(approx(kx_record_f64(r, 3), 2.5, 1e-12), "parquet f64");
                    CHECK(strcmp(kx_record_str(r, 4), "x") == 0, "parquet string");
                }
                if (n == 2) {
                    CHECK(strcmp(kx_record_str(r, 0), "false") == 0, "parquet bool false");
                    CHECK(kx_record_i64(r, 1) == -20, "parquet i32 negative");
                }
            }
            CHECK(n == 3, "parquet types rows");
            kx_close_reader(r);
        }
    } else printf("skip parquet types (fixture absent)\n");
    join(p, sizeof(p), dir, "data_nulls.parquet");
    if (file_exists(p)) {
        r = kx_open_parquet(p, 0);
        CHECK(r != NULL, "parquet nulls open");
        if (r) {
            int n = 0;
            while (kx_read_next(r) == 1) {
                n++;
                if (n == 2) CHECK(strcmp(kx_record_str(r, 1), "") == 0, "parquet NULL -> empty");
                if (n == 3) CHECK(approx(kx_record_f64(r, 1), 3.5, 1e-12), "parquet value after NULL");
            }
            CHECK(n == 3, "parquet nulls rows");
            kx_close_reader(r);
        }
    } else printf("skip parquet nulls (fixture absent)\n");
    join(p, sizeof(p), dir, "data_gzip.parquet");
    if (file_exists(p)) {
        r = kx_open_parquet(p, 0);
        CHECK(r == NULL, "parquet gzip codec rejected cleanly");
        if (!r) CHECK(strstr(kx_data_last_error(), "codec") != NULL, "parquet gzip error mentions codec");
    } else printf("skip parquet gzip (fixture absent)\n");
    join(p, sizeof(p), dir, "data_trunc.parquet");
    if (file_exists(p)) {
        CHECK(kx_open_parquet(p, 0) == NULL, "truncated parquet rejected");
    } else printf("skip parquet trunc (fixture absent)\n");

    // ---- images: PPM P6/P3, BMP ----
    join(p, sizeof(p), dir, "tiny.ppm");
    FlintTensor* img = (FlintTensor*)kx_load_image(p);
    CHECK(img != NULL, "ppm p6 load");
    if (img) {
        CHECK(img->ndim == 3 && img->shape[0] == 2 && img->shape[1] == 2 && img->shape[2] == 3, "ppm dims");
        CHECK(approx(img->data32[0], 255, 1e-6) && approx(img->data32[1], 0, 1e-6), "ppm px(0,0)=red");
        CHECK(approx(img->data32[3], 0, 1e-6) && approx(img->data32[4], 255, 1e-6), "ppm px(1,0)=green");
        CHECK(approx(img->data32[6], 0, 1e-6) && approx(img->data32[8], 255, 1e-6), "ppm px(0,1)=blue");
        // transforms
        FlintTensor* fl = (FlintTensor*)kx_flip_image_h(img);
        CHECK(fl && approx(fl->data32[0], 0, 1e-6) && approx(fl->data32[1], 255, 1e-6), "flip_h");
        if (fl) flt_destroy(fl);
        FlintTensor* cr = (FlintTensor*)kx_crop_image(img, 1, 1, 1, 1);
        CHECK(cr && approx(cr->data32[0], 10, 1e-6) && approx(cr->data32[2], 30, 1e-6), "crop");
        if (cr) flt_destroy(cr);
        FlintTensor* rs = (FlintTensor*)kx_resize_image(img, 1, 1);
        CHECK(rs && rs->shape[0] == 1 && approx(rs->data32[0], 255, 1e-6), "resize 1x1 = corner");
        if (rs) flt_destroy(rs);
        FlintTensor* nm = (FlintTensor*)kx_normalize_image(img, 0.0, 1.0);
        CHECK(nm && approx(nm->data32[0], 1.0, 1e-6), "normalize (v/255)");
        if (nm) flt_destroy(nm);
        CHECK(kx_crop_image(img, 1, 1, 5, 5) == NULL, "crop out-of-range rejected");
        CHECK(kx_resize_image(img, 0, 4) == NULL, "resize zero rejected");
        CHECK(kx_normalize_image(img, 0.0, 0.0) == NULL, "normalize std=0 rejected");
        // augmentation ops (Batch 8 follow-up)
        FlintTensor* fv = (FlintTensor*)kx_flip_image_v(img);
        CHECK(fv && approx(fv->data32[0], 0, 1e-6) && approx(fv->data32[2], 255, 1e-6), "flip_v");
        if (fv) flt_destroy(fv);
        FlintTensor* rot = (FlintTensor*)kx_rotate_image_90(img, 1);
        CHECK(rot && rot->shape[0] == 2 && approx(rot->data32[2], 255, 1e-6) && approx(rot->data32[3], 255, 1e-6), "rotate90 cw");
        if (rot) flt_destroy(rot);
        FlintTensor* rot4 = (FlintTensor*)kx_rotate_image_90(img, -4);
        CHECK(rot4 && approx(rot4->data32[0], 255, 1e-6), "rotate90 k=-4 is identity");
        if (rot4) flt_destroy(rot4);
        FlintTensor* br = (FlintTensor*)kx_brightness_image(img, 10.0);
        CHECK(br && approx(br->data32[0], 265, 1e-6), "brightness +10");
        if (br) flt_destroy(br);
        FlintTensor* ct = (FlintTensor*)kx_contrast_image(img, 0.0);
        CHECK(ct && approx(ct->data32[0], 127.5, 1e-6), "contrast 0 -> 127.5");
        if (ct) flt_destroy(ct);
        FlintTensor* rc1 = (FlintTensor*)kx_random_crop_image(img, 7, 1, 1);
        CHECK(rc1 && rc1->shape[0] == 1 && rc1->shape[1] == 1, "random_crop dims");
        if (rc1) flt_destroy(rc1);
        FlintTensor* rf1 = (FlintTensor*)kx_random_flip_image_h(img, 1, 1.0);
        CHECK(rf1 && approx(rf1->data32[1], 255, 1e-6), "random_flip p=1 flips");
        if (rf1) flt_destroy(rf1);
        FlintTensor* rf0 = (FlintTensor*)kx_random_flip_image_h(img, 1, 0.0);
        CHECK(rf0 && approx(rf0->data32[0], 255, 1e-6), "random_flip p=0 keeps");
        if (rf0) flt_destroy(rf0);
        CHECK(kx_brightness_image(img, INFINITY) == NULL, "brightness inf rejected");
        CHECK(kx_contrast_image(img, -1.0) == NULL, "contrast negative rejected");
        CHECK(kx_random_flip_image_h(img, 1, 1.5) == NULL, "random_flip bad prob rejected");
        CHECK(kx_random_crop_image(img, 1, 9, 1) == NULL, "random_crop oversize rejected");
        flt_destroy(img);
    }
    join(p, sizeof(p), dir, "tiny_p3.ppm");
    img = (FlintTensor*)kx_load_image(p);
    CHECK(img && approx(img->data32[0], 255, 1e-6) && approx(img->data32[11], 30, 1e-6), "ppm p3 load");
    if (img) flt_destroy(img);
    join(p, sizeof(p), dir, "tiny.bmp");
    img = (FlintTensor*)kx_load_image(p);
    CHECK(img != NULL, "bmp load");
    if (img) {
        CHECK(img->shape[0] == 2 && img->shape[1] == 2, "bmp dims");
        CHECK(approx(img->data32[0], 255, 1e-6) && approx(img->data32[2], 0, 1e-6), "bmp top-left red (bottom-up)");
        CHECK(approx(img->data32[6], 0, 1e-6) && approx(img->data32[8], 255, 1e-6), "bmp bottom-left blue");
        flt_destroy(img);
    }

    // ---- PNG exact / JPEG dims via ffmpeg (skipped when absent) ----
    join(p, sizeof(p), dir, "tiny.png");
    if (file_exists(p)) {
        img = (FlintTensor*)kx_load_image(p);
        CHECK(img && img->shape[0] == 2 && approx(img->data32[0], 255, 1e-6), "png load");
        if (img) flt_destroy(img);
    } else printf("skip png (fixture absent)\n");
    join(p, sizeof(p), dir, "tiny.jpg");
    if (file_exists(p)) {
        img = (FlintTensor*)kx_load_image(p);
        CHECK(img && img->shape[0] == 2 && img->shape[1] == 2, "jpeg load dims");
        if (img) flt_destroy(img);
    } else printf("skip jpeg (fixture absent)\n");

    // garbage image (a CSV) must fail cleanly, not crash
    join(p, sizeof(p), dir, "data.csv");
    CHECK(kx_load_image(p) == NULL, "garbage image rejected");
    join(p, sizeof(p), dir, "tiny_trunc.ppm");
    CHECK(kx_load_image(p) == NULL, "truncated ppm rejected");
    join(p, sizeof(p), dir, "tone_trunc.wav");
    { int64_t tn = 0, tr = 0; CHECK(kx_load_wav(p, &tn, &tr) == NULL, "truncated wav rejected"); }
    CHECK(kx_load_image(NULL) == NULL, "null image path rejected");
    CHECK(kx_open_csv("", 0) == NULL, "empty csv path rejected");
    CHECK(kx_read_batch(NULL, 3, 2) == NULL, "null batch rejected");
    CHECK(kx_crop_image(NULL, 0, 0, 1, 1) == NULL, "null crop rejected");

    // ---- WAV: exact values, stereo mix, tensor form ----
    join(p, sizeof(p), dir, "tone.wav");
    int64_t n = 0, rate = 0;
    float* samples = kx_load_wav(p, &n, &rate);
    CHECK(samples != NULL && n == 8 && rate == 8000, "wav header");
    if (samples) {
        CHECK(approx(samples[1], 0.5, 1e-6) && approx(samples[2], -0.5, 1e-6) &&
              approx(samples[4], -1.0, 1e-6), "wav values");
        free(samples);
    }
    join(p, sizeof(p), dir, "tone_stereo.wav");
    samples = kx_load_wav(p, &n, &rate);
    CHECK(samples && n == 2 && approx(samples[0], 0.0, 1e-6) &&
          approx(samples[1], 32767.0 / 65536.0, 1e-6), "wav stereo mix to mono");
    if (samples) free(samples);

    join(p, sizeof(p), dir, "tone.wav");
    FlintTensor* wav = (FlintTensor*)kx_load_wav_tensor(p);
    CHECK(wav && wav->ndim == 1 && wav->size == 8, "wav tensor");
    if (wav) {
        FlintTensor* rs = (FlintTensor*)kx_resample_audio(wav, 8000, 16000);
        CHECK(rs && rs->size == 15 && approx(rs->data32[0], 0.0, 1e-6) &&
              approx(rs->data32[14], 0.0, 1e-6) && approx(rs->data32[7], 0.0, 1e-3), "resample 8k->16k");
        if (rs) flt_destroy(rs);
        CHECK(kx_resample_audio(wav, 0, 16000) == NULL, "resample bad rate rejected");
        FlintTensor* gn = (FlintTensor*)kx_gain_audio(wav, 6.020599913);
        CHECK(gn && approx(gn->data32[1], 1.0, 1e-5), "gain +6.02dB doubles");
        if (gn) flt_destroy(gn);
        CHECK(kx_gain_audio(wav, 100.0) == NULL, "gain out-of-range rejected");
        FlintTensor* mel = (FlintTensor*)kx_mel_spectrogram(wav, 8000, 16, 8, 4);
        CHECK(mel && mel->shape[0] == 1 && mel->shape[1] == 4, "mel dims (short input, 1 frame)");
        if (mel) {
            int finite = 1;
            for (int64_t i = 0; i < mel->size; i++) if (!isfinite(mel->data32[i])) finite = 0;
            CHECK(finite, "mel finite");
            flt_destroy(mel);
        }
        CHECK(kx_mel_spectrogram(wav, 8000, 100, 8, 4) == NULL, "mel non-pow2 fft rejected");
        flt_destroy(wav);
    }

    // ---- mel: silence floor + sine band structure ----
    FlintTensor* sil = (FlintTensor*)flt_create_f32_1d(512);
    FlintTensor* sine = (FlintTensor*)flt_create_f32_1d(1600);
    if (sil && sine) {
        for (int64_t i = 0; i < 1600; i++)
            flt_set(sine, i, 0.5 * sin(2.0 * 3.141592653589793 * 440.0 * (double)i / 8000.0));
        FlintTensor* m1 = (FlintTensor*)kx_mel_spectrogram(sil, 8000, 256, 128, 8);
        CHECK(m1 && m1->shape[0] == 3 && m1->shape[1] == 8 &&
              approx(m1->data32[0], log(1e-10), 1e-3), "mel silence = log(1e-10) floor");
        if (m1) flt_destroy(m1);
        FlintTensor* m2 = (FlintTensor*)kx_mel_spectrogram(sine, 8000, 256, 128, 8);
        CHECK(m2 && m2->shape[0] == 11 && m2->shape[1] == 8, "mel sine dims");
        if (m2) {
            double best = -1e300, worst = 1e300;
            for (int64_t i = 0; i < m2->size; i++) {
                if (m2->data32[i] > best) best = m2->data32[i];
                if (m2->data32[i] < worst) worst = m2->data32[i];
            }
            CHECK(best > worst + 1.0, "mel sine has band structure");
            flt_destroy(m2);
        }
    }
    if (sil) flt_destroy(sil);
    if (sine) flt_destroy(sine);

    // ---- BPE trainer: determinism + export shape ----
    join(p, sizeof(p), dir, "bpe_corpus.txt");
    if (file_exists(p)) {
        const char* sp[1] = {"<|endoftext|>"};
        KxBpeTrainStats st;
        memset(&st, 0, sizeof(st));
        int ok = kx_bpe_train(p, "/tmp/kx_bpe_vocab.json", "/tmp/kx_bpe_merges.txt",
                              "/tmp/kx_bpe_tokenizer.json", 64, 2, 0, sp, 1, &st);
        CHECK(ok == 1, "bpe train succeeds");
        CHECK(st.merges_done > 0, "bpe merges happened");
        CHECK(st.vocab_size == 1 + 256 + st.merges_done, "bpe vocab size invariant");
        size_t vn = 0, mn = 0;
        char* voc = read_whole("/tmp/kx_bpe_vocab.json", &vn);
        char* mer = read_whole("/tmp/kx_bpe_merges.txt", &mn);
        CHECK(voc && strstr(voc, "<|endoftext|>") != NULL, "bpe vocab has special");
        CHECK(voc && strstr(voc, "\xc4\xa0hello") != NULL, "bpe vocab has merged space-hello token");
        CHECK(mer && strncmp(mer, "#version: 0.2\n", 14) == 0, "bpe merges header");
        int64_t lines = 0;
        if (mer) for (size_t i = 0; i < mn; i++) if (mer[i] == '\n') lines++;
        CHECK(lines == st.merges_done + 1, "bpe merges line count");
        // second run must be byte-identical
        KxBpeTrainStats st2;
        memset(&st2, 0, sizeof(st2));
        int ok2 = kx_bpe_train(p, "/tmp/kx_bpe_vocab2.json", "/tmp/kx_bpe_merges2.txt",
                               NULL, 64, 2, 0, sp, 1, &st2);
        size_t vn2 = 0, mn2 = 0;
        char* voc2 = read_whole("/tmp/kx_bpe_vocab2.json", &vn2);
        char* mer2 = read_whole("/tmp/kx_bpe_merges2.txt", &mn2);
        CHECK(ok2 == 1 && st2.merges_done == st.merges_done, "bpe retrain same merge count");
        CHECK(voc && voc2 && vn == vn2 && memcmp(voc, voc2, vn) == 0, "bpe vocab deterministic");
        CHECK(mer && mer2 && mn == mn2 && memcmp(mer, mer2, mn) == 0, "bpe merges deterministic");
        free(voc); free(mer); free(voc2); free(mer2);
    } else printf("skip bpe (fixture absent)\n");
    join(p, sizeof(p), dir, "bpe_empty.txt");
    if (file_exists(p)) {
        const char* sp[1] = {"<|endoftext|>"};
        KxBpeTrainStats st;
        memset(&st, 0, sizeof(st));
        int ok = kx_bpe_train(p, "/tmp/kx_bpe_ev.json", "/tmp/kx_bpe_em.txt", NULL, 16, 1, 0, sp, 1, &st);
        CHECK(ok == 1 && st.merges_done == 0 && st.vocab_size == 257, "bpe empty corpus -> byte vocab only");
    }
    {
        const char* sp[1] = {"<|endoftext|>"};
        CHECK(kx_bpe_train("/nonexistent/corpus.txt", "/tmp/kx_bpe_x.json", "/tmp/kx_bpe_x.txt",
                           NULL, 16, 1, 0, sp, 1, NULL) == 0, "bpe missing corpus rejected");
        CHECK(strstr(kx_data_last_error(), "bpe:") != NULL, "bpe error message set");
        CHECK(kx_bpe_train_default(NULL, "/tmp/kx_bpe_x.json", "/tmp/kx_bpe_x.txt", 16, 1) == 0,
              "bpe default wrapper rejects null corpus");
    }

    // ---- diffusion schedulers: exact DDIM/DDPM step values ----
    {
        KxScheduler* dd = kx_scheduler_create(KX_SCHED_DDIM, 1000, 0.0001, 0.02,
                                              KX_BETA_LINEAR, 2, 0.0, KX_PRED_EPSILON, 123);
        CHECK(dd != NULL, "ddim create");
        if (dd) {
            CHECK(kx_scheduler_num_steps(dd) == 2, "ddim steps");
            CHECK(kx_scheduler_timestep(dd, 0) == 999 && kx_scheduler_timestep(dd, 1) == 0, "ddim timesteps");
            CHECK(kx_scheduler_timestep(dd, 2) == -1, "ddim timestep oor");
            FlintTensor* xx = (FlintTensor*)flt_create_f32_1d(2);
            FlintTensor* mm = (FlintTensor*)flt_create_f32_1d(2);
            flt_set(xx, 0, 1.0); flt_set(xx, 1, 2.0);
            flt_set(mm, 0, 0.5); flt_set(mm, 1, -0.5);
            FlintTensor* o0 = (FlintTensor*)kx_scheduler_step(dd, 0, mm, xx, NULL);
            CHECK(o0 && approx(o0->data32[0], 1.0017938632, 1e-5) &&
                  approx(o0->data32[1], 1.9981166693, 1e-5), "ddim step0 exact");
            FlintTensor* o1 = (FlintTensor*)kx_scheduler_step(dd, 1, mm, xx, NULL);
            CHECK(o1 && approx(o1->data32[0], 50.0025000625, 1e-3) &&
                  approx(o1->data32[1], 249.9974999375, 1e-3), "ddim final step = x0 exact");
            CHECK(kx_scheduler_step(dd, 2, mm, xx, NULL) == NULL, "ddim step oor rejected");
            if (o0) flt_destroy(o0);
            if (o1) flt_destroy(o1);
            flt_destroy(xx); flt_destroy(mm);
            kx_scheduler_free(dd);
        }
        KxScheduler* dd4 = kx_scheduler_create(KX_SCHED_DDIM, 1000, 0.0001, 0.02,
                                               KX_BETA_LINEAR, 4, 0.0, KX_PRED_EPSILON, 1);
        CHECK(dd4 && kx_scheduler_timestep(dd4, 0) == 999 && kx_scheduler_timestep(dd4, 1) == 666 &&
              kx_scheduler_timestep(dd4, 2) == 333 && kx_scheduler_timestep(dd4, 3) == 0, "ddim 4-step schedule");
        if (dd4) kx_scheduler_free(dd4);
        CHECK(kx_scheduler_create(KX_SCHED_DDPM, 1000, 0.0001, 0.02, KX_BETA_LINEAR, 10, 0.0, 0, 1) == NULL,
              "ddpm subsampled steps rejected");
        KxScheduler* dp = kx_scheduler_create(KX_SCHED_DDPM, 4, 0.1, 0.4,
                                              KX_BETA_LINEAR, 4, 0.0, KX_PRED_SAMPLE, 7);
        CHECK(dp != NULL, "ddpm create");
        if (dp) {
            FlintTensor* xx = (FlintTensor*)flt_create_f32_1d(1);
            FlintTensor* mm = (FlintTensor*)flt_create_f32_1d(1);
            FlintTensor* nz = (FlintTensor*)flt_create_f32_1d(1);
            flt_set(xx, 0, 1.0); flt_set(mm, 0, 0.3); flt_set(nz, 0, 0.25);
            FlintTensor* oo = (FlintTensor*)kx_scheduler_step(dp, 0, mm, xx, nz);
            CHECK(oo && approx(oo->data32[0], 0.8061900276, 1e-6), "ddpm ancestral step exact");
            if (oo) flt_destroy(oo);
            FlintTensor* bad = (FlintTensor*)flt_create_f32_1d(3);
            CHECK(kx_scheduler_step(dp, 0, mm, bad, nz) == NULL, "scheduler shape mismatch rejected");
            if (bad) flt_destroy(bad);
            flt_destroy(xx); flt_destroy(mm); flt_destroy(nz);
            kx_scheduler_free(dp);
        }
        CHECK(isnan(kx_scheduler_alpha_cumprod(NULL, 0)), "alpha_cumprod null -> NaN");
    }

    // ---- Batch 9: resource bounds (huge line/field) + hash pinning ----
    {
        const char* huge_path = "/tmp/kx_huge.csv";
        FILE* hf = fopen(huge_path, "wb");
        CHECK(hf != NULL, "huge fixture writable");
        if (hf) {
            fputs("id,name\n", hf);
            for (int i = 0; i < (17 << 20); i++) fputc('x', hf);
            fputs(",2\n3,ok\n", hf);
            fclose(hf);
            KxReader* hr = kx_open_csv(huge_path, 0);
            CHECK(hr != NULL, "huge csv opens (header only)");
            if (hr) {
                CHECK(kx_read_next(hr) == -1, "oversized CSV field rejected");
                kx_close_reader(hr);
            }
            hr = kx_open_csv(huge_path, 1);
            CHECK(hr != NULL, "huge csv skip opens");
            if (hr) {
                int rc = kx_read_next(hr);
                // after discarding the oversized line, the next
                // well-formed record may surface or clean EOF both
                // count as bounded behavior (no hang/OOM); the bad
                // record must have been counted.
                CHECK(rc >= 0 && kx_reader_bad(hr) >= 1, "oversized CSV field skipped+counted");
                kx_close_reader(hr);
            }
            unlink(huge_path);
        }
        const char* huge_path2 = "/tmp/kx_huge.jsonl";
        hf = fopen(huge_path2, "wb");
        CHECK(hf != NULL, "huge jsonl writable");
        if (hf) {
            fputs("{\"a\":1}\n", hf);
            fputc('"', hf);
            for (int i = 0; i < (17 << 20); i++) fputc('y', hf);
            fputs("\"\n{\"a\":2}\n", hf);
            fclose(hf);
            KxReader* hr = kx_open_jsonl(huge_path2, 0);
            CHECK(hr != NULL, "huge jsonl opens");
            if (hr) {
                CHECK(kx_read_next(hr) == 1 && kx_record_i64(hr, 0) == 1, "jsonl first row ok");
                CHECK(kx_read_next(hr) == -1, "oversized JSONL line rejected");
                kx_close_reader(hr);
            }
            unlink(huge_path2);
        }
    }
    {
        join(p, sizeof(p), dir, "data.csv");
        char ep[1024];
        join(ep, sizeof(ep), dir, "expected_sha256.txt");
        int64_t en = 0;
        double* dummy = NULL;
        (void)dummy;
        char* expected = read_whole(ep, &en);
        CHECK(expected != NULL, "expected sha256 fixture");
        if (expected) {
            // strip trailing newline
            while (en > 0 && (expected[en - 1] == '\n' || expected[en - 1] == '\r')) expected[--en] = '\0';
            char* hex = kx_sha256_file_hex(p);
            CHECK(hex && strcmp(hex, expected) == 0, "sha256_file_hex matches hashlib");
            CHECK(kx_verify_sha256_file(p, expected) == 1, "verify_sha256_file accepts pin");
            char bad[65];
            memcpy(bad, expected, 65);
            bad[0] = (bad[0] == '0') ? '1' : '0';
            CHECK(kx_verify_sha256_file(p, bad) == 0, "verify_sha256_file rejects wrong pin");
            CHECK(kx_verify_sha256_file(p, "xyz") == 0, "verify rejects malformed pin");
            CHECK(kx_sha256_file_hex("/nonexistent/file.bin") == NULL, "sha256 missing file -> NULL");
            free(hex);
            free(expected);
        }
    }

    // ---- model ecosystem: ViT / Whisper / UNet vs numpy oracles ----
    join(p, sizeof(p), dir, "tiny_vit");
    {
        KxVitModel* vit = kx_vit_load(p);
        CHECK(vit != NULL, "vit load");
        char ip[1024];
        join(ip, sizeof(ip), dir, "vit_image.bin");
        int64_t in = 0;
        float* idata = read_f32_bin(ip, &in);
        CHECK(idata && in == 48, "vit image fixture");
        FlintTensor* img = NULL;
        if (idata) { int64_t sh[3] = {4, 4, 3}; img = tensor_from_f32(idata, 3, sh); }
        if (vit && img) {
            FlintTensor* logits = (FlintTensor*)kx_vit_classify(vit, img);
            char ep[1024];
            join(ep, sizeof(ep), dir, "expected_vit_logits.txt");
            int64_t en = 0;
            double* expv = read_expected(ep, &en);
            CHECK(logits && logits->ndim == 1 && logits->size == 3 && expv && en == 3, "vit logits shape");
            if (logits && expv && en == 3) {
                int okv = 1;
                for (int64_t i = 0; i < 3; i++) if (!approx(logits->data32[i], expv[i], 1e-3)) okv = 0;
                CHECK(okv, "vit logits match oracle");
            }
            if (logits) flt_destroy(logits);
            FlintTensor* emb = (FlintTensor*)kx_vit_cls_embedding(vit, img);
            CHECK(emb && emb->size == 8 && isfinite(emb->data32[0]), "vit cls embedding");
            if (emb) flt_destroy(emb);
            int64_t bsh[3] = {4, 4, 1};
            float* zeros = (float*)calloc(16, sizeof(float));
            FlintTensor* badimg = tensor_from_f32(zeros, 3, bsh);
            CHECK(kx_vit_classify(vit, badimg) == NULL, "vit bad channels rejected");
            if (badimg) flt_destroy(badimg);
            free(zeros);
            free(expv);
        }
        if (img) flt_destroy(img);
        free(idata);
        if (vit) kx_vit_free(vit);
    }
    join(p, sizeof(p), dir, "tiny_whisper");
    {
        KxWhisperModel* wh = kx_whisper_load(p);
        CHECK(wh != NULL, "whisper load");
        char ip[1024];
        join(ip, sizeof(ip), dir, "whisper_mel.bin");
        int64_t in = 0;
        float* mdata = read_f32_bin(ip, &in);
        CHECK(mdata && in == 40, "whisper mel fixture");
        FlintTensor* mel = NULL;
        if (mdata) { int64_t sh[2] = {4, 10}; mel = tensor_from_f32(mdata, 2, sh); }
        if (wh && mel) {
            FlintTensor* enc = (FlintTensor*)kx_whisper_encode(wh, mel);
            char ep[1024];
            join(ep, sizeof(ep), dir, "expected_whisper_enc.txt");
            int64_t en = 0;
            double* expv = read_expected(ep, &en);
            CHECK(enc && enc->ndim == 2 && enc->shape[0] == 5 && enc->shape[1] == 8, "whisper encode dims");
            if (enc && expv && en == 40) {
                CHECK(approx(enc->data32[0], expv[0], 1e-3) && approx(enc->data32[12], expv[12], 1e-3) &&
                      approx(enc->data32[39], expv[39], 1e-3), "whisper encode values match oracle");
            }
            if (enc) flt_destroy(enc);
            FlintTensor* ids = (FlintTensor*)kx_whisper_generate_ids(wh, mel, 4);
            char ip2[1024];
            join(ip2, sizeof(ip2), dir, "expected_whisper_ids.txt");
            int64_t xn = 0;
            double* expids = read_expected(ip2, &xn);
            CHECK(ids && expids && ids->size == xn, "whisper generate count");
            if (ids && expids && ids->size == xn) {
                int okv = 1;
                for (int64_t i = 0; i < xn; i++) if (!approx(ids->data32[i], expids[i], 1e-6)) okv = 0;
                CHECK(okv, "whisper greedy ids match oracle");
            }
            if (ids) flt_destroy(ids);
            free(expids);
            CHECK(kx_whisper_transcribe(wh, mel, 4) == NULL, "whisper transcribe without tokenizer.json rejected");
            int64_t bsh[2] = {3, 10};
            float* zeros = (float*)calloc(30, sizeof(float));
            FlintTensor* badmel = tensor_from_f32(zeros, 2, bsh);
            CHECK(kx_whisper_encode(wh, badmel) == NULL, "whisper bad mel bins rejected");
            if (badmel) flt_destroy(badmel);
            free(zeros);
            free(expv);
        }
        if (mel) flt_destroy(mel);
        free(mdata);
        if (wh) kx_whisper_free(wh);
    }
    join(p, sizeof(p), dir, "tiny_unet");
    {
        KxUnetModel* un = kx_unet_load(p);
        CHECK(un != NULL, "unet load");
        char lp[1024], cp2[1024];
        join(lp, sizeof(lp), dir, "unet_latent.bin");
        join(cp2, sizeof(cp2), dir, "unet_ctx.bin");
        int64_t ln2 = 0, cn2 = 0;
        float* ldata = read_f32_bin(lp, &ln2);
        float* cdata = read_f32_bin(cp2, &cn2);
        CHECK(ldata && ln2 == 32 && cdata && cn2 == 9, "unet fixtures");
        FlintTensor* lat = NULL;
        FlintTensor* ctx = NULL;
        if (ldata) { int64_t sh[3] = {2, 4, 4}; lat = tensor_from_f32(ldata, 3, sh); }
        if (cdata) { int64_t sh[2] = {3, 3}; ctx = tensor_from_f32(cdata, 2, sh); }
        if (un && lat && ctx) {
            FlintTensor* out = (FlintTensor*)kx_unet_forward(un, lat, 3, ctx);
            char ep[1024];
            join(ep, sizeof(ep), dir, "expected_unet.txt");
            int64_t en = 0;
            double* expv = read_expected(ep, &en);
            CHECK(out && out->ndim == 3 && out->shape[0] == 2 && out->shape[1] == 4 && out->shape[2] == 4,
                  "unet output dims");
            if (out && expv && en == 32) {
                double maxd = 0;
                for (int64_t i = 0; i < 32; i++) {
                    double d = out->data32[i] - expv[i]; if (d < 0) d = -d;
                    if (d > maxd) maxd = d;
                }
                CHECK(maxd <= 5e-3, "unet forward matches oracle");
                if (maxd > 5e-3) printf("unet maxdiff=%g\n", maxd);
            }
            if (out) flt_destroy(out);
            free(expv);
            CHECK(kx_unet_forward(un, lat, 3, NULL) == NULL, "unet missing context rejected");
            CHECK(kx_unet_forward(un, lat, -1, ctx) == NULL, "unet bad timestep rejected");
        }
        if (lat) flt_destroy(lat);
        if (ctx) flt_destroy(ctx);
        free(ldata);
        free(cdata);
        if (un) kx_unet_free(un);
    }

    // ---- video (ffmpeg-generated fixture; skipped when absent) ----
    join(p, sizeof(p), dir, "clip.mp4");
    if (file_exists(p)) {
        FlintTensor* vid = (FlintTensor*)kx_load_video_frames(p, 2, 3, 8, 6);
        CHECK(vid && vid->ndim == 4 && vid->shape[0] >= 1 && vid->shape[0] <= 3 &&
              vid->shape[1] == 6 && vid->shape[2] == 8 && vid->shape[3] == 3, "video frames dims");
        if (vid) {
            int finite = 1;
            for (int64_t i = 0; i < vid->size; i++) if (!isfinite(vid->data32[i])) finite = 0;
            CHECK(finite, "video values finite");
            flt_destroy(vid);
        }
        CHECK(kx_load_video_frames(p, 0, 3, 8, 6) == NULL, "video bad fps rejected");
    } else printf("skip video (fixture absent)\n");

    if (failures == 0) printf("data-check: ok\n");
    else printf("data-check: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
