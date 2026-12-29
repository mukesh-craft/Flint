#include "flint_tensor.h"
#include "flint_blas.h"
#include "flint_metal.h" // Batch 3: Metal dispatch bridge (weak kx_* probe)
#include "flint_nn.h" // Batch 5: flt_softmax / flt_layer_norm / flt_rms_norm forwards
#include <float.h>

// runtime.c's panic path: cold and never returns. Declaring the attribute here
// keeps the compiler from assuming control continues after an OOM panic.
extern void flint_panic(const char* msg) __attribute__((cold, noreturn));
// Runtime RNG in [0,1), seeded by flt_srand programs: dropout masks draw
// from the same stream as flt_dropout, so seeded runs reproduce.
extern double flint_rand_f64(void);
extern void flint_srand(uint64_t seed); // runtime.c stream (see flt_srand)

// Batch 11 attention helpers (defined below; used by earlier autograd paths).
static int _attn_dims(int64_t qnd, const int64_t* qsh, int64_t knd, const int64_t* ksh,
                      int64_t vnd, const int64_t* vsh, int64_t hd,
                      int64_t* Tq, int64_t* Tk, int64_t* Dq, int64_t* Dk);
static void _attn_bwd_all(const double* qv, const double* kv, const double* vv,
                          const double* mv, int has_mask, const double* gout,
                          int64_t Tq, int64_t Tk, int64_t Dq, int64_t Dk, int64_t hd,
                          double* dq, double* dk, double* dv);

// =========================================================================
// Internal helpers
// =========================================================================
static int64_t* _shape_copy(int64_t ndim, int64_t* shape) {
    if (ndim <= 0) return NULL;
    int64_t* s = malloc((size_t)ndim * sizeof(int64_t));
    if (!s) flint_panic("out of memory");
    memcpy(s, shape, (size_t)ndim * sizeof(int64_t));
    return s;
}

static int64_t _calc_size(int64_t ndim, int64_t* shape) {
    int64_t n = 1;
    for (int64_t i = 0; i < ndim; i++) n *= shape[i];
    return n;
}

static FlintTensor* _as_tensor(void* t) { return (FlintTensor*)t; }

static int64_t* _broadcast_shape(int64_t ndim_a, int64_t* shape_a,
                                   int64_t ndim_b, int64_t* shape_b,
                                   int64_t* out_ndim) {
    int64_t max_ndim = ndim_a > ndim_b ? ndim_a : ndim_b;
    int64_t* bs = calloc((size_t)max_ndim, sizeof(int64_t));
    for (int64_t i = 0; i < max_ndim; i++) {
        int64_t sa = i < ndim_a ? shape_a[ndim_a - 1 - i] : 1;
        int64_t sb = i < ndim_b ? shape_b[ndim_b - 1 - i] : 1;
        if (sa != sb && sa != 1 && sb != 1) { free(bs); return NULL; }
        bs[max_ndim - 1 - i] = sa > sb ? sa : sb;
    }
    *out_ndim = max_ndim;
    return bs;
}

static int64_t _strided_idx(int64_t i, int64_t ndim, int64_t* shape, int64_t* strides) {
    int64_t idx = 0;
    for (int64_t d = ndim - 1; d >= 0; d--) {
        int64_t pos = i % shape[d];
        idx += pos * strides[d];
        i /= shape[d];
    }
    return idx;
}

// =========================================================================
// Tensor creation / destruction
// =========================================================================
// Rank-1 and rank-2 constructors.
//
// flt_create takes an `int64_t*`, but a Flint array is a vec handle (a
// pointer to an opaque object), not a bare i64 buffer -- so a Flint caller
// cannot build one, and every attempt to pass a literal shape either fails the
// type check or reinterprets the handle as a pointer. These take the
// dimensions directly, which is what every call site actually wants.
void* flt_create_1d(int64_t n0) {
    int64_t shape[1] = { n0 };
    return flt_create(1, shape);
}

void* flt_create_2d(int64_t n0, int64_t n1) {
    int64_t shape[2] = { n0, n1 };
    return flt_create(2, shape);
}

void* flt_create_3d(int64_t n0, int64_t n1, int64_t n2) {
    int64_t shape[3] = { n0, n1, n2 };
    return flt_create(3, shape);
}

// 4-D (N, C, H, W) is the layout convolutions and pooling work in, so it needs
// a constructor like the others -- a Flint caller cannot pass the int64_t*
// that flt_create takes.
void* flt_create_4d(int64_t n0, int64_t n1, int64_t n2, int64_t n3) {
    int64_t shape[4] = { n0, n1, n2, n3 };
    return flt_create(4, shape);
}

// 5-D (N, C, D, H, W) for 3-D convolutions and volumes.
void* flt_create_5d(int64_t n0, int64_t n1, int64_t n2, int64_t n3, int64_t n4) {
    int64_t shape[5] = { n0, n1, n2, n3, n4 };
    return flt_create(5, shape);
}

// Fill from a caller-supplied array, so a tensor can be seeded without N
// separate flt_set calls.
void flt_set_all(void* t, const double* vals, int64_t n) {
    FlintTensor* tt = _as_tensor(t);
    if (!tt) return;
    int64_t k = n < tt->size ? n : tt->size;
    for (int64_t i = 0; i < k; i++) tt->data[i] = vals[i];
    flint_metal_invalidate(tt);
}

// Allocate with no element type yet; callers fill in one of data/data32.
static FlintTensor* _alloc(int64_t ndim, int64_t* shape, int is_f32) {
    FlintTensor* t = calloc(1, sizeof(FlintTensor));
    if (!t) flint_panic("out of memory");
    t->ndim = ndim;
    t->shape = _shape_copy(ndim, shape);
    t->size = _calc_size(ndim, shape);
    t->dtype = is_f32 ? FLT_F32 : FLT_F64;
    if (is_f32) {
        t->data32 = calloc((size_t)t->size, sizeof(float));
        if (!t->data32 && t->size > 0) {
            free(t->shape); free(t);
            flint_panic("out of memory");
        }
    } else {
        t->data = calloc((size_t)t->size, sizeof(double));
        if (!t->data && t->size > 0) {
            free(t->shape); free(t);
            flint_panic("out of memory");
        }
    }
    t->device = DEVICE_AUTO;
    t->grad = NULL;
    t->grad_id = -1;
    return t;
}

void* flt_create(int64_t ndim, int64_t* shape) {
    return _alloc(ndim, shape, 0);
}

void* flt_empty(int64_t ndim, int64_t* shape, int32_t is_f32) {
    return _alloc(ndim, shape, is_f32 ? 1 : 0);
}

// ---- f32 constructors, mirroring the f64 rank-specific helpers ----
void* flt_create_f32_1d(int64_t n0) {
    int64_t shape[1] = { n0 };
    return _alloc(1, shape, 1);
}
void* flt_create_f32_2d(int64_t n0, int64_t n1) {
    int64_t shape[2] = { n0, n1 };
    return _alloc(2, shape, 1);
}
void* flt_create_f32_3d(int64_t n0, int64_t n1, int64_t n2) {
    int64_t shape[3] = { n0, n1, n2 };
    return _alloc(3, shape, 1);
}
void* flt_create_f32_4d(int64_t n0, int64_t n1, int64_t n2, int64_t n3) {
    int64_t shape[4] = { n0, n1, n2, n3 };
    return _alloc(4, shape, 1);
}

int64_t flt_is_f32(void* t) {
    FlintTensor* t_ = _as_tensor(t);
    return (t_ && t_->dtype == FLT_F32) ? 1 : 0;
}

void* flt_to_metal(void* t) {
    FlintTensor* t_ = _as_tensor(t);
    if (t_) t_->device = DEVICE_METAL;
    return t;
}

int64_t flt_device(void* t) {
    FlintTensor* t_ = _as_tensor(t);
    return t_ ? (int64_t)t_->device : -1;
}

float* flt_data_f32(void* t) {
    FlintTensor* t_ = _as_tensor(t);
    if (t_) flint_metal_invalidate(t_); // raw pointer access may mutate in place
    return (t_ && t_->dtype == FLT_F32) ? t_->data32 : NULL;
}

int64_t flt_bytes(void* t) {
    FlintTensor* t_ = _as_tensor(t);
    if (!t_) return 0;
    return t_->size * (int64_t)(t_->dtype == FLT_F32 ? sizeof(float) : sizeof(double));
}

// ---- casts ----
// Widening and narrowing both go through double, which is exact for f32 -> f64
// and round-to-nearest for f64 -> f32.
void* flt_to_f32(void* t) {
    FlintTensor* s = _as_tensor(t);
    if (!s) return NULL;
    if (s->dtype == FLT_F32) return flt_clone(t);
    FlintTensor* r = _alloc(s->ndim, s->shape, 1);
    for (int64_t i = 0; i < s->size; i++) r->data32[i] = (float)s->data[i];
    return r;
}

void* flt_to_f64(void* t) {
    FlintTensor* s = _as_tensor(t);
    if (!s) return NULL;
    if (s->dtype == FLT_F64) return flt_clone(t);
    FlintTensor* r = _alloc(s->ndim, s->shape, 0);
    for (int64_t i = 0; i < s->size; i++) r->data[i] = (double)s->data32[i];
    return r;
}

void flt_destroy(void* t) {
    if (!t) return;
    FlintTensor* t_ = _as_tensor(t);
    flint_metal_on_free(t_);
    if (t_->grad) free(t_->grad);
    // Exactly one of these is set, by dtype. free(NULL) is a no-op, so both
    // can be called unconditionally.
    free(t_->data);
    free(t_->data32);
    free(t_->shape);
    free(t_);
}

// Clone preserves the element type: copying an f32 tensor into f64 storage
// would silently quadruple its footprint and change what flt_is_f32 reports.
void* flt_clone(void* t) {
    FlintTensor* src = _as_tensor(t);
    FlintTensor* dst = _alloc(src->ndim, src->shape, src->dtype == FLT_F32);
    if (src->dtype == FLT_F32) memcpy(dst->data32, src->data32, (size_t)src->size * sizeof(float));
    else                    memcpy(dst->data, src->data, (size_t)src->size * sizeof(double));
    return dst;
}

void* flt_zeros_like(void* t) {
    FlintTensor* src = _as_tensor(t);
    return _alloc(src->ndim, src->shape, src->dtype == FLT_F32);
}

void* flt_zeros_like_f32(void* t) {
    FlintTensor* src = _as_tensor(t);
    return _alloc(src->ndim, src->shape, 1);
}

void* flt_clone_f32(void* t) {
    FlintTensor* src = _as_tensor(t);
    FlintTensor* dst = _alloc(src->ndim, src->shape, 1);
    if (src->dtype == FLT_F32) memcpy(dst->data32, src->data32, (size_t)src->size * sizeof(float));
    else                    for (int64_t i = 0; i < src->size; i++) dst->data32[i] = (float)src->data[i];
    return dst;
}

int64_t flt_size(void* t) { return _as_tensor(t)->size; }
int64_t flt_ndim(void* t) { return _as_tensor(t)->ndim; }
int64_t flt_shape(void* t, int64_t dim) { return _as_tensor(t)->shape[dim]; }

// Widening read: an f32 value returned as double is exact, so a caller that
// ignores flt_is_f32 still gets the right number for f32 tensors.
double flt_get(void* t, int64_t idx) {
    FlintTensor* t_ = _as_tensor(t);
    return (t_->dtype == FLT_F32) ? (double)t_->data32[idx] : t_->data[idx];
}

// The backing buffer. Layers need it to write into a tensor's storage
// directly -- an element-at-a-time flt_set loop is quadratic in overhead for
// anything the size of a convolution weight. Valid while the tensor lives;
// the layout is flat and row-major regardless of ndim. NULL for an f32
// tensor: use flt_data_f32 there, so a layer cannot write f32 through a
// double* and corrupt the buffer.
double* flt_data(void* t) {
    FlintTensor* t_ = _as_tensor(t);
    flint_metal_invalidate(t_); // raw pointer access may mutate in place
    return (t_->dtype == FLT_F32) ? NULL : t_->data;
}
// Writes route by the DESTINATION's dtype: flt_set on an f32 tensor narrows,
// which is what the caller means by setting an f32 element.
void flt_set(void* t, int64_t idx, double v) {
    FlintTensor* t_ = _as_tensor(t);
    if (!t_) return;
    if (t_->dtype == FLT_F32) t_->data32[idx] = (float)v;
    else                    t_->data[idx] = v;
    flint_metal_invalidate(t_);
}
void flt_fill(void* t, double v) {
    FlintTensor* t_ = _as_tensor(t);
    if (!t_) return;
    if (t_->dtype == FLT_F32) { float fv = (float)v; for (int64_t i = 0; i < t_->size; i++) t_->data32[i] = fv; }
    else                    { for (int64_t i = 0; i < t_->size; i++) t_->data[i] = v; }
    flint_metal_invalidate(t_);
}
void flt_copy(void* dst, void* src) {
    FlintTensor* d = _as_tensor(dst);
    FlintTensor* s = _as_tensor(src);
    if (!d || !s) return;
    flint_metal_invalidate(d);
    int64_t n = d->size < s->size ? d->size : s->size;
    // Convert element-wise when the widths differ; a raw memcpy between an
    // f32 and an f64 buffer would reinterpret every 4 bytes as 8.
    if (d->dtype == FLT_F32 && s->dtype == FLT_F32) {
        memcpy(d->data32, s->data32, (size_t)n * sizeof(float));
    } else if (d->dtype == FLT_F32) {
        for (int64_t i = 0; i < n; i++) d->data32[i] = (float)s->data[i];
    } else if (s->dtype == FLT_F32) {
        for (int64_t i = 0; i < n; i++) d->data[i] = (double)s->data32[i];
    } else {
        memcpy(d->data, s->data, (size_t)n * sizeof(double));
    }
}
void flt_randn(void* t) {
    FlintTensor* t_ = _as_tensor(t);
    if (!t_) return;
    for (int64_t i = 0; i < t_->size; i++) {
        double v = (double)rand() / RAND_MAX * 2.0 - 1.0;
        if (t_->dtype == FLT_F32) t_->data32[i] = (float)v; else t_->data[i] = v;
    }
    flint_metal_invalidate(t_);
}
void flt_rand(void* t) {
    FlintTensor* t_ = _as_tensor(t);
    for (int64_t i = 0; i < t_->size; i++)
        t_->data[i] = (double)rand() / RAND_MAX;
    flint_metal_invalidate(t_);
}
void flt_uniform(void* t, double lo, double hi) {
    FlintTensor* t_ = _as_tensor(t);
    for (int64_t i = 0; i < t_->size; i++)
        t_->data[i] = lo + (hi - lo) * (double)rand() / RAND_MAX;
    flint_metal_invalidate(t_);
}

// =========================================================================
// Element-wise unary ops (return new tensor)
// =========================================================================

static double _neg(double x) { return -x; }
static double _exp(double x) { return exp(x); }
static double _log(double x) { return log(x > 0 ? x : 1e-10); }
static double _sqrt(double x) { return sqrt(x > 0 ? x : 0); }
static double _relu(double x) { return x > 0 ? x : 0; }
static double _sigmoid(double x) { return 1.0 / (1.0 + exp(-x)); }
static double _tanh_(double x) { return tanh(x); }
static double _gelu(double x) { return 0.5 * x * (1.0 + erf(x * 0.70710678118654752)); }
static double _silu(double x) { return x / (1.0 + exp(-x)); }

// Elementwise ops, generated for both element types from one body.
//
// The f32 path computes in double and narrows on store: exp/tanh/sigmoid keep
// double precision where it matters (the final value) and there is still only
// one implementation of each math function to keep correct.
#define DEF_UNARY(NAME, FN)                                                   \
    static void* NAME(void* a) {                                              \
        FlintTensor* ta = _as_tensor(a);                                      \
        if (!ta) return NULL;                                                 \
        FlintTensor* r = _alloc(ta->ndim, ta->shape, ta->dtype == FLT_F32);     \
        if (ta->dtype == FLT_F32) {                                           \
            for (int64_t i = 0; i < ta->size; i++)                            \
                r->data32[i] = (float)FN((double)ta->data32[i]);               \
        } else {                                                              \
            for (int64_t i = 0; i < ta->size; i++)                            \
                r->data[i] = FN(ta->data[i]);                                 \
        }                                                                     \
        return r;                                                             \
    }

DEF_UNARY(flt_neg_impl, _neg)
DEF_UNARY(flt_exp_impl, _exp)
DEF_UNARY(flt_log_impl, _log)
DEF_UNARY(flt_sqrt_impl, _sqrt)
DEF_UNARY(flt_relu_impl, _relu)
DEF_UNARY(flt_sigmoid_impl, _sigmoid)
DEF_UNARY(flt_tanh_impl, _tanh_)
DEF_UNARY(flt_gelu_impl, _gelu)
DEF_UNARY(flt_silu_impl, _silu)

void* flt_neg(void* a)     { return flt_neg_impl(a); }
void* flt_exp(void* a)     { return flt_exp_impl(a); }
void* flt_log(void* a)     { return flt_log_impl(a); }
void* flt_sqrt(void* a)    { return flt_sqrt_impl(a); }
void* flt_relu(void* a)    { return flt_relu_impl(a); }
void* flt_sigmoid(void* a) { return flt_sigmoid_impl(a); }
void* flt_tanh(void* a)    { return flt_tanh_impl(a); }
void* flt_gelu(void* a)    { return flt_gelu_impl(a); }
void* flt_silu(void* a)    { return flt_silu_impl(a); }


void* flt_pow(void* a, double e) {
    FlintTensor* ta = _as_tensor(a);
    if (!ta) return NULL;
    FlintTensor* r = _alloc(ta->ndim, ta->shape, ta->dtype == FLT_F32);
    if (ta->dtype == FLT_F32) {
        for (int64_t i = 0; i < ta->size; i++)
            r->data32[i] = (float)pow((double)ta->data32[i], e);
    } else {
        for (int64_t i = 0; i < ta->size; i++) r->data[i] = pow(ta->data[i], e);
    }
    return r;
}

// =========================================================================
// In-place activations
// =========================================================================
// In-place: compute in double, narrow on store, matching the out-of-place ops.
void flt_relu_inplace(void* a) {
    FlintTensor* t = _as_tensor(a);
    if (!t) return;
    flint_metal_invalidate(t);
    if (t->dtype == FLT_F32) {
        for (int64_t i = 0; i < t->size; i++)
            if (t->data32[i] < 0.0f) t->data32[i] = 0.0f;
    } else {
        for (int64_t i = 0; i < t->size; i++)
            if (t->data[i] < 0) t->data[i] = 0;
    }
}
void flt_sigmoid_inplace(void* a) {
    FlintTensor* t = _as_tensor(a);
    if (!t) return;
    flint_metal_invalidate(t);
    if (t->dtype == FLT_F32) {
        for (int64_t i = 0; i < t->size; i++)
            t->data32[i] = (float)(1.0 / (1.0 + exp(-(double)t->data32[i])));
    } else {
        for (int64_t i = 0; i < t->size; i++)
            t->data[i] = 1.0 / (1.0 + exp(-t->data[i]));
    }
}
void flt_tanh_inplace(void* a) {
    FlintTensor* t = _as_tensor(a);
    if (!t) return;
    flint_metal_invalidate(t);
    if (t->dtype == FLT_F32) {
        for (int64_t i = 0; i < t->size; i++) t->data32[i] = (float)tanh((double)t->data32[i]);
    } else {
        for (int64_t i = 0; i < t->size; i++) t->data[i] = tanh(t->data[i]);
    }
}

// =========================================================================
// Element-wise binary ops (broadcasting)
// =========================================================================

// Proper broadcast indexing. The old forward used i % size, which is only
// correct when the broadcast repeats contiguously along the last dim; the
// old backward reduction made the matching wrong assumption. Both now map
// flat output indices through trailing-aligned shapes with size-1 dims
// collapsing to 0, for arbitrary ndim <= 32 (heap path beyond).
static void _strides_of(int64_t ndim, const int64_t* shape, int64_t* strides) {
    for (int64_t d = ndim - 1; d >= 0; d--) {
        strides[d] = (d == ndim - 1) ? 1 : strides[d + 1] * (shape[d + 1] > 0 ? shape[d + 1] : 1);
    }
}

static int64_t _bcast_map(int64_t flat, int64_t out_ndim, const int64_t* out_shape,
                          int64_t op_ndim, const int64_t* op_shape,
                          const int64_t* op_strides) {
    int64_t coords_stack[32];
    int64_t* coords = coords_stack;
    int64_t* heap = NULL;
    if (out_ndim > 32) { heap = (int64_t*)malloc((size_t)out_ndim * sizeof(int64_t)); coords = heap; }
    int64_t rem = flat;
    for (int64_t d = out_ndim - 1; d >= 0; d--) {
        int64_t dim = out_shape[d] > 0 ? out_shape[d] : 1;
        coords[d] = rem % dim;
        rem /= dim;
    }
    int64_t idx = 0;
    int64_t off = out_ndim - op_ndim;
    for (int64_t od = 0; od < op_ndim; od++) {
        int64_t coord = (op_shape[od] == 1 || od + off < 0) ? 0 : coords[od + off];
        idx += coord * op_strides[od];
    }
    free(heap);
    return idx;
}

static void* _binary_op(void* a, void* b, double (*f)(double, double)) {
    FlintTensor* ta = _as_tensor(a);
    FlintTensor* tb = _as_tensor(b);
    int64_t out_ndim;
    int64_t* bs = _broadcast_shape(ta->ndim, ta->shape, tb->ndim, tb->shape, &out_ndim);
    if (!bs) { fprintf(stderr, "error: shapes not broadcastable\n"); return NULL; }
    // Type promotion: f32 only when BOTH sides are f32.
    int out_f32 = (ta->dtype == FLT_F32 && tb->dtype == FLT_F32);
    FlintTensor* r = _alloc(out_ndim, bs, out_f32);
    if (!r) { free(bs); return NULL; }
    int64_t a_str_stack[32], b_str_stack[32];
    int64_t *a_str = a_str_stack, *b_str = b_str_stack;
    int64_t *a_heap = NULL, *b_heap = NULL;
    if (ta->ndim > 32) { a_heap = (int64_t*)malloc((size_t)ta->ndim * sizeof(int64_t)); a_str = a_heap; }
    if (tb->ndim > 32) { b_heap = (int64_t*)malloc((size_t)tb->ndim * sizeof(int64_t)); b_str = b_heap; }
    _strides_of(ta->ndim, ta->shape, a_str);
    _strides_of(tb->ndim, tb->shape, b_str);
    for (int64_t i = 0; i < r->size; i++) {
        int64_t ai = _bcast_map(i, out_ndim, bs, ta->ndim, ta->shape, a_str);
        int64_t bi = _bcast_map(i, out_ndim, bs, tb->ndim, tb->shape, b_str);
        double av = (ta->dtype == FLT_F32) ? (double)ta->data32[ai] : ta->data[ai];
        double bv = (tb->dtype == FLT_F32) ? (double)tb->data32[bi] : tb->data[bi];
        double res = f(av, bv);
        if (out_f32) r->data32[i] = (float)res;
        else        r->data[i] = res;
    }
    free(a_heap); free(b_heap);
    free(bs);
    return r;
}

static double _add(double a, double b) { return a + b; }
static double _sub(double a, double b) { return a - b; }
static double _mul(double a, double b) { return a * b; }
static double _div(double a, double b) { return b != 0 ? a / b : (a > 0 ? DBL_MAX : -DBL_MAX); }

void* flt_add_tt(void* a, void* b) { return _binary_op(a, b, _add); }
void* flt_sub_tt(void* a, void* b) { return _binary_op(a, b, _sub); }
void* flt_mul_tt(void* a, void* b) { return _binary_op(a, b, _mul); }
void* flt_div_tt(void* a, void* b) { return _binary_op(a, b, _div); }

