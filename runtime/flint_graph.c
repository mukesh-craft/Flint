// flint_graph.c - Keryx graph compiler + planned executor (Batch 6).
// See flint_graph.h for the contract. Implementation notes:
//  - Capture walks creator links from the output (binary search over the
//    output_id-sorted ancestor list), never the whole tape.
//  - CSE is open-addressing hash consing over (op, canonical input ids,
//    extra bits). Constant folding reuses the tape's own snapshot
//    semantics via ag_forward_node, so folded values are identical to
//    eager execution of those nodes.
//  - Fusion recognizes [matmul -> add(bias) -> act] and [elem -> act]
//    chains (single-use only) and lowers them to the fused Metal/CPU
//    kernels - the intermediate tensors never materialize.
//  - Memory planning is exact liveness over the final node list with
//    best-fit slot reuse; slot tensors are owned by the graph and reused
//    across runs (no allocation per run on the hot paths).
//  - Execution writes directly into slot tensors: BLAS/Metal for matmul
//    shapes, flt_elem_bin_into for elementwise, in-place bias+act loops
//    for the CPU fused path. Non-hot ops fall back to computing a
//    temporary via ag_forward_node and copying into the slot.

#include "flint_graph.h"
#include "flint_tensor.h"
#include "flint_blas.h"
#include "flint_metal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__)
#define GX_WEAK __attribute__((weak_import))
#else
#define GX_WEAK __attribute__((weak))
#endif
extern int kx_metal_available(void) GX_WEAK;
extern int kx_metal_matmul_bias_act_f32(uint32_t M, uint32_t K, uint32_t N,
                                        const float* A, const float* B,
                                        const float* bias, float* C,
                                        int transB, int act) GX_WEAK;
extern int kx_metal_act_f32(uint32_t n, const float* a, float* o, int act) GX_WEAK;

enum { GX_VAL_INPUT = 0, GX_VAL_CONST = 1, GX_VAL_NODE = 2 };
enum { GX_PLAIN = 0, GX_FUSED_LINEAR = 1, GX_FUSED_ELEM = 2 };

typedef struct {
    FlintTensor* tensor;
    int kind;
    int64_t* shape;
    int64_t ndim;
    int64_t size;
    int is_f32;
    int slot;
    int last_use;
} GXValue;

typedef struct {
    int op;
    int fused;
    int aux_op;
    int in[3];
    int n_in;
    int out_val;
    int out_slot;
    void* extra;
    int dead;
} GXNode;

typedef struct {
    FlintTensor* tensor;
    int64_t capacity;
    int free_flag;
} GXSlot;

struct FlintGraph {
    GXNode* nodes;
    int n_nodes;
    GXValue* values;
    int n_values;
    GXSlot* slots;
    int n_slots;
    int output_val;
    int64_t peak_bytes;
    int64_t fused_count;
    int64_t folded_count;
    int64_t dce_count;
    uint64_t hash;
    FlintTensor** input_tensors;
    int64_t** input_shapes;
    int64_t* input_ndims;
    int n_inputs;
};

static int64_t g_compiled = 0;
static int64_t g_runs = 0;
static int64_t g_cache_hits = 0;
static int64_t g_guard_fails = 0;

#define GX_CACHE_N 8
static FlintGraph* g_cache[GX_CACHE_N];

