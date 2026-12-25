// flint_infer.h - Keryx inference engine (Batch 7, spec section 7).
//
// Loads pretrained weights (safetensors / GGUF / native KXCF via
// flint_formats), maps them onto supported architectures with a clear
// compatibility error for anything unsupported (weights alone are not a
// model: arch config + tokenizer + tensor mapping are all required),
// and runs them with resident packed weights, a block-pooled KV cache
// with a memory budget, prefill/decode separation and seeded sampling.
// Inference tensors are f32 FlintTensors; compute dispatches to Metal
// kernels (fused linear, GGUF-quantized GEMM, GEMV decode) with CPU
// fallbacks everywhere. No Python at runtime, no pickle execution.
#ifndef FLINT_INFER_H
#define FLINT_INFER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct KxModel KxModel;
typedef struct KxOnnxModel KxOnnxModel;

typedef struct {
    float temperature;      // <= 0: greedy
    int64_t top_k;          // 0 = disabled
    float top_p;            // >= 1: disabled
    float repeat_penalty;   // 1.0 = disabled
    int64_t repeat_last_n;  // window for repetition penalty
    uint64_t seed;          // 0 = fixed default seed (deterministic)
} KxSampleParams;

typedef void (*KxStreamCb)(const char* piece, int64_t token_id, void* user);

// Load a model directory or file. quant: "none" (source precision,
// GGUF stays packed), "int8" / "int4" (quantize f32/f16 weights on load
// per output channel). device is accepted for API compatibility
// ("auto"/"cpu"/"metal"); "cpu" forces CPU compute paths.
// Returns NULL on failure; reason in kx_last_error().
KxModel* kx_model_load(const char* path, const char* quant, const char* device);
// Budgeted load: like kx_model_load, but if the resident weight
// bytes exceed max_weight_bytes (>0; <=0 = unlimited) the model is
// freed and NULL is returned with kx_last_error() set. The check
// is post-load (weights are already counted in weight_bytes), so
// it bounds retained memory, not transient load allocation. KV
// cache is separately budgeted (FLINT_KX_KV_BUDGET_MB, default
// 512 MiB, clean failure on exceed - no eviction).
KxModel* kx_model_load_budget(const char* path, const char* quant, const char* device, int64_t max_weight_bytes);
void kx_model_free(KxModel* m);
const char* kx_last_error(void);

// Model inspection (borrowed strings, valid until model free/next call).
const char* kx_model_info(KxModel* m);
const char* kx_model_profile(KxModel* m);
int64_t kx_model_memory_bytes(KxModel* m);

// Generation. Returns owned decoded text (free with kx_str_free), or NULL
// on failure (reason in kx_last_error()). Streaming variant invokes cb
// per emitted token (piece is a one-token decoded fragment, valid only
// during the callback); returns 1 on success.
char* kx_model_generate(KxModel* m, const char* prompt, int64_t max_tokens,
                        const KxSampleParams* params);
int kx_model_generate_stream(KxModel* m, const char* prompt, int64_t max_tokens,
                             const KxSampleParams* params, KxStreamCb cb, void* user);
void kx_str_free(char* s);

// Next-token logits for a prompt (owned FlintTensor*, caller destroys
// with flt_destroy). Encoder models: pooled embedding instead comes from
// kx_model_embed. Both are inference entry points from spec section 7D.
void* kx_model_logits(KxModel* m, const char* prompt);
void* kx_model_embed(KxModel* m, const char* text);

// Blocking single-threaded HTTP server: POST /generate with JSON body
// {"prompt": "...", "max_tokens": N} -> {"text": "..."}. Returns 0 only
// on bind/listen failure (the loop itself runs until killed).
// Production notes (Batch 9): binds 127.0.0.1 by default
// (FLINT_KX_SERVE_BIND=0.0.0.0 opts into all interfaces); plain HTTP
// with NO authentication - do not expose beyond a trusted network;
// client errors are generic (internal error strings containing
// server paths are never reflected). Generation on one KxModel is
// single-threaded: concurrent kx_model_generate/kx_model_logits
// calls on the same model are NOT safe (no internal locking).
int kx_model_serve(KxModel* m, int64_t port);

// Tokenizer helpers (also used by tests): encode allocates int64 ids
// (free with free()); decode returns owned text (kx_str_free).
int64_t* kx_model_encode(KxModel* m, const char* text, int64_t* n_out);
char* kx_model_decode(KxModel* m, const int64_t* ids, int64_t n);
// Standalone decode using <dir>/tokenizer.json (for Whisper).
// Owned text (kx_str_free) or NULL with kx_last_error() set.
char* kx_tokenizer_decode_dir(const char* dir, const int64_t* ids, int64_t n);

// ---- ONNX import (supported-op subset, clear errors otherwise) ----------------
KxOnnxModel* kx_onnx_load(const char* path);
void kx_onnx_free(KxOnnxModel* m);
// Run with the graph's first input bound to tensor (borrowed during the
// call). Returns a model-owned output tensor (valid until next run/free).
void* kx_onnx_run_first(KxOnnxModel* m, void* input_tensor);

#ifdef __cplusplus
}
#endif
#endif // FLINT_INFER_H