// =========================================================================
// Matrix multiply
// =========================================================================
// Dispatches through flint_blas, which resolves OpenBLAS at first use via a
// weak symbol probe and otherwise uses the portable loop. This replaces an
// `#ifdef FLINT_USE_BLAS` that no build ever defined, which meant the BLAS
// branch was dead code and every matmul took the scalar triple loop.
void* flt_matmul(void* a, void* b) {
    FlintTensor* ta = _as_tensor(a);
    FlintTensor* tb = _as_tensor(b);
    if (!ta || !tb) { fprintf(stderr, "matmul: null tensor\n"); return NULL; }
    if (ta->ndim != 2 || tb->ndim != 2) { fprintf(stderr, "matmul: need 2D\n"); return NULL; }
    int64_t M = ta->shape[0], K = ta->shape[1], N = tb->shape[1];
    if (tb->shape[0] != K) { fprintf(stderr, "matmul: shape mismatch\n"); return NULL; }

    int64_t shape[2] = {M, N};
    // Mixed input promotes to f64 rather than truncating one operand.
    int out_f32 = (ta->dtype == FLT_F32 && tb->dtype == FLT_F32);
    FlintTensor* out = _alloc(2, shape, out_f32);
    if (!out) return NULL;
    if (out_f32) {
        // Batch 3: Metal path via the weak-symbol bridge. Falls through to
        // BLAS/portable when Metal is unavailable, below the size
        // threshold, or pinned to CPU. Data reads go straight from the
        // operand buffers (resident handles), so no scratch copies here.
        if (flint_metal_matmul_f32(ta, tb, out)) return out;
        // Convert into f32 buffers and run sgemm. Reusing the input buffers is
        // not safe (they are const and belong to the caller), so this
        // allocates two scratch copies -- matmul is dominated by the kernel
        // for any size worth calling it on.
        float* A = (float*)malloc((size_t)(M * K) * sizeof(float));
        float* B = (float*)malloc((size_t)(K * N) * sizeof(float));
        if (!A || !B) { free(A); free(B); flt_destroy(out); return NULL; }
        for (int64_t i = 0; i < M * K; i++)
            A[i] = (ta->dtype == FLT_F32) ? ta->data32[i] : (float)ta->data[i];
        for (int64_t i = 0; i < K * N; i++)
            B[i] = (tb->dtype == FLT_F32) ? tb->data32[i] : (float)tb->data[i];
        flint_blas_matmul_f32(M, K, N, A, B, out->data32);
        free(A); free(B);
    } else {
        // Widen any f32 operand, then run dgemm.
        const double *Ad = ta->data, *Bd = tb->data;
        double* Aw = NULL; double* Bw = NULL;
        if (ta->dtype == FLT_F32) {
            Aw = (double*)malloc((size_t)(M * K) * sizeof(double));
            if (!Aw) { flt_destroy(out); return NULL; }
            for (int64_t i = 0; i < M * K; i++) Aw[i] = (double)ta->data32[i];
            Ad = Aw;
        }
        if (tb->dtype == FLT_F32) {
            Bw = (double*)malloc((size_t)(K * N) * sizeof(double));
            if (!Bw) { free(Aw); flt_destroy(out); return NULL; }
            for (int64_t i = 0; i < K * N; i++) Bw[i] = (double)tb->data32[i];
            Bd = Bw;
        }
        flint_blas_matmul(M, K, N, Ad, Bd, out->data);
        free(Aw); free(Bw);
    }
    return out;
}

// Explicit-BLAS matmul. Declared in the header since before the backend
// existed but never defined or registered -- calling it was a link error. It
// now forces the portable reference path, so it is the deterministic
// counterpart to flt_matmul (same answer, no BLAS variance) and doubles as the
// oracle the test gate compares the live path against.
void* flt_matmul_blas(void* a, void* b) {
    FlintTensor* ta = _as_tensor(a);
    FlintTensor* tb = _as_tensor(b);
    if (!ta || !tb) { fprintf(stderr, "matmul_blas: null tensor\n"); return NULL; }
    if (ta->ndim != 2 || tb->ndim != 2) { fprintf(stderr, "matmul_blas: need 2D\n"); return NULL; }
    int64_t M = ta->shape[0], K = ta->shape[1], N = tb->shape[1];
    if (tb->shape[0] != K) { fprintf(stderr, "matmul_blas: shape mismatch\n"); return NULL; }

    int64_t shape[2] = {M, N};
    int out_f32 = (ta->dtype == FLT_F32 && tb->dtype == FLT_F32);
    FlintTensor* out = _alloc(2, shape, out_f32);
    if (!out) return NULL;
    if (out_f32) {
        float* A = (float*)malloc((size_t)(M * K) * sizeof(float));
        float* B = (float*)malloc((size_t)(K * N) * sizeof(float));
        if (!A || !B) { free(A); free(B); flt_destroy(out); return NULL; }
        for (int64_t i = 0; i < M * K; i++) A[i] = (float)(ta->dtype == FLT_F32 ? ta->data32[i] : ta->data[i]);
        for (int64_t i = 0; i < K * N; i++) B[i] = (float)(tb->dtype == FLT_F32 ? tb->data32[i] : tb->data[i]);
        flint_blas_matmul_f32_reference(M, K, N, A, B, out->data32);
        free(A); free(B);
    } else {
        const double *Ad = ta->data, *Bd = tb->data;
        double *Aw = NULL, *Bw = NULL;
        if (ta->dtype == FLT_F32) {
            Aw = (double*)malloc((size_t)(M * K) * sizeof(double));
            if (!Aw) { flt_destroy(out); return NULL; }
            for (int64_t i = 0; i < M * K; i++) Aw[i] = (double)ta->data32[i];
            Ad = Aw;
        }
        if (tb->dtype == FLT_F32) {
            Bw = (double*)malloc((size_t)(K * N) * sizeof(double));
            if (!Bw) { free(Aw); flt_destroy(out); return NULL; }
            for (int64_t i = 0; i < K * N; i++) Bw[i] = (double)tb->data32[i];
            Bd = Bw;
        }
        flint_blas_matmul_reference(M, K, N, Ad, Bd, out->data);
        free(Aw); free(Bw);
    }
    return out;
}

// =========================================================================
// Reductions
// =========================================================================
double flt_sum(void* a) {
    FlintTensor* ta = _as_tensor(a);
    if (!ta) return 0.0;
    // Accumulate in double for both element types: the sum is where f32
    // storage most often loses precision, and the accumulator is not the thing
    // being stored, so widening it is free.
    double s = 0.0;
    if (ta->dtype == FLT_F32) { for (int64_t i = 0; i < ta->size; i++) s += (double)ta->data32[i]; }
    else                    { for (int64_t i = 0; i < ta->size; i++) s += ta->data[i]; }
    return s;
}

double flt_mean(void* a) {
    FlintTensor* ta = _as_tensor(a);
    return ta->size > 0 ? flt_sum(a) / ta->size : 0;
}

// =========================================================================
// Reshape / Transpose
// =========================================================================
void* flt_reshape(void* a, int64_t ndim, int64_t* shape) {
    FlintTensor* ta = _as_tensor(a);
    int64_t sz = _calc_size(ndim, shape);
    if (sz != ta->size) { fprintf(stderr, "reshape: size mismatch\n"); return NULL; }
    FlintTensor* r = _alloc(ndim, shape, ta->dtype == FLT_F32);
    if (ta->dtype == FLT_F32) memcpy(r->data32, ta->data32, (size_t)ta->size * sizeof(float));
    else                    memcpy(r->data, ta->data, (size_t)ta->size * sizeof(double));
    return r;
}

void* flt_transpose(void* a, int64_t dim0, int64_t dim1) {
    FlintTensor* ta = _as_tensor(a);
    if (dim0 < 0 || dim0 >= ta->ndim || dim1 < 0 || dim1 >= ta->ndim)
        { fprintf(stderr, "transpose: invalid dims\n"); return NULL; }
    int64_t* new_shape = malloc(ta->ndim * sizeof(int64_t));
    memcpy(new_shape, ta->shape, ta->ndim * sizeof(int64_t));
    int64_t tmp = new_shape[dim0];
    new_shape[dim0] = new_shape[dim1];
    new_shape[dim1] = tmp;
    FlintTensor* r = _alloc(ta->ndim, new_shape, ta->dtype == FLT_F32);
    free(new_shape);
    // Copy with transposed indexing
    int64_t* src_strides = malloc(ta->ndim * sizeof(int64_t));
    int64_t* dst_strides = malloc(r->ndim * sizeof(int64_t));
    src_strides[ta->ndim-1] = 1;
    for (int64_t d = ta->ndim-2; d >= 0; d--)
        src_strides[d] = src_strides[d+1] * ta->shape[d+1];
    dst_strides[r->ndim-1] = 1;
    for (int64_t d = r->ndim-2; d >= 0; d--)
        dst_strides[d] = dst_strides[d+1] * r->shape[d+1];
    // Map flat indices through transposed shape
    int64_t* tmp_idx = calloc(ta->ndim, sizeof(int64_t));
    for (int64_t i = 0; i < ta->size; i++) {
        int64_t x = i;
        for (int64_t d = ta->ndim-1; d >= 0; d--) {
            tmp_idx[d] = x % ta->shape[d];
            x /= ta->shape[d];
        }
        int64_t tmp_v = tmp_idx[dim0];
        tmp_idx[dim0] = tmp_idx[dim1];
        tmp_idx[dim1] = tmp_v;
        int64_t dst_i = 0;
        for (int64_t d = 0; d < r->ndim; d++)
            dst_i += tmp_idx[d] * dst_strides[d];
        if (ta->dtype == FLT_F32) r->data32[dst_i] = ta->data32[i];
        else                    r->data[dst_i] = ta->data[i];
    }
    free(tmp_idx); free(src_strides); free(dst_strides);
    return r;
}

// =========================================================================
// Loss functions
// =========================================================================
double mse_loss(void* pred, void* target) {
    FlintTensor* p = _as_tensor(pred);
    FlintTensor* t = _as_tensor(target);
    int64_t n = p->size < t->size ? p->size : t->size;
    double s = 0;
    for (int64_t i = 0; i < n; i++) {
        double pv = (p->dtype == FLT_F32) ? (double)p->data32[i] : p->data[i];
        double tv = (t->dtype == FLT_F32) ? (double)t->data32[i] : t->data[i];
        double d = pv - tv; s += d * d;
    }
    return s / n;
}

void* mse_loss_grad(void* pred, void* target) {
    FlintTensor* p = _as_tensor(pred);
    FlintTensor* t = _as_tensor(target);
    int64_t n = p->size;
    double scale = 2.0 / n;
    // The gradient tensor matches the PREDICTION's dtype, so a chain ending in
    // an f32 forward pass produces f32 gradients all the way back.
    FlintTensor* g = _alloc(p->ndim, p->shape, p->dtype == FLT_F32);
    if (!g) return NULL;
    for (int64_t i = 0; i < n; i++) {
        double pv = (p->dtype == FLT_F32) ? (double)p->data32[i] : p->data[i];
        double tv = (t->dtype == FLT_F32) ? (double)t->data32[i] : t->data[i];
        double gv = (pv - tv) * scale;
        if (g->dtype == FLT_F32) g->data32[i] = (float)gv; else g->data[i] = gv;
    }
    return g;
}

// =========================================================================
// AUTOGRAH ENGINE
// =========================================================================
// Global autograd state
static AGNode* ag_graph = NULL;
static AGNode* ag_graph_last = NULL;
static int64_t ag_next_id = 0;
static int ag_initialized = 0;

// grad_id -> tensor registry.
//
// ag_backward accumulates into the tensor's own `grad` buffer, but the caller
// only holds the id that ag_track_tensor returned. Without a way to map the id
// back, ag_get_grad has nothing to resolve and gradients are unreachable --
// which is why it used to be a stub returning NULL. Ids are dense and start at
// 0, so a growable array indexed by id is enough; entries are cleared on
// cleanup so a stale id cannot hand back a freed tensor.
static FlintTensor** ag_reg = NULL;
static int64_t ag_reg_n = 0;

static void _ag_reg_set(int64_t id, FlintTensor* t) {
    if (id < 0) return;
    if (id >= ag_reg_n) {
        int64_t want = id + 1;
        int64_t cap = ag_reg_n ? ag_reg_n : 16;
        while (cap < want) cap *= 2;
        FlintTensor** nr = (FlintTensor**)realloc(ag_reg, (size_t)cap * sizeof(FlintTensor*));
        if (!nr) return;
        memset(nr + ag_reg_n, 0, (size_t)(cap - ag_reg_n) * sizeof(FlintTensor*));
        ag_reg = nr;
        ag_reg_n = cap;
    }
    ag_reg[id] = t;
}

static FlintTensor* _ag_reg_get(int64_t id) {
    if (id < 0 || id >= ag_reg_n) return NULL;
    return ag_reg[id];
}

// Output-id -> node index (Batch 12). _find_node used to linear-scan the
// whole tape per lookup; ag_backward does one lookup per input per node,
// so training cost grew quadratically with tape length (a 120-epoch GRU
// fixture took minutes). Ids are assigned sequentially, so a dense
// growable array gives O(1) lookup; the linear scan remains as fallback
// for externally recorded nodes with arbitrary ids.
static AGNode** ag_node_reg = NULL;
static int64_t ag_node_reg_n = 0;
static void _ag_node_reg_set(int64_t id, AGNode* n) {
    if (id < 0 || id > (1 << 26)) return;
    if (id >= ag_node_reg_n) {
        int64_t cap = ag_node_reg_n ? ag_node_reg_n : 1024;
        while (cap <= id) cap *= 2;
        AGNode** nr = (AGNode**)realloc(ag_node_reg, (size_t)cap * sizeof(AGNode*));
        if (!nr) return;
        memset(nr + ag_node_reg_n, 0, (size_t)(cap - ag_node_reg_n) * sizeof(AGNode*));
        ag_node_reg = nr;
        ag_node_reg_n = cap;
    }
    ag_node_reg[id] = n;
}

// Track tensor: assign a grad_id and allocate gradient buffer
int64_t ag_track_tensor(void* tensor) {
    if (!ag_initialized) ag_init();
    FlintTensor* t = _as_tensor(tensor);
    t->grad_id = ag_next_id++;
    // Re-tracking an already-tracked tensor (the cleanup + retrack cycle
    // long training loops use to bound graph memory) reuses its gradient
    // buffer instead of leaking a fresh allocation every cycle.
    if (!t->grad)
        t->grad = calloc((size_t)t->size, sizeof(double));
    else
        memset(t->grad, 0, (size_t)t->size * sizeof(double));
    _ag_reg_set(t->grad_id, t);
    return t->grad_id;
}

void ag_init(void) {
    if (ag_initialized) return;
    ag_graph = NULL;
    ag_graph_last = NULL;
    ag_next_id = 0;
    ag_initialized = 1;
}

static int64_t* ag_ckpt_segs = NULL;
static int64_t ag_ckpt_n = 0;
static int64_t ag_ckpt_cap = 0;

void ag_cleanup(void) {
    ag_ckpt_n = 0;
    AGNode* n = ag_graph;
    while (n) { AGNode* next = n->next; free(n->input_ids); free(n->extra); free(n->values); free(n->value_offsets); free(n->dropped); free(n->value_shapes); free(n->value_ndims); free(n); n = next; }
    ag_graph = NULL;
    ag_graph_last = NULL;
    ag_next_id = 0;
    free(ag_node_reg);
    ag_node_reg = NULL;
    ag_node_reg_n = 0;
}

// Snapshot the input tensors' data into the node.
//
// Backward is a function of the operands as well as grad_out: d(ab)/da needs b,
// and relu's derivative needs the sign of its input. The tape used to record
// ids only, so every rule degraded to a pass-through. The copies are owned by
// the node and freed in ag_cleanup.
static void _ag_capture(AGNode* n, void* const* tensors, int n_tensors) {
    int64_t total = 0, shape_total = 0;
    for (int i = 0; i < n_tensors; i++) {
        FlintTensor* t = (FlintTensor*)tensors[i];
        n->value_ndims[i] = t ? t->ndim : 0;
        total += t ? t->size : 0;
        shape_total += t ? t->ndim : 0;
    }
    n->values = total > 0 ? (double*)malloc((size_t)total * sizeof(double)) : NULL;
    n->value_shapes = shape_total > 0 ? (int64_t*)malloc((size_t)shape_total * sizeof(int64_t)) : NULL;
    if ((total > 0 && !n->values) || (shape_total > 0 && !n->value_shapes))
        flint_panic("out of memory");
    int64_t off = 0, soff = 0;
    for (int i = 0; i < n_tensors; i++) {
        FlintTensor* t = (FlintTensor*)tensors[i];
        if (!t) continue;
        // The tape stays f64 whatever the tensor is: the snapshot is read by
        // the backward rules as doubles, and widening an f32 value is exact, so
        // this loses nothing while keeping one implementation of every rule.
        // A raw memcpy of an f32 buffer into this would reinterpret 4-byte
        // floats as 8-byte doubles and produce silent garbage.
        if (t->dtype == FLT_F32) {
            for (int64_t k = 0; k < t->size; k++) n->values[off + k] = (double)t->data32[k];
        } else if (t->size > 0 && t->data) {
            memcpy(n->values + off, t->data, (size_t)t->size * sizeof(double));
        }
        if (t->ndim > 0 && t->shape)
            memcpy(n->value_shapes + soff, t->shape, (size_t)t->ndim * sizeof(int64_t));
        off += t->size;
        soff += t->ndim;
    }
}

void ag_record(int64_t op_type, int64_t output_id, int64_t* input_ids,
                int n_inputs, void* extra, int extra_int) {
    AGNode* n = calloc(1, sizeof(AGNode));
    if (!n) flint_panic("out of memory");
    n->op = (AGOpType)op_type;
    n->output_id = output_id;
    n->n_inputs = n_inputs;
    n->input_ids = n_inputs > 0 ? malloc((size_t)n_inputs * sizeof(int64_t)) : NULL;
    if (n_inputs > 0 && !n->input_ids) flint_panic("out of memory");
    if (n_inputs > 0) memcpy(n->input_ids, input_ids, (size_t)n_inputs * sizeof(int64_t));
    n->extra = extra;
    n->extra_int = extra_int;
    n->next = NULL;
    if (ag_graph_last) ag_graph_last->next = n;
    else ag_graph = n;
    ag_graph_last = n;
    _ag_node_reg_set(output_id, n);
}

// Record an op together with a snapshot of its operands, which is what makes a
// real backward rule possible.
static void ag_record_values(int64_t op_type, int64_t output_id, int64_t* input_ids,
                             int n_inputs, void* extra, int extra_int,
                             void* const* tensors) {
    ag_record(op_type, output_id, input_ids, n_inputs, extra, extra_int);
    AGNode* n = ag_graph_last;
    n->value_ndims = n_inputs > 0
        ? (int64_t*)calloc((size_t)n_inputs, sizeof(int64_t))
        : NULL;
    if (n_inputs > 0 && !n->value_ndims) flint_panic("out of memory");
    _ag_capture(n, tensors, n_inputs);
}

// Shape of operand i.
static const int64_t* _ag_shape_of(const AGNode* n, int i) {
    if (!n->value_shapes || !n->value_ndims) return NULL;
    int64_t soff = 0;
    for (int k = 0; k < i; k++) soff += n->value_ndims[k];
    return n->value_shapes + soff;
}

// Element count of operand i. Derived from its recorded shape so a 1-element
// shape gives 1 rather than the product of an empty array.
static int64_t _ag_value_size(const AGNode* n, int i) {
    int64_t ndim = n->value_ndims[i], sz = 1;
    const int64_t* shape = _ag_shape_of(n, i);
    for (int64_t d = 0; d < ndim; d++) sz *= shape[d];
    return sz;
}

// Resolve input i's snapshot into (values pointer, ndim, shape pointer).
static const double* _ag_operand(const AGNode* n, int i, int64_t* size_out,
                                 int64_t* ndim_out, const int64_t** shape_out) {
    *size_out = 0; *ndim_out = 0; *shape_out = NULL;
    if (!n->values || !n->value_ndims || !n->value_shapes) return NULL;
    int64_t voff = 0, soff = 0;
    for (int k = 0; k < i; k++) {
        voff += _ag_value_size(n, k);
        soff += n->value_ndims[k];
    }
    *size_out = _ag_value_size(n, i);
    *ndim_out = n->value_ndims[i];
    *shape_out = n->value_shapes + soff;
    if (n->value_offsets) {
        if (n->value_offsets[i] < 0) return NULL;
        voff = n->value_offsets[i];
    }
    return n->values + voff;
}

// Set the gradient that ag_backward differentiates from.
//
// mse_loss_grad returns a tensor of dL/dpred but does not put it on the tape,
// so ag_backward(from) would seed with ones and ignore it entirely. This
// records a node that passes that gradient through unchanged, so the real loss
// gradient reaches the parameters. Without it, training optimises a made-up
// objective.
// Record the gradient that the next ag_backward(output_id) must START from.
//
// The previous design appended a disconnected AG_EMPTY node holding the value.
// That node has no inputs, so nothing consumed it: the traversal still began at
// ones, every rule downstream saw a seed of 1, and training moved weights the
// WRONG WAY -- a scalar fit from 1.0 toward a target of 5 drove w down to 0.2.
// The loss gradient was computed and thrown away every step.
//
// Instead stash the tensor so ag_backward can seed the traversal with it. That
// is the one place the value can actually enter the graph.
static FlintTensor* g_seed_tensor = NULL;

void ag_seed(void* grad) {
    FlintTensor* g = _as_tensor(grad);
    if (!g || g->size <= 0) { g_seed_tensor = NULL; return; }
    g_seed_tensor = g;
}
static AGNode* _find_node(int64_t output_id) {
    if (output_id < 0) return NULL; // untracked operand: never scan the tape
    if (output_id >= 0 && output_id < ag_node_reg_n && ag_node_reg) {
        // Every recorded node registers its slot (ag_record), so an
        // in-range NULL slot is authoritative: a leaf with no creator.
        // Scanning for it instead costs O(tape) per leaf lookup.
        AGNode* n = ag_node_reg[output_id];
        if (!n || n->output_id == output_id) return n;
    }
    AGNode* n = ag_graph;
    while (n) { if (n->output_id == output_id) return n; n = n->next; }
    return NULL;
}

static void _acc_grad(FlintTensor* t, double* grad, int64_t n) {
    if (!t->grad) {
        t->grad = calloc((size_t)t->size, sizeof(double));
        memcpy(t->grad, grad, (size_t)n * sizeof(double));
    } else {
        for (int64_t i = 0; i < n && i < t->size; i++) t->grad[i] += grad[i];
    }
}

// Batch 5 helpers are defined with the ag_* wrappers below; declared here
// so ag_backward (above them) can call them.
static const double* _ag_expand_operand(AGNode* node, int idx, int64_t flat_n, int* owned_out);
static double* _ag_reduce_broadcast(AGNode* node, const double* gk, int64_t nk, FlintTensor* leaf);
static double _ag_extra_double(AGNode* node, double dflt);
static int _ag_restore_checkpointed(AGNode* root);
// Batch 11 helpers (defined with the forwards below).
static int _attn_dims(int64_t qnd, const int64_t* qsh, int64_t knd, const int64_t* ksh,
                      int64_t vnd, const int64_t* vsh, int64_t hd,
                      int64_t* Tq, int64_t* Tk, int64_t* Dq, int64_t* Dk);
static void _attn_bwd_all(const double* qv, const double* kv, const double* vv,
                          const double* mv, int has_mask, const double* gout,
                          int64_t Tq, int64_t Tk, int64_t Dq, int64_t Dk, int64_t hd,
                          double* dq, double* dk, double* dv);

static int _ag_all_f32(AGNode* node) {
    for (int k = 0; k < node->n_inputs; k++) {
        FlintTensor* t = _ag_reg_get(node->input_ids[k]);
        if (!t || t->dtype != FLT_F32) return 0;
    }
    return 1;
}