static double _gx_get(FlintTensor* t, int64_t i) {
    return (t->dtype == FLT_F32) ? (double)t->data32[i] : t->data[i];
}
static void _gx_set(FlintTensor* t, int64_t i, double v) {
    if (t->dtype == FLT_F32) t->data32[i] = (float)v;
    else t->data[i] = v;
}
static int _gx_is_act(int op) {
    return op == AG_RELU || op == AG_GELU || op == AG_SILU || op == AG_SIGMOID || op == AG_TANH;
}
static int _gx_kx_act(int op) {
    switch (op) {
        case AG_RELU: return 1;
        case AG_GELU: return 2;
        case AG_SILU: return 3;
        case AG_SIGMOID: return 4;
        case AG_TANH: return 5;
        default: return 0;
    }
}
static double _gx_act_apply(double x, int op) {
    switch (op) {
        case AG_RELU: return x > 0.0 ? x : 0.0;
        case AG_GELU: return 0.5 * x * (1.0 + erf(x * 0.70710678118654752));
        case AG_SILU: return x / (1.0 + exp(-x));
        case AG_SIGMOID: return 1.0 / (1.0 + exp(-x));
        case AG_TANH: return tanh(x);
        default: return x;
    }
}
static int64_t _gx_numel(int64_t ndim, const int64_t* shape) {
    int64_t n = 1;
    for (int64_t d = 0; d < ndim; d++) n *= shape[d] > 0 ? shape[d] : 1;
    return ndim > 0 ? n : 1;
}
static int64_t* _gx_shape_copy(const int64_t* shape, int64_t ndim) {
    int64_t* r = (int64_t*)malloc((size_t)(ndim > 0 ? ndim : 1) * sizeof(int64_t));
    for (int64_t d = 0; d < ndim; d++) r[d] = shape[d];
    if (ndim == 0) r[0] = 1;
    return r;
}
static int _gx_shape_eq(const int64_t* a, int64_t na, const int64_t* b, int64_t nb) {
    if (na != nb) return 0;
    for (int64_t d = 0; d < na; d++) if (a[d] != b[d]) return 0;
    return 1;
}
static uint64_t _gx_mix(uint64_t h, uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    return h;
}
static uint64_t _gx_extra_bits(int op, void* extra) {
    if (!extra) return 0;
    if (op == AG_POW || op == AG_LAYERNORM || op == AG_RMSNORM || op == AG_HUBER) {
        uint64_t bits = 0;
        memcpy(&bits, extra, sizeof(double));
        return bits;
    }
    if (op == AG_ATTENTION || op == AG_ROPE) {
        return _gx_mix(1469598103934665603ULL, (uint64_t)((int64_t*)extra)[0]);
    }
    if (op == AG_DROPOUT) {
        // The mask is per-element state: mix its identity so two dropout
        // draws on the same input never CSE-merge.
        return (uint64_t)(uintptr_t)extra;
    }
    if (op == AG_RESHAPE || op == AG_CONV2D || op == AG_MAXPOOL2D || op == AG_AVGPOOL2D) {
        uint64_t h = 1469598103934665603ULL;
        h = _gx_mix(h, (uint64_t)((int64_t*)extra)[0]);
        h = _gx_mix(h, (uint64_t)((int64_t*)extra)[1]);
        return h;
    }
    return 0;
}
static void* _gx_extra_copy(int op, void* extra, int64_t value_len) {
    if (!extra) return NULL;
    if (op == AG_POW || op == AG_LAYERNORM || op == AG_RMSNORM || op == AG_HUBER) {
        double* r = (double*)malloc(sizeof(double));
        memcpy(r, extra, sizeof(double));
        return r;
    }
    if (op == AG_ATTENTION || op == AG_ROPE) {
        int64_t* r = (int64_t*)malloc(sizeof(int64_t));
        if (r) memcpy(r, extra, sizeof(int64_t));
        return r;
    }
    if (op == AG_DROPOUT) {
        // value_len is the tape node's recorded output (= input) size.
        if (value_len <= 0) return NULL;
        double* r = (double*)malloc((size_t)value_len * sizeof(double));
        if (r) memcpy(r, extra, (size_t)value_len * sizeof(double));
        return r;
    }
    if (op == AG_RESHAPE || op == AG_CONV2D || op == AG_MAXPOOL2D || op == AG_AVGPOOL2D) {
        int64_t* r = (int64_t*)malloc(2 * sizeof(int64_t));
        memcpy(r, extra, 2 * sizeof(int64_t));
        return r;
    }
    return NULL;
}

static int _gx_cmp_node(const void* a, const void* b) {
    AGNode* na = *(AGNode* const*)a;
    AGNode* nb = *(AGNode* const*)b;
    if (na->output_id < nb->output_id) return -1;
    if (na->output_id > nb->output_id) return 1;
    return 0;
}
static AGNode* _gx_find_creator(AGNode** sorted, int64_t n, int64_t output_id) {
    int64_t lo = 0, hi = n - 1;
    while (lo <= hi) {
        int64_t mid = (lo + hi) / 2;
        if (sorted[mid]->output_id == output_id) return sorted[mid];
        if (sorted[mid]->output_id < output_id) lo = mid + 1;
        else hi = mid - 1;
    }
    return NULL;
}
static int _gx_in_nodes(AGNode** arr, int64_t n, AGNode* node) {
    for (int64_t i = 0; i < n; i++) if (arr[i] == node) return 1;
    return 0;
}
static AGNode** _gx_collect(int64_t output_id, int64_t* n_out) {
    *n_out = 0;
    AGNode* root = (AGNode*)ag_find_node(output_id);
    if (!root) return NULL;
    AGNode** set = NULL;
    int64_t n = 0, cap = 0;
    AGNode** stack = NULL;
    int64_t sn = 0, scap = 0;
    #define GX_PUSH(arr, cnt, cp, v) do { \
        if ((cnt) >= (cp)) { (cp) = (cp) ? (cp) * 2 : 16; (arr) = (AGNode**)realloc((arr), (size_t)(cp) * sizeof(AGNode*)); } \
        (arr)[(cnt)++] = (v); } while (0)
    GX_PUSH(stack, sn, scap, root);
    while (sn > 0) {
        AGNode* node = stack[--sn];
        if (!node || node->op == AG_EMPTY) continue;
        if (_gx_in_nodes(set, n, node)) continue;
        GX_PUSH(set, n, cap, node);
        for (int i = 0; i < node->n_inputs; i++) {
            AGNode* cr = (AGNode*)ag_find_node(node->input_ids[i]);
            if (cr) GX_PUSH(stack, sn, scap, cr);
        }
    }
    free(stack);
    #undef GX_PUSH
    if (n > 1) qsort(set, (size_t)n, sizeof(AGNode*), _gx_cmp_node);
    *n_out = n;
    return set;
}
static uint64_t _gx_graph_hash(AGNode** nodes, int64_t n) {
    uint64_t h = 1469598103934665603ULL;
    h = _gx_mix(h, (uint64_t)n);
    for (int64_t i = 0; i < n; i++) {
        AGNode* node = nodes[i];
        h = _gx_mix(h, (uint64_t)(node->op + 1));
        h = _gx_mix(h, (uint64_t)node->n_inputs);
        for (int k = 0; k < node->n_inputs; k++) {
            int64_t id = node->input_ids[k];
            uint64_t key = (uint64_t)(id + 1);
            if (id < 0) key = 0xdead0000ULL ^ (uint64_t)(node->output_id * 4 + k + 1);
            else if (!_gx_find_creator(nodes, n, id)) key = (uint64_t)(uintptr_t)ag_tensor_of(id);
            h = _gx_mix(h, key);
        }
        h = _gx_mix(h, _gx_extra_bits(node->op, node->extra));
    }
    return h;
}

