#ifndef FLINT_TENSOR_H
#define FLINT_TENSOR_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>

#ifdef __cplusplus
extern "C" {
#endif

// =========================================================================
// Tensor struct
// =========================================================================
typedef enum { DEVICE_CPU = 0, DEVICE_CUDA = 1, DEVICE_ROCM = 2,
               DEVICE_METAL = 3, DEVICE_AUTO = 4 } DeviceType;

// Element type. FLT_F64 is the default and keeps every existing program
// working unchanged; FLT_F32 halves memory and halves the bytes moved by
// matmul, which is what a real model wants.
//
// f32 tensors compute in double and narrow on store. That costs one convert
// per element but gives transcendentals (exp, tanh, sigmoid) double-precision
// accuracy in the last place it matters -- after the value is already final --
// and keeps a single implementation of every math function instead of two.
typedef enum { FLT_F64 = 0, FLT_F32 = 1 } FlintDType;

typedef struct {
    // Exactly one of these is non-NULL, selected by dtype. An op handed the
    // wrong one returns NULL with a diagnostic rather than reinterpreting
    // memory, so a dtype mix-up is a message, not a segfault.
    double* data;     // FLT_F64 storage (NULL for an f32 tensor)
    float*  data32;   // FLT_F32 storage (NULL for an f64 tensor)
    FlintDType dtype;
    int64_t* shape;   // shape dimensions
    int64_t ndim;     // number of dimensions
    int64_t size;     // total elements
    DeviceType device;
    // Gradient (for autograd)
    double* grad;     // gradient buffer (NULL if no gradient needed)
    int64_t grad_id;  // unique ID for gradient tracking (-1 if not tracked)
} FlintTensor;

// =========================================================================
// Operation types for autograd
// =========================================================================
typedef enum {
    AG_MATMUL, AG_ADD, AG_SUB, AG_MUL, AG_DIV,
    AG_NEG, AG_EXP, AG_LOG, AG_SQRT, AG_POW,
    AG_RELU, AG_SIGMOID, AG_TANH,
    AG_SUM, AG_MEAN,
    AG_RESHAPE, AG_TRANSPOSE,
    AG_EMPTY,  // marker (value preserved; new ops append after it)
    AG_GELU, AG_SILU, AG_SOFTMAX, AG_LAYERNORM, AG_RMSNORM,
    AG_CROSS_ENTROPY, AG_BCE, AG_EMBEDDING,
    AG_MSE, AG_MAE, AG_HUBER, AG_DROPOUT, AG_CONV2D, // Batch 10 (appended)
    AG_ATTENTION, AG_ROPE, // Batch 11 (appended)
    AG_MAXPOOL2D, AG_AVGPOOL2D // Batch 12 (appended)
} AGOpType;

// =========================================================================
// Autograd node
// =========================================================================
typedef struct AGNode {
    AGOpType op;
    int n_inputs;
    int64_t* input_ids;    // grad_id of each input
    int64_t output_id;     // grad_id of output
    void* extra;           // op-specific extra data
    int extra_int;
    // Copies of the input tensors' DATA, captured when the op was recorded.
    // Backward needs them: d(ab)/da = grad * b, so without the operand values
    // the tape can only pass the gradient through, which is what it did -- and
    // why ag_mul returned the seed instead of the real derivative. `values` is
    // n_inputs tensors laid out contiguously (each with its own shape), so the
    // shapes are recorded alongside in value_ndims.
    double* values;
    int64_t* value_offsets; // NULL normally; per-operand offsets when checkpoint-dropped (-1 = dropped)
    uint8_t* dropped;       // per-operand dropped flags (checkpointing), NULL normally
    int64_t* value_ndims;
    int64_t* value_shapes; // n_inputs * value_ndims[i] entries
    struct AGNode* next;   // linked list
} AGNode;

// =========================================================================
// Tensor API
// =========================================================================
void*  flt_create(int64_t ndim, int64_t* shape);

// ---- f32 tensors -------------------------------------------------------
// Same API, half the memory and half the matmul bandwidth. Constructors
// mirror the f64 ones; every op below dispatches on the tensor's dtype, so a
// program mixes f32 and f64 freely and the binary ops promote to f64 when the
// two sides differ.
void*  flt_empty(int64_t ndim, int64_t* shape, int32_t is_f32);
void*  flt_create_f32_1d(int64_t n0);
void*  flt_create_f32_2d(int64_t n0, int64_t n1);
void*  flt_create_f32_3d(int64_t n0, int64_t n1, int64_t n2);
void*  flt_create_f32_4d(int64_t n0, int64_t n1, int64_t n2, int64_t n3);
void*  flt_zeros_like_f32(void* t);      // same shape and dtype, zeroed
void*  flt_clone_f32(void* t);           // same shape and dtype, copied
int64_t flt_is_f32(void* t);             // 1 for f32, 0 for f64
// Device preference (Batch 3): tensors default to DEVICE_AUTO (Metal when
// available and the matmul is large enough, else CPU). flt_to_metal pins a
// tensor to Metal (and returns it for chaining); flt_device reads the pref.
void*   flt_to_metal(void* t);
int64_t flt_device(void* t);
float*  flt_data_f32(void* t);           // backing buffer; NULL if the tensor is f64
int64_t flt_bytes(void* t);              // payload size, for comparing footprint

// Casts. Both allocate a new tensor.
void*  flt_to_f32(void* t);
void*  flt_to_f64(void* t);
// Rank-specific constructors. A Flint array is a vec handle, not an i64
// buffer, so a caller in Flint cannot supply the `int64_t*` that flt_create
// wants -- these take the dimensions directly.
void*  flt_create_1d(int64_t n0);
void*  flt_create_2d(int64_t n0, int64_t n1);
void*  flt_create_3d(int64_t n0, int64_t n1, int64_t n2);
void*  flt_create_4d(int64_t n0, int64_t n1, int64_t n2, int64_t n3);
void*  flt_create_5d(int64_t n0, int64_t n1, int64_t n2, int64_t n3, int64_t n4);
void   flt_set_all(void* t, const double* vals, int64_t n);
void   flt_destroy(void* t);
void*  flt_clone(void* t);
void*  flt_zeros_like(void* t);
int64_t flt_size(void* t);
int64_t flt_ndim(void* t);
int64_t flt_shape(void* t, int64_t dim);
double flt_get(void* t, int64_t idx);
// Backing buffer, row-major and flat regardless of ndim. Valid while the
// tensor lives. Layers write through this instead of looping flt_set.
double* flt_data(void* t);
void   flt_set(void* t, int64_t idx, double v);
void   flt_fill(void* t, double v);
void   flt_copy(void* dst, void* src);
void   flt_randn(void* t);
void   flt_rand(void* t);
void   flt_uniform(void* t, double lo, double hi);

// Math ops (returns new tensor)
void* flt_neg(void* a);
void* flt_exp(void* a);
void* flt_log(void* a);
void* flt_sqrt(void* a);
void* flt_pow(void* a, double e);
void* flt_relu(void* a);
void* flt_gelu(void* a);
void* flt_silu(void* a);
void  flt_srand(int64_t seed);
int64_t flt_rename(const char* old_path, const char* new_path);
void* flt_sigmoid(void* a);
void* flt_tanh(void* a);
void* flt_add_tt(void* a, void* b);
void* flt_sub_tt(void* a, void* b);
void* flt_mul_tt(void* a, void* b);
void* flt_div_tt(void* a, void* b);
void* flt_matmul(void* a, void* b);
double flt_sum(void* a);
double flt_mean(void* a);
void*  flt_reshape(void* a, int64_t ndim, int64_t* shape);
void*  flt_transpose(void* a, int64_t dim0, int64_t dim1);

// Deterministic matmul: always the portable reference loop, never BLAS.
// Same result as flt_matmul, so it is the oracle the test gate compares the
// live (possibly BLAS-accelerated) path against.
void* flt_matmul_blas(void* a, void* b);

// In-place ops
void flt_relu_inplace(void* a);
void flt_sigmoid_inplace(void* a);
void flt_tanh_inplace(void* a);

// =========================================================================
// Autograd API
// =========================================================================
void   ag_init(void);
void   ag_cleanup(void);
int64_t ag_track_tensor(void* tensor);
void   ag_record(int64_t op_type, int64_t output_id, int64_t* input_ids,
                  int n_inputs, void* extra, int extra_int);
void   ag_backward(int64_t output_id);
double* ag_get_grad(int64_t grad_id);
// The grad_id an ag_* op assigned to its output tensor. Needed because the op
// sets grad_id itself: re-tracking with ag_track_tensor allocates a second id
// and orphans the recorded node, so ag_backward would find nothing.
int64_t ag_grad_id(void* tensor);
// Read gradient element `idx` of the tensor tracked as `grad_id`. Provided
// because `double*` cannot be indexed from Flint -- `ptr[i]` is string
// indexing, so `g[0]` on a gradient buffer traps on the length check.
double ag_grad_at(int64_t grad_id, int64_t idx);
int64_t ag_grad_len(int64_t grad_id);
void   ag_zero_grad(int64_t grad_id);
void   ag_print_graph(void);

// ---- weight checkpoints (FLWT v1) ------------------------------------------
// Append-only, per-call serialization with a versioned header. Save a tensor
// per call (fresh writes the "FLWT" v1 header; append adds one record), then
// count the records and load each back by index with its exact shape and
// dtype. All little-endian, host byte order; rank 1-5 (f32 1-4). Paths come
// straight from the caller; the runtime performs no sandboxing there (same
// contract as every file-capable C runtime function).
// Batch 10: native model serialization on KXCF (named tensors +
// embedded config JSON, atomic tmp+rename via kx_write_native).
// Fixed 4 slots to match the Flint checkpoint convention; an empty
// name slot is skipped. Returns 1 on success, 0 on any validation or
// IO failure (nothing partial is left at the target path).
int64_t kx_save_native4(const char* path, const char* config_json,
                        const char* n1, void* t1, const char* n2, void* t2,
                        const char* n3, void* t3, const char* n4, void* t4);
int64_t flt_weights_save(const char* path, void* t, int64_t append);
void*   flt_weights_load(const char* path, int64_t index);
int64_t flt_weights_count(const char* path);

// High-level autograd ops (record + compute)
void* ag_matmul(void* a, void* b);
void* ag_add(void* a, void* b);
void* ag_mul(void* a, void* b);
void* ag_relu(void* a);
void* ag_sigmoid(void* a);
void* ag_tanh(void* a);
void* ag_log(void* a);
void* ag_exp(void* a);
void* ag_div(void* a, void* b);
void* ag_sqrt(void* a);
void* ag_pow(void* a, double e);
void* ag_transpose(void* a);
void* ag_reshape2d(void* a, int64_t n0, int64_t n1);
void* ag_gelu(void* a);
void* ag_silu(void* a);
void* ag_softmax(void* a);
void* ag_layernorm(void* x, void* gain, void* bias, double eps);
void* ag_rmsnorm(void* x, void* gain, double eps);
void* ag_cross_entropy(void* logits, void* target);
void* ag_bce(void* pred, void* target);
void* ag_mse(void* pred, void* target);
void* ag_mae(void* pred, void* target);
void* ag_huber(void* pred, void* target, double delta);
void* ag_dropout(void* a, double p);
// Batch 10: conv2d on the tape. in (N,IC,IH,IW), w (OC,IC,KH,KW),
// bias (OC) or NULL; stride>=1, padding>=0. Backward computes dIn
// (transposed conv), dW and dBias on CPU from the operand snapshots.
void* ag_conv2d(void* in, void* w, void* bias, int64_t stride, int64_t padding);
// Batch 11: multi-head attention on the tape over 2-D projections.
// q (Tq,Dq), k/v (Tk,Dk), head_dim divides both Dq and Dk; kv heads
// may be fewer (GQA repeat). Optional additive mask (Tq,Tk) or NULL.
// Output (Tq,Dq): per-head softmax(QK^T/sqrt(Dh) + mask) @ V. Backward
// computes dQ/dK/dV (mask is a constant operand, no gradient).
void* ag_attention(void* q, void* k, void* v, void* mask, int64_t head_dim);
// Rotary position embedding on a 2-D (T,D) tensor: interleaved pairs
// within each head_dim block rotated by cos/sin (T, head_dim/2).
void* ag_rope(void* x, void* cos_t, void* sin_t, int64_t head_dim);
// Batch 12: 2x2-style pooling on the tape (k,k window, stride; no
// padding, matching flt_maxpool2d/flt_avgpool2d). Backward routes
// gradient to the argmax (max) or uniformly (avg). Input (N,C,H,W).
void* ag_maxpool2d(void* x, int64_t k, int64_t stride);
void* ag_avgpool2d(void* x, int64_t k, int64_t stride);
void* ag_embedding(void* table, void* idx);
// Batch 6: shared forward dispatch over tape ops (inputs are tensors,
// extra is the op's recorded extra: exponent/eps/shape). Returns a new
// tensor or NULL for unsupported ops. Used by checkpoint restore and
// the graph compiler's constant folder.
void* ag_forward_node(int op, void** inputs, int64_t n_inputs, void* extra);
// Activation checkpointing: drop snapshots of segment-internal edges
// (all ancestors of output_id), recomputed in ag_backward before use.
// Returns 1 if dropped, 0 if unsupported (nothing dropped).
int ag_checkpoint_segment(int64_t output_id);
// Total live snapshot bytes across the tape (profiler / tests).
int64_t ag_snapshot_bytes(void);
// Broadcast elementwise into a preallocated output (graph executor).
// op: 0 add, 1 sub, 2 mul, 3 div. out shape must be the broadcast shape.
void flt_elem_bin_into(void* a, void* b, void* out, int64_t op);
// Batch 6 graph compiler accessors (registry/node lookup by grad_id).
void* ag_tensor_of(int64_t grad_id);
void* ag_find_node(int64_t output_id);
void* ag_log(void* a);
void* ag_neg(void* a);
void* ag_sub(void* a, void* b);
void* ag_sum(void* a);
void* ag_mean(void* a);
void  ag_seed_scalar(int64_t output_id, double v);

// =========================================================================
// Optimizer API
// =========================================================================
typedef struct {
    double lr;
    double beta1, beta2;
    double eps;
    double weight_decay; // AdamW decoupled decay; 0 for plain Adam
    int t;
    // Per-parameter state stored as parallel arrays indexed by grad_id
    double* m;       // first moment
    double* v;       // second moment
    int64_t* ids;    // parameter grad_ids
    int n_params;
    int capacity;
    int64_t total_elems; // sum of param sizes, for correct m/v sizing
} AdamState;

AdamState* adam_create(double lr);
AdamState* adamw_create(double lr, double weight_decay);
void adam_set_lr(AdamState* s, double lr);
double adam_get_lr(AdamState* s);
// Gradient clipping helpers (operate on the tensor's grad buffer):
// norm of the accumulated gradient, and in-place scaling by a factor.
double ag_grad_norm(void* tensor);
void ag_grad_scale(void* tensor, double scale);
void adam_add_param(AdamState* s, int64_t grad_id, int64_t size);
void adam_step(AdamState* s);
void adam_destroy(AdamState* s);
// Batch 10: optimizer-state checkpoints. Save moments + hyperparams +
// step counter to a versioned file ("KXAD"/"KXSG"); load into an
// optimizer that already has the same parameters added in the same
// order (validated: count and per-parameter sizes must match, else
// the load is rejected without mutating the optimizer). Returns 1/0.
int64_t adam_save_state(const char* path, AdamState* s);
int64_t adam_load_state(const char* path, AdamState* s);

// SGD
typedef struct {
    double lr;
    double momentum;
    int64_t* ids;
    double* velocities;
    int n_params;
    int capacity;
    int64_t total_elems; // sum of param sizes, for correct velocity sizing
} SGDState;

SGDState* sgd_create(double lr, double momentum);
void sgd_add_param(SGDState* s, int64_t grad_id, int64_t size);
void sgd_step(SGDState* s);
void sgd_destroy(SGDState* s);
int64_t sgd_save_state(const char* path, SGDState* s);
int64_t sgd_load_state(const char* path, SGDState* s);

// =========================================================================
// Loss functions
// =========================================================================
double mse_loss(void* pred, void* target);
void*  mse_loss_grad(void* pred, void* target);

#ifdef __cplusplus
}
#endif
#endif // FLINT_TENSOR_H