void ag_backward(int64_t output_id) {
    AGNode* n = _find_node(output_id);
    if (!n) return;
    _ag_restore_checkpointed(n); // Batch 6: recompute dropped segment snapshots first

    // Traverse the DAG backwards breadth-first.
    //
    // The stack used to be two 65536-entry arrays declared here, i.e. 1 MB of
    // automatic storage. That overflows the default stack on a normal thread and
    // aborted inside ag_backward before doing any work -- the function was
    // uncallable on any real program. Heap-allocate it instead: a graph is
    // bounded by its node count, so 1024 entries handles any realistic tape and
    // growth is explicit if one ever needs more.
    #define AG_STACK_INIT 1024
    #define AG_STACK_MAX  (1 << 20)
    int stack_cap = AG_STACK_INIT;
    AGNode** stack = (AGNode**)malloc((size_t)stack_cap * sizeof(AGNode*));
    double** grad_stack = (double**)malloc((size_t)stack_cap * sizeof(double*));
    if (!stack || !grad_stack) { free(stack); free(grad_stack); return; }
    int stack_size = 0;

    stack[stack_size] = n;
    // Seed the output gradient. The old code seeded a single 1.0 regardless of
    // the output's rank, so every op read grad_out[0] and left the rest of the
    // buffer untouched -- ag_backward on a length-3 tensor produced zeros past
    // element 0. Seed one 1.0 per element, which is the correct seed for a
    // non-scalar output (d/dx sum(x) = 1) and reduces to the old behaviour for
    // a scalar.
    // Width of every gradient buffer in this traversal: the OUTPUT size of the
    // node we differentiate from. extra_int records the op's INPUT extent, so
    // for a reduction it is the wrong number -- sum/mean emit a 1-element
    // output. Using it made the seed look mismatched (silently falling back to
    // ones) and sized every buffer wrong.
    int64_t seed_n = 1;
    {
        FlintTensor* ot = _ag_reg_get(n->output_id);
        if (ot && ot->size > 0) seed_n = ot->size;
    }
    double* seed = (double*)malloc((size_t)seed_n * sizeof(double));
    if (!seed) { free(stack); free(grad_stack); return; }
    if (g_seed_tensor && g_seed_tensor->size == seed_n) {
        // ag_seed supplied dL/doutput. This is the value that must enter the
        // graph; seeding ones instead silently trained a fabricated objective.
        for (int64_t i = 0; i < seed_n; i++)
            seed[i] = flt_get(g_seed_tensor, i);
        g_seed_tensor = NULL;   // consumed: one seed per backward
    } else {
        g_seed_tensor = NULL;
        for (int64_t i = 0; i < seed_n; i++) seed[i] = 1.0;
    }
    grad_stack[stack_size] = seed;
    stack_size++;

    // Duplicate-input merging (ag_mul(d, d)) is handled below: a pending
    // stack entry is merged into instead of being pushed twice. The previous
    // accumulator here was written but never read, leaked its arrays on every
    // backward pass, and its realloc pattern lost the original pointer on
    // failure -- removed rather than "fixed".

    while (stack_size > 0) {
        stack_size--;
        AGNode* node = stack[stack_size];
        double* grad_out = grad_stack[stack_size];

        if (!node) { free(grad_out); continue; }

        // Find output tensor by grad_id (crude: iterate all tensors)
        // For now, compute gradients using op-specific math

        double* grad_inputs = NULL;
        int64_t n_grad = 0;
        // True when grad_inputs is a freshly allocated buffer this loop owns,
        // false when it aliases grad_out (which is freed separately below).
        // Without this the two frees at the end of the loop double-free whenever
        // an op passes its input gradient straight through -- which ag_mul does,
        // so ag_backward aborted on any program using it. ASan caught it.
        int grad_inputs_owned = 0;

        switch (node->op) {
            // Real rules. Each needs the operand values the node captured:
            // d(ab)/da = grad * b, relu's derivative needs the sign of its
            // input, and so on. Every one of these used to be a pass-through,
            // which is why ag_mul returned the seed instead of 2x.
            case AG_NEG: {
                n_grad = node->extra_int > 0 ? node->extra_int : 1;
                double* gi = (double*)malloc((size_t)n_grad * sizeof(double));
                grad_inputs_owned = 1;
                if (!(_ag_all_f32(node) && flint_metal_unary_bwd(FLINT_BWD_NEG, grad_out, NULL, gi, n_grad))) for (int64_t i = 0; i < n_grad; i++) gi[i] = -grad_out[i];
                grad_inputs = gi;
                break;
            }
            case AG_RELU: {
                n_grad = node->extra_int > 0 ? node->extra_int : 1;
                int64_t asz = 0, and = 0; const int64_t* ash = NULL;
                const double* av = _ag_operand(node, 0, &asz, &and, &ash);
                double* gi = (double*)malloc((size_t)n_grad * sizeof(double));
                grad_inputs_owned = 1;
                if (!(_ag_all_f32(node) && flint_metal_unary_bwd(FLINT_BWD_RELU, grad_out, av, gi, n_grad)))
                    for (int64_t i = 0; i < n_grad; i++)
                    gi[i] = (av && i < asz && av[i] > 0.0) ? grad_out[i] : 0.0;
                grad_inputs = gi;
                break;
            }
            case AG_SIGMOID: {
                n_grad = node->extra_int > 0 ? node->extra_int : 1;
                int64_t osz = 0, ond = 0; const int64_t* osh = NULL;
                const double* ov = _ag_operand(node, 1 >= node->n_inputs ? 0 : 1, &osz, &ond, &osh);
                // s'(x) = s * (1 - s); ov is the OUTPUT (input i=0), so use the
                // output tensor's own value via the recorded operand when it is
                // the same size, else fall back to the seed.
                double* gi = (double*)malloc((size_t)n_grad * sizeof(double));
                grad_inputs_owned = 1;
                if (!(_ag_all_f32(node) && flint_metal_unary_bwd(FLINT_BWD_SIGMOID, grad_out, ov, gi, n_grad))) {
                    for (int64_t i = 0; i < n_grad; i++) {
                        double s = (ov && i < osz) ? 1.0 / (1.0 + exp(-ov[i])) : 1.0;
                        gi[i] = grad_out[i] * s * (1.0 - s);
                    }
                    }
                grad_inputs = gi;
                break;
            }
            case AG_TANH: {
                n_grad = node->extra_int > 0 ? node->extra_int : 1;
                int64_t asz = 0, and = 0; const int64_t* ash = NULL;
                const double* av = _ag_operand(node, 0, &asz, &and, &ash);
                double* gi = (double*)malloc((size_t)n_grad * sizeof(double));
                grad_inputs_owned = 1;
                if (!(_ag_all_f32(node) && flint_metal_unary_bwd(FLINT_BWD_TANH, grad_out, av, gi, n_grad))) {
                    for (int64_t i = 0; i < n_grad; i++) {
                        double t = (av && i < asz) ? tanh(av[i]) : 0.0;
                        gi[i] = grad_out[i] * (1.0 - t * t);
                    }
                    }
                grad_inputs = gi;
                break;
            }
            case AG_EXP: {
                n_grad = node->extra_int > 0 ? node->extra_int : 1;
                int64_t asz = 0, and = 0; const int64_t* ash = NULL;
                const double* av = _ag_operand(node, 0, &asz, &and, &ash);
                double* gi = (double*)malloc((size_t)n_grad * sizeof(double));
                grad_inputs_owned = 1;
                if (!(_ag_all_f32(node) && flint_metal_unary_bwd(FLINT_BWD_EXP, grad_out, av, gi, n_grad)))
                    for (int64_t i = 0; i < n_grad; i++)
                    gi[i] = (av && i < asz) ? grad_out[i] * exp(av[i]) : grad_out[i];
                grad_inputs = gi;
                break;
            }
            case AG_LOG: {
                n_grad = node->extra_int > 0 ? node->extra_int : 1;
                int64_t asz = 0, and = 0; const int64_t* ash = NULL;
                const double* av = _ag_operand(node, 0, &asz, &and, &ash);
                double* gi = (double*)malloc((size_t)n_grad * sizeof(double));
                grad_inputs_owned = 1;
                if (!(_ag_all_f32(node) && flint_metal_unary_bwd(FLINT_BWD_LOG, grad_out, av, gi, n_grad))) {
                    for (int64_t i = 0; i < n_grad; i++) {
                        double x = (av && i < asz) ? av[i] : 1.0;
                        gi[i] = (x != 0.0) ? grad_out[i] / x : 0.0;
                    }
                    }
                grad_inputs = gi;
                break;
            }
            case AG_SUB: {
                // d(a-b)/da = 1, d(a-b)/db = -1
                n_grad = node->extra_int > 0 ? node->extra_int : 1;
                double* gi = (double*)malloc((size_t)n_grad * sizeof(double));
                grad_inputs_owned = 1;
                memcpy(gi, grad_out, (size_t)n_grad * sizeof(double));
                grad_inputs = gi;
                break;
            }
            case AG_SUM: {
                // d(sum x)/dx_i = 1: every element gets the incoming gradient
                // unchanged, broadcast from the scalar output. n (the input
                // count) is what extra_int records; the incoming gradient is
                // one element wide.
                int64_t n = node->extra_int > 0 ? node->extra_int : 1;
                grad_inputs = (double*)malloc((size_t)n * sizeof(double));
                grad_inputs_owned = 1;
                for (int64_t i = 0; i < n; i++) grad_inputs[i] = grad_out[0];
                n_grad = n;
                // The chain handed downstream is n wide, which may exceed the
                // traversal width.
                break;
            }
            case AG_MEAN: {
                // d(mean x)/dx_i = 1/n, with n carried in extra.
                int64_t n = node->extra_int > 0 ? node->extra_int : 1;
                double scale = 1.0;
                if (node->extra) scale = ((double*)node->extra)[0];
                grad_inputs = (double*)malloc((size_t)n * sizeof(double));
                grad_inputs_owned = 1;
                for (int64_t i = 0; i < n; i++) grad_inputs[i] = grad_out[0] * scale;
                n_grad = n;
                break;
            }
            case AG_ADD: {
                // d(a+b)/da = d(a+b)/db = 1
                n_grad = node->extra_int > 0 ? node->extra_int : 1;
                double* gi = (double*)malloc((size_t)n_grad * sizeof(double));
                grad_inputs_owned = 1;
                memcpy(gi, grad_out, (size_t)n_grad * sizeof(double));
                grad_inputs = gi;
                break;
            }
            case AG_MUL: {
                // d(a*b)/da = grad * b and d(a*b)/db = grad * a. The node
                // records both operands, so both chains are available; the
                // per-input split happens in the propagation loop below.
                n_grad = node->extra_int > 0 ? node->extra_int : 1;
                int64_t bsz = 0, bnd = 0; const int64_t* bsh = NULL;
                const double* bv = _ag_operand(node, 1, &bsz, &bnd, &bsh);
                (void)bv; (void)bsz; (void)bnd; (void)bsh;
                double* gi = (double*)malloc((size_t)n_grad * sizeof(double));
                grad_inputs_owned = 1;
                int _bo = 0;
                const double* bvf = _ag_expand_operand(node, 1, n_grad, &_bo);
                if (!(_ag_all_f32(node) && bvf && flint_metal_mul_bwd(grad_out, bvf, gi, n_grad)))
                    for (int64_t i = 0; i < n_grad; i++)
                        gi[i] = bvf ? grad_out[i] * bvf[i] : grad_out[i];
                if (_bo) free((void*)bvf);
                grad_inputs = gi;
                break;
            }
            case AG_MATMUL: {
                // C = A(MxK) @ B(KxN). dA = grad(MxN) @ B^T (MxN * NxK = MxK),
                // dB = A^T (KxM) @ grad (KxM * MxN = KxN). Row-major.
                int64_t* shp = (int64_t*)node->extra;
                int64_t M = shp ? shp[0] : 0, K = shp ? shp[1] : 0, N = shp ? shp[2] : 0;
                int64_t asz = 0, and_ = 0; const int64_t* ash = NULL;
                int64_t bsz = 0, bnd = 0; const int64_t* bsh = NULL;
                const double* av = _ag_operand(node, 0, &asz, &and_, &ash);
                const double* bv = _ag_operand(node, 1, &bsz, &bnd, &bsh);
                if (M > 0 && K > 0 && N > 0 && av && bv) {
                    int64_t da_sz = 0, da_nd = 0; const int64_t* da_sh = NULL;
                    const double* da = _ag_operand(node, 0, &da_sz, &da_nd, &da_sh);
                    int64_t out_sz = M * N;
                    // dA into grad_inputs, dB recomputed in the split below.
                    grad_inputs = (double*)calloc((size_t)(M * K), sizeof(double));
                    grad_inputs_owned = 1;
                    if (!(_ag_all_f32(node) && flint_metal_matmul_gradA(grad_out, bv, grad_inputs, M, K, N)))
                        for (int64_t i = 0; i < M; i++)
                            for (int64_t k = 0; k < K; k++) {
                                double s = 0.0;
                                for (int64_t j = 0; j < N; j++) s += grad_out[i * N + j] * bv[k * N + j];
                                grad_inputs[i * K + k] = s;
                            }
                    n_grad = M * K;
                    (void)da; (void)out_sz; (void)and_;
                } else {
                    n_grad = node->extra_int > 0 ? node->extra_int : 1;
                    grad_inputs = (double*)malloc((size_t)n_grad * sizeof(double));
                    grad_inputs_owned = 1;
                    memcpy(grad_inputs, grad_out, (size_t)n_grad * sizeof(double));
                }
                break;
            }
            case AG_DIV: {
                int64_t out_n = node->extra_int > 0 ? node->extra_int : 1;
                int _bo = 0, _ao = 0;
                const double* bvf = _ag_expand_operand(node, 1, out_n, &_bo);
                const double* avf = _ag_expand_operand(node, 0, out_n, &_ao);
                (void)avf;
                double* gi = (double*)malloc((size_t)out_n * sizeof(double));
                grad_inputs_owned = 1;
                if (!(_ag_all_f32(node) && bvf && flint_metal_div_bwd_a(grad_out, bvf, gi, out_n))) {
                    for (int64_t i = 0; i < out_n; i++) {
                        double bv = bvf ? bvf[i] : 0.0;
                        gi[i] = (bv != 0.0) ? grad_out[i] / bv : 0.0;
                    }
                }
                if (_bo) free((void*)bvf);
                if (_ao) free((void*)avf);
                grad_inputs = gi;
                n_grad = out_n;
                break;
            }
            case AG_SQRT: {
                n_grad = node->extra_int > 0 ? node->extra_int : 1;
                int64_t asz = 0, and_ = 0; const int64_t* ash = NULL;
                const double* av = _ag_operand(node, 0, &asz, &and_, &ash);
                double* gi = (double*)malloc((size_t)n_grad * sizeof(double));
                grad_inputs_owned = 1;
                if (!(_ag_all_f32(node) && flint_metal_unary_bwd(FLINT_BWD_SQRT, grad_out, av, gi, n_grad))) {
                    for (int64_t i = 0; i < n_grad; i++) {
                        double xv = (av && i < asz) ? av[i] : 0.0;
                        gi[i] = (xv > 0.0) ? grad_out[i] * 0.5 / sqrt(xv) : 0.0;
                    }
                }
                grad_inputs = gi;
                break;
            }
            case AG_POW: {
                n_grad = node->extra_int > 0 ? node->extra_int : 1;
                double e = _ag_extra_double(node, 0.0);
                int64_t asz = 0, and_ = 0; const int64_t* ash = NULL;
                const double* av = _ag_operand(node, 0, &asz, &and_, &ash);
                double* gi = (double*)malloc((size_t)n_grad * sizeof(double));
                grad_inputs_owned = 1;
                if (!(_ag_all_f32(node) && flint_metal_pow_bwd(grad_out, av, e, gi, n_grad))) {
                    for (int64_t i = 0; i < n_grad; i++) {
                        double xv = (av && i < asz) ? av[i] : 0.0;
                        double der = (xv == 0.0) ? (e > 1.0 ? 0.0 : (e == 1.0 ? 1.0 : 0.0)) : e * pow(xv, e - 1.0);
                        gi[i] = grad_out[i] * der;
                    }
                }
                grad_inputs = gi;
                break;
            }
            case AG_TRANSPOSE: {
                int64_t asz = 0, and_ = 0; const int64_t* ash = NULL;
                (void)_ag_operand(node, 0, &asz, &and_, &ash);
                n_grad = node->extra_int > 0 ? node->extra_int : 1;
                double* gi = (double*)malloc((size_t)n_grad * sizeof(double));
                grad_inputs_owned = 1;
                if (ash && and_ >= 2) {
                    int64_t* oc = (int64_t*)malloc((size_t)and_ * sizeof(int64_t));
                    int64_t* ic = (int64_t*)malloc((size_t)and_ * sizeof(int64_t));
                    for (int64_t flat = 0; flat < n_grad; flat++) {
                        int64_t rem = flat;
                        for (int64_t d = and_ - 1; d >= 0; d--) {
                            int64_t dim = (d == 0 ? ash[1] : (d == 1 ? ash[0] : ash[d]));
                            dim = dim > 0 ? dim : 1;
                            oc[d] = rem % dim; rem /= dim;
                        }
                        ic[0] = oc[1]; ic[1] = oc[0];
                        for (int64_t d = 2; d < and_; d++) ic[d] = oc[d];
                        int64_t in_idx = 0, mult = 1;
                        for (int64_t d = and_ - 1; d >= 0; d--) { in_idx += ic[d] * mult; mult *= (ash[d] > 0 ? ash[d] : 1); }
                        gi[in_idx] = grad_out[flat];
                    }
                    free(oc); free(ic);
                } else {
                    int64_t m = n_grad < asz ? n_grad : asz;
                    for (int64_t i = 0; i < m; i++) gi[i] = grad_out[i];
                    for (int64_t i = m; i < n_grad; i++) gi[i] = 0.0;
                }
                grad_inputs = gi;
                break;
            }
            case AG_RESHAPE: {
                n_grad = node->extra_int > 0 ? node->extra_int : 1;
                double* gi = (double*)malloc((size_t)n_grad * sizeof(double));
                grad_inputs_owned = 1;
                memcpy(gi, grad_out, (size_t)n_grad * sizeof(double));
                grad_inputs = gi;
                break;
            }
            case AG_GELU: {
                n_grad = node->extra_int > 0 ? node->extra_int : 1;
                int64_t asz = 0, and_ = 0; const int64_t* ash = NULL;
                const double* av = _ag_operand(node, 0, &asz, &and_, &ash);
                double* gi = (double*)malloc((size_t)n_grad * sizeof(double));
                grad_inputs_owned = 1;
                if (!(_ag_all_f32(node) && flint_metal_unary_bwd(FLINT_BWD_GELU, grad_out, av, gi, n_grad))) {
                    for (int64_t i = 0; i < n_grad; i++) {
                        double xv = (av && i < asz) ? av[i] : 0.0;
                        double Phi = 0.5 * (1.0 + erf(xv * 0.70710678118654752));
                        double phi = exp(-0.5 * xv * xv) * 0.3989422804014327;
                        gi[i] = grad_out[i] * (Phi + xv * phi);
                    }
                }
                grad_inputs = gi;
                break;
            }
            case AG_SILU: {
                n_grad = node->extra_int > 0 ? node->extra_int : 1;
                int64_t asz = 0, and_ = 0; const int64_t* ash = NULL;
                const double* av = _ag_operand(node, 0, &asz, &and_, &ash);
                double* gi = (double*)malloc((size_t)n_grad * sizeof(double));
                grad_inputs_owned = 1;
                if (!(_ag_all_f32(node) && flint_metal_unary_bwd(FLINT_BWD_SILU, grad_out, av, gi, n_grad))) {
                    for (int64_t i = 0; i < n_grad; i++) {
                        double xv = (av && i < asz) ? av[i] : 0.0;
                        double sg = 1.0 / (1.0 + exp(-xv));
                        gi[i] = grad_out[i] * sg * (1.0 + xv * (1.0 - sg));
                    }
                }
                grad_inputs = gi;
                break;
            }
            case AG_SOFTMAX: {
                n_grad = node->extra_int > 0 ? node->extra_int : 1;
                int64_t asz = 0, and_ = 0; const int64_t* ash = NULL;
                const double* av = _ag_operand(node, 0, &asz, &and_, &ash);
                double* gi = (double*)malloc((size_t)n_grad * sizeof(double));
                grad_inputs_owned = 1;
                int64_t cols = (and_ > 0 && ash) ? ash[and_ - 1] : asz;
                if (cols <= 0) cols = 1;
                int64_t rows = asz / cols;
                double* sbuf = (double*)malloc((size_t)cols * sizeof(double));
                if (av && sbuf && rows > 0) {
                    for (int64_t r = 0; r < rows; r++) {
                        double mx = av[r * cols];
                        for (int64_t j = 1; j < cols; j++) mx = fmax(mx, av[r * cols + j]);
                        double se = 0.0;
                        for (int64_t j = 0; j < cols; j++) { sbuf[j] = exp(av[r * cols + j] - mx); se += sbuf[j]; }
                        double gsum = 0.0;
                        for (int64_t j = 0; j < cols; j++) { sbuf[j] /= se; gsum += grad_out[r * cols + j] * sbuf[j]; }
                        for (int64_t j = 0; j < cols; j++)
                            gi[r * cols + j] = sbuf[j] * (grad_out[r * cols + j] - gsum);
                    }
                } else {
                    for (int64_t i = 0; i < n_grad; i++) gi[i] = grad_out[i];
                }
                free(sbuf);
                grad_inputs = gi;
                break;
            }
            case AG_LAYERNORM: {
                n_grad = node->extra_int > 0 ? node->extra_int : 1;
                int64_t asz = 0, and_ = 0; const int64_t* ash = NULL;
                const double* av = _ag_operand(node, 0, &asz, &and_, &ash);
                int64_t gsz = 0, gnd = 0; const int64_t* gsh = NULL;
                const double* gv = _ag_operand(node, 1, &gsz, &gnd, &gsh);
                double eps = _ag_extra_double(node, 1e-5);
                double* gi = (double*)malloc((size_t)n_grad * sizeof(double));
                grad_inputs_owned = 1;
                int64_t cols = (and_ > 0 && ash) ? ash[and_ - 1] : 1;
                int64_t rows = cols > 0 ? asz / cols : 0;
                if (av && rows > 0) {
                    for (int64_t r = 0; r < rows; r++) {
                        double mean = 0.0, var = 0.0;
                        for (int64_t j = 0; j < cols; j++) mean += av[r * cols + j];
                        mean /= (double)cols;
                        for (int64_t j = 0; j < cols; j++) { double dv = av[r * cols + j] - mean; var += dv * dv; }
                        var /= (double)cols;
                        double inv = 1.0 / sqrt(var + eps);
                        double s1 = 0.0, s2 = 0.0;
                        for (int64_t j = 0; j < cols; j++) {
                            double gain = gv ? gv[j % (gsz > 0 ? gsz : 1)] : 1.0;
                            double gg = grad_out[r * cols + j] * gain;
                            s1 += gg;
                            s2 += gg * (av[r * cols + j] - mean) * inv;
                        }
                        for (int64_t j = 0; j < cols; j++) {
                            double gain = gv ? gv[j % (gsz > 0 ? gsz : 1)] : 1.0;
                            double gg = grad_out[r * cols + j] * gain;
                            double xhat = (av[r * cols + j] - mean) * inv;
                            gi[r * cols + j] = (inv / (double)cols) * ((double)cols * gg - s1 - xhat * s2);
                        }
                    }
                } else {
                    for (int64_t i = 0; i < n_grad; i++) gi[i] = grad_out[i];
                }
                grad_inputs = gi;
                break;
            }
            case AG_RMSNORM: {
                n_grad = node->extra_int > 0 ? node->extra_int : 1;
                int64_t asz = 0, and_ = 0; const int64_t* ash = NULL;
                const double* av = _ag_operand(node, 0, &asz, &and_, &ash);
                int64_t gsz = 0, gnd = 0; const int64_t* gsh = NULL;
                const double* gv = _ag_operand(node, 1, &gsz, &gnd, &gsh);
                double eps = _ag_extra_double(node, 1e-5);
                double* gi = (double*)malloc((size_t)n_grad * sizeof(double));
                grad_inputs_owned = 1;
                int64_t cols = (and_ > 0 && ash) ? ash[and_ - 1] : 1;
                int64_t rows = cols > 0 ? asz / cols : 0;
                if (av && rows > 0) {
                    for (int64_t r = 0; r < rows; r++) {
                        double ms = 0.0;
                        for (int64_t j = 0; j < cols; j++) { double xv = av[r * cols + j]; ms += xv * xv; }
                        ms /= (double)cols;
                        double inv = 1.0 / sqrt(ms + eps);
                        double sum = 0.0;
                        for (int64_t j = 0; j < cols; j++) {
                            double gain = gv ? gv[j % (gsz > 0 ? gsz : 1)] : 1.0;
                            sum += grad_out[r * cols + j] * gain * av[r * cols + j];
                        }
                        for (int64_t j = 0; j < cols; j++) {
                            double gain = gv ? gv[j % (gsz > 0 ? gsz : 1)] : 1.0;
                            double xv = av[r * cols + j];
                            gi[r * cols + j] = gain * inv * grad_out[r * cols + j]
                                - xv * inv * inv * inv * sum / (double)cols;
                        }
                    }
                } else {
                    for (int64_t i = 0; i < n_grad; i++) gi[i] = grad_out[i];
                }
                grad_inputs = gi;
                break;
            }
            case AG_CROSS_ENTROPY: {
                n_grad = node->extra_int > 0 ? node->extra_int : 1;
                int64_t asz = 0, and_ = 0; const int64_t* ash = NULL;
                const double* av = _ag_operand(node, 0, &asz, &and_, &ash);
                int64_t ysz = 0, ynd = 0; const int64_t* ysh = NULL;
                const double* yv = _ag_operand(node, 1, &ysz, &ynd, &ysh);
                if (asz > 0) n_grad = asz; // dx is input-sized; extra_int is the scalar output
                double* gi = (double*)malloc((size_t)n_grad * sizeof(double));
                grad_inputs_owned = 1;
                int64_t cols = (and_ > 0 && ash) ? ash[and_ - 1] : asz;
                if (cols <= 0) cols = 1;
                int64_t rows = asz / cols;
                double* sbuf = (double*)malloc((size_t)cols * sizeof(double));
                if (av && sbuf && rows > 0) {
                    for (int64_t r = 0; r < rows; r++) {
                        double mx = av[r * cols];
                        for (int64_t j = 1; j < cols; j++) mx = fmax(mx, av[r * cols + j]);
                        double se = 0.0;
                        for (int64_t j = 0; j < cols; j++) { sbuf[j] = exp(av[r * cols + j] - mx); se += sbuf[j]; }
                        for (int64_t j = 0; j < cols; j++) {
                            double y = (yv && (r * cols + j) < ysz) ? yv[r * cols + j] : 0.0;
                            gi[r * cols + j] = grad_out[0] * (sbuf[j] / se - y) / (double)rows;
                        }
                    }
                } else {
                    for (int64_t i = 0; i < n_grad; i++) gi[i] = grad_out[i];
                }
                free(sbuf);
                grad_inputs = gi;
                break;
            }
            case AG_BCE: {
                n_grad = node->extra_int > 0 ? node->extra_int : 1;
                int64_t asz = 0, and_ = 0; const int64_t* ash = NULL;
                const double* av = _ag_operand(node, 0, &asz, &and_, &ash);
                int64_t ysz = 0, ynd = 0; const int64_t* ysh = NULL;
                const double* yv = _ag_operand(node, 1, &ysz, &ynd, &ysh);
                if (asz > 0) n_grad = asz; // dpred is input-sized; extra_int is the scalar output
                double* gi = (double*)malloc((size_t)n_grad * sizeof(double));
                grad_inputs_owned = 1;
                for (int64_t i = 0; i < n_grad; i++) {
                    double pv = (av && i < asz) ? av[i] : 0.0;
                    double pc = pv < 1e-7 ? 1e-7 : (pv > 1.0 - 1e-7 ? 1.0 - 1e-7 : pv);
                    double y = (yv && i < ysz) ? yv[i] : 0.0;
                    gi[i] = grad_out[0] * ((pc - y) / (pc * (1.0 - pc))) / (double)(n_grad > 0 ? n_grad : 1);
                }
                grad_inputs = gi;
                break;
            }
            case AG_MSE: case AG_MAE: case AG_HUBER: {
                // dL/dpred for mean losses; the target chain is skipped in
                // propagation (targets are not differentiable operands).
                int64_t asz = 0, and_ = 0; const int64_t* ash = NULL;
                const double* av = _ag_operand(node, 0, &asz, &and_, &ash);
                int64_t ysz = 0, ynd = 0; const int64_t* ysh = NULL;
                const double* yv = _ag_operand(node, 1, &ysz, &ynd, &ysh);
                if (asz > 0) n_grad = asz;
                double* gi = (double*)malloc((size_t)n_grad * sizeof(double));
                grad_inputs_owned = 1;
                double delta = _ag_extra_double(node, 1.0);
                for (int64_t i = 0; i < n_grad; i++) {
                    double pv = (av && i < asz) ? av[i] : 0.0;
                    double y = (yv && i < ysz) ? yv[i] : 0.0;
                    double d = pv - y, der = 0.0;
                    if (node->op == AG_MSE) der = 2.0 * d;
                    else if (node->op == AG_MAE) der = (d > 0.0) ? 1.0 : (d < 0.0 ? -1.0 : 0.0);
                    else { double ad = fabs(d); der = (ad <= delta) ? d : (d > 0.0 ? delta : -delta); }
                    gi[i] = grad_out[0] * der / (double)(n_grad > 0 ? n_grad : 1);
                }
                grad_inputs = gi;
                break;
            }
            case AG_DROPOUT: {
                // out = in * mask (mask in extra), so dIn = grad * mask.
                n_grad = node->extra_int > 0 ? node->extra_int : 1;
                const double* mask = (const double*)node->extra;
                double* gi = (double*)malloc((size_t)n_grad * sizeof(double));
                grad_inputs_owned = 1;
                for (int64_t i = 0; i < n_grad; i++) gi[i] = grad_out[i] * (mask ? mask[i] : 1.0);
                grad_inputs = gi;
                break;
            }
            case AG_CONV2D: {
                // dIn = transposed convolution of grad_out with w. The
                // weight/bias chains are built in propagation below.
                int64_t isz = 0, ind = 0; const int64_t* ish = NULL;
                const double* iv = _ag_operand(node, 0, &isz, &ind, &ish);
                int64_t wsz = 0, wnd = 0; const int64_t* wsh = NULL;
                const double* wv = _ag_operand(node, 1, &wsz, &wnd, &wsh);
                (void)iv; (void)isz;
                const int64_t* ex = (const int64_t*)node->extra;
                int64_t stride = ex ? ex[0] : 1, padding = ex ? ex[1] : 0;
                double* gi = NULL;
                if (ind == 4 && wnd == 4 && ish && wsh && stride >= 1 && padding >= 0) {
                    int64_t N = ish[0], IC = ish[1], IH = ish[2], IW = ish[3];
                    int64_t OC = wsh[0], KH = wsh[2], KW = wsh[3];
                    int64_t OH = (IH + 2 * padding - KH) / stride + 1;
                    int64_t OW = (IW + 2 * padding - KW) / stride + 1;
                    if (OH > 0 && OW > 0 && wv) {
                        gi = (double*)calloc((size_t)(isz > 0 ? isz : 1), sizeof(double));
                        if (gi) {
                            grad_inputs_owned = 1; n_grad = isz;
                            for (int64_t n = 0; n < N; n++)
                                for (int64_t oc = 0; oc < OC; oc++)
                                    for (int64_t oh = 0; oh < OH; oh++)
                                        for (int64_t ow = 0; ow < OW; ow++) {
                                            double g = grad_out[((n * OC + oc) * OH + oh) * OW + ow];
                                            if (g == 0.0) continue;
                                            for (int64_t ic = 0; ic < IC; ic++)
                                                for (int64_t kh = 0; kh < KH; kh++) {
                                                    int64_t ih = oh * stride + kh - padding;
                                                    if (ih < 0 || ih >= IH) continue;
                                                    for (int64_t kw = 0; kw < KW; kw++) {
                                                        int64_t iw2 = ow * stride + kw - padding;
                                                        if (iw2 < 0 || iw2 >= IW) continue;
                                                        gi[((n * IC + ic) * IH + ih) * IW + iw2] += g * wv[((oc * IC + ic) * KH + kh) * KW + kw];
                                                    }
                                                }
                                        }
                        }
                    }
                }
                if (!gi) {
                    n_grad = node->extra_int > 0 ? node->extra_int : 1;
                    gi = (double*)malloc((size_t)n_grad * sizeof(double));
                    grad_inputs_owned = 1;
                    for (int64_t i = 0; i < n_grad; i++) gi[i] = grad_out[i];
                }
                grad_inputs = gi;
                break;
            }
            case AG_ATTENTION: {
                // dQ chain; dK/dV are built per-input in propagation (the
                // helper computes all three, this case keeps dQ).
                int64_t qsz = 0, qnd = 0; const int64_t* qsh = NULL;
                const double* qv = _ag_operand(node, 0, &qsz, &qnd, &qsh);
                int64_t ksz = 0, knd = 0; const int64_t* ksh = NULL;
                const double* kv = _ag_operand(node, 1, &ksz, &knd, &ksh);
                int64_t vsz = 0, vnd = 0; const int64_t* vsh = NULL;
                const double* vv = _ag_operand(node, 2, &vsz, &vnd, &vsh);
                const double* mv = NULL;
                int has_mask = 0;
                int64_t Tq = 0, Tk = 0, Dq = 0, Dk = 0;
                int64_t hd11 = node->extra ? ((const int64_t*)node->extra)[0] : 0;
                int dims_ok = qv && kv && vv && _attn_dims(qnd, qsh, knd, ksh, vnd, vsh, hd11, &Tq, &Tk, &Dq, &Dk);
                if (dims_ok && node->n_inputs > 3) {
                    int64_t msz = 0, mnd = 0; const int64_t* msh = NULL;
                    mv = _ag_operand(node, 3, &msz, &mnd, &msh);
                    if (mv && mnd == 2 && msz == Tq * Tk) has_mask = 1;
                }
                double* gi = NULL;
                if (dims_ok) {
                    double* dq = (double*)calloc((size_t)qsz, sizeof(double));
                    double* dk = (double*)calloc((size_t)ksz, sizeof(double));
                    double* dv = (double*)calloc((size_t)vsz, sizeof(double));
                    if (dq && dk && dv) {
                        _attn_bwd_all(qv, kv, vv, mv, has_mask, grad_out, Tq, Tk, Dq, Dk, hd11, dq, dk, dv);
                        gi = dq;
                    }
                    free(dk); free(dv);
                }
                if (!gi) {
                    n_grad = node->extra_int > 0 ? node->extra_int : 1;
                    gi = (double*)malloc((size_t)n_grad * sizeof(double));
                    for (int64_t i = 0; i < n_grad; i++) gi[i] = grad_out[i];
                } else n_grad = qsz;
                grad_inputs_owned = 1;
                grad_inputs = gi;
                break;
            }
            case AG_ROPE: {
                // Inverse-rotate the incoming gradient per pair; cos/sin
                // chains are skipped in propagation.
                int64_t xsz = 0, xnd = 0; const int64_t* xsh = NULL;
                const double* xv = _ag_operand(node, 0, &xsz, &xnd, &xsh);
                (void)xv;
                int64_t csz = 0, cnd = 0; const int64_t* csh = NULL;
                const double* cv = _ag_operand(node, 1, &csz, &cnd, &csh);
                int64_t ssz = 0, snd = 0; const int64_t* ssh = NULL;
                const double* sv = _ag_operand(node, 2, &ssz, &snd, &ssh);
                int64_t hd11 = node->extra ? ((const int64_t*)node->extra)[0] : 0;
                double* gi = NULL;
                if (xnd == 2 && cnd == 2 && snd == 2 && xsh && csh && ssh && hd11 > 0 && (hd11 % 2) == 0 && cv && sv) {
                    int64_t T11 = xsh[0], D11 = xsh[1];
                    if (D11 % hd11 == 0 && csh[0] == T11 && csh[1] == hd11 / 2 && ssh[0] == T11 && ssh[1] == hd11 / 2) {
                        gi = (double*)malloc((size_t)xsz * sizeof(double));
                        if (gi) {
                            int64_t half = hd11 / 2, nh = D11 / hd11;
                            for (int64_t t = 0; t < T11; t++)
                                for (int64_t h = 0; h < nh; h++)
                                    for (int64_t i = 0; i < half; i++) {
                                        int64_t b = h * hd11 + 2 * i;
                                        double g0 = grad_out[t * D11 + b], g1 = grad_out[t * D11 + b + 1];
                                        double co = cv[t * half + i], si = sv[t * half + i];
                                        gi[t * D11 + b] = g0 * co + g1 * si;
                                        gi[t * D11 + b + 1] = g1 * co - g0 * si;
                                    }
                        }
                    }
                }
                if (!gi) {
                    n_grad = node->extra_int > 0 ? node->extra_int : 1;
                    gi = (double*)malloc((size_t)n_grad * sizeof(double));
                    for (int64_t i = 0; i < n_grad; i++) gi[i] = grad_out[i];
                } else n_grad = xsz;
                grad_inputs_owned = 1;
                grad_inputs = gi;
                break;
            }
            case AG_MAXPOOL2D: case AG_AVGPOOL2D: {
                // dX: avgpool spreads g/(k*k); maxpool routes g to the
                // snapshot argmax (first maximum wins, matching forward).
                int64_t xsz = 0, xnd = 0; const int64_t* xsh = NULL;
                const double* xv = _ag_operand(node, 0, &xsz, &xnd, &xsh);
                const int64_t* ex = (const int64_t*)node->extra;
                int64_t kk = ex ? ex[0] : 2, ss = ex ? ex[1] : 2;
                double* gi = NULL;
                if (xv && xnd == 4 && xsh && kk >= 1 && ss >= 1) {
                    int64_t N = xsh[0], C = xsh[1], H = xsh[2], W = xsh[3];
                    int64_t OH = (H - kk) / ss + 1, OW = (W - kk) / ss + 1;
                    if (OH > 0 && OW > 0) {
                        gi = (double*)calloc((size_t)(xsz > 0 ? xsz : 1), sizeof(double));
                        if (gi) {
                            double inv = 1.0 / ((double)kk * (double)kk);
                            for (int64_t n = 0; n < N; n++)
                                for (int64_t c = 0; c < C; c++)
                                    for (int64_t oh = 0; oh < OH; oh++)
                                        for (int64_t ow = 0; ow < OW; ow++) {
                                            double g = grad_out[((n * C + c) * OH + oh) * OW + ow];
                                            if (node->op == AG_AVGPOOL2D) {
                                                for (int64_t kh = 0; kh < kk; kh++)
                                                    for (int64_t kw = 0; kw < kk; kw++) {
                                                        int64_t ih = oh * ss + kh, iw = ow * ss + kw;
                                                        gi[((n * C + c) * H + ih) * W + iw] += g * inv;
                                                    }
                                            } else {
                                                double best = -1e300;
                                                int64_t bih = oh * ss, biw = ow * ss;
                                                for (int64_t kh = 0; kh < kk; kh++)
                                                    for (int64_t kw = 0; kw < kk; kw++) {
                                                        int64_t ih = oh * ss + kh, iw = ow * ss + kw;
                                                        double v = xv[((n * C + c) * H + ih) * W + iw];
                                                        if (v > best) { best = v; bih = ih; biw = iw; }
                                                    }
                                                gi[((n * C + c) * H + bih) * W + biw] += g;
                                            }
                                        }
                        }
                    }
                }
                if (!gi) {
                    n_grad = node->extra_int > 0 ? node->extra_int : 1;
                    gi = (double*)malloc((size_t)n_grad * sizeof(double));
                    for (int64_t i = 0; i < n_grad; i++) gi[i] = grad_out[i];
                } else n_grad = xsz;
                grad_inputs_owned = 1;
                grad_inputs = gi;
                break;
            }
            case AG_EMBEDDING: {
                int64_t asz = 0, and_ = 0; const int64_t* ash = NULL;
                const double* av = _ag_operand(node, 0, &asz, &and_, &ash);
                (void)av;
                int64_t isz = 0, ind = 0; const int64_t* ish = NULL;
                const double* iv = _ag_operand(node, 1, &isz, &ind, &ish);
                double* gi = (double*)calloc((size_t)(asz > 0 ? asz : 1), sizeof(double));
                grad_inputs_owned = 1;
                int64_t dim = (and_ >= 2 && ash) ? ash[1] : asz;
                int64_t trows = dim > 0 ? asz / dim : 0;
                if (iv && dim > 0) {
                    for (int64_t k = 0; k < isz; k++) {
                        int64_t id = (int64_t)iv[k];
                        if (id < 0 || id >= trows) continue;
                        for (int64_t d = 0; d < dim; d++)
                            gi[id * dim + d] += grad_out[k * dim + d];
                    }
                }
                grad_inputs = gi;
                n_grad = asz;
                break;
            }
            case AG_EMPTY: {
                // Seed node: the gradient IS the value captured by ag_seed
                // (dL/dpred), not the incoming grad_out, which the traversal
                // sets to ones. Reading grad_out here would discard the loss
                // gradient and train against a made-up objective.
                n_grad = node->extra_int > 0 ? node->extra_int : 1;
                double* gi = (double*)malloc((size_t)n_grad * sizeof(double));
                grad_inputs_owned = 1;
                if (node->values) memcpy(gi, node->values, (size_t)n_grad * sizeof(double));
                else memcpy(gi, grad_out, (size_t)n_grad * sizeof(double));
                grad_inputs = gi;
                break;
            }
            default: {
                n_grad = node->extra_int > 0 ? node->extra_int : 1;
                double* gi = (double*)malloc((size_t)n_grad * sizeof(double));
                grad_inputs_owned = 1;
                memcpy(gi, grad_out, (size_t)n_grad * sizeof(double));
                grad_inputs = gi;
                break;
            }
        }

        // Propagate to inputs. An input with no creator node is a leaf -- a
        // tensor the caller tracked -- so its gradient accumulates into its own
        // buffer. Without this the whole pass computed gradients and discarded
        // them: _acc_grad existed but had no callers, so ag_backward left every
        // tracked tensor's grad at zero.
        //
        // A repeated input (ag_mul(x, x) records x's id twice) must accumulate
        // once. It did, but the loop then freed grad_inputs once per input, so
        // the second pass double-freed -- ASan caught it, and without ASan it
        // aborted the process inside ag_backward. Accumulate per unique input
        // and free the buffer once after the loop.
        for (int k = 0; k < node->n_inputs; k++) {
            AGNode* input_node = _find_node(node->input_ids[k]);
            // Per-input gradient. `grad_inputs` is input 0's chain; a binary op
            // needs a different chain per input (d(ab)/da uses b, d(ab)/db uses
            // a), so input 1 gets its own buffer here rather than a copy of
            // input 0's.
            double* gk = grad_inputs;
            int64_t nk = n_grad;
            int gk_owned = 0;
            int _handled = 0;
            if (node->op == AG_DIV && k == 1 && node->n_inputs == 2) {
                int _bo2 = 0, _ao2 = 0;
                const double* avf = _ag_expand_operand(node, 0, n_grad, &_ao2);
                const double* bvf = _ag_expand_operand(node, 1, n_grad, &_bo2);
                gk = (double*)malloc((size_t)n_grad * sizeof(double));
                if (gk) {
                    gk_owned = 1;
                    if (!(_ag_all_f32(node) && avf && bvf && flint_metal_div_bwd_b(grad_out, avf, bvf, gk, n_grad))) {
                        for (int64_t i = 0; i < n_grad; i++) {
                            double bv = bvf ? bvf[i] : 0.0;
                            double av2 = avf ? avf[i] : 0.0;
                            double den = bv * bv;
                            gk[i] = (den != 0.0) ? -(grad_out[i] * av2) / den : 0.0;
                        }
                    }
                    _handled = 1;
                }
                if (_ao2) free((void*)avf);
                if (_bo2) free((void*)bvf);
            } else if (node->op == AG_LAYERNORM && k >= 1) {
                int64_t asz2 = 0, and2 = 0; const int64_t* ash2 = NULL;
                const double* av2 = _ag_operand(node, 0, &asz2, &and2, &ash2);
                int64_t cols2 = (and2 > 0 && ash2) ? ash2[and2 - 1] : 1;
                double eps2 = _ag_extra_double(node, 1e-5);
                gk = (double*)calloc((size_t)(cols2 > 0 ? cols2 : 1), sizeof(double));
                if (gk) {
                    gk_owned = 1; nk = cols2; _handled = 1;
                    int64_t rows2 = cols2 > 0 ? asz2 / cols2 : 0;
                    if (av2) {
                        for (int64_t r = 0; r < rows2; r++) {
                            double mean = 0.0, var = 0.0;
                            for (int64_t j = 0; j < cols2; j++) mean += av2[r * cols2 + j];
                            mean /= (double)cols2;
                            for (int64_t j = 0; j < cols2; j++) { double dv = av2[r * cols2 + j] - mean; var += dv * dv; }
                            var /= (double)cols2;
                            double inv = 1.0 / sqrt(var + eps2);
                            for (int64_t j = 0; j < cols2; j++) {
                                double xhat = (av2[r * cols2 + j] - mean) * inv;
                                gk[j] += (k == 1) ? grad_out[r * cols2 + j] * xhat : grad_out[r * cols2 + j];
                            }
                        }
                    }
                }
            } else if (node->op == AG_RMSNORM && k == 1) {
                int64_t asz2 = 0, and2 = 0; const int64_t* ash2 = NULL;
                const double* av2 = _ag_operand(node, 0, &asz2, &and2, &ash2);
                int64_t cols2 = (and2 > 0 && ash2) ? ash2[and2 - 1] : 1;
                double eps2 = _ag_extra_double(node, 1e-5);
                gk = (double*)calloc((size_t)(cols2 > 0 ? cols2 : 1), sizeof(double));
                if (gk) {
                    gk_owned = 1; nk = cols2; _handled = 1;
                    int64_t rows2 = cols2 > 0 ? asz2 / cols2 : 0;
                    if (av2) {
                        for (int64_t r = 0; r < rows2; r++) {
                            double ms = 0.0;
                            for (int64_t j = 0; j < cols2; j++) { double xv = av2[r * cols2 + j]; ms += xv * xv; }
                            ms /= (double)cols2;
                            double inv = 1.0 / sqrt(ms + eps2);
                            for (int64_t j = 0; j < cols2; j++)
                                gk[j] += grad_out[r * cols2 + j] * av2[r * cols2 + j] * inv;
                        }
                    }
                }
            } else if ((node->op == AG_MSE || node->op == AG_MAE || node->op == AG_HUBER) && k == 1) {
                continue; // loss targets are not differentiable operands
            } else if (node->op == AG_CONV2D && k == 1) {
                int64_t isz3 = 0, ind3 = 0; const int64_t* ish3 = NULL;
                const double* iv3 = _ag_operand(node, 0, &isz3, &ind3, &ish3);
                int64_t wsz3 = 0, wnd3 = 0; const int64_t* wsh3 = NULL;
                (void)_ag_operand(node, 1, &wsz3, &wnd3, &wsh3);
                const int64_t* ex3 = (const int64_t*)node->extra;
                int64_t stride3 = ex3 ? ex3[0] : 1, padding3 = ex3 ? ex3[1] : 0;
                gk = (double*)calloc((size_t)(wsz3 > 0 ? wsz3 : 1), sizeof(double));
                if (gk) {
                    gk_owned = 1; nk = wsz3; _handled = 1;
                    if (ind3 == 4 && wnd3 == 4 && ish3 && wsh3 && iv3 && stride3 >= 1 && padding3 >= 0) {
                        int64_t N3 = ish3[0], IC3 = ish3[1], IH3 = ish3[2], IW3 = ish3[3];
                        int64_t OC3 = wsh3[0], KH3 = wsh3[2], KW3 = wsh3[3];
                        int64_t OH3 = (IH3 + 2 * padding3 - KH3) / stride3 + 1;
                        int64_t OW3 = (IW3 + 2 * padding3 - KW3) / stride3 + 1;
                        if (OH3 > 0 && OW3 > 0) {
                            for (int64_t n = 0; n < N3; n++)
                                for (int64_t oc = 0; oc < OC3; oc++)
                                    for (int64_t oh = 0; oh < OH3; oh++)
                                        for (int64_t ow = 0; ow < OW3; ow++) {
                                            double g = grad_out[((n * OC3 + oc) * OH3 + oh) * OW3 + ow];
                                            if (g == 0.0) continue;
                                            for (int64_t ic = 0; ic < IC3; ic++)
                                                for (int64_t kh = 0; kh < KH3; kh++) {
                                                    int64_t ih = oh * stride3 + kh - padding3;
                                                    if (ih < 0 || ih >= IH3) continue;
                                                    for (int64_t kw = 0; kw < KW3; kw++) {
                                                        int64_t iw2 = ow * stride3 + kw - padding3;
                                                        if (iw2 < 0 || iw2 >= IW3) continue;
                                                        gk[((oc * IC3 + ic) * KH3 + kh) * KW3 + kw] += g * iv3[((n * IC3 + ic) * IH3 + ih) * IW3 + iw2];
                                                    }
                                                }
                                        }
                        }
                    }
                }
            } else if (node->op == AG_CONV2D && k == 2) {
                int64_t wsz4 = 0, wnd4 = 0; const int64_t* wsh4 = NULL;
                (void)_ag_operand(node, 1, &wsz4, &wnd4, &wsh4);
                int64_t bsz4 = 0, bnd4 = 0; const int64_t* bsh4 = NULL;
                (void)_ag_operand(node, 2, &bsz4, &bnd4, &bsh4);
                if (bsz4 <= 0 || wnd4 != 4 || !wsh4) continue; // no-bias conv
                const int64_t* ex4 = (const int64_t*)node->extra;
                int64_t bstride = ex4 ? ex4[0] : 1, bpadding = ex4 ? ex4[1] : 0;
                int64_t isz4 = 0, ind4 = 0; const int64_t* ish4 = NULL;
                (void)_ag_operand(node, 0, &isz4, &ind4, &ish4);
                gk = (double*)calloc((size_t)bsz4, sizeof(double));
                if (gk) {
                    gk_owned = 1; nk = bsz4; _handled = 1;
                    if (ind4 == 4 && ish4 && bstride >= 1 && bpadding >= 0) {
                        int64_t N4 = ish4[0], IH4 = ish4[2], IW4 = ish4[3];
                        int64_t OC4 = wsh4[0], KH4 = wsh4[2], KW4 = wsh4[3];
                        int64_t OH4 = (IH4 + 2 * bpadding - KH4) / bstride + 1;
                        int64_t OW4 = (IW4 + 2 * bpadding - KW4) / bstride + 1;
                        if (OH4 > 0 && OW4 > 0) {
                            for (int64_t n = 0; n < N4; n++)
                                for (int64_t oc = 0; oc < OC4; oc++) {
                                    double s = 0.0;
                                    for (int64_t i = 0; i < OH4 * OW4; i++) s += grad_out[((n * OC4 + oc) * OH4 * OW4) + i];
                                    gk[oc] += s;
                                }
                        }
                    }
                }
            } else if (node->op == AG_ATTENTION && k >= 1) {
                if (k == 3) continue; // mask is a constant operand
                int64_t qsz5 = 0, qnd5 = 0; const int64_t* qsh5 = NULL;
                const double* qv5 = _ag_operand(node, 0, &qsz5, &qnd5, &qsh5);
                int64_t ksz5 = 0, knd5 = 0; const int64_t* ksh5 = NULL;
                const double* kv5 = _ag_operand(node, 1, &ksz5, &knd5, &ksh5);
                int64_t vsz5 = 0, vnd5 = 0; const int64_t* vsh5 = NULL;
                const double* vv5 = _ag_operand(node, 2, &vsz5, &vnd5, &vsh5);
                int64_t hd5 = node->extra ? ((const int64_t*)node->extra)[0] : 0;
                int64_t Tq5 = 0, Tk5 = 0, Dq5 = 0, Dk5 = 0;
                if (qv5 && kv5 && vv5 && _attn_dims(qnd5, qsh5, knd5, ksh5, vnd5, vsh5, hd5, &Tq5, &Tk5, &Dq5, &Dk5)) {
                    const double* mv5 = NULL;
                    int has_mask5 = 0;
                    if (node->n_inputs > 3) {
                        int64_t msz5 = 0, mnd5 = 0; const int64_t* msh5 = NULL;
                        mv5 = _ag_operand(node, 3, &msz5, &mnd5, &msh5);
                        if (mv5 && mnd5 == 2 && msz5 == Tq5 * Tk5) has_mask5 = 1;
                    }
                    double* dq5 = (double*)calloc((size_t)qsz5, sizeof(double));
                    double* dk5 = (double*)calloc((size_t)ksz5, sizeof(double));
                    double* dv5 = (double*)calloc((size_t)vsz5, sizeof(double));
                    if (dq5 && dk5 && dv5) {
                        _attn_bwd_all(qv5, kv5, vv5, mv5, has_mask5, grad_out, Tq5, Tk5, Dq5, Dk5, hd5, dq5, dk5, dv5);
                        gk = (k == 1) ? dk5 : dv5;
                        nk = (k == 1) ? ksz5 : vsz5;
                        gk_owned = 1; _handled = 1;
                        free(dq5);
                        if (k == 1) free(dv5); else free(dk5);
                    } else { free(dq5); free(dk5); free(dv5); }
                }
            } else if (node->op == AG_ROPE && k >= 1) {
                continue; // cos/sin are constant operands
            } else if (node->op == AG_EMBEDDING && k == 1) {
                continue; // indices are not differentiable: no chain to accumulate
            }
            if (!_handled && k == 1 && node->n_inputs == 2) {
                if (node->op == AG_SUB) {
                    // d(a-b)/db = -1, so the second chain negates.
                    gk = (double*)malloc((size_t)n_grad * sizeof(double));
                    if (!gk) { gk = grad_inputs; }
                    else {
                        gk_owned = 1;
                        for (int64_t i = 0; i < n_grad; i++) gk[i] = -grad_inputs[i];
                    }
                }
                if (node->op == AG_MUL) {
                    int64_t asz = 0, and_ = 0; const int64_t* ash = NULL;
                    const double* av = _ag_operand(node, 0, &asz, &and_, &ash);
                    (void)av; (void)asz; (void)and_; (void)ash;
                    gk = (double*)malloc((size_t)n_grad * sizeof(double));
                    if (!gk) { gk = grad_inputs; }
                    else {
                        gk_owned = 1;
                        int _ao = 0;
                        const double* avf = _ag_expand_operand(node, 0, n_grad, &_ao);
                        if (!(_ag_all_f32(node) && avf && flint_metal_mul_bwd(grad_out, avf, gk, n_grad)))
                            for (int64_t i = 0; i < n_grad; i++)
                                gk[i] = avf ? grad_out[i] * avf[i] : grad_out[i];
                        if (_ao) free((void*)avf);
                    }
                } else if (node->op == AG_MATMUL) {
                    int64_t* shp = (int64_t*)node->extra;
                    int64_t M = shp ? shp[0] : 0, K = shp ? shp[1] : 0, N = shp ? shp[2] : 0;
                    int64_t asz = 0, and_ = 0; const int64_t* ash = NULL;
                    const double* av = _ag_operand(node, 0, &asz, &and_, &ash);
                    if (M > 0 && K > 0 && N > 0 && av) {
                        nk = K * N;
                        gk = (double*)calloc((size_t)nk, sizeof(double));
                        if (gk) {
                            gk_owned = 1;
                            if (!(_ag_all_f32(node) && flint_metal_matmul_gradB(grad_out, av, gk, M, K, N)))
                                for (int64_t kk = 0; kk < K; kk++)
                                    for (int64_t j = 0; j < N; j++) {
                                        double s = 0.0;
                                        for (int64_t i2 = 0; i2 < M; i2++) s += av[i2 * K + kk] * grad_out[i2 * N + j];
                                        gk[kk * N + j] = s;
                                    }
                        } else { gk = grad_inputs; nk = n_grad; }
                    } else { gk = grad_inputs; nk = n_grad; }
                }
            }
            if (!input_node) {
                FlintTensor* leaf = _ag_reg_get(node->input_ids[k]);
                if (leaf) {
                    // Reduce to the operand's shape before accumulating.
                    // A broadcast operand (a bias row added across every row of
                    // an (H x N) tensor) receives the same gradient once per
                    // position it was broadcast to, so summing is required --
                    // without it every bias gradient came out divided by N,
                    // which is enough to make training diverge.
                    // Compare against the LEAF's own shape rather than the
                    // recorded operand snapshot: when an operand was broadcast,
                    // the snapshot already has the expanded size, so it cannot
                    // distinguish "same shape" from "was broadcast".
                    int64_t lsz = leaf->size;
                    if (lsz > 0 && lsz < nk) {
                        double* red = _ag_reduce_broadcast(node, gk, nk, leaf);
                        if (red) {
                            _acc_grad(leaf, red, lsz);
                            free(red);
                            if (gk_owned) free(gk);
                            continue;
                        }
                    }
                    _acc_grad(leaf, gk, nk);
                }
                if (gk_owned) free(gk);
                continue;
            }
            // A repeated input (ag_mul(d, d)) must contribute BOTH chains, but
            // it must be traversed ONCE. Pushing the node twice made it pop
            // twice, so _acc_grad ran twice on the same leaf and the gradient
            // came out at 4x instead of 2x (caught by the finite-difference
            // check). When this input was already scheduled, merge the chain
            // into that pending buffer instead of adding a second work item.
            int dup = -1;
            for (int j = 0; j < stack_size; j++) {
                if (stack[j] == input_node) { dup = j; break; }
            }
            if (dup >= 0) {
                // The pending entry has the length its own chain needs; merge
                // element-wise over the shorter length, which is what the
                // same-input case always is (both chains have equal length).
                double* pend = grad_stack[dup];
                for (int64_t i = 0; i < n_grad && i < nk; i++) pend[i] += gk[i];
                if (gk_owned) free(gk);
                continue;
            }
            if (stack_size == stack_cap && stack_cap < AG_STACK_MAX) {
                int ncap = stack_cap * 2;
                AGNode** ns = (AGNode**)realloc(stack, (size_t)ncap * sizeof(AGNode*));
                double** ng = (double**)realloc(grad_stack, (size_t)ncap * sizeof(double*));
                if (ns) stack = ns;
                if (ng) grad_stack = ng;
                if (ns && ng) stack_cap = ncap;
            }
            if (stack_size < stack_cap) {
                stack[stack_size] = input_node;
                double* g = malloc((size_t)nk * sizeof(double));
                if (!g) { if (gk_owned) free(gk); break; }
                memcpy(g, gk, (size_t)nk * sizeof(double));
                grad_stack[stack_size] = g;
                stack_size++;
            }
            if (gk_owned) free(gk);
        }

        free(grad_out);
        if (grad_inputs && grad_inputs_owned) free(grad_inputs);
    }

    free(stack);
    free(grad_stack);
    #undef AG_STACK_INIT
    #undef AG_STACK_MAX
}