// tracked-leaf list in first-use order (cache compare + post-build record)
typedef struct { FlintTensor* t; int64_t id; } GXLeaf;
static int _gx_collect_inputs(AGNode** anc, int64_t n, GXLeaf** out_leaves) {
    GXLeaf* leaves = NULL;
    int count = 0, cap = 0;
    for (int64_t ni = 0; ni < n; ni++) {
        AGNode* node = anc[ni];
        for (int k = 0; k < node->n_inputs; k++) {
            int64_t id = node->input_ids[k];
            if (id < 0) continue;
            if (_gx_find_creator(anc, n, id)) continue;
            int seen = 0;
            for (int i = 0; i < count; i++) if (leaves[i].id == id) { seen = 1; break; }
            if (seen) continue;
            if (count >= cap) { cap = cap ? cap * 2 : 16; leaves = (GXLeaf*)realloc(leaves, (size_t)cap * sizeof(GXLeaf)); }
            leaves[count].id = id;
            leaves[count].t = (FlintTensor*)ag_tensor_of(id);
            count++;
        }
    }
    *out_leaves = leaves;
    return count;
}

static int _gx_new_value(FlintGraph* g, int kind, FlintTensor* tensor,
                         const int64_t* shape, int64_t ndim, int is_f32, int* cap) {
    if (g->n_values >= *cap) {
        *cap = *cap ? *cap * 2 : 32;
        g->values = (GXValue*)realloc(g->values, (size_t)*cap * sizeof(GXValue));
    }
    int idx = g->n_values++;
    GXValue* v = &g->values[idx];
    memset(v, 0, sizeof(GXValue));
    v->tensor = tensor;
    v->kind = kind;
    v->ndim = ndim;
    v->shape = _gx_shape_copy(shape, ndim);
    v->size = _gx_numel(ndim, shape);
    v->is_f32 = is_f32;
    v->slot = -1;
    v->last_use = -1;
    return idx;
}

static FlintTensor* _gx_tensor_from_snapshot(AGNode* node, int idx) {
    if (node->value_offsets && node->value_offsets[idx] < 0) return NULL;
    int64_t voff = 0, soff = 0;
    for (int k = 0; k < idx; k++) {
        voff += _gx_numel(node->value_ndims[k], node->value_shapes + soff);
        soff += node->value_ndims[k];
    }
    int64_t sz = _gx_numel(node->value_ndims[idx], node->value_shapes + soff);
    int64_t nd = node->value_ndims[idx];
    const int64_t* sh = node->value_shapes + soff;
    if (node->value_offsets) voff = node->value_offsets[idx];
    FlintTensor* t = (FlintTensor*)flt_create((int)nd, (int64_t*)sh);
    if (t && sz > 0 && node->values) memcpy(t->data, node->values + voff, (size_t)sz * sizeof(double));
    return t;
}

// ---- fusion + DCE + memory plan -------------------------------------------------------

static void _gx_recount_use(FlintGraph* g, int* use) {
    for (int i = 0; i < g->n_values; i++) use[i] = 0;
    for (int i = 0; i < g->n_nodes; i++) {
        GXNode* nd = &g->nodes[i];
        if (nd->dead) continue;
        for (int k = 0; k < nd->n_in; k++) use[nd->in[k]]++;
    }
    if (g->output_val >= 0) use[g->output_val]++;
}

static int* _gx_producer_map(FlintGraph* g) {
    int* prod = (int*)malloc((size_t)(g->n_values > 0 ? g->n_values : 1) * sizeof(int));
    for (int i = 0; i < g->n_values; i++) prod[i] = -1;
    for (int i = 0; i < g->n_nodes; i++)
        if (!g->nodes[i].dead) prod[g->nodes[i].out_val] = i;
    return prod;
}

