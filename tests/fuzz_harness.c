// fuzz_harness.c - Batch 9 binary-parser fuzz driver.
// Drives every untrusted-input loader (CSV/JSONL/text/Parquet/JSON
// DOM/images/WAV/safetensors/GGUF/model/ONNX) with mutated bytes
// under ASan+UBSan. Two modes:
//   standalone: fuzz_harness <format> <file>   (exit 0 = survived)
//   libFuzzer:  -fsanitize=fuzzer,address build; first input byte
//               selects the format (mod 11), rest is the payload.
// All inputs are capped/core-bounded inside the loaders themselves;
// this driver additionally caps records drained per reader and
// input size so a hang is the only remaining failure class (the
// gate driver enforces per-case timeouts). Reaching this code with
// mutated data must never crash, abort (other than clean loader
// errors), or leak sanitizer findings.
#include "flint_data.h"
#include "flint_formats.h"
#include "flint_infer.h"
#include "flint_json.h"
#include <sys/stat.h>
#include "flint_models.h"
#include "flint_tensor.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char g_dir[256] = "";
static char g_mdir[300] = "";
static const char* kFiles[] = {
    "in.csv", "in.jsonl", "in.txt", "in.parquet", "in.bin",
    "model.safetensors", "model.gguf", "model.pt", "input.onnx", NULL
};

static void cleanup_tmp(void) {
    if (!g_dir[0]) return;
    char p[320];
    for (int i = 0; kFiles[i]; i++) {
        snprintf(p, sizeof(p), "%s/%s", g_dir, kFiles[i]);
        unlink(p);
        snprintf(p, sizeof(p), "%s/%s", g_mdir, kFiles[i]);
        unlink(p);
    }
    rmdir(g_mdir);
    rmdir(g_dir);
}

static int ensure_tmp(void) {
    if (g_dir[0]) return 1;
    char tmpl[] = "/tmp/kx_fuzz_XXXXXX";
    if (!mkdtemp(tmpl)) return 0;
    snprintf(g_dir, sizeof(g_dir), "%s", tmpl);
    snprintf(g_mdir, sizeof(g_mdir), "%s/m", g_dir);
    if (mkdir(g_mdir, 0700) != 0) return 0;
    atexit(cleanup_tmp);
    return 1;
}

static int write_file(const char* path, const uint8_t* data, size_t len) {
    FILE* f = fopen(path, "wb");
    if (!f) return 0;
    if (len && fwrite(data, 1, len, f) != len) { fclose(f); return 0; }
    return fclose(f) == 0;
}

static void drain_reader(KxReader* r) {
    if (!r) return;
    for (int i = 0; i < 512; i++) {
        int rc = kx_read_next(r);
        if (rc <= 0) break;
    }
    kx_close_reader(r);
}

static void try_load_model_dir(const char* dir, int kind) {
    if (kind == 0) {
        KxModel* m = kx_model_load(dir, "none", "auto");
        if (m) {
            void* lg = kx_model_logits(m, "A");
            if (lg) flt_destroy(lg);
            kx_model_free(m);
        }
    } else if (kind == 1) {
        KxVitModel* m = kx_vit_load(dir);
        if (m) kx_vit_free(m);
    } else if (kind == 2) {
        KxWhisperModel* m = kx_whisper_load(dir);
        if (m) kx_whisper_free(m);
    } else {
        KxUnetModel* m = kx_unet_load(dir);
        if (m) kx_unet_free(m);
    }
}

static void run_one(const char* fmt, const uint8_t* data, size_t len) {
    if (!ensure_tmp()) return;
    if (len > (1u << 20)) len = 1u << 20;
    char path[320];
    if (strcmp(fmt, "csv") == 0 || strcmp(fmt, "jsonl") == 0 ||
        strcmp(fmt, "text") == 0 || strcmp(fmt, "parquet") == 0) {
        snprintf(path, sizeof(path), "%s/in.dat", g_dir);
        if (!write_file(path, data, len)) return;
        KxReader* r = kx_reader_open(path, fmt, 0, 1);
        drain_reader(r);
    } else if (strcmp(fmt, "json") == 0) {
        char* copy = (char*)malloc(len + 1);
        if (!copy) return;
        if (len) memcpy(copy, data, len);
        copy[len] = '\0';
        JVal* dom = flint_json_parse_dom(copy, len);
        if (dom) json_free(dom);
        free(copy);
    } else if (strcmp(fmt, "image") == 0) {
        snprintf(path, sizeof(path), "%s/in.bin", g_dir);
        if (!write_file(path, data, len)) return;
        void* t = kx_load_image(path);
        if (t) flt_destroy(t);
    } else if (strcmp(fmt, "wav") == 0) {
        snprintf(path, sizeof(path), "%s/in.bin", g_dir);
        if (!write_file(path, data, len)) return;
        int64_t n = 0, rate = 0;
        float* s = kx_load_wav(path, &n, &rate);
        free(s);
    } else if (strcmp(fmt, "safetensors") == 0 || strcmp(fmt, "gguf") == 0 ||
               strcmp(fmt, "pytorch") == 0) {
        const char* name = strcmp(fmt, "gguf") == 0 ? "model.gguf"
                         : strcmp(fmt, "pytorch") == 0 ? "model.pt"
                         : "model.safetensors";
        snprintf(path, sizeof(path), "%s/%s", g_mdir, name);
        if (!write_file(path, data, len)) return;
        char errbuf[256];
        errbuf[0] = '\0';
        KxTensorSource* src = NULL;
        if (kx_source_open(g_mdir, &src, errbuf, sizeof(errbuf))) {
            int cnt = kx_source_count(src);
            for (int i = 0; i < cnt; i++) (void)kx_source_tensor(src, i);
            kx_source_close(src);
        }
    } else if (strcmp(fmt, "model") == 0) {
        snprintf(path, sizeof(path), "%s/model.safetensors", g_mdir);
        if (!write_file(path, data, len)) return;
        for (int k = 0; k < 4; k++) try_load_model_dir(g_mdir, k);
    } else if (strcmp(fmt, "onnx") == 0) {
        snprintf(path, sizeof(path), "%s/input.onnx", g_dir);
        if (!write_file(path, data, len)) return;
        KxOnnxModel* m = kx_onnx_load(path);
        if (m) kx_onnx_free(m);
    }
}

static const char* kFormats[] = {
    "csv", "jsonl", "text", "parquet", "json",
    "image", "wav", "safetensors", "gguf", "model", "onnx", "pytorch"
};
#define NFORMATS 12

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 1) return 0;
    run_one(kFormats[data[0] % NFORMATS], data + 1, size - 1);
    return 0;
}

#ifndef KX_FUZZ_NO_MAIN
int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: fuzz_harness <format> <file>\n");
        return 2;
    }
    FILE* f = fopen(argv[2], "rb");
    if (!f) return 2;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz < 0 || sz > (16 << 20)) { fclose(f); return 2; }
    fseek(f, 0, SEEK_SET);
    uint8_t* buf = (uint8_t*)malloc(sz > 0 ? (size_t)sz : 1);
    if (!buf) { fclose(f); return 2; }
    if (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        fclose(f);
        return 2;
    }
    fclose(f);
    run_one(argv[1], buf, (size_t)sz);
    free(buf);
    return 0;
}
#endif