void* ag_tensor_of(int64_t grad_id) { return _ag_reg_get(grad_id); }
void* ag_find_node(int64_t output_id) { return _find_node(output_id); }

double* ag_get_grad(int64_t grad_id) {
    FlintTensor* t = _ag_reg_get(grad_id);
    return t ? t->grad : NULL;
}

// The grad_id an ag_* op assigned to its output.
//
// ag_matmul and friends set grad_id on the tensor they return, but the caller
// has no way to read it back: re-tracking with ag_track_tensor allocates a
// SECOND id and orphans the recorded node, so ag_backward finds nothing and the
// gradient stays zero. Callers need this to name the node they want to
// differentiate from.
// Read one gradient element.
//
// The `double*` ag_get_grad returns cannot be indexed from Flint: `ptr[i]` is
// defined as string indexing (an i8 load guarded by flint_str_length), so
// `g[0]` reads the gradient buffer as if it were a NUL-terminated string and
// traps on the length check. Exposing the element read as a call keeps the
// language unchanged and makes gradients actually reachable.
double ag_grad_at(int64_t grad_id, int64_t idx) {
    FlintTensor* t = _ag_reg_get(grad_id);
    if (!t || !t->grad) return 0.0;
    if (idx < 0 || idx >= t->size) {
        fprintf(stderr, "ag_grad_at: index %lld out of bounds for length %lld\n",
                (long long)idx, (long long)t->size);
        return 0.0;
    }
    return t->grad[idx];
}