static void _gx_fuse(FlintGraph* g) {
    int* use = (int*)calloc((size_t)(g->n_values > 0 ? g->n_values : 1), sizeof(int));
    int* prod = _gx_producer_map(g);
    _gx_recount_use(g, use);
    for (int i = 0; i < g->n_nodes; i++) {
        GXNode* nd = &g->nodes[i];
        if (nd->dead || nd->fused != GX_PLAIN || !_gx_is_act(nd->op) || nd->n_in < 1) continue;
        int p1 = prod[nd->in[0]];
        if (p1 < 0) continue;
        GXNode* pn = &g->nodes[p1];
        if (pn->dead || use[pn->out_val] != 1) continue;
        if (pn->op == AG_MATMUL && pn->n_in == 2) {
            int p0 = prod[pn->in[0]];
            (void)p0;
            int pmm = -1;
            // pn is ADD here? No: pn must be ADD for linear; check below.
            (void)pmm;
        }
        if (pn->op == AG_ADD && pn->n_in == 2) {
            int pmm = prod[pn->in[0]];
            if (pmm > 0 || pmm == 0) {
                GXNode* mm = &g->nodes[pmm];
                if (pmm >= 0 && !mm->dead && mm->op == AG_MATMUL && mm->n_in == 2 && use[mm->out_val] == 1) {
                    int bias_val = pn->in[1];
                    GXValue* bv = &g->values[bias_val];
                    GXValue* mov = &g->values[mm->out_val];
                    int64_t cols = mov->ndim > 0 ? mov->shape[mov->ndim - 1] : 0;
                    int bias_ok = bv->size == cols &&
                        (bv->ndim == 1 || (bv->ndim == 2 && bv->shape[0] == 1));
                    if (bias_ok) {
                        nd->fused = GX_FUSED_LINEAR;
                        nd->aux_op = nd->op;
                        nd->in[0] = mm->in[0];
                        nd->in[1] = mm->in[1];
                        nd->in[2] = bias_val;
                        nd->n_in = 3;
                        mm->dead = 1;
                        pn->dead = 1;
                        g->fused_count++;
                        continue;
                    }
                }
            }
        }
        if ((pn->op == AG_ADD || pn->op == AG_SUB || pn->op == AG_MUL || pn->op == AG_DIV) && pn->n_in == 2) {
            nd->fused = GX_FUSED_ELEM;
            nd->aux_op = pn->op;
            nd->in[0] = pn->in[0];
            nd->in[1] = pn->in[1];
            nd->n_in = 2;
            pn->dead = 1;
            g->fused_count++;
        }
    }
    // DCE to fixpoint
    int changed = 1;
    while (changed) {
        changed = 0;
        _gx_recount_use(g, use);
        for (int i = 0; i < g->n_nodes; i++) {
            GXNode* nd = &g->nodes[i];
            if (nd->dead) continue;
            if (use[nd->out_val] == 0 && nd->out_val != g->output_val) {
                nd->dead = 1;
                g->dce_count++;
                changed = 1;
            }
        }
    }
    free(use);
    free(prod);
}

static void _gx_plan(FlintGraph* g) {
    for (int i = 0; i < g->n_values; i++) g->values[i].last_use = -1;
    int alive_idx = 0;
    for (int i = 0; i < g->n_nodes; i++) {
        GXNode* nd = &g->nodes[i];
        if (nd->dead) continue;
        for (int k = 0; k < nd->n_in; k++) g->values[nd->in[k]].last_use = alive_idx;
        alive_idx++;
    }
    const int NEVER = 1 << 30;
    if (g->output_val >= 0) g->values[g->output_val].last_use = NEVER;
    int64_t live = 0, peak = 0;
    int cur = 0;
    for (int i = 0; i < g->n_nodes; i++) {
        GXNode* nd = &g->nodes[i];
        if (nd->dead) continue;
        GXValue* ov = &g->values[nd->out_val];
        int64_t bytes = ov->size * (ov->is_f32 ? 4 : 8);
        int64_t need = ((bytes + 255) / 256) * 256;
        int best = -1;
        int64_t best_cap = -1;
        for (int si = 0; si < g->n_slots; si++) {
            GXSlot* sl = &g->slots[si];
            if (sl->free_flag && sl->capacity >= need && (best < 0 || sl->capacity < best_cap)) {
                best = si; best_cap = sl->capacity;
            }
        }
        if (best < 0) {
            g->slots = (GXSlot*)realloc(g->slots, (size_t)(g->n_slots + 1) * sizeof(GXSlot));
            best = g->n_slots++;
            g->slots[best].tensor = NULL;
            g->slots[best].capacity = need;
            g->slots[best].free_flag = 0;
        } else {
            g->slots[best].free_flag = 0;
        }
        nd->out_slot = best;
        ov->slot = best;
        live += g->slots[best].capacity;
        if (live > peak) peak = live;
        for (int k = 0; k < nd->n_in; k++) {
            GXValue* iv = &g->values[nd->in[k]];
            if (iv->kind == GX_VAL_NODE && iv->last_use == cur && iv->slot >= 0) {
                GXSlot* sl = &g->slots[iv->slot];
                if (!sl->free_flag) { sl->free_flag = 1; live -= sl->capacity; }
            }
        }
        cur++;
    }
    g->peak_bytes = peak;
}

// ---- execution -------------------------------------------------------------------------

static FlintTensor* _gx_slot_tensor(FlintGraph* g, int slot_idx, GXValue* v) {
    GXSlot* sl = &g->slots[slot_idx];
    int64_t bytes = v->size * (v->is_f32 ? 4 : 8);
    if (!sl->tensor) {
        sl->tensor = (FlintTensor*)flt_empty((int)v->ndim, v->shape, v->is_f32);
        sl->capacity = ((bytes + 255) / 256) * 256;
        return sl->tensor;
    }
    FlintTensor* t = sl->tensor;
    int need_realloc = (sl->capacity < bytes) || ((t->dtype == FLT_F32) != v->is_f32);
    int shape_diff = (t->ndim != v->ndim) || !_gx_shape_eq(t->shape, t->ndim, v->shape, v->ndim);
    if (need_realloc) {
        free(t->data); free(t->data32);
        int64_t cap = ((bytes + 255) / 256) * 256;
        t->data = v->is_f32 ? NULL : (double*)calloc((size_t)(cap / 8), sizeof(double));
        t->data32 = v->is_f32 ? (float*)calloc((size_t)(cap / 4), sizeof(float)) : NULL;
        sl->capacity = cap;
    }
    if (shape_diff) {
        free(t->shape);
        t->shape = _gx_shape_copy(v->shape, v->ndim);
    }
    t->ndim = (int)v->ndim;
    t->size = v->size;
    t->dtype = v->is_f32 ? FLT_F32 : FLT_F64;
    t->device = DEVICE_AUTO;
    t->grad_id = -1;
    return t;
}

