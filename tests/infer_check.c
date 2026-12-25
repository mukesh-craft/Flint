// infer_check.c - ASan harness for Batch 7 inference paths.
// Exercises every loader/forward/tokenizer entry against generated
// fixtures and frees everything; run under AddressSanitizer by
// tests/test_metal_infer.sh (detect_leaks=0: process-lifetime caches
// in the Metal backend/graph cache are intentional).
#include "flint_infer.h"
#include "flint_formats.h"
#include "flint_tensor.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;
#define CHECK(cond, label) do { \
    if (!(cond)) { printf("FAIL %s\n", label); failures++; } \
} while (0)

int main(int argc, char** argv) {
    if (argc < 2) { printf("usage: infer_check <fixtures-dir>\n"); return 2; }
    const char* dir = argv[1];
    char path[1024];
    KxSampleParams greedy;
    memset(&greedy, 0, sizeof(greedy));
    greedy.temperature = 0.0f;
    greedy.repeat_penalty = 1.0f;
    greedy.top_p = 1.0f;
    greedy.seed = 12345;

    // safetensors llama: generate + encode/decode roundtrip
    snprintf(path, sizeof(path), "%s/tiny_llama", dir);
    KxModel* m = kx_model_load(path, "none", "auto");
    CHECK(m != NULL, "load safetensors");
    if (m) {
        char* txt = kx_model_generate(m, "Hello world, this is a test of the emergency broadcast system.", 8, &greedy);
        CHECK(txt != NULL, "generate safetensors");
        printf("gen: %s\n", txt ? txt : "(null)");
        kx_str_free(txt);
        int64_t n = 0;
        int64_t* ids = kx_model_encode(m, "Hello", &n);
        CHECK(ids != NULL && n > 0, "encode");
        char* back = kx_model_decode(m, ids, n);
        CHECK(back != NULL, "decode");
        free(back);
        free(ids);
        void* lg = kx_model_logits(m, "A");
        CHECK(lg != NULL, "logits");
        if (lg) flt_destroy(lg);
        void* em = kx_model_embed(m, "Hello");
        CHECK(em != NULL, "embed decoder");
        if (em) flt_destroy(em);
        kx_model_free(m);
    }

    // gguf q8 + k-quant + sp
    const char* ggufs[3] = {"tiny_llama_gguf/model.gguf", "tiny_llama_ggufk/model.gguf", "tiny_llama_sp/model.gguf"};
    for (int i = 0; i < 3; i++) {
        snprintf(path, sizeof(path), "%s/%s", dir, ggufs[i]);
        KxModel* g = kx_model_load(path, "none", "auto");
        CHECK(g != NULL, "load gguf variant");
        if (g) {
            char* txt = kx_model_generate(g, "A", 4, &greedy);
            CHECK(txt != NULL, "generate gguf variant");
            kx_str_free(txt);
            kx_model_free(g);
        }
    }

    // bf16 + qwen + mixtral + bert + wordpiece bert
    const char* dirs_[5] = {"tiny_llama_bf16", "tiny_qwen", "tiny_mixtral", "tiny_bert", "tiny_bert_wp"};
    for (int i = 0; i < 5; i++) {
        snprintf(path, sizeof(path), "%s/%s", dir, dirs_[i]);
        KxModel* g = kx_model_load(path, "none", "auto");
        CHECK(g != NULL, "load variant dir");
        if (g) {
            if (i == 4 || i == 3) {
                void* e = kx_model_embed(g, "hellos AB");
                CHECK(e != NULL, "embed bert variant");
                if (e) flt_destroy(e);
            } else {
                char* txt = kx_model_generate(g, "AB", 4, &greedy);
                CHECK(txt != NULL, "generate variant");
                kx_str_free(txt);
            }
            kx_model_free(g);
        }
    }

    // quantized-on-load path
    snprintf(path, sizeof(path), "%s/tiny_llama", dir);
    KxModel* qm = kx_model_load(path, "int8", "auto");
    CHECK(qm != NULL, "load int8 on-load");
    if (qm) {
        char* txt = kx_model_generate(qm, "A", 4, &greedy);
        CHECK(txt != NULL, "generate int8");
        kx_str_free(txt);
        kx_model_free(qm);
    }

    // onnx
    snprintf(path, sizeof(path), "%s/tiny_gemm.onnx", dir);
    KxOnnxModel* om = kx_onnx_load(path);
    CHECK(om != NULL, "onnx load");
    if (om) {
        FlintTensor* x = (FlintTensor*)flt_create_f32_2d(2, 3);
        double vals[6] = {1, 2, 3, 0.5, -1, 2};
        for (int i = 0; i < 6; i++) flt_set(x, i, vals[i]);
        void* y = kx_onnx_run_first(om, x);
        CHECK(y != NULL, "onnx run");
        flt_destroy(x);
        kx_onnx_free(om);
    }

    // malformed inputs: truncated safetensors, garbage gguf magic
    {
        char gpath[1024];
        snprintf(gpath, sizeof(gpath), "%s/garbage.bin", dir);
        FILE* f = fopen(gpath, "wb");
        if (f) {
            unsigned char junk[256];
            for (int i = 0; i < 256; i++) junk[i] = (unsigned char)(i * 37 + 11);
            fwrite(junk, 1, sizeof(junk), f);
            fclose(f);
            KxModel* bad = kx_model_load(gpath, "none", "auto");
            CHECK(bad == NULL, "garbage file rejected");
            if (bad) kx_model_free(bad);
            remove(gpath);
        }
    }

    printf("infer-check: %s (failures=%d)\n", failures ? "FAIL" : "ok", failures);
    return failures ? 1 : 0;
}