// Elements in a tracked tensor's gradient buffer.
int64_t ag_grad_len(int64_t grad_id) {
    FlintTensor* t = _ag_reg_get(grad_id);
    return (t && t->grad) ? t->size : 0;
}

int64_t ag_grad_id(void* tensor) {
    if (!tensor) return -1;
    FlintTensor* t = _as_tensor(tensor);
    return t->grad_id;
}

void ag_zero_grad(int64_t grad_id) {
    FlintTensor* t = _ag_reg_get(grad_id);
    if (t && t->grad)
        memset(t->grad, 0, (size_t)t->size * sizeof(double));
}

// =========================================================================

// Broadcast-aware tape helpers (Batch 5). Gradient chains are always the
// full broadcast-output size; operand snapshots keep their own size, so
// rules expand operands to the output shape (forward values) and reduce
// leaf gradients back to the leaf shape (summing over broadcast positions
// by true index mapping, not contiguous-run assumptions).
static double _ag_extra_double(AGNode* node, double dflt) {
    return node->extra ? ((double*)node->extra)[0] : dflt;
}

static int64_t* _ag_out_shape(AGNode* node, int64_t* ndim_out) {
    int64_t nd0 = node->value_ndims ? node->value_ndims[0] : 0;
    const int64_t* sh0 = _ag_shape_of(node, 0);
    if (!sh0 || nd0 <= 0) {
        int64_t* r = (int64_t*)malloc(sizeof(int64_t));
        r[0] = 1; *ndim_out = 1; return r;
    }
    if (node->n_inputs < 2 || node->op == AG_MATMUL) {
        int64_t* r = (int64_t*)malloc((size_t)nd0 * sizeof(int64_t));
        memcpy(r, sh0, (size_t)nd0 * sizeof(int64_t));
        *ndim_out = nd0; return r;
    }
    int64_t nd1 = node->value_ndims ? node->value_ndims[1] : 0;
    const int64_t* sh1 = _ag_shape_of(node, 1);
    int64_t* r = _broadcast_shape(nd0, (int64_t*)sh0, nd1, (int64_t*)sh1, ndim_out);
    if (!r) {
        r = (int64_t*)malloc((size_t)nd0 * sizeof(int64_t));
        memcpy(r, sh0, (size_t)nd0 * sizeof(int64_t));
        *ndim_out = nd0;
    }
    return r;
}

static const double* _ag_expand_operand(AGNode* node, int idx, int64_t flat_n, int* owned_out) {
    *owned_out = 0;
    int64_t sz = 0, nd = 0; const int64_t* sh = NULL;
    const double* snap = _ag_operand(node, idx, &sz, &nd, &sh);
    if (!snap) return NULL;
    int64_t out_nd = 0;
    int64_t* out_sh = _ag_out_shape(node, &out_nd);
    int same = (sz == flat_n && nd == out_nd);
    if (same) for (int64_t d = 0; d < nd; d++) if (sh[d] != out_sh[d]) { same = 0; break; }
    if (same) { free(out_sh); return snap; }
    double* buf = (double*)malloc((size_t)flat_n * sizeof(double));
    if (!buf) { free(out_sh); return NULL; }
    int64_t st_stack[32]; int64_t* st = st_stack; int64_t* heap = NULL;
    if (nd > 32) { heap = (int64_t*)malloc((size_t)nd * sizeof(int64_t)); st = heap; }
    _strides_of(nd, sh, st);
    for (int64_t i = 0; i < flat_n; i++)
        buf[i] = snap[_bcast_map(i, out_nd, out_sh, nd, sh, st)];
    free(heap); free(out_sh);
    *owned_out = 1;
    return buf;
}

static double* _ag_reduce_broadcast(AGNode* node, const double* gk, int64_t nk, FlintTensor* leaf) {
    int64_t out_nd = 0;
    int64_t* out_sh = _ag_out_shape(node, &out_nd);
    double* red = (double*)calloc((size_t)(leaf->size > 0 ? leaf->size : 1), sizeof(double));
    if (!red) { free(out_sh); return NULL; }
    int64_t st_stack[32]; int64_t* st = st_stack; int64_t* heap = NULL;
    if (leaf->ndim > 32) { heap = (int64_t*)malloc((size_t)leaf->ndim * sizeof(int64_t)); st = heap; }
    _strides_of(leaf->ndim, leaf->shape, st);
    for (int64_t i = 0; i < nk; i++)
        red[_bcast_map(i, out_nd, out_sh, leaf->ndim, leaf->shape, st)] += gk[i];
    free(heap); free(out_sh);
    return red;
}

static double _get_d(FlintTensor* t, int64_t i) {
    return (t->dtype == FLT_F32) ? (double)t->data32[i] : t->data[i];
}
static void _set_d(FlintTensor* t, int64_t i, double v) {
    if (t->dtype == FLT_F32) t->data32[i] = (float)v;
    else t->data[i] = v;
}

static void* _fwd_cross_entropy(void* logits_, void* target_) {
    FlintTensor* lg = _as_tensor(logits_);
    FlintTensor* tg = _as_tensor(target_);
    if (!lg || !tg || lg->size != tg->size || lg->ndim < 1) { fprintf(stderr, "cross_entropy: shape mismatch\n"); return NULL; }
    int64_t cols = lg->shape[lg->ndim - 1];
    int64_t rows = cols > 0 ? lg->size / cols : 0;
    if (rows <= 0) return NULL;
    double total = 0.0;
    for (int64_t r = 0; r < rows; r++) {
        double mx = _get_d(lg, r * cols);
        for (int64_t j = 1; j < cols; j++) mx = fmax(mx, _get_d(lg, r * cols + j));
        double se = 0.0;
        for (int64_t j = 0; j < cols; j++) se += exp(_get_d(lg, r * cols + j) - mx);
        double lse = mx + log(se);
        for (int64_t j = 0; j < cols; j++)
            total += _get_d(tg, r * cols + j) * (lse - _get_d(lg, r * cols + j));
    }
    int64_t shape[2] = {1, 1};
    FlintTensor* out = _alloc(2, shape, lg->dtype == FLT_F32);
    if (out) _set_d(out, 0, total / (double)rows);
    return out;
}

static void* _fwd_bce(void* pred_, void* target_) {
    FlintTensor* pr = _as_tensor(pred_);
    FlintTensor* tg = _as_tensor(target_);
    if (!pr || !tg || pr->size != tg->size || pr->size <= 0) { fprintf(stderr, "bce: shape mismatch\n"); return NULL; }
    double total = 0.0;
    for (int64_t i = 0; i < pr->size; i++) {
        double p = _get_d(pr, i);
        double pc = p < 1e-7 ? 1e-7 : (p > 1.0 - 1e-7 ? 1.0 - 1e-7 : p);
        double y = _get_d(tg, i);
        total += -(y * log(pc) + (1.0 - y) * log(1.0 - pc));
    }
    int64_t shape[2] = {1, 1};
    FlintTensor* out = _alloc(2, shape, pr->dtype == FLT_F32);
    if (out) _set_d(out, 0, total / (double)pr->size);
    return out;
}

// ---- Batch 10: MSE / MAE / Huber / dropout / conv2d forwards ---------------
// Elementwise losses share the BCE shape contract: equal sizes, scalar
// {1,1} output, target is a non-differentiable operand.
static int _loss_shapes_ok(FlintTensor* p, FlintTensor* t, const char* name) {
    if (!p || !t || p->size != t->size || p->size <= 0) {
        fprintf(stderr, "%s: shape mismatch\n", name); return 0;
    }
    return 1;
}
static void* _fwd_mse(void* pred_, void* target_) {
    FlintTensor* pr = _as_tensor(pred_);
    FlintTensor* tg = _as_tensor(target_);
    if (!_loss_shapes_ok(pr, tg, "mse")) return NULL;
    double total = 0.0;
    for (int64_t i = 0; i < pr->size; i++) { double d = _get_d(pr, i) - _get_d(tg, i); total += d * d; }
    int64_t shape[2] = {1, 1};
    FlintTensor* out = _alloc(2, shape, pr->dtype == FLT_F32);
    if (out) _set_d(out, 0, total / (double)pr->size);
    return out;
}
static void* _fwd_mae(void* pred_, void* target_) {
    FlintTensor* pr = _as_tensor(pred_);
    FlintTensor* tg = _as_tensor(target_);
    if (!_loss_shapes_ok(pr, tg, "mae")) return NULL;
    double total = 0.0;
    for (int64_t i = 0; i < pr->size; i++) total += fabs(_get_d(pr, i) - _get_d(tg, i));
    int64_t shape[2] = {1, 1};
    FlintTensor* out = _alloc(2, shape, pr->dtype == FLT_F32);
    if (out) _set_d(out, 0, total / (double)pr->size);
    return out;
}
static void* _fwd_huber(void* pred_, void* target_, double delta) {
    FlintTensor* pr = _as_tensor(pred_);
    FlintTensor* tg = _as_tensor(target_);
    if (!_loss_shapes_ok(pr, tg, "huber")) return NULL;
    if (!(delta > 0.0) || !isfinite(delta)) { fprintf(stderr, "huber: delta must be positive and finite\n"); return NULL; }
    double total = 0.0;
    for (int64_t i = 0; i < pr->size; i++) {
        double d = _get_d(pr, i) - _get_d(tg, i), ad = fabs(d);
        total += (ad <= delta) ? 0.5 * d * d : delta * (ad - 0.5 * delta);
    }
    int64_t shape[2] = {1, 1};
    FlintTensor* out = _alloc(2, shape, pr->dtype == FLT_F32);
    if (out) _set_d(out, 0, total / (double)pr->size);
    return out;
}
// Dropout forward from a recorded mask of per-element scales (0 or
// 1/(1-p)). A NULL mask is the identity (eval-mode replay).
static void* _fwd_dropout_mask(void* in_, const double* mask) {
    FlintTensor* in = _as_tensor(in_);
    if (!in) return NULL;
    FlintTensor* out = _as_tensor(flt_clone(in));
    if (!out) return NULL;
    if (mask) for (int64_t i = 0; i < in->size; i++) _set_d(out, i, _get_d(in, i) * mask[i]);
    return out;
}
// Conv forward with shape sanity: a bias whose size is not OC (e.g. the
// placeholder a checkpoint restore builds for a NULL bias operand) is
// treated as no bias rather than read out of bounds.
static void* _fwd_conv2d(void* in, void* w, void* bias, int64_t stride, int64_t padding) {
    FlintTensor* iw = _as_tensor(in);
    FlintTensor* ww = _as_tensor(w);
    if (!iw || !ww || iw->ndim != 4 || ww->ndim != 4) { fprintf(stderr, "conv2d: need 4D input and weights\n"); return NULL; }
    if (stride < 1 || padding < 0) { fprintf(stderr, "conv2d: stride>=1 and padding>=0 required\n"); return NULL; }
    if (ww->shape[1] != iw->shape[1]) { fprintf(stderr, "conv2d: weight/input channel mismatch\n"); return NULL; }
    void* b = bias;
    if (b) {
        FlintTensor* bt = _as_tensor(b);
        if (!bt || bt->size != ww->shape[0]) b = NULL;
    }
    return flt_conv2d(in, w, b, stride, padding);
}