static int _gx_via_forward(GXNode* nd, FlintTensor** ins, FlintTensor* out, GXValue* ov) {
    void* tmp = ag_forward_node(nd->op, (void**)ins, nd->n_in, nd->extra);
    if (!tmp) return 0;
    for (int64_t i = 0; i < ov->size; i++) _gx_set(out, i, _gx_get((FlintTensor*)tmp, i));
    flt_destroy(tmp);
    return 1;
}

static int _gx_exec_matmul(GXNode* nd, FlintTensor** ins, FlintTensor* out, GXValue* ov, GXValue* av, GXValue* bv) {
    (void)nd;
    if (av->ndim != 2 || bv->ndim != 2) return _gx_via_forward(nd, ins, out, ov);
    int64_t M = av->shape[0], K = av->shape[1], N = bv->shape[1];
    if (av->is_f32 && bv->is_f32 && ov->is_f32) {
        if (flint_metal_matmul_f32(ins[0], ins[1], out)) return 1;
        flint_blas_matmul_f32(M, K, N, ins[0]->data32, ins[1]->data32, out->data32);
        return 1;
    }
    if (!av->is_f32 && !bv->is_f32 && !ov->is_f32) {
        flint_blas_matmul(M, K, N, ins[0]->data, ins[1]->data, out->data);
        return 1;
    }
    // mixed promotion: widen into scratch, dgemm, store (out is f64 here)
    if (ov->is_f32) return _gx_via_forward(nd, ins, out, ov);
    double* da = (double*)malloc((size_t)(M * K) * sizeof(double));
    double* db = (double*)malloc((size_t)(K * N) * sizeof(double));
    if (!da || !db) { free(da); free(db); return 0; }
    for (int64_t i = 0; i < M * K; i++) da[i] = _gx_get(ins[0], i);
    for (int64_t i = 0; i < K * N; i++) db[i] = _gx_get(ins[1], i);
    flint_blas_matmul(M, K, N, da, db, out->data);
    free(da); free(db);
    return 1;
}

static int _gx_exec_fused_linear(FlintGraph* g, GXNode* nd, FlintTensor** ins, FlintTensor* out, GXValue* ov) {
    GXValue* xv = &g->values[nd->in[0]];
    GXValue* wv = &g->values[nd->in[1]];
    if (xv->ndim != 2 || wv->ndim != 2 || ov->ndim != 2) {
        // Shape surprise: cannot use the fused kernels. Compute the chain
        // manually into the slot (matmul -> bias -> act) via temporaries.
        void* mtmp = flt_matmul(ins[0], ins[1]);
        if (!mtmp) return 0;
        void* atmp = flt_add_tt(mtmp, ins[2]);
        flt_destroy(mtmp);
        if (!atmp) return 0;
        FlintTensor* at = (FlintTensor*)atmp;
        for (int64_t i = 0; i < ov->size; i++) _gx_set(out, i, _gx_act_apply(_gx_get(at, i), nd->aux_op));
        flt_destroy(at);
        return 1;
    }
    int64_t M = xv->shape[0], K = xv->shape[1], N = wv->shape[1];
    int act = nd->aux_op;
    int allf32 = xv->is_f32 && wv->is_f32 && ov->is_f32 && g->values[nd->in[2]].is_f32;
    if (allf32 && kx_metal_matmul_bias_act_f32 != NULL) {
        int ok = kx_metal_matmul_bias_act_f32((uint32_t)M, (uint32_t)K, (uint32_t)N,
                                              ins[0]->data32, ins[1]->data32,
                                              ins[2]->data32, out->data32,
                                              0, _gx_kx_act(act));
        if (ok) return 1;
    }
    if (allf32) {
        flint_blas_matmul_f32(M, K, N, ins[0]->data32, ins[1]->data32, out->data32);
    } else if (!xv->is_f32 && !wv->is_f32 && !ov->is_f32) {
        flint_blas_matmul(M, K, N, ins[0]->data, ins[1]->data, out->data);
    } else if (ov->is_f32) {
        float* da = (float*)malloc((size_t)(M * K) * sizeof(float));
        float* db = (float*)malloc((size_t)(K * N) * sizeof(float));
        if (!da || !db) { free(da); free(db); return 0; }
        for (int64_t i = 0; i < M * K; i++) da[i] = (float)_gx_get(ins[0], i);
        for (int64_t i = 0; i < K * N; i++) db[i] = (float)_gx_get(ins[1], i);
        flint_blas_matmul_f32(M, K, N, da, db, out->data32);
        free(da); free(db);
    } else {
        double* da = (double*)malloc((size_t)(M * K) * sizeof(double));
        double* db = (double*)malloc((size_t)(K * N) * sizeof(double));
        if (!da || !db) { free(da); free(db); return 0; }
        for (int64_t i = 0; i < M * K; i++) da[i] = _gx_get(ins[0], i);
        for (int64_t i = 0; i < K * N; i++) db[i] = _gx_get(ins[1], i);
        flint_blas_matmul(M, K, N, da, db, out->data);
        free(da); free(db);
    }
    for (int64_t i = 0; i < M * N; i++) {
        double v = _gx_get(out, i) + _gx_get(ins[2], i % N);
        _gx_set(out, i, _gx_act_apply(v, act));
    }
    return 1;
}

