// flint_formats.h - model weight formats for Keryx inference (Batch 7).
//
// One TensorSource abstraction over the spec section 7A formats, in
// priority order: Safetensors (primary, mmap zero-copy, sharded index
// supported), GGUF (quantized llama.cpp weights), native KXCF (our own
// checkpoint format). ONNX lives in flint_infer.c (graph import, not a
// weight source). Batch 10 adds a PyTorch .pt source: zip torch.save
// only (STORE/DEFLATE), parsed by a bounded pickle-subset VM that
// builds tensor values only - it never executes pickle callables
// (spec 10). Legacy non-zip .pt and TF SavedModel are clean errors.
//
// All parsers treat files as untrusted: every offset/length/count is
// bounds- and overflow-checked against the mapped file size before use;
// malformed input is a clean error code + message, never a crash.
#ifndef FLINT_FORMATS_H
#define FLINT_FORMATS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    KXDT_F32 = 0, KXDT_F16 = 1, KXDT_I8 = 2, KXDT_U8 = 3,
    KXDT_I32 = 4, KXDT_I64 = 5, KXDT_F64 = 6, KXDT_BF16 = 7,
    KXDT_Q8_0 = 20, KXDT_Q4_0 = 21, KXDT_Q4_1 = 22,
    KXDT_Q2_K = 23, KXDT_Q3_K = 24, KXDT_Q4_K = 25, KXDT_Q5_K = 26, KXDT_Q6_K = 27,
    KXDT_UNKNOWN = 99
};

typedef struct {
    char* name;            // owned by source
    int dtype;             // KXDT_*
    int64_t* shape;        // owned, PyTorch order (GGUF dims reversed)
    int64_t ndim;
    const void* data;      // borrowed: valid until source close (mmap)
    uint64_t nbytes;
} KxTensorInfo;

typedef struct KxTensorSource KxTensorSource;

// Open a file or directory. Directory resolution order:
// model.safetensors.index.json, model.safetensors, weights.kx,
// model.gguf, pytorch_model.bin / model.pt / model.pth / weights.pt,
// sole *.gguf in the directory. Files dispatch by magic/extension:
// GGUF, KXCF, safetensors, zip .pt/.pth/.bin.
// On failure returns 0 and writes a human-readable reason (no secrets in
// it beyond paths the caller supplied) into errbuf when provided.
int kx_source_open(const char* path, KxTensorSource** out, char* errbuf, size_t errcap);
void kx_source_close(KxTensorSource* src);
const char* kx_source_format(KxTensorSource* src); // "safetensors" | "gguf" | "kx" | "pytorch"
int kx_source_count(KxTensorSource* src);
const KxTensorInfo* kx_source_tensor(KxTensorSource* src, int idx);
int kx_source_find(KxTensorSource* src, const char* name); // -1 if absent
// Metadata (GGUF kv / safetensors __metadata__ / kx config): numeric or
// string value by key, with caller default. Borrowed string result.
int64_t kx_source_meta_i64(KxTensorSource* src, const char* key, int64_t dflt);
double kx_source_meta_f64(KxTensorSource* src, const char* key, double dflt);
const char* kx_source_meta_str(KxTensorSource* src, const char* key, const char* dflt);
// Array metadata (GGUF token arrays, JSON arrays): length and by-index
// access for tokenizer/config arrays. Borrowed strings; numeric default
// on missing/wrong type.
int64_t kx_source_meta_arr_len(KxTensorSource* src, const char* key);
const char* kx_source_meta_str_at(KxTensorSource* src, const char* key, int64_t idx);
double kx_source_meta_num_at(KxTensorSource* src, const char* key, int64_t idx, double dflt);

// CPU dequantizer for GGUF block types (fallback when Metal path is not
// used and loader-side conversion). n = element count; dst must hold n
// floats. Q8_0: fp16 scale + 32 int8. Q4_0: fp16 scale + 16 packed bytes
// (low nibble first, value-8). Q4_1: fp16 scale + fp16 min + 16 packed
// bytes (value-8)*scale+min. Returns 1 on success.
int kx_dequant_gguf(const void* src, int dtype, float* dst, int64_t n);

// Native KXCF writer (atomic via tmp+rename). tensors' data is copied.
typedef struct {
    const char* name;
    int dtype;
    const int64_t* shape;
    int64_t ndim;
    const void* data;
} KxWriteTensor;
// Named state_dict save/load over FlintValue registry arrays
// (Batch 12): names are string values, tensors are i64 ptr bits.
// Load is strict (every name present, equal shape) and returns the
// loaded count or -1; save returns 1/0. Dense dtypes only.
int64_t kx_save_state_dict(const char* path, const char* config_json,
                           void* names_arr, void* tensors_arr);
int64_t kx_load_state_dict(const char* path, void* names_arr, void* tensors_arr);
int kx_write_native(const char* path, const char* config_json,
                    const KxWriteTensor* tensors, int n_tensors,
                    char* errbuf, size_t errcap);

#ifdef __cplusplus
}
#endif
#endif // FLINT_FORMATS_H