// ---- Batch 11: attention (2-D, internal head split) + RoPE -----------------
// q (Tq,Dq), k/v (Tk,Dk). Hq = Dq/head_dim, Hk = Dk/head_dim, Hq % Hk == 0
// (GQA repeat). Per head: softmax(QK^T/sqrt(Dh) + mask) @ V, heads
// concatenated back to (Tq,Dq). Optional additive mask (Tq,Tk).
static int _attn_dims(int64_t qnd, const int64_t* qsh, int64_t knd, const int64_t* ksh,
                      int64_t vnd, const int64_t* vsh, int64_t hd,
                      int64_t* Tq, int64_t* Tk, int64_t* Dq, int64_t* Dk) {
    if (qnd != 2 || knd != 2 || vnd != 2 || hd <= 0) return 0;
    if (qsh[0] <= 0 || qsh[1] <= 0 || ksh[0] <= 0 || ksh[1] <= 0) return 0;
    if (vsh[0] != ksh[0] || vsh[1] != ksh[1]) return 0;
    if (qsh[1] % hd != 0 || ksh[1] % hd != 0) return 0;
    int64_t Hq = qsh[1] / hd, Hk = ksh[1] / hd;
    if (Hk <= 0 || Hq % Hk != 0) return 0;
    *Tq = qsh[0]; *Tk = ksh[0]; *Dq = qsh[1]; *Dk = ksh[1];
    return 1;
}
static void* _fwd_attention(void* q_, void* k_, void* v_, void* mask_, int64_t hd) {
    FlintTensor* q = _as_tensor(q_);
    FlintTensor* k = _as_tensor(k_);
    FlintTensor* v = _as_tensor(v_);
    FlintTensor* mask = mask_ ? _as_tensor(mask_) : NULL;
    int64_t Tq = 0, Tk = 0, Dq = 0, Dk = 0;
    if (!q || !k || !v ||
        !_attn_dims(q->ndim, q->shape, k->ndim, k->shape, v->ndim, v->shape, hd, &Tq, &Tk, &Dq, &Dk)) {
        fprintf(stderr, "attention: bad shapes (need 2-D q/k/v, head_dim dividing D)\n");
        return NULL;
    }
    if (mask && (mask->ndim != 2 || mask->shape[0] != Tq || mask->shape[1] != Tk)) {
        fprintf(stderr, "attention: mask shape must be (Tq,Tk)\n");
        return NULL;
    }
    int64_t Hq = Dq / hd, Hk = Dk / hd, rep = Hq / Hk;
    double scale = 1.0 / sqrt((double)hd);
    FlintTensor* out = _alloc(2, q->shape, q->dtype == FLT_F32);
    if (!out) return NULL;
    // Batch 12: fused Metal SDPA forward for all-f32 operands.
    if (q->dtype == FLT_F32 && k->dtype == FLT_F32 && v->dtype == FLT_F32 &&
        (!mask || mask->dtype == FLT_F32) &&
        flint_metal_attention(q, k, v, mask, out, hd)) {
        return out;
    }
    double* S = (double*)malloc((size_t)Tq * (size_t)Tk * sizeof(double));
    if (!S) { flt_destroy(out); return NULL; }
    for (int64_t h = 0; h < Hq; h++) {
        int64_t hk = h / rep;
        for (int64_t i = 0; i < Tq; i++) {
            double mx = -1e300;
            for (int64_t j = 0; j < Tk; j++) {
                double acc = 0.0;
                for (int64_t d = 0; d < hd; d++)
                    acc += _get_d(q, i * Dq + h * hd + d) * _get_d(k, j * Dk + hk * hd + d);
                double s = acc * scale + (mask ? _get_d(mask, i * Tk + j) : 0.0);
                S[i * Tk + j] = s;
                if (s > mx) mx = s;
            }
            double se = 0.0;
            for (int64_t j = 0; j < Tk; j++) { S[i * Tk + j] = exp(S[i * Tk + j] - mx); se += S[i * Tk + j]; }
            for (int64_t j = 0; j < Tk; j++) S[i * Tk + j] /= se;
        }
        for (int64_t i = 0; i < Tq; i++)
            for (int64_t d = 0; d < hd; d++) {
                double acc = 0.0;
                for (int64_t j = 0; j < Tk; j++)
                    acc += S[i * Tk + j] * _get_d(v, j * Dk + hk * hd + d);
                _set_d(out, i * Dq + h * hd + d, acc);
            }
    }
    free(S);
    return out;
}
// Full dQ/dK/dV on snapshot doubles (outputs pre-zeroed by caller).
static void _attn_bwd_all(const double* qv, const double* kv, const double* vv,
                          const double* mv, int has_mask, const double* gout,
                          int64_t Tq, int64_t Tk, int64_t Dq, int64_t Dk, int64_t hd,
                          double* dq, double* dk, double* dv) {
    int64_t Hq = Dq / hd, Hk = Dk / hd, rep = Hq / Hk;
    double scale = 1.0 / sqrt((double)hd);
    double* P = (double*)malloc((size_t)Tq * (size_t)Tk * sizeof(double));
    double* dP = (double*)malloc((size_t)Tq * (size_t)Tk * sizeof(double));
    if (!P || !dP) { free(P); free(dP); return; }
    for (int64_t h = 0; h < Hq; h++) {
        int64_t hk = h / rep;
        for (int64_t i = 0; i < Tq; i++) {
            double mx = -1e300;
            for (int64_t j = 0; j < Tk; j++) {
                double acc = 0.0;
                for (int64_t d = 0; d < hd; d++)
                    acc += qv[i * Dq + h * hd + d] * kv[j * Dk + hk * hd + d];
                double s = acc * scale + (has_mask ? mv[i * Tk + j] : 0.0);
                P[i * Tk + j] = s;
                if (s > mx) mx = s;
            }
            double se = 0.0;
            for (int64_t j = 0; j < Tk; j++) { P[i * Tk + j] = exp(P[i * Tk + j] - mx); se += P[i * Tk + j]; }
            for (int64_t j = 0; j < Tk; j++) P[i * Tk + j] /= se;
        }
        // dV += P^T @ dO ; dP = dO @ V^T
        for (int64_t j = 0; j < Tk; j++)
            for (int64_t d = 0; d < hd; d++) {
                double acc = 0.0;
                for (int64_t i = 0; i < Tq; i++)
                    acc += P[i * Tk + j] * gout[i * Dq + h * hd + d];
                dv[j * Dk + hk * hd + d] += acc;
            }
        for (int64_t i = 0; i < Tq; i++)
            for (int64_t j = 0; j < Tk; j++) {
                double acc = 0.0;
                for (int64_t d = 0; d < hd; d++)
                    acc += gout[i * Dq + h * hd + d] * vv[j * Dk + hk * hd + d];
                dP[i * Tk + j] = acc;
            }
        // dS = P * (dP - rowdot(dP, P)); dQ = dS@K * scale; dK += dS^T@Q * scale
        for (int64_t i = 0; i < Tq; i++) {
            double rs = 0.0;
            for (int64_t j = 0; j < Tk; j++) rs += dP[i * Tk + j] * P[i * Tk + j];
            for (int64_t j = 0; j < Tk; j++) P[i * Tk + j] *= (dP[i * Tk + j] - rs); // now dS
        }
        for (int64_t i = 0; i < Tq; i++)
            for (int64_t d = 0; d < hd; d++) {
                double acc = 0.0;
                for (int64_t j = 0; j < Tk; j++)
                    acc += P[i * Tk + j] * kv[j * Dk + hk * hd + d];
                dq[i * Dq + h * hd + d] += acc * scale;
            }
        for (int64_t j = 0; j < Tk; j++)
            for (int64_t d = 0; d < hd; d++) {
                double acc = 0.0;
                for (int64_t i = 0; i < Tq; i++)
                    acc += P[i * Tk + j] * qv[i * Dq + h * hd + d];
                dk[j * Dk + hk * hd + d] += acc * scale;
            }
    }
    free(P);
    free(dP);
}
// RoPE: interleaved pair rotation inside each head_dim block of a 2-D
// (T,D) tensor. cos/sin are (T, head_dim/2), shared across heads.
static int _rope_dims(FlintTensor* x, FlintTensor* c, FlintTensor* s, int64_t hd,
                      int64_t* T, int64_t* D) {
    if (!x || !c || !s || x->ndim != 2 || hd <= 0 || (hd % 2) != 0) return 0;
    if (x->shape[1] % hd != 0) return 0;
    if (c->ndim != 2 || s->ndim != 2) return 0;
    if (c->shape[0] != x->shape[0] || c->shape[1] != hd / 2) return 0;
    if (s->shape[0] != x->shape[0] || s->shape[1] != hd / 2) return 0;
    *T = x->shape[0];
    *D = x->shape[1];
    return 1;
}
static void* _fwd_rope(void* x_, void* cos_, void* sin_, int64_t hd) {
    FlintTensor* x = _as_tensor(x_);
    FlintTensor* c = _as_tensor(cos_);
    FlintTensor* s = _as_tensor(sin_);
    int64_t T = 0, D = 0;
    if (!_rope_dims(x, c, s, hd, &T, &D)) {
        fprintf(stderr, "rope: bad shapes (need x (T,D), cos/sin (T,head_dim/2))\n");
        return NULL;
    }
    FlintTensor* out = _alloc(2, x->shape, x->dtype == FLT_F32);
    if (!out) return NULL;
    int64_t half = hd / 2, nheads = D / hd;
    for (int64_t t = 0; t < T; t++)
        for (int64_t h = 0; h < nheads; h++)
            for (int64_t i = 0; i < half; i++) {
                int64_t b = h * hd + 2 * i;
                double x0 = _get_d(x, t * D + b), x1 = _get_d(x, t * D + b + 1);
                double co = _get_d(c, t * half + i), si = _get_d(s, t * half + i);
                _set_d(out, t * D + b, x0 * co - x1 * si);
                _set_d(out, t * D + b + 1, x1 * co + x0 * si);
            }
    return out;
}


static void* _fwd_embedding(void* table_, void* idx_) {
    FlintTensor* tb = _as_tensor(table_);
    FlintTensor* ix = _as_tensor(idx_);
    if (!tb || !ix || tb->ndim != 2) { fprintf(stderr, "embedding: table must be 2D\n"); return NULL; }
    int64_t rows = tb->shape[0], dim = tb->shape[1];
    for (int64_t k = 0; k < ix->size; k++) {
        double v = _get_d(ix, k);
        int64_t iv = (int64_t)v;
        if ((double)iv != v || iv < 0 || iv >= rows) {
            fprintf(stderr, "embedding: index out of range\n");
            return NULL;
        }
    }
    int64_t shape[2] = {ix->size, dim};
    FlintTensor* out = _alloc(2, shape, tb->dtype == FLT_F32);
    if (!out) return NULL;
    for (int64_t k = 0; k < ix->size; k++) {
        int64_t iv = (int64_t)_get_d(ix, k);
        for (int64_t d = 0; d < dim; d++)
            _set_d(out, k * dim + d, _get_d(tb, iv * dim + d));
    }
    return out;
}


static void* _fwd_layernorm(void* x_, void* g_, void* b_, double eps) {
    FlintTensor* x = _as_tensor(x_);
    FlintTensor* g = _as_tensor(g_);
    FlintTensor* b = _as_tensor(b_);
    if (!x || x->ndim != 2) { fprintf(stderr, "layernorm: need 2D input\n"); return NULL; }
    int64_t rows = x->shape[0], cols = x->shape[1];
    if (cols <= 0) return NULL;
    FlintTensor* out = _alloc(2, x->shape, x->dtype == FLT_F32);
    if (!out) return NULL;
    for (int64_t r = 0; r < rows; r++) {
        double mean = 0.0, var = 0.0;
        for (int64_t j = 0; j < cols; j++) mean += _get_d(x, r * cols + j);
        mean /= (double)cols;
        for (int64_t j = 0; j < cols; j++) { double dv = _get_d(x, r * cols + j) - mean; var += dv * dv; }
        var /= (double)cols;
        double inv = 1.0 / sqrt(var + eps);
        for (int64_t j = 0; j < cols; j++) {
            double gain = g ? _get_d(g, j % (g->size > 0 ? g->size : 1)) : 1.0;
            double bias = b ? _get_d(b, j % (b->size > 0 ? b->size : 1)) : 0.0;
            _set_d(out, r * cols + j, (_get_d(x, r * cols + j) - mean) * inv * gain + bias);
        }
    }
    return out;
}

static void* _fwd_rmsnorm(void* x_, void* g_, double eps) {
    FlintTensor* x = _as_tensor(x_);
    FlintTensor* g = _as_tensor(g_);
    if (!x || x->ndim != 2) { fprintf(stderr, "rmsnorm: need 2D input\n"); return NULL; }
    int64_t rows = x->shape[0], cols = x->shape[1];
    if (cols <= 0) return NULL;
    FlintTensor* out = _alloc(2, x->shape, x->dtype == FLT_F32);
    if (!out) return NULL;
    for (int64_t r = 0; r < rows; r++) {
        double ms = 0.0;
        for (int64_t j = 0; j < cols; j++) { double xv = _get_d(x, r * cols + j); ms += xv * xv; }
        ms /= (double)cols;
        double inv = 1.0 / sqrt(ms + eps);
        for (int64_t j = 0; j < cols; j++) {
            double gain = g ? _get_d(g, j % (g->size > 0 ? g->size : 1)) : 1.0;
            _set_d(out, r * cols + j, _get_d(x, r * cols + j) * inv * gain);
        }
    }
    return out;
}

static void* _ag_wrap1(void* a, AGOpType op, void* out, void* extra) {
    FlintTensor* ta = _as_tensor(a);
    if (!out) { free(extra); return NULL; }
    if (ta && ta->grad_id >= 0) {
        FlintTensor* tout = _as_tensor(out);
        tout->grad_id = ag_next_id++;
        _ag_reg_set(tout->grad_id, tout);
        int64_t ids[1] = {ta->grad_id};
        void* tt[1] = {ta};
        ag_record_values(op, tout->grad_id, ids, 1, extra, (int)tout->size, tt);
    } else free(extra);
    return out;
}

static void* _ag_wrap2(void* a, void* b, AGOpType op, void* out, void* extra) {
    FlintTensor* ta = _as_tensor(a);
    FlintTensor* tb = _as_tensor(b);
    if (!out) { free(extra); return NULL; }
    if ((ta && ta->grad_id >= 0) || (tb && tb->grad_id >= 0)) {
        FlintTensor* tout = _as_tensor(out);
        tout->grad_id = ag_next_id++;
        _ag_reg_set(tout->grad_id, tout);
        int64_t ids[2] = {ta ? ta->grad_id : -1, tb ? tb->grad_id : -1};
        void* tt[2] = {ta, tb};
        ag_record_values(op, tout->grad_id, ids, 2, extra, (int)tout->size, tt);
    } else free(extra);
    return out;
}

static void* _ag_wrap3(void* a, void* b, void* c, AGOpType op, void* out, void* extra) {
    FlintTensor* ta = _as_tensor(a);
    FlintTensor* tb = _as_tensor(b);
    FlintTensor* tc = _as_tensor(c);
    if (!out) { free(extra); return NULL; }
    if ((ta && ta->grad_id >= 0) || (tb && tb->grad_id >= 0) || (tc && tc->grad_id >= 0)) {
        FlintTensor* tout = _as_tensor(out);
        tout->grad_id = ag_next_id++;
        _ag_reg_set(tout->grad_id, tout);
        int64_t ids[3] = {ta ? ta->grad_id : -1, tb ? tb->grad_id : -1, tc ? tc->grad_id : -1};
        void* tt[3] = {ta, tb, tc};
        ag_record_values(op, tout->grad_id, ids, 3, extra, (int)tout->size, tt);
    } else free(extra);
    return out;
}

static void* _ag_wrap4(void* a, void* b, void* c, void* d, AGOpType op, void* out, void* extra) {
    FlintTensor* ta = _as_tensor(a);
    FlintTensor* tb = _as_tensor(b);
    FlintTensor* tc = _as_tensor(c);
    FlintTensor* td = _as_tensor(d);
    if (!out) { free(extra); return NULL; }
    if ((ta && ta->grad_id >= 0) || (tb && tb->grad_id >= 0) || (tc && tc->grad_id >= 0) || (td && td->grad_id >= 0)) {
        FlintTensor* tout = _as_tensor(out);
        tout->grad_id = ag_next_id++;
        _ag_reg_set(tout->grad_id, tout);
        int64_t ids[4] = {ta ? ta->grad_id : -1, tb ? tb->grad_id : -1, tc ? tc->grad_id : -1, td ? td->grad_id : -1};
        void* tt[4] = {ta, tb, tc, td};
        ag_record_values(op, tout->grad_id, ids, 4, extra, (int)tout->size, tt);
    } else free(extra);
    return out;
}

void* ag_div(void* a, void* b) { return _ag_wrap2(a, b, AG_DIV, flt_div_tt(a, b), NULL); }
void* ag_sqrt(void* a) { return _ag_wrap1(a, AG_SQRT, flt_sqrt(a), NULL); }
void* ag_pow(void* a, double e) {
    double* ex = (double*)malloc(sizeof(double)); *ex = e;
    return _ag_wrap1(a, AG_POW, flt_pow(a, e), ex);
}
void* ag_transpose(void* a) { return _ag_wrap1(a, AG_TRANSPOSE, flt_transpose(a, 0, 1), NULL); }
void* ag_reshape2d(void* a, int64_t n0, int64_t n1) {
    int64_t shp[2] = {n0, n1};
    int64_t* ex = (int64_t*)malloc(2 * sizeof(int64_t));
    ex[0] = n0; ex[1] = n1;
    return _ag_wrap1(a, AG_RESHAPE, flt_reshape(a, 2, shp), ex);
}
void* ag_gelu(void* a) { return _ag_wrap1(a, AG_GELU, flt_gelu(a), NULL); }
void* ag_silu(void* a) { return _ag_wrap1(a, AG_SILU, flt_silu(a), NULL); }
void* ag_softmax(void* a) { return _ag_wrap1(a, AG_SOFTMAX, flt_softmax(a), NULL); }
void* ag_layernorm(void* x, void* g, void* b, double eps) {
    double* ex = (double*)malloc(sizeof(double)); *ex = eps;
    return _ag_wrap3(x, g, b, AG_LAYERNORM, _fwd_layernorm(x, g, b, eps), ex);
}
void* ag_rmsnorm(void* x, void* g, double eps) {
    double* ex = (double*)malloc(sizeof(double)); *ex = eps;
    return _ag_wrap2(x, g, AG_RMSNORM, _fwd_rmsnorm(x, g, eps), ex);
}
void* ag_cross_entropy(void* logits, void* target) {
    return _ag_wrap2(logits, target, AG_CROSS_ENTROPY, _fwd_cross_entropy(logits, target), NULL);
}
void* ag_bce(void* pred, void* target) {
    return _ag_wrap2(pred, target, AG_BCE, _fwd_bce(pred, target), NULL);
}
void* ag_embedding(void* table, void* idx) {
    return _ag_wrap2(table, idx, AG_EMBEDDING, _fwd_embedding(table, idx), NULL);
}
void* ag_mse(void* pred, void* target) {
    return _ag_wrap2(pred, target, AG_MSE, _fwd_mse(pred, target), NULL);
}
void* ag_mae(void* pred, void* target) {
    return _ag_wrap2(pred, target, AG_MAE, _fwd_mae(pred, target), NULL);
}
void* ag_huber(void* pred, void* target, double delta) {
    if (!(delta > 0.0) || !isfinite(delta)) { fprintf(stderr, "huber: delta must be positive and finite\n"); return NULL; }
    double* ex = (double*)malloc(sizeof(double)); if (!ex) return NULL; *ex = delta;
    return _ag_wrap2(pred, target, AG_HUBER, _fwd_huber(pred, target, delta), ex);
}
void* ag_dropout(void* a, double p) {
    FlintTensor* ta = _as_tensor(a);
    if (!ta || !isfinite(p) || p < 0.0 || p >= 1.0) { fprintf(stderr, "dropout: p must be in [0,1)\n"); return NULL; }
    double* mask = (double*)malloc((size_t)(ta->size > 0 ? ta->size : 1) * sizeof(double));
    if (!mask) return NULL;
    double keep = 1.0 / (1.0 - p);
    for (int64_t i = 0; i < ta->size; i++) mask[i] = (flint_rand_f64() < p) ? 0.0 : keep;
    // The mask rides in `extra` (owned by the node, freed at cleanup) so
    // backward and checkpoint-restore replay reuse this exact draw.
    return _ag_wrap1(a, AG_DROPOUT, _fwd_dropout_mask(a, mask), mask);
}
void* ag_attention(void* q, void* k, void* v, void* mask, int64_t head_dim) {
    int64_t* ex = (int64_t*)malloc(sizeof(int64_t));
    if (!ex) return NULL;
    *ex = head_dim;
    return _ag_wrap4(q, k, v, mask, AG_ATTENTION, _fwd_attention(q, k, v, mask, head_dim), ex);
}
void* ag_rope(void* x, void* cos_t, void* sin_t, int64_t head_dim) {
    int64_t* ex = (int64_t*)malloc(sizeof(int64_t));
    if (!ex) return NULL;
    *ex = head_dim;
    return _ag_wrap3(x, cos_t, sin_t, AG_ROPE, _fwd_rope(x, cos_t, sin_t, head_dim), ex);
}
static void* _fwd_pool2d(void* x_, int64_t k, int64_t stride, int want_max) {
    FlintTensor* x = _as_tensor(x_);
    if (!x || x->ndim != 4 || k < 1 || stride < 1) { fprintf(stderr, "pool2d: need 4-D input, k>=1, stride>=1\n"); return NULL; }
    int64_t OH = (x->shape[2] - k) / stride + 1;
    int64_t OW = (x->shape[3] - k) / stride + 1;
    if (OH <= 0 || OW <= 0) { fprintf(stderr, "pool2d: kernel larger than input\n"); return NULL; }
    return want_max ? flt_maxpool2d(x, k, stride) : flt_avgpool2d(x, k, stride);
}
void* ag_maxpool2d(void* x, int64_t k, int64_t stride) {
    int64_t* ex = (int64_t*)malloc(2 * sizeof(int64_t));
    if (!ex) return NULL;
    ex[0] = k; ex[1] = stride;
    return _ag_wrap1(x, AG_MAXPOOL2D, _fwd_pool2d(x, k, stride, 1), ex);
}
void* ag_avgpool2d(void* x, int64_t k, int64_t stride) {
    int64_t* ex = (int64_t*)malloc(2 * sizeof(int64_t));
    if (!ex) return NULL;
    ex[0] = k; ex[1] = stride;
    return _ag_wrap1(x, AG_AVGPOOL2D, _fwd_pool2d(x, k, stride, 0), ex);
}
void* ag_conv2d(void* in, void* w, void* bias, int64_t stride, int64_t padding) {
    int64_t* ex = (int64_t*)malloc(2 * sizeof(int64_t));
    if (!ex) return NULL;
    ex[0] = stride; ex[1] = padding;
    return _ag_wrap3(in, w, bias, AG_CONV2D, _fwd_conv2d(in, w, bias, stride, padding), ex);
}


void flt_elem_bin_into(void* a, void* b, void* out_, int64_t op) {
    FlintTensor* ta = _as_tensor(a);
    FlintTensor* tb = _as_tensor(b);
    FlintTensor* to = _as_tensor(out_);
    if (!ta || !tb || !to) return;
    int64_t a_stack[32], b_stack[32];
    int64_t *a_str = a_stack, *b_str = b_stack;
    int64_t *a_heap = NULL, *b_heap = NULL;
    if (ta->ndim > 32) { a_heap = (int64_t*)malloc((size_t)ta->ndim * sizeof(int64_t)); a_str = a_heap; }
    if (tb->ndim > 32) { b_heap = (int64_t*)malloc((size_t)tb->ndim * sizeof(int64_t)); b_str = b_heap; }
    _strides_of(ta->ndim, ta->shape, a_str);
    _strides_of(tb->ndim, tb->shape, b_str);
    for (int64_t i = 0; i < to->size; i++) {
        int64_t ai = _bcast_map(i, to->ndim, to->shape, ta->ndim, ta->shape, a_str);
        int64_t bi = _bcast_map(i, to->ndim, to->shape, tb->ndim, tb->shape, b_str);
        double av = (ta->dtype == FLT_F32) ? (double)ta->data32[ai] : ta->data[ai];
        double bv = (tb->dtype == FLT_F32) ? (double)tb->data32[bi] : tb->data[bi];
        double res = (op == 0) ? av + bv : (op == 1) ? av - bv : (op == 2) ? av * bv : (bv != 0.0 ? av / bv : 0.0);
        _set_d(to, i, res);
    }
    free(a_heap); free(b_heap);
}