static int _gx_exec_node(FlintGraph* g, GXNode* nd) {
    FlintTensor* ins[3] = {NULL, NULL, NULL};
    for (int k = 0; k < nd->n_in; k++) {
        GXValue* iv = &g->values[nd->in[k]];
        ins[k] = (iv->kind == GX_VAL_NODE) ? g->slots[iv->slot].tensor : iv->tensor;
        if (!ins[k]) return 0;
    }
    GXValue* ov = &g->values[nd->out_val];
    FlintTensor* out = _gx_slot_tensor(g, nd->out_slot, ov);
    if (!out) return 0;
    if (nd->fused == GX_FUSED_LINEAR) return _gx_exec_fused_linear(g, nd, ins, out, ov);
    if (nd->fused == GX_FUSED_ELEM) {
        int64_t kind = nd->aux_op == AG_ADD ? 0 : nd->aux_op == AG_SUB ? 1 : nd->aux_op == AG_MUL ? 2 : 3;
        flt_elem_bin_into(ins[0], ins[1], out, kind);
        if (ov->is_f32 && ins[0]->dtype == FLT_F32 && kx_metal_act_f32 != NULL) {
            if (kx_metal_act_f32((uint32_t)ov->size, out->data32, out->data32, _gx_kx_act(nd->op))) return 1;
        }
        for (int64_t i = 0; i < ov->size; i++) _gx_set(out, i, _gx_act_apply(_gx_get(out, i), nd->op));
        return 1;
    }
    switch (nd->op) {
        case AG_MATMUL:
            return _gx_exec_matmul(nd, ins, out, ov, &g->values[nd->in[0]], &g->values[nd->in[1]]);
        case AG_ADD: flt_elem_bin_into(ins[0], ins[1], out, 0); return 1;
        case AG_SUB: flt_elem_bin_into(ins[0], ins[1], out, 1); return 1;
        case AG_MUL: flt_elem_bin_into(ins[0], ins[1], out, 2); return 1;
        case AG_DIV: flt_elem_bin_into(ins[0], ins[1], out, 3); return 1;
        case AG_RELU: case AG_GELU: case AG_SILU: case AG_SIGMOID: case AG_TANH:
            if (ov->is_f32 && ins[0]->dtype == FLT_F32 && kx_metal_act_f32 != NULL) {
                if (kx_metal_act_f32((uint32_t)ov->size, ins[0]->data32, out->data32, _gx_kx_act(nd->op))) return 1;
            }
            return _gx_via_forward(nd, ins, out, ov);
        default:
            return _gx_via_forward(nd, ins, out, ov);
    }
}

// ---- compile (build phase) --------------------------------------------------------------