void* ag_forward_node(int op_, void** inputs, int64_t n_inputs, void* extra) {
    (void)n_inputs;
    switch ((AGOpType)op_) {
        case AG_MATMUL: return flt_matmul(inputs[0], inputs[1]);
        case AG_ADD: return flt_add_tt(inputs[0], inputs[1]);
        case AG_SUB: return flt_sub_tt(inputs[0], inputs[1]);
        case AG_MUL: return flt_mul_tt(inputs[0], inputs[1]);
        case AG_DIV: return flt_div_tt(inputs[0], inputs[1]);
        case AG_NEG: return flt_neg(inputs[0]);
        case AG_EXP: return flt_exp(inputs[0]);
        case AG_LOG: return flt_log(inputs[0]);
        case AG_SQRT: return flt_sqrt(inputs[0]);
        case AG_POW: return flt_pow(inputs[0], extra ? ((double*)extra)[0] : 0.0);
        case AG_RELU: return flt_relu(inputs[0]);
        case AG_SIGMOID: return flt_sigmoid(inputs[0]);
        case AG_TANH: return flt_tanh(inputs[0]);
        case AG_GELU: return flt_gelu(inputs[0]);
        case AG_SILU: return flt_silu(inputs[0]);
        case AG_SOFTMAX: return flt_softmax(inputs[0]);
        case AG_TRANSPOSE: return flt_transpose(inputs[0], 0, 1);
        case AG_RESHAPE: return extra ? flt_reshape(inputs[0], 2, (int64_t*)extra) : NULL;
        case AG_LAYERNORM: return _fwd_layernorm(inputs[0], inputs[1], inputs[2], extra ? ((double*)extra)[0] : 1e-5);
        case AG_RMSNORM: return _fwd_rmsnorm(inputs[0], inputs[1], extra ? ((double*)extra)[0] : 1e-5);
        case AG_CROSS_ENTROPY: return _fwd_cross_entropy(inputs[0], inputs[1]);
        case AG_BCE: return _fwd_bce(inputs[0], inputs[1]);
        case AG_MSE: return _fwd_mse(inputs[0], inputs[1]);
        case AG_MAE: return _fwd_mae(inputs[0], inputs[1]);
        case AG_HUBER: return _fwd_huber(inputs[0], inputs[1], extra ? ((double*)extra)[0] : 1.0);
        case AG_DROPOUT: return _fwd_dropout_mask(inputs[0], (const double*)extra);
        case AG_CONV2D: return _fwd_conv2d(inputs[0], inputs[1], n_inputs > 2 ? inputs[2] : NULL, extra ? ((const int64_t*)extra)[0] : 1, extra ? ((const int64_t*)extra)[1] : 0);
        case AG_ATTENTION: return _fwd_attention(inputs[0], inputs[1], inputs[2], n_inputs > 3 ? inputs[3] : NULL, extra ? ((const int64_t*)extra)[0] : 0);
        case AG_ROPE: return _fwd_rope(inputs[0], inputs[1], inputs[2], extra ? ((const int64_t*)extra)[0] : 0);
        case AG_MAXPOOL2D: return _fwd_pool2d(inputs[0], extra ? ((const int64_t*)extra)[0] : 2, extra ? ((const int64_t*)extra)[1] : 2, 1);
        case AG_AVGPOOL2D: return _fwd_pool2d(inputs[0], extra ? ((const int64_t*)extra)[0] : 2, extra ? ((const int64_t*)extra)[1] : 2, 0);
        case AG_EMBEDDING: return _fwd_embedding(inputs[0], inputs[1]);
        case AG_SUM: case AG_MEAN: {
            FlintTensor* ta = _as_tensor(inputs[0]);
            void* out = flt_create_1d(1);
            if (!ta || !out) return out;
            double tot = 0.0;
            for (int64_t i = 0; i < ta->size; i++) tot += flt_get(ta, i);
            if (op_ == AG_MEAN) tot /= ta->size > 0 ? (double)ta->size : 1.0;
            _as_tensor(out)->data[0] = tot;
            return out;
        }
        default: return NULL;
    }
}


// ---- activation checkpointing (Batch 6) ---------------------------------------
// ag_checkpoint_segment(output) drops the operand snapshots of every
// segment-internal edge (operands whose creator is also in the segment),
// keeping only boundary operands. ag_backward restores them by replaying
// the segment forward (ag_forward_node) from the boundary snapshots, so
// peak snapshot memory between forward and backward shrinks while the
// gradients stay identical to the non-checkpointed tape.

static int _ag_in_set(AGNode** set, int64_t n, AGNode* node) {
    for (int64_t i = 0; i < n; i++) if (set[i] == node) return 1;
    return 0;
}

static AGNode** _ag_collect_segment(int64_t output_id, int64_t* n_out) {
    *n_out = 0;
    AGNode* root = _find_node(output_id);
    if (!root) return NULL;
    AGNode** set = NULL;
    int64_t n = 0, cap = 0;
    AGNode** stack = NULL;
    int64_t sn = 0, scap = 0;
    #define AG_PUSH(arr, cnt, cp, v) do { \
        if ((cnt) >= (cp)) { (cp) = (cp) ? (cp) * 2 : 16; (arr) = (AGNode**)realloc((arr), (size_t)(cp) * sizeof(AGNode*)); } \
        (arr)[(cnt)++] = (v); } while (0)
    AG_PUSH(stack, sn, scap, root);
    while (sn > 0) {
        AGNode* node = stack[--sn];
        if (!node || node->op == AG_EMPTY) continue;
        if (_ag_in_set(set, n, node)) continue;
        AG_PUSH(set, n, cap, node);
        for (int i = 0; i < node->n_inputs; i++) {
            AGNode* cr = _find_node(node->input_ids[i]);
            if (cr) AG_PUSH(stack, sn, scap, cr);
        }
    }
    free(stack);
    #undef AG_PUSH
    // Reorder into ag_graph (forward/topological) order.
    AGNode** ordered = (AGNode**)malloc((size_t)(n > 0 ? n : 1) * sizeof(AGNode*));
    int64_t m = 0;
    for (AGNode* node = ag_graph; node; node = node->next)
        if (_ag_in_set(set, n, node)) ordered[m++] = node;
    free(set);
    *n_out = m;
    return ordered;
}

static int _ag_op_supported(int op) {
    switch ((AGOpType)op) {
        case AG_MATMUL: case AG_ADD: case AG_SUB: case AG_MUL: case AG_DIV:
        case AG_NEG: case AG_EXP: case AG_LOG: case AG_SQRT: case AG_POW:
        case AG_RELU: case AG_SIGMOID: case AG_TANH: case AG_GELU: case AG_SILU:
        case AG_SOFTMAX: case AG_LAYERNORM: case AG_RMSNORM: case AG_CROSS_ENTROPY:
        case AG_BCE: case AG_EMBEDDING: case AG_TRANSPOSE: case AG_RESHAPE:
        case AG_MSE: case AG_MAE: case AG_HUBER: case AG_DROPOUT: case AG_CONV2D:
        case AG_ATTENTION: case AG_ROPE: case AG_MAXPOOL2D: case AG_AVGPOOL2D:
        case AG_SUM: case AG_MEAN:
            return 1;
        default: return 0;
    }
}

int ag_checkpoint_segment(int64_t output_id) {
    int64_t n = 0;
    AGNode** seg = _ag_collect_segment(output_id, &n);
    if (!seg || n == 0) { free(seg); return 0; }
    for (int64_t si = 0; si < n; si++) {
        if (!_ag_op_supported(seg[si]->op) || !seg[si]->values || seg[si]->n_inputs == 0) {
            free(seg);
            return 0;
        }
    }
    for (int64_t si = 0; si < n; si++) {
        AGNode* node = seg[si];
        int64_t* offs = (int64_t*)malloc((size_t)node->n_inputs * sizeof(int64_t));
        uint8_t* dropped = (uint8_t*)calloc((size_t)node->n_inputs, 1);
        int64_t kept = 0;
        int any = 0;
        for (int i = 0; i < node->n_inputs; i++) {
            AGNode* cr = _find_node(node->input_ids[i]);
            int in_seg = cr && _ag_in_set(seg, n, cr);
            int64_t sz = _ag_value_size(node, i);
            if (in_seg) { offs[i] = -1; dropped[i] = 1; any = 1; }
            else { offs[i] = kept; kept += sz; }
        }
        if (!any) { free(offs); free(dropped); continue; }
        double* nb = (double*)malloc((size_t)(kept > 0 ? kept : 1) * sizeof(double));
        if (!nb) { free(offs); free(dropped); continue; }
        int64_t oldoff = 0;
        for (int i = 0; i < node->n_inputs; i++) {
            int64_t sz = _ag_value_size(node, i);
            if (!dropped[i]) memcpy(nb + offs[i], node->values + oldoff, (size_t)sz * sizeof(double));
            oldoff += sz;
        }
        free(node->values);
        free(node->value_offsets);
        free(node->dropped);
        node->values = nb;
        node->value_offsets = offs;
        node->dropped = dropped;
    }
    if (ag_ckpt_n >= ag_ckpt_cap) {
        ag_ckpt_cap = ag_ckpt_cap ? ag_ckpt_cap * 2 : 8;
        ag_ckpt_segs = (int64_t*)realloc(ag_ckpt_segs, (size_t)ag_ckpt_cap * sizeof(int64_t));
    }
    ag_ckpt_segs[ag_ckpt_n++] = output_id;
    free(seg);
    return 1;
}

static int _ag_restore_segment(int64_t seg_output_id) {
    int64_t n = 0;
    AGNode** seg = _ag_collect_segment(seg_output_id, &n);
    if (!seg) return 0;
    FlintTensor** outs = (FlintTensor**)calloc((size_t)(n > 0 ? n : 1), sizeof(FlintTensor*));
    int ok = 1;
    for (int64_t si = 0; si < n && ok; si++) {
        AGNode* node = seg[si];
        int64_t ni = node->n_inputs > 0 ? node->n_inputs : 1;
        FlintTensor** ins = (FlintTensor**)calloc((size_t)ni, sizeof(FlintTensor*));
        int* owned_tmp = (int*)calloc((size_t)ni, sizeof(int));
        for (int i = 0; i < node->n_inputs && ok; i++) {
            AGNode* cr = _find_node(node->input_ids[i]);
            int cidx = -1;
            if (cr) for (int64_t j = 0; j < n; j++) if (seg[j] == cr) { cidx = (int)j; break; }
            if (cidx >= 0) {
                ins[i] = outs[cidx];
            } else {
                int64_t sz = 0, nd = 0; const int64_t* sh = NULL;
                const double* snap = _ag_operand(node, i, &sz, &nd, &sh);
                if (!snap) { ok = 0; break; }
                FlintTensor* bt = _alloc((int)nd, (int64_t*)sh, 0);
                if (!bt) { ok = 0; break; }
                if (sz > 0) memcpy(bt->data, snap, (size_t)sz * sizeof(double));
                ins[i] = bt;
                owned_tmp[i] = 1;
            }
        }
        FlintTensor* out = ok ? (FlintTensor*)ag_forward_node(node->op, (void**)ins, node->n_inputs, node->extra) : NULL;
        if (!out) ok = 0;
        else {
            outs[si] = out;
            if (node->value_offsets) {
                int64_t total = 0;
                for (int i = 0; i < node->n_inputs; i++) total += _ag_value_size(node, i);
                double* nb = (double*)malloc((size_t)(total > 0 ? total : 1) * sizeof(double));
                if (nb) {
                    int64_t off = 0;
                    for (int i = 0; i < node->n_inputs; i++) {
                        int64_t sz = _ag_value_size(node, i);
                        for (int64_t k = 0; k < sz; k++) nb[off + k] = flt_get(ins[i], k);
                        off += sz;
                    }
                    free(node->values);
                    node->values = nb;
                    free(node->value_offsets); node->value_offsets = NULL;
                    free(node->dropped); node->dropped = NULL;
                }
            }
        }
        for (int i = 0; i < ni; i++) if (owned_tmp[i] && ins[i]) flt_destroy(ins[i]);
        free(ins); free(owned_tmp);
    }
    for (int64_t si = 0; si < n; si++) if (outs[si]) flt_destroy(outs[si]);
    free(outs);
    free(seg);
    return ok;
}

static int _ag_restore_checkpointed(AGNode* root) {
    if (ag_ckpt_n <= 0 || !root) return 0;
    int64_t n = 0;
    AGNode** anc = _ag_collect_segment(root->output_id, &n);
    int restored = 0;
    if (anc) {
        for (int64_t s = 0; s < ag_ckpt_n; s++) {
            int found = 0;
            for (int64_t a = 0; a < n; a++) if (anc[a]->output_id == ag_ckpt_segs[s]) { found = 1; break; }
            if (found && _ag_restore_segment(ag_ckpt_segs[s])) restored = 1;
        }
        free(anc);
    }
    ag_ckpt_n = 0;
    return restored;
}

int64_t ag_snapshot_bytes(void) {
    int64_t total = 0;
    for (AGNode* node = ag_graph; node; node = node->next) {
        if (node->values) {
            for (int i = 0; i < node->n_inputs; i++) {
                if (node->value_offsets && node->value_offsets[i] < 0) continue;
                total += _ag_value_size(node, i) * (int64_t)sizeof(double);
            }
        }
        if (node->value_ndims)
            for (int i = 0; i < node->n_inputs; i++) total += node->value_ndims[i] * (int64_t)sizeof(int64_t);
        if (node->value_offsets) total += node->n_inputs * (int64_t)(sizeof(int64_t) + 1);
    }
    return total;
}

// High-level autograd ops (for Flint wrapper)
// =========================================================================
void* ag_matmul(void* a, void* b) {
    FlintTensor* ta = _as_tensor(a);
    FlintTensor* tb = _as_tensor(b);
    void* out = flt_matmul(a, b);
    if (ta->grad_id >= 0 || tb->grad_id >= 0) {
        int64_t ids[2] = {ta->grad_id, tb->grad_id};
        FlintTensor* tout = _as_tensor(out);
        tout->grad_id = ag_next_id++;
        _ag_reg_set(tout->grad_id, tout);
        // Store shapes for backward
        int64_t* shapes = malloc(4 * sizeof(int64_t));
        shapes[0] = ta->shape[0]; shapes[1] = ta->shape[1];
        shapes[2] = tb->shape[1]; shapes[3] = 0;
        void* t0[2] = { ta, tb };
        ag_record_values(AG_MATMUL, tout->grad_id, ids, 2, shapes, (int)tout->size, t0);
    }
    return out;
}

void* ag_add(void* a, void* b) {
    FlintTensor* ta = _as_tensor(a);
    FlintTensor* tb = _as_tensor(b);
    void* out = flt_add_tt(a, b);
    if (ta->grad_id >= 0 || tb->grad_id >= 0) {
        int64_t ids[2] = {ta->grad_id, tb->grad_id};
        FlintTensor* tout = _as_tensor(out);
        tout->grad_id = ag_next_id++;
        _ag_reg_set(tout->grad_id, tout);
        void* t1[2] = { ta, tb };
        ag_record_values(AG_ADD, tout->grad_id, ids, 2, NULL, (int)tout->size, t1);
    }
    return out;
}

// d(a - b)/da = 1, d(a - b)/db = -1
void* ag_sub(void* a, void* b) {
    FlintTensor* ta = _as_tensor(a);
    FlintTensor* tb = _as_tensor(b);
    void* out = flt_sub_tt(a, b);
    if (ta->grad_id >= 0 || tb->grad_id >= 0) {
        int64_t ids[2] = {ta->grad_id, tb->grad_id};
        FlintTensor* tout = _as_tensor(out);
        tout->grad_id = ag_next_id++;
        _ag_reg_set(tout->grad_id, tout);
        void* t[2] = { ta, tb };
        ag_record_values(AG_SUB, tout->grad_id, ids, 2, NULL, (int)tout->size, t);
    }
    return out;
}

// Sum over every element, producing a 1-element tensor so the result can stay
// on the tape. d(sum)/dx_i = 1 for all i, so backward is a broadcast of the
// incoming gradient -- the reduction the tape could not previously express.
void* ag_sum(void* a) {
    FlintTensor* ta = _as_tensor(a);
    int64_t sz = ta->size;
    void* out = flt_create_1d(1);
    FlintTensor* to = _as_tensor(out);
    // Read through flt_get: ta->data is NULL for an f32 tensor, and
    // accumulating through the widening accessor is exact.
    double total = 0.0;
    for (int64_t i = 0; i < sz; i++) total += flt_get(ta, i);
    to->data[0] = total;
    if (ta->grad_id >= 0) {
        to->grad_id = ag_next_id++;
        _ag_reg_set(to->grad_id, to);
        int64_t ids[1] = { ta->grad_id };
        void* t[1] = { ta };
        ag_record_values(AG_SUM, to->grad_id, ids, 1, NULL, (int)sz, t);
    }
    return out;
}

// Mean over every element. Same chain as sum, scaled by 1/n -- the scale is
// carried in extra so backward applies it without needing a divide node.
void* ag_mean(void* a) {
    FlintTensor* ta = _as_tensor(a);
    int64_t sz = ta->size > 0 ? ta->size : 1;
    void* out = flt_create_1d(1);
    FlintTensor* to = _as_tensor(out);
    double total = 0.0;
    for (int64_t i = 0; i < ta->size; i++) total += flt_get(ta, i);
    to->data[0] = total / (double)sz;
    if (ta->grad_id >= 0) {
        to->grad_id = ag_next_id++;
        _ag_reg_set(to->grad_id, to);
        int64_t ids[1] = { ta->grad_id };
        double* extra = (double*)malloc(sizeof(double));
        extra[0] = 1.0 / (double)sz;
        void* t[1] = { ta };
        ag_record_values(AG_MEAN, to->grad_id, ids, 1, extra, (int)sz, t);
    }
    return out;
}

// Seed the traversal with a uniform scalar. The common case is seeding a scalar
// loss with 1.0; ag_seed takes a whole tensor, which is awkward there.
void ag_seed_scalar(int64_t output_id, double v) {
    void* t = flt_create_1d(1);
    flt_set(t, 0, v);
    _ag_reg_set(output_id, _as_tensor(t));
    g_seed_tensor = _as_tensor(t);
    // The seed tensor must survive until backward consumes it.
    _ag_reg_set(output_id, _as_tensor(t));
}

void* ag_mul(void* a, void* b) {
    FlintTensor* ta = _as_tensor(a);
    FlintTensor* tb = _as_tensor(b);
    void* out = flt_mul_tt(a, b);
    if (ta->grad_id >= 0 || tb->grad_id >= 0) {
        int64_t ids[2] = {ta->grad_id, tb->grad_id};
        FlintTensor* tout = _as_tensor(out);
        tout->grad_id = ag_next_id++;
        _ag_reg_set(tout->grad_id, tout);
        void* t2[2] = { ta, tb };
        ag_record_values(AG_MUL, tout->grad_id, ids, 2, NULL, (int)tout->size, t2);
    }
    return out;
}

void* ag_relu(void* a) {
    FlintTensor* ta = _as_tensor(a);
    void* out = flt_relu(a);
    if (ta->grad_id >= 0) {
        int64_t ids[1] = {ta->grad_id};
        FlintTensor* tout = _as_tensor(out);
        tout->grad_id = ag_next_id++;
        _ag_reg_set(tout->grad_id, tout);
        void* t_ag_relu[1] = { ta };
        ag_record_values(AG_RELU, tout->grad_id, ids, 1, NULL, (int)tout->size, t_ag_relu);
    }
    return out;
}

void* ag_tanh(void* a) {
    FlintTensor* ta = _as_tensor(a);
    void* out = flt_tanh(a);
    if (ta->grad_id >= 0) {
        int64_t ids[1] = {ta->grad_id};
        FlintTensor* tout = _as_tensor(out);
        tout->grad_id = ag_next_id++;
        _ag_reg_set(tout->grad_id, tout);
        void* t_tanh[1] = { ta };
        ag_record_values(AG_TANH, tout->grad_id, ids, 1, NULL, (int)tout->size, t_tanh);
    }
    return out;
}

void* ag_log(void* a) {
    FlintTensor* ta = _as_tensor(a);
    void* out = flt_log(a);
    if (ta->grad_id >= 0) {
        int64_t ids[1] = {ta->grad_id};
        FlintTensor* tout = _as_tensor(out);
        tout->grad_id = ag_next_id++;
        _ag_reg_set(tout->grad_id, tout);
        void* t_log[1] = { ta };
        ag_record_values(AG_LOG, tout->grad_id, ids, 1, NULL, (int)tout->size, t_log);
    }
    return out;
}

void* ag_sigmoid(void* a) {
    FlintTensor* ta = _as_tensor(a);
    void* out = flt_sigmoid(a);
    if (ta->grad_id >= 0) {
        int64_t ids[1] = {ta->grad_id};
        FlintTensor* tout = _as_tensor(out);
        tout->grad_id = ag_next_id++;
        _ag_reg_set(tout->grad_id, tout);
        void* t_ag_sigmoid[1] = { ta };
        ag_record_values(AG_SIGMOID, tout->grad_id, ids, 1, NULL, (int)tout->size, t_ag_sigmoid);
    }
    return out;
}

void* ag_exp(void* a) {
    FlintTensor* ta = _as_tensor(a);
    void* out = flt_exp(a);
    if (ta->grad_id >= 0) {
        int64_t ids[1] = {ta->grad_id};
        FlintTensor* tout = _as_tensor(out);
        tout->grad_id = ag_next_id++;
        _ag_reg_set(tout->grad_id, tout);
        void* t_ag_exp[1] = { ta };
        ag_record_values(AG_EXP, tout->grad_id, ids, 1, NULL, (int)tout->size, t_ag_exp);
    }
    return out;
}

void* ag_neg(void* a) {
    FlintTensor* ta = _as_tensor(a);
    void* out = flt_neg(a);
    if (ta->grad_id >= 0) {
        int64_t ids[1] = {ta->grad_id};
        FlintTensor* tout = _as_tensor(out);
        tout->grad_id = ag_next_id++;
        _ag_reg_set(tout->grad_id, tout);
        void* t_ag_neg[1] = { ta };
        ag_record_values(AG_NEG, tout->grad_id, ids, 1, NULL, (int)tout->size, t_ag_neg);
    }
    return out;
}

// =========================================================================
// Optimizers
// =========================================================================
// Elements allocated so far in the m/v buffers. Each parameter gets a
// contiguous slice at its own offset; reallocating on growth would move every
// later slice, so instead the buffers are sized for the total and the offsets
// are recomputed from the parameter sizes each step.
static int64_t _adam_cap_elems = 0;

AdamState* adam_create(double lr) {
    AdamState* s = calloc(1, sizeof(AdamState));
    s->lr = lr; s->beta1 = 0.9; s->beta2 = 0.999; s->eps = 1e-8;
    s->t = 0; s->capacity = 16;
    s->ids = malloc(s->capacity * sizeof(int64_t));
    s->m = NULL; s->v = NULL;
    s->n_params = 0;
    return s;
}

// Ensure the moment buffers can hold `total` elements.
static void _adam_reserve(AdamState* s, int64_t total) {
    if (total <= _adam_cap_elems && s->m) return;
    int64_t cap = _adam_cap_elems ? _adam_cap_elems * 2 : 1024;
    while (cap < total) cap *= 2;
    s->m = realloc(s->m, (size_t)cap * sizeof(double));
    s->v = realloc(s->v, (size_t)cap * sizeof(double));
    memset(s->m, 0, (size_t)cap * sizeof(double));
    memset(s->v, 0, (size_t)cap * sizeof(double));
    _adam_cap_elems = cap;
}

void adam_add_param(AdamState* s, int64_t grad_id, int64_t size) {
    if (s->n_params >= s->capacity) {
        s->capacity *= 2;
        s->ids = realloc(s->ids, s->capacity * sizeof(int64_t));
    }
    s->ids[s->n_params++] = grad_id;
    // Size the moment buffers for the CUMULATIVE total. (The old formula,
    // capacity * this param size, requested 177M elements for a 2.8M-param
    // tensor at capacity 64 -- gigabytes of moments for a 10M model.)
    s->total_elems += (size > 0 ? size : 1);
    _adam_reserve(s, s->total_elems);
}

// Apply the accumulated gradients to the parameters and advance the moments.
//
// Both optimizers were stubs: adam_step incremented t, computed a bias-
// correction factor, threw it away and did nothing, and sgd_step was an empty
// body. So "training" with this runtime moved no weights at all. Both now
// perform the real update on the tensors registered by *_add_param, whose
// gradients live in their `grad` buffers after ag_backward.
//
// Adam (Kingma & Ba): m = b1*m + (1-b1)*g;  v = b2*v + (1-b2)*g^2
//                     w -= lr * mhat / (sqrt(vhat) + eps)
// SGD with momentum: v = mu*v + g;  w -= lr * v
void adam_step(AdamState* s) {
    flint_metal_invalidate_all();
    if (!s) return;
    s->t++;
    if (!s->m || !s->v) return;
    double b1c = 1.0 - pow(s->beta1, s->t);
    double b2c = 1.0 - pow(s->beta2, s->t);
    int64_t off = 0;
    for (int p = 0; p < s->n_params; p++) {
        FlintTensor* w = _ag_reg_get(s->ids[p]);
        if (!w || !w->grad) { off += w ? w->size : 0; continue; }
        if (s->weight_decay != 0.0) {
            for (int64_t i = 0; i < w->size; i++) {
                double cur = (w->dtype == FLT_F32) ? (double)w->data32[i] : w->data[i];
                double dec = cur * (1.0 - s->lr * s->weight_decay);
                if (w->dtype == FLT_F32) w->data32[i] = (float)dec; else w->data[i] = dec;
            }
        }
        for (int64_t i = 0; i < w->size; i++) {
            double g = w->grad[i];
            s->m[off + i] = s->beta1 * s->m[off + i] + (1.0 - s->beta1) * g;
            s->v[off + i] = s->beta2 * s->v[off + i] + (1.0 - s->beta2) * g * g;
            double mhat = s->m[off + i] / b1c;
            double vhat = s->v[off + i] / b2c;
            double upd = s->lr * mhat / (sqrt(vhat) + s->eps);
            if (w->dtype == FLT_F32) w->data32[i] = (float)((double)w->data32[i] - upd);
            else w->data[i] -= upd;
        }
        off += w->size;
    }
}

void adam_destroy(AdamState* s) { free(s->ids); free(s->m); free(s->v); free(s); }

AdamState* adamw_create(double lr, double weight_decay) {
    AdamState* s = adam_create(lr);
    if (s) s->weight_decay = weight_decay;
    return s;
}

void adam_set_lr(AdamState* s, double lr) { if (s) s->lr = lr; }
double adam_get_lr(AdamState* s) { return s ? s->lr : 0.0; }

SGDState* sgd_create(double lr, double momentum) {
    SGDState* s = calloc(1, sizeof(SGDState));
    s->lr = lr; s->momentum = momentum; s->capacity = 16;
    s->ids = malloc(s->capacity * sizeof(int64_t));
    s->velocities = NULL; s->n_params = 0; return s;
}

void sgd_add_param(SGDState* s, int64_t grad_id, int64_t size) {
    if (s->n_params >= s->capacity) {
        s->capacity *= 2;
        s->ids = realloc(s->ids, s->capacity * sizeof(int64_t));
    }
    s->ids[s->n_params++] = grad_id;
    // Velocities are one contiguous buffer with per-param slices (same
    // layout as Adam moments); size it for the cumulative total up front
    // instead of lazily at the first param size in sgd_step. Only the new
    // slice is zeroed: zeroing the whole buffer (the old code) wiped every
    // earlier parameter's velocity on each add_param.
    int64_t old_total = s->total_elems;
    s->total_elems += (size > 0 ? size : 1);
    s->velocities = (double*)realloc(s->velocities, (size_t)s->total_elems * sizeof(double));
    if (s->velocities) memset(s->velocities + old_total, 0, (size_t)(s->total_elems - old_total) * sizeof(double));
}

void sgd_step(SGDState* s) {
    flint_metal_invalidate_all();
    if (!s || !s->velocities) return;
    int64_t off = 0;
    for (int p = 0; p < s->n_params; p++) {
        FlintTensor* w = _ag_reg_get(s->ids[p]);
        if (!w || !w->grad) { off += w ? w->size : 0; continue; }
        for (int64_t i = 0; i < w->size; i++) {
            s->velocities[off + i] = s->momentum * s->velocities[off + i] + w->grad[i];
            if (w->dtype == FLT_F32) w->data32[i] = (float)((double)w->data32[i] - s->lr * s->velocities[off + i]);
            else w->data[i] -= s->lr * s->velocities[off + i];
        }
        off += w->size;
    }
}
void sgd_destroy(SGDState* s) { free(s->ids); free(s->velocities); free(s); }

// =========================================================================
// Optimizer-state checkpoints (Batch 10)
// -------------------------------------------------------------------------
// File layout (little-endian, host order like FLWT):
//   Adam "KXAD": magic, u32 ver=1, f64 lr,beta1,beta2,eps,weight_decay,
//     i64 t, i64 n_params, i64 total_elems, i64 sizes[n], m[total], v[total]
//   SGD  "KXSG": magic, u32 ver=1, f64 lr,momentum,
//     i64 n_params, i64 total_elems, i64 sizes[n], velocities[total]
// Sizes are the parameter tensors' sizes in registration order. Load
// requires the target optimizer to have exactly those params (count and
// sizes); a mismatch is rejected before anything is mutated, so a
// half-applied resume cannot corrupt moments. Every count is capped
// and every read is exact: truncated/hand-mutated files fail clean.
// =========================================================================
static int _opt_write_exact(FILE* fp, const void* p, size_t bytes) {
    return bytes == 0 || fwrite(p, 1, bytes, fp) == bytes;
}
static int _opt_read_exact(FILE* fp, void* p, size_t bytes) {
    return bytes == 0 || fread(p, 1, bytes, fp) == bytes;
}
static int _opt_sizes_match(int64_t* ids, int n, const int64_t* sizes) {
    for (int i = 0; i < n; i++) {
        FlintTensor* t = _ag_reg_get(ids[i]);
        if (!t || t->size != sizes[i]) return 0;
    }
    return 1;
}
static int64_t* _opt_param_sizes(int64_t* ids, int n, int64_t* total_out) {
    int64_t* sizes = (int64_t*)malloc((size_t)(n > 0 ? n : 1) * sizeof(int64_t));
    if (!sizes) return NULL;
    __int128 total = 0;
    for (int i = 0; i < n; i++) {
        FlintTensor* t = _ag_reg_get(ids[i]);
        if (!t) { free(sizes); return NULL; }
        sizes[i] = t->size;
        total += t->size;
        if (total > ((__int128)1 << 31)) { free(sizes); return NULL; }
    }
    *total_out = (int64_t)total;
    return sizes;
}
static int _opt_read_header(FILE* fp, const char* magic, uint32_t* ver) {
    char m[4];
    if (!_opt_read_exact(fp, m, 4) || memcmp(m, magic, 4) != 0) return 0;
    if (!_opt_read_exact(fp, ver, sizeof(uint32_t)) || *ver != 1) return 0;
    return 1;
}
static int _opt_counts_ok(int64_t n, int64_t total) {
    return n >= 0 && n <= (1 << 20) && total >= 0 && total <= ((int64_t)1 << 31);
}

int64_t adam_save_state(const char* path, AdamState* s) {
    if (!path || !s) { fprintf(stderr, "adam_save_state: invalid args\n"); return 0; }
    int64_t total = 0;
    int64_t* sizes = _opt_param_sizes(s->ids, s->n_params, &total);
    if (!sizes) { fprintf(stderr, "adam_save_state: parameter tensors unavailable\n"); return 0; }
    FILE* fp = fopen(path, "wb");
    int ok = fp != NULL;
    if (ok) {
        uint32_t ver = 1;
        int64_t t64 = s->t, n64 = s->n_params;
        ok = _opt_write_exact(fp, "KXAD", 4) && _opt_write_exact(fp, &ver, 4)
          && _opt_write_exact(fp, &s->lr, 8) && _opt_write_exact(fp, &s->beta1, 8)
          && _opt_write_exact(fp, &s->beta2, 8) && _opt_write_exact(fp, &s->eps, 8)
          && _opt_write_exact(fp, &s->weight_decay, 8) && _opt_write_exact(fp, &t64, 8)
          && _opt_write_exact(fp, &n64, 8) && _opt_write_exact(fp, &total, 8)
          && _opt_write_exact(fp, sizes, (size_t)s->n_params * sizeof(int64_t));
        if (ok && total > 0) {
            if (s->m) ok = _opt_write_exact(fp, s->m, (size_t)total * sizeof(double));
            else { double z = 0.0; for (int64_t i = 0; ok && i < total; i++) ok = _opt_write_exact(fp, &z, 8); }
        }
        if (ok && total > 0) {
            if (s->v) ok = _opt_write_exact(fp, s->v, (size_t)total * sizeof(double));
            else { double z = 0.0; for (int64_t i = 0; ok && i < total; i++) ok = _opt_write_exact(fp, &z, 8); }
        }
        fclose(fp);
    }
    free(sizes);
    if (!ok) fprintf(stderr, "adam_save_state: write failed on %s\n", path);
    return ok ? 1 : 0;
}

int64_t adam_load_state(const char* path, AdamState* s) {
    if (!path || !s) { fprintf(stderr, "adam_load_state: invalid args\n"); return 0; }
    FILE* fp = fopen(path, "rb");
    if (!fp) { fprintf(stderr, "adam_load_state: cannot open %s\n", path); return 0; }
    uint32_t ver = 0;
    double lr = 0, b1 = 0, b2 = 0, eps = 0, wd = 0;
    int64_t t64 = 0, n64 = 0, total = 0;
    int ok = _opt_read_header(fp, "KXAD", &ver)
      && _opt_read_exact(fp, &lr, 8) && _opt_read_exact(fp, &b1, 8)
      && _opt_read_exact(fp, &b2, 8) && _opt_read_exact(fp, &eps, 8)
      && _opt_read_exact(fp, &wd, 8) && _opt_read_exact(fp, &t64, 8)
      && _opt_read_exact(fp, &n64, 8) && _opt_read_exact(fp, &total, 8)
      && _opt_counts_ok(n64, total);
    int64_t* sizes = NULL;
    if (ok) {
        sizes = (int64_t*)malloc((size_t)(n64 > 0 ? n64 : 1) * sizeof(int64_t));
        ok = sizes && _opt_read_exact(fp, sizes, (size_t)n64 * sizeof(int64_t));
    }
    if (ok) {
        __int128 sum = 0;
        for (int64_t i = 0; i < n64; i++) { if (sizes[i] < 0) { ok = 0; break; } sum += sizes[i]; }
        if (ok && (sum != total || n64 != s->n_params || !_opt_sizes_match(s->ids, s->n_params, sizes))) ok = 0;
    }
    if (ok) {
        _adam_reserve(s, total > 0 ? total : 1);
        ok = s->m && s->v
          && _opt_read_exact(fp, s->m, (size_t)total * sizeof(double))
          && _opt_read_exact(fp, s->v, (size_t)total * sizeof(double));
        if (ok) {
            // Reject trailing garbage: the file must end here.
            ok = fgetc(fp) == EOF;
        }
    }
    fclose(fp);
    free(sizes);
    if (!ok) { fprintf(stderr, "adam_load_state: bad or mismatched state file %s\n", path); return 0; }
    s->lr = lr; s->beta1 = b1; s->beta2 = b2; s->eps = eps; s->weight_decay = wd; s->t = (int)t64;
    return 1;
}

int64_t sgd_save_state(const char* path, SGDState* s) {
    if (!path || !s) { fprintf(stderr, "sgd_save_state: invalid args\n"); return 0; }
    int64_t total = 0;
    int64_t* sizes = _opt_param_sizes(s->ids, s->n_params, &total);
    if (!sizes) { fprintf(stderr, "sgd_save_state: parameter tensors unavailable\n"); return 0; }
    FILE* fp = fopen(path, "wb");
    int ok = fp != NULL;
    if (ok) {
        uint32_t ver = 1;
        int64_t n64 = s->n_params;
        ok = _opt_write_exact(fp, "KXSG", 4) && _opt_write_exact(fp, &ver, 4)
          && _opt_write_exact(fp, &s->lr, 8) && _opt_write_exact(fp, &s->momentum, 8)
          && _opt_write_exact(fp, &n64, 8) && _opt_write_exact(fp, &total, 8)
          && _opt_write_exact(fp, sizes, (size_t)s->n_params * sizeof(int64_t));
        if (ok && total > 0) {
            if (s->velocities) ok = _opt_write_exact(fp, s->velocities, (size_t)total * sizeof(double));
            else { double z = 0.0; for (int64_t i = 0; ok && i < total; i++) ok = _opt_write_exact(fp, &z, 8); }
        }
        fclose(fp);
    }
    free(sizes);
    if (!ok) fprintf(stderr, "sgd_save_state: write failed on %s\n", path);
    return ok ? 1 : 0;
}

int64_t sgd_load_state(const char* path, SGDState* s) {
    if (!path || !s) { fprintf(stderr, "sgd_load_state: invalid args\n"); return 0; }
    FILE* fp = fopen(path, "rb");
    if (!fp) { fprintf(stderr, "sgd_load_state: cannot open %s\n", path); return 0; }
    uint32_t ver = 0;
    double lr = 0, momentum = 0;
    int64_t n64 = 0, total = 0;
    int ok = _opt_read_header(fp, "KXSG", &ver)
      && _opt_read_exact(fp, &lr, 8) && _opt_read_exact(fp, &momentum, 8)
      && _opt_read_exact(fp, &n64, 8) && _opt_read_exact(fp, &total, 8)
      && _opt_counts_ok(n64, total);
    int64_t* sizes = NULL;
    double* vel = NULL;
    if (ok) {
        sizes = (int64_t*)malloc((size_t)(n64 > 0 ? n64 : 1) * sizeof(int64_t));
        vel = (double*)malloc((size_t)(total > 0 ? total : 1) * sizeof(double));
        ok = sizes && vel && _opt_read_exact(fp, sizes, (size_t)n64 * sizeof(int64_t))
          && _opt_read_exact(fp, vel, (size_t)total * sizeof(double))
          && fgetc(fp) == EOF;
    }
    if (ok) {
        __int128 sum = 0;
        for (int64_t i = 0; i < n64; i++) { if (sizes[i] < 0) { ok = 0; break; } sum += sizes[i]; }
        if (ok && (sum != total || n64 != s->n_params || !_opt_sizes_match(s->ids, s->n_params, sizes))) ok = 0;
    }
    fclose(fp);
    free(sizes);
    if (!ok) { free(vel); fprintf(stderr, "sgd_load_state: bad or mismatched state file %s\n", path); return 0; }
    if (total > 0) {
        double* nv = (double*)realloc(s->velocities, (size_t)total * sizeof(double));
        if (!nv) { free(vel); fprintf(stderr, "sgd_load_state: out of memory\n"); return 0; }
        s->velocities = nv;
        memcpy(s->velocities, vel, (size_t)total * sizeof(double));
    }
    free(vel);
    s->lr = lr; s->momentum = momentum;
    return 1;
}


// Gradient clipping helpers and seeding (Batch 5). Gradients live in the
// tensor's own double buffer whatever its dtype, so these are dtype-free.
int64_t flt_rename(const char* old_path, const char* new_path) {
    if (!old_path || !new_path) return 0;
    return rename(old_path, new_path) == 0 ? 1 : 0;
}

double ag_grad_norm(void* tensor) {
    FlintTensor* t = _as_tensor(tensor);
    if (!t || !t->grad) return 0.0;
    double s = 0.0;
    for (int64_t i = 0; i < t->size; i++) s += t->grad[i] * t->grad[i];
    return sqrt(s);
}

void ag_grad_scale(void* tensor, double scale) {
    FlintTensor* t = _as_tensor(tensor);
    if (!t || !t->grad) return;
    for (int64_t i = 0; i < t->size; i++) t->grad[i] *= scale;
}

void flt_srand(int64_t seed) {
    // Seed BOTH streams: C rand() backs flt_randn/flt_rand, while the
    // runtime xorshift backs flint_rand_f64 (xavier/he init, dropout
    // masks). Seeding only C rand left the xorshift at its zero fixed
    // point in tensor programs: constant xavier fills and dropout
    // masks that dropped everything (rand==0 < p always true).
    srand((unsigned int)seed);
    flint_srand((uint64_t)seed);
}

// =========================================================================
// Utility for Flint: print tensor
// =========================================================================
void flt_print_tensor(void* t, int64_t max_elems) {
    FlintTensor* t_ = _as_tensor(t);
    int64_t n = t_->size < max_elems ? t_->size : max_elems;
    printf("[");
    for (int64_t i = 0; i < n; i++) {
        if (i > 0) printf(", ");
        printf("%f", t_->data[i]);
    }
    if (n < t_->size) printf(", ...");
    printf("]\n");
}

void flt_print_shape(void* t) {
    FlintTensor* t_ = _as_tensor(t);
    printf("[");
    for (int64_t i = 0; i < t_->ndim; i++) {
        if (i > 0) printf(" x ");
        printf("%lld", (long long)t_->shape[i]);
    }
    printf("]\n");
}


// =========================================================================
// Weight checkpoints (FLWT v1) — inspectable, versioned tensor serialization.
//
// File layout, all little-endian, host byte order (the build targets
// aarch64 LE; a BE reader would need byte-swapping and is out of scope):
//   magic  "FLWT" (4 bytes)
//   u32    format version (1)
//   u32    number of tensor records
//   records, each:
//     u16    dtype (0 = f64, 1 = f32)
//     u16    rank
//     i64    rank dimension values
//     raw    element bytes in that dtype, row-major order
//
// Flint cannot hand-write an i64 array (the header comment on flt_create
// documents why), so the API is per-tensor: save one tensor per call,
// fresh or appended, then load each record back by index with its exact
// shape and dtype. Records are independent of each other, so stopping the
// program between the two is safe.
// =========================================================================

static void _flwt_u32(FILE* fp, uint32_t v) { fwrite(&v, sizeof v, 1, fp); }

static int _flwt_magic_ok(FILE* fp, uint32_t* version) {
    char m[4];
    if (fread(m, 1, 4, fp) != 4) return 0;
    if (memcmp(m, "FLWT", 4) != 0) return 0;
    if (fread(version, sizeof(uint32_t), 1, fp) != 1) return 0;
    return *version == 1;
}

int64_t flt_weights_save(const char* path, void* t, int64_t append) {
    FlintTensor* ts = _as_tensor(t);
    if (!path || !ts) { fprintf(stderr, "weights_save: invalid tensor or path\n"); return 0; }
    FILE* fp = fopen(path, append ? "ab" : "wb");
    if (!fp) { fprintf(stderr, "weights_save: cannot open %s\n", path); return 0; }
    if (!append) {
        fwrite("FLWT", 1, 4, fp);
        _flwt_u32(fp, 1);
        // The count field is a snapshot of nothing (records are appended
        // by later calls across the same or a fresh process); it stays 0
        // here by definition and flt_weights_count re-walks records, which
        // is the authoritative value.
        _flwt_u32(fp, 0);
    }
    uint16_t dtype = (uint16_t)(ts->dtype == FLT_F32 ? 1 : 0);
    uint16_t rank = (uint16_t)ts->ndim;
    fwrite(&dtype, sizeof dtype, 1, fp);
    fwrite(&rank, sizeof rank, 1, fp);
    for (int64_t i = 0; i < ts->ndim; i++)
        fwrite(&ts->shape[i], sizeof(int64_t), 1, fp);
    int64_t n = ts->size;
    if (ts->dtype == FLT_F32) fwrite(ts->data32, sizeof(float), (size_t)n, fp);
    else fwrite(ts->data, sizeof(double), (size_t)n, fp);
    if (ferror(fp)) { fprintf(stderr, "weights_save: write failed on %s\n", path); fclose(fp); return 0; }
    fclose(fp);
    return 1;
}

void* flt_weights_load(const char* path, int64_t index) {
    if (!path) return NULL;
    FILE* fp = fopen(path, "rb");
    if (!fp) { fprintf(stderr, "weights_load: cannot open %s\n", path); return NULL; }
    uint32_t version = 0;
    if (!_flwt_magic_ok(fp, &version)) {
        fprintf(stderr, "weights_load: not a FLWT v1 file: %s\n", path);
        fclose(fp);
        return NULL;
    }
    // magic (4) + version (4) + count (4): records start at offset 12.
    (void)fseek(fp, 4 + 4 + 4, SEEK_SET);
    int64_t i = 0;
    void* found = NULL;
    for (;;) {
        uint16_t dtype = 0, rank = 0;
        if (fread(&dtype, sizeof dtype, 1, fp) != 1) break;
        if (fread(&rank, sizeof rank, 1, fp) != 1) break;
        int64_t dims[8];
        if (rank == 0 || rank > 5) { fprintf(stderr, "weights_load: bad rank %u\n", rank); break; }
        if (fread(dims, sizeof(int64_t), rank, fp) != rank) break;
        int64_t n = 1;
        int bad = 0;
        for (int64_t k = 0; k < rank; k++) {
            if (dims[k] <= 0) { bad = 1; break; }
            n *= dims[k];
        }
        if (bad) { fprintf(stderr, "weights_load: bad dims\n"); break; }
        int64_t data_offset = ftell(fp);
        long skip = (long)n * (dtype == 1 ? (long)sizeof(float) : (long)sizeof(double));
        if (i == index) {
            // Rank 1-5 dispatch to the fixed-arity creators the header
            // documents for Flint-side use.
            void* out = NULL;
            if (dtype == 1) {
                switch (rank) {
                    case 1: out = flt_create_f32_1d(dims[0]); break;
                    case 2: out = flt_create_f32_2d(dims[0], dims[1]); break;
                    case 3: out = flt_create_f32_3d(dims[0], dims[1], dims[2]); break;
                    case 4: out = flt_create_f32_4d(dims[0], dims[1], dims[2], dims[3]); break;
                }
            } else {
                switch (rank) {
                    case 1: out = flt_create_1d(dims[0]); break;
                    case 2: out = flt_create_2d(dims[0], dims[1]); break;
                    case 3: out = flt_create_3d(dims[0], dims[1], dims[2]); break;
                    case 4: out = flt_create_4d(dims[0], dims[1], dims[2], dims[3]); break;
                    case 5: out = flt_create_5d(dims[0], dims[1], dims[2], dims[3], dims[4]); break;
                }
            }
            if (!out) { fprintf(stderr, "weights_load: rank %u is not supported for this dtype\n", (unsigned)rank); break; }
            FlintTensor* to = _as_tensor(out);
            if (dtype == 1) {
                if (fread(to->data32, sizeof(float), (size_t)n, fp) != (size_t)n) {
                    fprintf(stderr, "weights_load: truncated record\n");
                    flt_destroy(to);   // allocated above; error path must free it
                    break;
                }
            } else {
                if (fread(to->data, sizeof(double), (size_t)n, fp) != (size_t)n) {
                    fprintf(stderr, "weights_load: truncated record\n");
                    flt_destroy(to);
                    break;
                }
            }
            found = out;
            break;
        }
        (void)fseek(fp, data_offset + skip, SEEK_SET);
        i++;
    }
    fclose(fp);
    return found;
}

int64_t flt_weights_count(const char* path) {
    if (!path) return 0;
    FILE* fp = fopen(path, "rb");
    if (!fp) return 0;
    uint32_t version = 0;
    if (!_flwt_magic_ok(fp, &version)) { fclose(fp); return 0; }
    (void)fseek(fp, 4 + 4 + 4, SEEK_SET);
    int64_t count = 0;
    for (;;) {
        uint16_t dtype = 0, rank = 0;
        if (fread(&dtype, sizeof dtype, 1, fp) != 1) break;
        if (fread(&rank, sizeof rank, 1, fp) != 1) break;
        if (rank == 0 || rank > 5) break;
        int64_t dims[8];
        if (fread(dims, sizeof(int64_t), rank, fp) != rank) break;
        int64_t n = 1;
        int bad = 0;
        for (int64_t k = 0; k < rank; k++) {
            if (dims[k] <= 0) { bad = 1; break; }
            n *= dims[k];
        }
        if (bad) break;
        long skip = (long)n * (dtype == 1 ? (long)sizeof(float) : (long)sizeof(double));
        int64_t here = ftell(fp);
        if (fseek(fp, here + skip, SEEK_SET) != 0) break;
        count++;
    }
    fclose(fp);
    return count;
}