FlintGraph* flint_graph_compile(int64_t output_id) {
    int64_t n_anc = 0;
    AGNode** anc = _gx_collect(output_id, &n_anc);
    if (!anc || n_anc == 0) { free(anc); return NULL; }
    uint64_t hash = _gx_graph_hash(anc, n_anc);

    GXLeaf* leaves = NULL;
    int n_leaves = _gx_collect_inputs(anc, n_anc, &leaves);
    for (int ci = 0; ci < GX_CACHE_N; ci++) {
        FlintGraph* cg = g_cache[ci];
        if (!cg || cg->hash != hash || cg->n_inputs != n_leaves) continue;
        int match = 1;
        for (int i = 0; i < n_leaves; i++) {
            FlintTensor* t = leaves[i].t;
            if (!t || cg->input_tensors[i] != t ||
                !_gx_shape_eq(cg->input_shapes[i], cg->input_ndims[i], t->shape, t->ndim)) { match = 0; break; }
        }
        if (match) {
            g_cache_hits++;
            free(leaves);
            free(anc);
            return cg;
        }
    }

    FlintGraph* g = (FlintGraph*)calloc(1, sizeof(FlintGraph));
    if (!g) { free(leaves); free(anc); return NULL; }
    g->hash = hash;
    g->output_val = -1;
    int vcap = 0, ncap = 0;

    int64_t* key_ids = NULL;
    int* key_vals = NULL;
    int n_keys = 0, keys_cap = 0;

    int cse_cap = 64;
    while (cse_cap < (int)(n_anc * 4 + 16)) cse_cap *= 2;
    uint64_t* cse_hash = (uint64_t*)calloc((size_t)cse_cap, sizeof(uint64_t));
    int* cse_node = (int*)malloc((size_t)cse_cap * sizeof(int));
    for (int i = 0; i < cse_cap; i++) cse_node[i] = -1;

    int tracked_output_val = -1;
    int failed = 0;
    for (int64_t ni = 0; ni < n_anc && !failed; ni++) {
        AGNode* node = anc[ni];
        // GXNode holds at most 3 inputs; 4-input ops (attention+mask)
        // fail the build here and fall back to eager execution.
        if (node->n_inputs > 3) { failed = 1; break; }
        int in_vals[3] = {-1, -1, -1};
        FlintTensor* in_tensors[3] = {NULL, NULL, NULL};
        int all_const = node->n_inputs > 0;
        for (int k = 0; k < node->n_inputs; k++) {
            int64_t id = node->input_ids[k];
            AGNode* creator = _gx_find_creator(anc, n_anc, id);
            int v = -1;
            if (creator) {
                for (int q = 0; q < n_keys; q++) if (key_ids[q] == id) { v = key_vals[q]; break; }
                if (v < 0) { failed = 1; break; }
            } else if (id >= 0) {
                for (int q = 0; q < n_keys; q++) if (key_ids[q] == id) { v = key_vals[q]; break; }
                if (v < 0) {
                    FlintTensor* t = (FlintTensor*)ag_tensor_of(id);
                    if (!t) { failed = 1; break; }
                    v = _gx_new_value(g, GX_VAL_INPUT, t, t->shape, t->ndim, t->dtype == FLT_F32, &vcap);
                    if (n_keys >= keys_cap) { keys_cap = keys_cap ? keys_cap * 2 : 32; key_ids = (int64_t*)realloc(key_ids, (size_t)keys_cap * sizeof(int64_t)); key_vals = (int*)realloc(key_vals, (size_t)keys_cap * sizeof(int)); }
                    key_ids[n_keys] = id; key_vals[n_keys] = v; n_keys++;
                }
            } else {
                FlintTensor* t = _gx_tensor_from_snapshot(node, k);
                if (!t) { failed = 1; break; }
                v = _gx_new_value(g, GX_VAL_CONST, t, t->shape, t->ndim, t->dtype == FLT_F32, &vcap);
            }
            in_vals[k] = v;
            in_tensors[k] = g->values[v].kind == GX_VAL_NODE ? NULL : g->values[v].tensor;
            if (g->values[v].kind != GX_VAL_CONST) all_const = 0;
        }
        if (failed) break;

        FlintTensor* out_t = (FlintTensor*)ag_tensor_of(node->output_id);
        int out_f32 = out_t ? (out_t->dtype == FLT_F32) : 0;
        const int64_t* out_shape = out_t ? out_t->shape : NULL;
        int64_t out_nd = out_t ? out_t->ndim : 0;
        if (!out_shape) {
            static const int64_t one_shape[1] = {1};
            out_shape = one_shape;
            out_nd = 1;
        }

        if (all_const) {
            void* folded = ag_forward_node(node->op, (void**)in_tensors, node->n_inputs, node->extra);
            if (folded) {
                FlintTensor* ft = (FlintTensor*)folded;
                if ((ft->dtype == FLT_F32) != out_f32) {
                    void* casted = out_f32 ? flt_to_f32(ft) : flt_to_f64(ft);
                    flt_destroy(ft);
                    ft = (FlintTensor*)casted;
                }
                if (ft) {
                    int v = _gx_new_value(g, GX_VAL_CONST, ft, ft->shape, ft->ndim, ft->dtype == FLT_F32, &vcap);
                    if (n_keys >= keys_cap) { keys_cap = keys_cap ? keys_cap * 2 : 32; key_ids = (int64_t*)realloc(key_ids, (size_t)keys_cap * sizeof(int64_t)); key_vals = (int*)realloc(key_vals, (size_t)keys_cap * sizeof(int)); }
                    key_ids[n_keys] = node->output_id; key_vals[n_keys] = v; n_keys++;
                    tracked_output_val = v;
                    continue;
                }
            }
        }

        uint64_t hh = 1469598103934665603ULL;
        hh = _gx_mix(hh, (uint64_t)(node->op + 1));
        for (int k = 0; k < node->n_inputs; k++) hh = _gx_mix(hh, (uint64_t)(in_vals[k] + 1));
        hh = _gx_mix(hh, _gx_extra_bits(node->op, node->extra));
        hh = _gx_mix(hh, (uint64_t)(out_f32 ? 1 : 0));
        int slot = (int)(hh & (uint64_t)(cse_cap - 1));
        int canon_node = -1;
        while (cse_node[slot] != -1) {
            if (cse_hash[slot] == hh) {
                GXNode* cn = &g->nodes[cse_node[slot]];
                int same = cn->op == node->op && cn->n_in == node->n_inputs && cn->fused == GX_PLAIN;
                for (int k = 0; k < node->n_inputs && same; k++) if (cn->in[k] != in_vals[k]) same = 0;
                if (same) { canon_node = cse_node[slot]; break; }
            }
            slot = (slot + 1) & (cse_cap - 1);
        }
        if (canon_node >= 0) {
            if (n_keys >= keys_cap) { keys_cap = keys_cap ? keys_cap * 2 : 32; key_ids = (int64_t*)realloc(key_ids, (size_t)keys_cap * sizeof(int64_t)); key_vals = (int*)realloc(key_vals, (size_t)keys_cap * sizeof(int)); }
            key_ids[n_keys] = node->output_id; key_vals[n_keys] = g->nodes[canon_node].out_val; n_keys++;
            tracked_output_val = g->nodes[canon_node].out_val;
            continue;
        }

        if (g->n_nodes >= ncap) {
            ncap = ncap ? ncap * 2 : 32;
            g->nodes = (GXNode*)realloc(g->nodes, (size_t)ncap * sizeof(GXNode));
        }
        int nidx = g->n_nodes++;
        GXNode* gn = &g->nodes[nidx];
        memset(gn, 0, sizeof(GXNode));
        gn->op = node->op;
        gn->fused = GX_PLAIN;
        gn->n_in = node->n_inputs;
        for (int k = 0; k < node->n_inputs; k++) gn->in[k] = in_vals[k];
        gn->extra = _gx_extra_copy(node->op, node->extra, node->extra_int);
        int ov = _gx_new_value(g, GX_VAL_NODE, NULL, out_shape, out_nd, out_f32, &vcap);
        gn->out_val = ov;
        gn->out_slot = -1;
        int64_t oid = node->output_id;
        if (n_keys >= keys_cap) { keys_cap = keys_cap ? keys_cap * 2 : 32; key_ids = (int64_t*)realloc(key_ids, (size_t)keys_cap * sizeof(int64_t)); key_vals = (int*)realloc(key_vals, (size_t)keys_cap * sizeof(int)); }
        key_ids[n_keys] = oid; key_vals[n_keys] = ov; n_keys++;
        tracked_output_val = ov;
        cse_hash[slot] = hh;
        cse_node[slot] = nidx;
    }
    free(cse_hash); free(cse_node);
    free(key_ids); free(key_vals);
    free(anc);
    free(leaves);
    if (failed || tracked_output_val < 0) {
        g->output_val = -1;
        flint_graph_free(g);
        return NULL;
    }
    g->output_val = tracked_output_val;

    _gx_fuse(g);
    _gx_plan(g);

    // Record tracked inputs for guard + cache compare (creation order).
    {
        int cnt = 0;
        for (int i = 0; i < g->n_values; i++) if (g->values[i].kind == GX_VAL_INPUT) cnt++;
        g->n_inputs = cnt;
        g->input_tensors = (FlintTensor**)malloc((size_t)(cnt > 0 ? cnt : 1) * sizeof(FlintTensor*));
        g->input_shapes = (int64_t**)malloc((size_t)(cnt > 0 ? cnt : 1) * sizeof(int64_t*));
        g->input_ndims = (int64_t*)malloc((size_t)(cnt > 0 ? cnt : 1) * sizeof(int64_t));
        int w = 0;
        for (int i = 0; i < g->n_values; i++) {
            if (g->values[i].kind != GX_VAL_INPUT) continue;
            g->input_tensors[w] = g->values[i].tensor;
            g->input_shapes[w] = _gx_shape_copy(g->values[i].shape, g->values[i].ndim);
            g->input_ndims[w] = g->values[i].ndim;
            w++;
        }
    }

    g_compiled++;
    for (int ci = 0; ci < GX_CACHE_N; ci++) {
        if (!g_cache[ci]) { g_cache[ci] = g; break; }
    }
    return g;
}

void* flint_graph_compile_tensor(void* tensor) {
    FlintTensor* t = (FlintTensor*)tensor;
    if (!t || t->grad_id < 0) return NULL;
    return flint_graph_compile(t->grad_id);
}

void* flint_graph_run(FlintGraph* g) {
    if (!g) return NULL;
    for (int i = 0; i < g->n_inputs; i++) {
        FlintTensor* t = g->input_tensors[i];
        if (!t || t->ndim != g->input_ndims[i] ||
            !_gx_shape_eq(t->shape, t->ndim, g->input_shapes[i], g->input_ndims[i])) {
            g_guard_fails++;
            return NULL;
        }
    }
    for (int i = 0; i < g->n_nodes; i++) {
        GXNode* nd = &g->nodes[i];
        if (nd->dead) continue;
        if (!_gx_exec_node(g, nd)) return NULL;
    }
    g_runs++;
    GXValue* ov = &g->values[g->output_val];
    if (ov->kind == GX_VAL_NODE) return g->slots[ov->slot].tensor;
    return ov->tensor;
}

void flint_graph_free(FlintGraph* g) {
    if (!g) return;
    for (int ci = 0; ci < GX_CACHE_N; ci++) if (g_cache[ci] == g) g_cache[ci] = NULL;
    for (int i = 0; i < g->n_nodes; i++) free(g->nodes[i].extra);
    free(g->nodes);
    for (int i = 0; i < g->n_values; i++) {
        free(g->values[i].shape);
        if (g->values[i].kind == GX_VAL_CONST && g->values[i].tensor)
            flt_destroy(g->values[i].tensor);
    }
    free(g->values);
    for (int i = 0; i < g->n_slots; i++)
        if (g->slots[i].tensor) flt_destroy(g->slots[i].tensor);
    free(g->slots);
    for (int i = 0; i < g->n_inputs; i++) free(g->input_shapes[i]);
    free(g->input_shapes);
    free(g->input_tensors);
    free(g->input_ndims);
    free(g);
}

int64_t flint_graph_compiled_count(void) { return g_compiled; }
int64_t flint_graph_run_count(void) { return g_runs; }
int64_t flint_graph_cache_hits(void) { return g_cache_hits; }
int64_t flint_graph_guard_failures(void) { return g_guard_fails; }
int64_t flint_graph_node_count(FlintGraph* g) {
    if (!g) return 0;
    int64_t n = 0;
    for (int i = 0; i < g->n_nodes; i++) if (!g->nodes[i].dead) n++;
    return n;
}
int64_t flint_graph_fused_count(FlintGraph* g) { return g ? g->fused_count : 0; }
int64_t flint_graph_folded_count(FlintGraph* g) { return g ? g->folded_count : 0; }
int64_t flint_graph_peak_bytes(FlintGraph* g) { return g ? g->peak_bytes : 0; }
