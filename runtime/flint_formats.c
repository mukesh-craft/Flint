// flint_formats.c - see flint_formats.h. Parsers treat files as
// untrusted: mmap-backed, every offset/count bounds-checked, overflow
// checks via __int128 before any allocation sized by file contents.

#include "flint_formats.h"
#include "flint_json.h"
#include "flint_tensor.h" // Batch 10: FlintTensor layout for kx_save_native4
// Batch 12: FlintValue accessors declared manually (opaque) instead of
// including flint_value.h: its FLT_F64 enumerator collides with
// flint_tensor.h's FlintDType in this translation unit.
typedef struct FlintValue FlintValue;
int64_t flint_value_len(const FlintValue* v);
FlintValue* flint_value_at(const FlintValue* arr, int64_t i);
int64_t flint_value_as_i64(const FlintValue* v, int64_t dflt);
const char* flint_value_as_str(const FlintValue* v, const char* dflt);

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __APPLE__
#include <sys/mman.h>
#else
#include <sys/mman.h>
#endif

static void _err(char* buf, size_t cap, const char* msg) {
    if (buf && cap) snprintf(buf, cap, "%s", msg);
}
static void _errf(char* buf, size_t cap, const char* fmt, const char* arg) {
    if (buf && cap) snprintf(buf, cap, fmt, arg);
}

static int _checked_mul_u128(uint64_t a, uint64_t b, uint64_t maxv, uint64_t* out) {
    __uint128_t r = (__uint128_t)a * b;
    if (r > maxv) return 0;
    *out = (uint64_t)r;
    return 1;
}

// ---- file mapping ---------------------------------------------------------------

typedef struct {
    int fd;
    void* map;
    uint64_t len;
    int is_mmap;
    char* path;
} KxFileMap;

static int _map_open(KxFileMap* f, const char* path, char* err, size_t errcap) {
    memset(f, 0, sizeof(*f));
    f->fd = -1;
    f->path = strdup(path);
    if (!f->path) { _err(err, errcap, "out of memory"); return 0; }
    int fd = open(path, O_RDONLY);
    if (fd < 0) { _errf(err, errcap, "cannot open file: %s", path); return 0; }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0) {
        close(fd);
        _errf(err, errcap, "cannot stat file: %s", path);
        return 0;
    }
    f->len = (uint64_t)st.st_size;
#if defined(_WIN32)
    (void)fd;
    _err(err, errcap, "mmap unsupported on this platform");
    return 0;
#else
    void* m = mmap(NULL, (size_t)f->len, PROT_READ, MAP_PRIVATE, fd, 0);
    if (m == MAP_FAILED) {
        // Fallback: heap read (small files / exotic fs without mmap).
        m = malloc((size_t)f->len);
        if (!m) { close(fd); _err(err, errcap, "out of memory"); return 0; }
        size_t got = 0;
        while (got < (size_t)f->len) {
            ssize_t r = read(fd, (char*)m + got, (size_t)f->len - got);
            if (r <= 0) break;
            got += (size_t)r;
        }
        close(fd);
        f->fd = -1;
        if (got < (size_t)f->len) { free(m); _err(err, errcap, "short read"); return 0; }
        f->map = m;
        f->is_mmap = 0;
        return 1;
    }
    f->map = m;
    f->is_mmap = 1;
    f->fd = fd;
    return 1;
#endif
}

static void _map_close(KxFileMap* f) {
    if (f->is_mmap && f->map) munmap(f->map, (size_t)f->len);
    else free(f->map);
    if (f->fd >= 0) close(f->fd);
    free(f->path);
    memset(f, 0, sizeof(*f));
    f->fd = -1;
}

// ---- source object ----------------------------------------------------------------

typedef struct {
    char* key;
    uint32_t type;      // gguf value type
    int64_t i;
    double f;
    char* s;            // owned for string type
    const void* arr;    // borrowed array data (gguf numeric arrays)
    char** arr_strs;    // owned string-array elements (gguf string arrays)
    uint32_t arr_type;
    uint64_t arr_len;
} GgufKV;

struct KxTensorSource {
    char format[16];
    KxFileMap* files;
    int n_files;
    int files_cap;
    KxTensorInfo* tensors;
    int n_tensors;
    int tensors_cap;
    JVal** doms;        // safetensors header DOMs (owned while open)
    int n_doms;
    JVal* meta_json;    // borrowed into a dom (safetensors/kx) or NULL
    GgufKV* kvs;
    int n_kvs;
    void** owned;        // owned buffers (inflated / de-strided pt data)
    int n_owned;
    int owned_cap;
};

static int _src_own(KxTensorSource* src, void* p) {
    if (!p) return 0;
    if (src->n_owned >= src->owned_cap) {
        int ncap = src->owned_cap ? src->owned_cap * 2 : 16;
        void** nb = (void**)realloc(src->owned, (size_t)ncap * sizeof(void*));
        if (!nb) return 0;
        src->owned = nb;
        src->owned_cap = ncap;
    }
    src->owned[src->n_owned++] = p;
    return 1;
}

static KxTensorSource* _src_new(const char* format) {
    KxTensorSource* src = (KxTensorSource*)calloc(1, sizeof(KxTensorSource));
    if (!src) return NULL;
    snprintf(src->format, sizeof(src->format), "%s", format);
    return src;
}

static int _src_add_tensor(KxTensorSource* src, const char* name, int dtype,
                           const int64_t* shape, int64_t ndim,
                           const void* data, uint64_t nbytes, char* err, size_t errcap) {
    for (int i = 0; i < src->n_tensors; i++) {
        if (strcmp(src->tensors[i].name, name) == 0) {
            _errf(err, errcap, "duplicate tensor in file: %s", name);
            return 0;
        }
    }
    if (src->n_tensors >= src->tensors_cap) {
        int ncap = src->tensors_cap ? src->tensors_cap * 2 : 64;
        KxTensorInfo* nt = (KxTensorInfo*)realloc(src->tensors, (size_t)ncap * sizeof(KxTensorInfo));
        if (!nt) { _err(err, errcap, "out of memory"); return 0; }
        src->tensors = nt;
        src->tensors_cap = ncap;
    }
    KxTensorInfo* t = &src->tensors[src->n_tensors];
    memset(t, 0, sizeof(*t));
    t->name = strdup(name);
    t->shape = (int64_t*)malloc((size_t)(ndim > 0 ? ndim : 1) * sizeof(int64_t));
    if (!t->name || !t->shape) {
        free(t->name); free(t->shape);
        _err(err, errcap, "out of memory");
        return 0;
    }
    for (int64_t d = 0; d < ndim; d++) t->shape[d] = shape[d];
    t->dtype = dtype;
    t->ndim = ndim;
    t->data = data;
    t->nbytes = nbytes;
    src->n_tensors++;
    return 1;
}

static int _elem_size(int dtype) {
    switch (dtype) {
        case KXDT_F32: return 4;
        case KXDT_F16: return 2;
        case KXDT_I8: return 1;
        case KXDT_U8: return 1;
        case KXDT_I32: return 4;
        case KXDT_I64: return 8;
        case KXDT_F64: return 8;
        case KXDT_BF16: return 2;
        default: return 0;
    }
}

static int _st_dtype(const char* name) {
    if (!name) return KXDT_UNKNOWN;
    if (strcmp(name, "F32") == 0) return KXDT_F32;
    if (strcmp(name, "F16") == 0) return KXDT_F16;
    if (strcmp(name, "I8") == 0) return KXDT_I8;
    if (strcmp(name, "U8") == 0) return KXDT_U8;
    if (strcmp(name, "I32") == 0) return KXDT_I32;
    if (strcmp(name, "I64") == 0) return KXDT_I64;
    if (strcmp(name, "F64") == 0) return KXDT_F64;
    if (strcmp(name, "BF16") == 0) return KXDT_BF16;
    return KXDT_UNKNOWN;
}

static uint64_t _rd_le64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}

// ---- safetensors ------------------------------------------------------------------

static int _parse_safetensors(KxTensorSource* src, const char* path, char* err, size_t errcap) {
    KxFileMap fm;
    if (!_map_open(&fm, path, err, errcap)) return 0;
    const uint8_t* base = (const uint8_t*)fm.map;
    if (fm.len < 8) { _err(err, errcap, "safetensors: file too small"); _map_close(&fm); return 0; }
    uint64_t hlen = _rd_le64(base);
    if (hlen > fm.len - 8 || hlen > (1ULL << 28)) {
        _err(err, errcap, "safetensors: header length out of range");
        _map_close(&fm);
        return 0;
    }
    JVal* dom = flint_json_parse_dom((const char*)base + 8, (size_t)hlen);
    if (!dom || dom->type != J_OBJ) {
        json_free(dom);
        _err(err, errcap, "safetensors: invalid header JSON");
        _map_close(&fm);
        return 0;
    }
    // keep DOM alive for tensor data pointers validity checks/metadata
    src->doms = (JVal**)realloc(src->doms, (size_t)(src->n_doms + 1) * sizeof(JVal*));
    src->doms[src->n_doms++] = dom;
    const JVal* meta = json_obj_get(dom, "__metadata__");
    if (meta && meta->type == J_OBJ && !src->meta_json) src->meta_json = (JVal*)meta;

    if (src->n_files >= src->files_cap) {
        src->files_cap = src->files_cap ? src->files_cap * 2 : 4;
        src->files = (KxFileMap*)realloc(src->files, (size_t)src->files_cap * sizeof(KxFileMap));
    }
    int file_idx = src->n_files;
    src->files[src->n_files++] = fm;
    uint64_t data_start = 8 + hlen;

    for (int i = 0; i < dom->n; i++) {
        const char* key = dom->keys[i];
        if (strcmp(key, "__metadata__") == 0) continue;
        const JVal* tv = dom->items[i];
        if (!tv || tv->type != J_OBJ) {
            _errf(err, errcap, "safetensors: bad tensor entry: %s", key);
            return 0;
        }
        const char* dtname = json_as_str(json_obj_get(tv, "dtype"), NULL);
        int dtype = _st_dtype(dtname);
        const JVal* shapev = json_obj_get(tv, "shape");
        const JVal* offv = json_obj_get(tv, "data_offsets");
        if (!shapev || shapev->type != J_ARR || !offv || offv->type != J_ARR || offv->n != 2) {
            _errf(err, errcap, "safetensors: bad shape/offsets for %s", key);
            return 0;
        }
        int64_t ndim = shapev->n;
        if (ndim > 8) { _err(err, errcap, "safetensors: rank too large"); return 0; }
        int64_t shapebuf[8];
        __uint128_t numel = 1;
        for (int64_t d = 0; d < ndim; d++) {
            double dv = json_as_num(shapev->items[d], -1.0);
            if (dv < 0 || dv > 2147483647.0 || dv != (double)(int64_t)dv) {
                _errf(err, errcap, "safetensors: bad shape dim for %s", key);
                return 0;
            }
            shapebuf[d] = (int64_t)dv;
            numel *= (unsigned long long)shapebuf[d];
        }
        if (ndim == 0) numel = 1;
        if (numel > ((__uint128_t)1 << 40)) { _err(err, errcap, "safetensors: tensor too large"); return 0; }
        double dstart = json_as_num(offv->items[0], -1.0);
        double dend = json_as_num(offv->items[1], -1.0);
        // offsets can exceed 2^53 only absurdly; use exact u64 path via f64
        // rounding guard: values are byte offsets < file size, checked next.
        if (dstart < 0 || dend < dstart || dend > 9.0e15) {
            _errf(err, errcap, "safetensors: bad data_offsets for %s", key);
            return 0;
        }
        uint64_t start = (uint64_t)dstart, end = (uint64_t)dend;
        if (end > fm.len || data_start > fm.len || start > fm.len - data_start ||
            end > fm.len - data_start + start /*implied by end<=len check below*/) {
            _errf(err, errcap, "safetensors: offsets out of range for %s", key);
            return 0;
        }
        if (data_start + end > fm.len) {
            _errf(err, errcap, "safetensors: offsets out of range for %s", key);
            return 0;
        }
        uint64_t nbytes = end - start;
        int esz = _elem_size(dtype);
        if (esz > 0) {
            uint64_t expect = 0;
            if (!_checked_mul_u128((uint64_t)numel, (uint64_t)esz, UINT64_MAX, &expect) || expect != nbytes) {
                _errf(err, errcap, "safetensors: size mismatch for %s", key);
                return 0;
            }
        }
        (void)file_idx;
        if (!_src_add_tensor(src, key, dtype, shapebuf, ndim,
                             base + data_start + start, nbytes, err, errcap))
            return 0;
    }
    return 1;
}

static int _parse_st_index(KxTensorSource* src, const char* dir, const char* index_path,
                           char* err, size_t errcap) {
    KxFileMap fm;
    if (!_map_open(&fm, index_path, err, errcap)) return 0;
    JVal* dom = flint_json_parse_dom((const char*)fm.map, (size_t)fm.len);
    _map_close(&fm);
    if (!dom) { _err(err, errcap, "safetensors index: invalid JSON"); return 0; }
    const JVal* wm = json_obj_get(dom, "weight_map");
    if (!wm || wm->type != J_OBJ || wm->n == 0) {
        json_free(dom);
        _err(err, errcap, "safetensors index: missing weight_map");
        return 0;
    }
    // distinct shard files in first-use order
    char** shards = NULL;
    int n_shards = 0, cap = 0;
    for (int i = 0; i < wm->n; i++) {
        const char* fname = json_as_str(wm->items[i], NULL);
        if (!fname || strchr(fname, '/') || strstr(fname, "..") || fname[0] == '.' ) {
            // shard names must be plain basenames (no traversal out of dir)
            if (!fname || strchr(fname, '/') || strstr(fname, "..")) {
                for (int q = 0; q < n_shards; q++) free(shards[q]);
                free(shards);
                json_free(dom);
                _err(err, errcap, "safetensors index: unsafe shard name");
                return 0;
            }
        }
        int seen = 0;
        for (int q = 0; q < n_shards; q++) if (strcmp(shards[q], fname) == 0) { seen = 1; break; }
        if (!seen) {
            if (n_shards >= cap) { cap = cap ? cap * 2 : 8; shards = (char**)realloc(shards, (size_t)cap * sizeof(char*)); }
            shards[n_shards++] = strdup(fname);
        }
    }
    int ok = 1;
    for (int si = 0; si < n_shards && ok; si++) {
        char full[4096];
        snprintf(full, sizeof(full), "%s/%s", dir, shards[si]);
        ok = _parse_safetensors(src, full, err, errcap);
    }
    for (int q = 0; q < n_shards; q++) free(shards[q]);
    free(shards);
    if (ok) {
        for (int i = 0; i < wm->n && ok; i++) {
            if (kx_source_find(src, wm->keys[i]) < 0) {
                _errf(err, errcap, "safetensors index: missing tensor %s", wm->keys[i]);
                ok = 0;
            }
        }
    }
    json_free(dom);
    return ok;
}

// ---- GGUF --------------------------------------------------------------------------------

typedef struct { const uint8_t* base; uint64_t len; uint64_t pos; int err; } Reader;

static uint32_t _rd_u32(Reader* r) {
    if (r->pos + 4 > r->len) { r->err = 1; return 0; }
    const uint8_t* p = r->base + r->pos;
    r->pos += 4;
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t _rd_u64(Reader* r) {
    if (r->pos + 8 > r->len) { r->err = 1; return 0; }
    uint64_t v = _rd_le64(r->base + r->pos);
    r->pos += 8;
    return v;
}
static char* _rd_ggstr(Reader* r) {
    uint64_t n = _rd_u64(r);
    if (r->err) return NULL;
    if (n > (1ULL << 24) || n > r->len - r->pos) { r->err = 1; return NULL; }
    char* s = (char*)malloc((size_t)n + 1);
    if (!s) { r->err = 1; return NULL; }
    memcpy(s, r->base + r->pos, (size_t)n);
    s[n] = '\0';
    r->pos += n;
    return s;
}
static void _rd_skip(Reader* r, uint64_t n) {
    if (n > r->len - r->pos) { r->err = 1; return; }
    r->pos += n;
}
static int _gguf_type_size(uint32_t t) {
    static const int sizes[] = {4,2,0,0,4,4,4,1,2,2,4,4,8,8,8,1,0,0,4,4,4,2,2,2,2,8,8};
    // ggml types we map: 0 F32,1 F16,2 Q4_0,3 Q4_1,6 Q5_0,7 Q5_1,8 Q8_0,9 Q8_1,10 Q2_K... block sizes handled separately
    if (t == 0) return 4;
    if (t == 1) return 2;
    if (t == 4 || t == 5 || t == 6) return 4;
    if (t == 7 || t == 17) return 1;
    if (t == 10 || t == 30) return 2;
    if (t == 18 || t == 19 || t == 20) return 4;
    if (t == 21 || t == 22 || t == 23 || t == 24) return 2;
    if (t == 25 || t == 26) return 8;
    (void)sizes;
    return 0;
}
static int _gguf_block_bytes(uint32_t t) {
    // bytes per 32-element block for quantized ggml types
    switch (t) {
        case 2: return 18;  // Q4_0
        case 3: return 20;  // Q4_1
        case 6: return 22;  // Q5_0
        case 7: return 24;  // Q5_1
        case 8: return 34;  // Q8_0
        case 9: return 34;  // Q8_1
        case 10: return 84; // Q2_K
        case 11: return 110; // Q3_K
        case 12: return 144; // Q4_K
        case 13: return 192; // Q5_K
        case 14: return 210; // Q6_K
        case 15: return 68;  // Q8_K
        case 16: return 24;  // IQ2_XXS (approx block accounting, unsupported tensors rejected at load)
        case 17: return 1;   // I8 handled as plain below (unreachable)
        default: return 0;
    }
}
static int _gguf_map_dtype(uint32_t t) {
    switch (t) {
        case 0: return KXDT_F32;
        case 1: return KXDT_F16;
        case 30: return KXDT_BF16;
        case 2: return KXDT_Q4_0;
        case 3: return KXDT_Q4_1;
        case 8: return KXDT_Q8_0;
        case 10: return KXDT_Q2_K;
        case 11: return KXDT_Q3_K;
        case 12: return KXDT_Q4_K;
        case 13: return KXDT_Q5_K;
        case 14: return KXDT_Q6_K;
        default: return KXDT_UNKNOWN;
    }
}

static int _kv_type_size(uint32_t t) {
    switch (t) {
        case 0: case 1: case 7: return 1;
        case 2: case 3: return 2;
        case 4: case 5: case 6: return 4;
        case 10: case 11: case 12: return 8;
        default: return 0;
    }
}

static void _kv_store_num(GgufKV* kv, uint32_t t, const uint8_t* p) {
    kv->type = t;
    switch (t) {
        case 0: kv->i = p[0]; break;
        case 1: kv->i = (int8_t)p[0]; break;
        case 2: kv->i = (uint16_t)(p[0] | (p[1] << 8)); break;
        case 3: kv->i = (int16_t)(p[0] | (p[1] << 8)); break;
        case 4: kv->i = (uint32_t)(p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24)); break;
        case 5: kv->i = (int32_t)(p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24)); break;
        case 6: { float fv; memcpy(&fv, p, 4); kv->f = fv; kv->i = (int64_t)fv; break; }
        case 7: kv->i = p[0]; break;
        case 10: kv->i = (int64_t)_rd_le64(p); break;
        case 11: kv->i = (int64_t)_rd_le64(p); break;
        case 12: { double dv; memcpy(&dv, p, 8); kv->f = dv; kv->i = (int64_t)dv; break; }
        default: kv->i = 0; break;
    }
}

static int _parse_gguf(KxTensorSource* src, const char* path, char* err, size_t errcap) {
    KxFileMap fm;
    if (!_map_open(&fm, path, err, errcap)) return 0;
    const uint8_t* base = (const uint8_t*)fm.map;
    Reader r;
    r.base = base; r.len = fm.len; r.pos = 0; r.err = 0;
    int ok = 0;
    if (fm.len < 24 || memcmp(base, "GGUF", 4) != 0) {
        _err(err, errcap, "gguf: bad magic");
        goto done;
    }
    r.pos = 4;
    uint32_t version = _rd_u32(&r);
    if (r.err || (version != 2 && version != 3)) {
        _err(err, errcap, "gguf: unsupported version (only 2/3)");
        goto done;
    }
    uint64_t n_tensors = _rd_u64(&r);
    uint64_t n_kv = _rd_u64(&r);
    if (r.err || n_tensors > 1000000 || n_kv > 1000000) {
        _err(err, errcap, "gguf: implausible counts");
        goto done;
    }
    src->kvs = (GgufKV*)calloc((size_t)(n_kv > 0 ? n_kv : 1), sizeof(GgufKV));
    src->n_kvs = 0;
    uint32_t alignment = 32;
    for (uint64_t i = 0; i < n_kv && !r.err; i++) {
        char* key = _rd_ggstr(&r);
        if (r.err) { free(key); break; }
        uint32_t type = _rd_u32(&r);
        GgufKV* kv = &src->kvs[src->n_kvs];
        memset(kv, 0, sizeof(*kv));
        kv->key = key;
        kv->type = type;
        if (type == 8) { // string
            kv->s = _rd_ggstr(&r);
            if (r.err) { src->n_kvs++; break; }
        } else if (type == 9) { // array
            uint32_t et = _rd_u32(&r);
            uint64_t alen = _rd_u64(&r);
            kv->arr_type = et;
            kv->arr_len = alen;
            if (r.err) break;
            if (et == 8) {
                if (alen > 1000000) { r.err = 1; break; }
                kv->arr_strs = (char**)calloc((size_t)(alen > 0 ? alen : 1), sizeof(char*));
                if (!kv->arr_strs) { r.err = 1; break; }
                uint64_t got = 0;
                for (uint64_t q = 0; q < alen && !r.err; q++) {
                    kv->arr_strs[q] = _rd_ggstr(&r);
                    if (!r.err) got++;
                }
                kv->arr_len = got;
                if (r.err) { src->n_kvs++; break; }
            } else {
                int esz = _kv_type_size(et);
                if (esz <= 0) { r.err = 1; break; }
                uint64_t need = 0;
                if (!_checked_mul_u128(alen, (uint64_t)esz, UINT64_MAX, &need) || need > r.len - r.pos) { r.err = 1; break; }
                kv->arr = r.base + r.pos;
                r.pos += need;
            }
        } else {
            int sz = _kv_type_size(type);
            if (sz <= 0 || r.pos + (uint64_t)sz > r.len) { r.err = 1; src->n_kvs++; break; }
            _kv_store_num(kv, type, r.base + r.pos);
            r.pos += (uint64_t)sz;
        }
        src->n_kvs++;
        if (strcmp(key, "general.alignment") == 0 && (kv->type == 4 || kv->type == 10)) {
            alignment = (uint32_t)kv->i;
            if (alignment == 0 || alignment > 4096 || (alignment & (alignment - 1)) != 0) {
                _err(err, errcap, "gguf: bad alignment");
                goto done;
            }
        }
    }
    if (r.err) { _err(err, errcap, "gguf: malformed metadata"); goto done; }

    typedef struct { char* name; uint32_t n_dims; uint64_t dims[8]; uint32_t type; uint64_t offset; } GTInfo;
    GTInfo* infos = (GTInfo*)calloc((size_t)(n_tensors > 0 ? n_tensors : 1), sizeof(GTInfo));
    if (!infos) { _err(err, errcap, "out of memory"); goto done; }
    int infos_ok = 1;
    for (uint64_t i = 0; i < n_tensors && infos_ok; i++) {
        GTInfo* gi = &infos[i];
        gi->name = _rd_ggstr(&r);
        gi->n_dims = _rd_u32(&r);
        if (r.err || gi->n_dims > 8) { infos_ok = 0; break; }
        for (uint32_t d = 0; d < gi->n_dims; d++) gi->dims[d] = _rd_u64(&r);
        gi->type = _rd_u32(&r);
        gi->offset = _rd_u64(&r);
        if (r.err) infos_ok = 0;
    }
    if (!infos_ok) {
        for (uint64_t i = 0; i < n_tensors; i++) free(infos[i].name);
        free(infos);
        _err(err, errcap, "gguf: malformed tensor infos");
        goto done;
    }
    uint64_t data_start = (r.pos + alignment - 1) & ~(uint64_t)(alignment - 1);
    if (data_start > fm.len) {
        for (uint64_t i = 0; i < n_tensors; i++) free(infos[i].name);
        free(infos);
        _err(err, errcap, "gguf: data start out of range");
        goto done;
    }
    if (src->n_files >= src->files_cap) {
        src->files_cap = src->files_cap ? src->files_cap * 2 : 4;
        src->files = (KxFileMap*)realloc(src->files, (size_t)src->files_cap * sizeof(KxFileMap));
    }
    src->files[src->n_files++] = fm;
    ok = 1;
    for (uint64_t i = 0; i < n_tensors && ok; i++) {
        GTInfo* gi = &infos[i];
        __uint128_t numel = 1;
        for (uint32_t d = 0; d < gi->n_dims; d++) {
            if (gi->dims[d] > (1ULL << 40)) { _err(err, errcap, "gguf: dim too large"); ok = 0; break; }
            numel *= gi->dims[d];
        }
        if (!ok) break;
        if (numel > ((__uint128_t)1 << 40)) { _err(err, errcap, "gguf: tensor too large"); ok = 0; break; }
        int dtype = _gguf_map_dtype(gi->type);
        uint64_t nbytes = 0;
        int bb = _gguf_block_bytes(gi->type);
        int is_kquant = (gi->type >= 10 && gi->type <= 14);
        if (is_kquant) {
            // K-quant super-blocks hold 256 elements (not 32).
            if (numel % 256 != 0) { _errf(err, errcap, "gguf: k-quant tensor size not multiple of 256: %s", gi->name); ok = 0; break; }
            if (!_checked_mul_u128((uint64_t)(numel / 256), (uint64_t)bb, UINT64_MAX, &nbytes)) { _err(err, errcap, "gguf: size overflow"); ok = 0; break; }
        } else if (bb > 0 && gi->type != 17 && dtype != KXDT_UNKNOWN) {
            if (numel % 32 != 0) { _errf(err, errcap, "gguf: quantized tensor size not multiple of 32: %s", gi->name); ok = 0; break; }
            if (!_checked_mul_u128((uint64_t)(numel / 32), (uint64_t)bb, UINT64_MAX, &nbytes)) { _err(err, errcap, "gguf: size overflow"); ok = 0; break; }
        } else {
            int esz = _gguf_type_size(gi->type);
            dtype = _gguf_map_dtype(gi->type);
            if (esz > 0) {
                if (!_checked_mul_u128((uint64_t)numel, (uint64_t)esz, UINT64_MAX, &nbytes)) { _err(err, errcap, "gguf: size overflow"); ok = 0; break; }
            } else {
                nbytes = 0; // unknown type: listed, loader rejects on use
            }
            if (gi->type == 17) dtype = KXDT_I8; // ggml I8 plain
        }
        __uint128_t endpos = (__uint128_t)data_start + gi->offset + nbytes;
        if (endpos > fm.len) { _errf(err, errcap, "gguf: tensor out of range: %s", gi->name); ok = 0; break; }
        int64_t shapebuf[8];
        for (uint32_t d = 0; d < gi->n_dims; d++) shapebuf[d] = (int64_t)gi->dims[gi->n_dims - 1 - d];
        if (!_src_add_tensor(src, gi->name, dtype, shapebuf, gi->n_dims,
                             base + data_start + gi->offset, nbytes, err, errcap)) { ok = 0; break; }
    }
    for (uint64_t i = 0; i < n_tensors; i++) free(infos[i].name);
    free(infos);
    if (!ok) {
        // file map ownership moved to src on success path only; on failure
        // tensors may point into fm - caller closes src which closes files.
        // If we failed before registering fm, close it here.
        int registered = 0;
        for (int fi = 0; fi < src->n_files; fi++) if (src->files[fi].map == fm.map) { registered = 1; break; }
        if (!registered) _map_close(&fm);
    }
    return ok;
done:
    _map_close(&fm);
    return 0;
}

// ---- native KXCF -------------------------------------------------------------------------

static int _parse_kx(KxTensorSource* src, const char* path, char* err, size_t errcap) {
    KxFileMap fm;
    if (!_map_open(&fm, path, err, errcap)) return 0;
    const uint8_t* base = (const uint8_t*)fm.map;
    Reader r;
    r.base = base; r.len = fm.len; r.pos = 0; r.err = 0;
    int ok = 0;
    if (fm.len < 12 || memcmp(base, "KXCF", 4) != 0) { _err(err, errcap, "kx: bad magic"); goto done; }
    r.pos = 4;
    uint32_t version = _rd_u32(&r);
    uint32_t cfg_len = _rd_u32(&r);
    if (r.err || version != 1 || cfg_len > (1U << 24) || r.pos + cfg_len > r.len) {
        _err(err, errcap, "kx: bad header");
        goto done;
    }
    if (cfg_len > 0) {
        JVal* dom = flint_json_parse_dom((const char*)base + r.pos, cfg_len);
        if (dom) {
            src->doms = (JVal**)realloc(src->doms, (size_t)(src->n_doms + 1) * sizeof(JVal*));
            src->doms[src->n_doms++] = dom;
            src->meta_json = dom;
        }
        r.pos += cfg_len;
    }
    if (src->n_files >= src->files_cap) {
        src->files_cap = src->files_cap ? src->files_cap * 2 : 4;
        src->files = (KxFileMap*)realloc(src->files, (size_t)src->files_cap * sizeof(KxFileMap));
    }
    src->files[src->n_files++] = fm;
    ok = 1;
    while (r.pos < r.len && ok) {
        uint32_t name_len = _rd_u32(&r);
        if (r.err || name_len == 0 || name_len > 4096) { _err(err, errcap, "kx: bad record name"); ok = 0; break; }
        if (r.pos + name_len > r.len) { _err(err, errcap, "kx: truncated record"); ok = 0; break; }
        char namebuf[4100];
        memcpy(namebuf, base + r.pos, name_len);
        namebuf[name_len] = '\0';
        r.pos += name_len;
        uint32_t ndim = _rd_u32(&r);
        uint32_t dtype = _rd_u32(&r);
        if (r.err || ndim > 8) { _err(err, errcap, "kx: bad record header"); ok = 0; break; }
        int64_t shapebuf[8];
        __uint128_t numel = 1;
        for (uint32_t d = 0; d < ndim; d++) {
            shapebuf[d] = (int64_t)_rd_u64(&r);
            if (shapebuf[d] < 0) { ok = 0; break; }
            numel *= (uint64_t)shapebuf[d];
        }
        if (!ok || r.err) { _err(err, errcap, "kx: bad shape"); ok = 0; break; }
        if (ndim == 0) numel = 1;
        uint64_t nbytes = _rd_u64(&r);
        int esz = _elem_size((int)dtype);
        if (r.err || esz <= 0) { _err(err, errcap, "kx: unsupported dtype"); ok = 0; break; }
        uint64_t expect = 0;
        if (!_checked_mul_u128((uint64_t)numel, (uint64_t)esz, UINT64_MAX, &expect) || expect != nbytes) {
            _err(err, errcap, "kx: size mismatch");
            ok = 0; break;
        }
        if (nbytes > r.len - r.pos) { _err(err, errcap, "kx: truncated data"); ok = 0; break; }
        const void* tdata = base + r.pos;
        if (esz > 1 && ((uintptr_t)tdata % (uintptr_t)esz) != 0) {
            // Record data follows unaligned headers; consumers cast to
            // typed pointers, so misaligned records are copied owned.
            uint8_t* copy = (uint8_t*)malloc(nbytes ? (size_t)nbytes : 1);
            if (!copy || !_src_own(src, copy)) { free(copy); _err(err, errcap, "out of memory"); ok = 0; break; }
            if (nbytes) memcpy(copy, tdata, (size_t)nbytes);
            tdata = copy;
        }
        if (!_src_add_tensor(src, namebuf, (int)dtype, shapebuf, ndim,
                             tdata, nbytes, err, errcap)) { ok = 0; break; }
        r.pos += nbytes;
    }
    if (!ok) {
        int registered = 0;
        for (int fi = 0; fi < src->n_files; fi++) if (src->files[fi].map == fm.map) { registered = 1; break; }
        if (!registered) _map_close(&fm);
    }
    return ok;
done:
    _map_close(&fm);
    return 0;
}

// ---- PyTorch .pt (zip torch.save) ------------------------------------------
// Supported subset (Batch 10): zip container (STORE + DEFLATE entries),
// pickle protocol 2-4 subset VM sufficient for state_dicts (dicts of
// tensors), storage persistent-ids, _rebuild_tensor_v2 / _rebuild_tensor
// / _rebuild_parameter, OrderedDict. Tensor dtypes come from the
// storage class in the persistent id (FloatStorage etc.). Legacy
// (non-zip) .pt, script archives (TorchScript code), quantized/meta/
// sparse tensors, and TensorFlow SavedModel are clean errors, never
// partial loads. Pickle is untrusted input: this VM only builds the
// value graph above - it never calls into host code.
typedef struct {
    char* name;
    const uint8_t* data;
    uint64_t len;
    uint8_t* owned; // inflated buffer when non-NULL (transferred to source)
} ZipEntry;
typedef struct { ZipEntry* e; int n; int cap; } ZipList;

static uint16_t _rd_le16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t _rd_le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// Raw DEFLATE (RFC 1951) decoder, puff-style canonical Huffman walk.
typedef struct { const uint8_t* in; uint64_t in_len; uint64_t bit_pos; } _BitRd;
static int _br_bits(_BitRd* b, int n, uint32_t* out) {
    if (b->bit_pos + (uint64_t)n > b->in_len * 8) return 0;
    uint32_t v = 0;
    for (int i = 0; i < n; i++) {
        uint64_t byte = b->bit_pos >> 3;
        v |= (uint32_t)((b->in[byte] >> (b->bit_pos & 7)) & 1) << i;
        b->bit_pos++;
    }
    *out = v;
    return 1;
}
typedef struct { uint16_t counts[16]; uint16_t symbols[320]; } _Huff;
static int _huff_build(_Huff* h, const uint8_t* lengths, int n) {
    memset(h, 0, sizeof(*h));
    for (int i = 0; i < n; i++) h->counts[lengths[i]]++;
    if (h->counts[0] == n) return 0;
    int left = 1;
    for (int len = 1; len <= 15; len++) {
        left <<= 1;
        left -= h->counts[len];
        if (left < 0) return 0;
    }
    uint16_t offs[16] = {0};
    for (int len = 1; len < 15; len++) offs[len + 1] = offs[len] + h->counts[len];
    for (int i = 0; i < n; i++) if (lengths[i]) h->symbols[offs[lengths[i]]++] = (uint16_t)i;
    return 1;
}
static int _huff_decode(_BitRd* b, const _Huff* h, int* sym) {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= 15; len++) {
        uint32_t bit;
        if (!_br_bits(b, 1, &bit)) return 0;
        code |= (int)bit;
        int count = h->counts[len];
        if (code - first < count) { *sym = h->symbols[index + (code - first)]; return 1; }
        index += count;
        first = (first + count) << 1;
        code <<= 1;
    }
    return 0;
}
static const uint16_t _LEN_BASE[29] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
static const uint8_t _LEN_EXT[29] = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
static const uint16_t _DIST_BASE[30] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
static const uint8_t _DIST_EXT[30] = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};
static int _inflate_raw(const uint8_t* in, uint64_t in_len, uint8_t* out, uint64_t out_len) {
    _BitRd b;
    b.in = in; b.in_len = in_len; b.bit_pos = 0;
    uint64_t produced = 0;
    static const int clen_order[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
    for (;;) {
        uint32_t bfinal = 0, btype = 0;
        if (!_br_bits(&b, 1, &bfinal) || !_br_bits(&b, 2, &btype)) return 0;
        if (btype == 0) {
            b.bit_pos = (b.bit_pos + 7) & ~(uint64_t)7;
            uint64_t byte = b.bit_pos >> 3;
            if (byte + 4 > in_len) return 0;
            uint32_t len = _rd_le16(in + byte);
            uint32_t nlen = _rd_le16(in + byte + 2);
            if (len != (uint16_t)~nlen) return 0;
            byte += 4;
            if (byte + len > in_len || produced + len > out_len) return 0;
            memcpy(out + produced, in + byte, len);
            produced += len;
            b.bit_pos = (byte + len) * 8;
        } else if (btype == 1 || btype == 2) {
            _Huff lit, dist;
            uint8_t lengths[320];
            int nlit, ndist;
            if (btype == 1) {
                nlit = 288; ndist = 32;
                for (int i = 0; i < 144; i++) lengths[i] = 8;
                for (int i = 144; i < 256; i++) lengths[i] = 9;
                for (int i = 256; i < 280; i++) lengths[i] = 7;
                for (int i = 280; i < 288; i++) lengths[i] = 8;
                if (!_huff_build(&lit, lengths, nlit)) return 0;
                for (int i = 0; i < ndist; i++) lengths[i] = 5;
                if (!_huff_build(&dist, lengths, ndist)) return 0;
            } else {
                uint32_t hlit = 0, hdist = 0, hclen = 0;
                if (!_br_bits(&b, 5, &hlit) || !_br_bits(&b, 5, &hdist) || !_br_bits(&b, 4, &hclen)) return 0;
                nlit = (int)hlit + 257;
                ndist = (int)hdist + 1;
                hclen += 4;
                if (nlit > 288 || ndist > 32 || hclen > 19) return 0;
                uint8_t clen[19] = {0};
                for (uint32_t i = 0; i < hclen; i++) {
                    uint32_t v;
                    if (!_br_bits(&b, 3, &v)) return 0;
                    clen[clen_order[i]] = (uint8_t)v;
                }
                _Huff ch;
                if (!_huff_build(&ch, clen, 19)) return 0;
                int total = nlit + ndist;
                int idx = 0;
                while (idx < total) {
                    int sym;
                    if (!_huff_decode(&b, &ch, &sym)) return 0;
                    if (sym < 16) {
                        lengths[idx++] = (uint8_t)sym;
                    } else if (sym == 16) {
                        if (idx == 0) return 0;
                        uint32_t rep;
                        if (!_br_bits(&b, 2, &rep)) return 0;
                        rep += 3;
                        if (idx + (int)rep > total) return 0;
                        uint8_t prev = lengths[idx - 1];
                        while (rep--) lengths[idx++] = prev;
                    } else if (sym == 17) {
                        uint32_t rep;
                        if (!_br_bits(&b, 3, &rep)) return 0;
                        rep += 3;
                        if (idx + (int)rep > total) return 0;
                        while (rep--) lengths[idx++] = 0;
                    } else {
                        uint32_t rep;
                        if (!_br_bits(&b, 7, &rep)) return 0;
                        rep += 11;
                        if (idx + (int)rep > total) return 0;
                        while (rep--) lengths[idx++] = 0;
                    }
                }
                if (!_huff_build(&lit, lengths, nlit)) return 0;
                if (!_huff_build(&dist, lengths + nlit, ndist)) return 0;
            }
            for (;;) {
                int sym;
                if (!_huff_decode(&b, &lit, &sym)) return 0;
                if (sym < 256) {
                    if (produced >= out_len) return 0;
                    out[produced++] = (uint8_t)sym;
                } else if (sym == 256) {
                    break;
                } else {
                    int li = sym - 257;
                    if (li < 0 || li >= 29) return 0;
                    uint32_t extra = 0;
                    if (_LEN_EXT[li] && !_br_bits(&b, _LEN_EXT[li], &extra)) return 0;
                    uint64_t length = (uint64_t)_LEN_BASE[li] + extra;
                    int dsym;
                    if (!_huff_decode(&b, &dist, &dsym)) return 0;
                    if (dsym < 0 || dsym >= 30) return 0;
                    uint32_t dextra = 0;
                    if (_DIST_EXT[dsym] && !_br_bits(&b, _DIST_EXT[dsym], &dextra)) return 0;
                    uint64_t distance = (uint64_t)_DIST_BASE[dsym] + dextra;
                    if (distance > produced || produced + length > out_len) return 0;
                    for (uint64_t i = 0; i < length; i++) {
                        out[produced] = out[produced - distance];
                        produced++;
                    }
                }
            }
        } else {
            return 0;
        }
        if (bfinal) break;
    }
    return produced == out_len;
}

static void _zip_free(ZipList* z) {
    for (int i = 0; i < z->n; i++) {
        free(z->e[i].name);
        free(z->e[i].owned);
    }
    free(z->e);
    memset(z, 0, sizeof(*z));
}
static int _zip_parse(const uint8_t* base, uint64_t len, ZipList* out, char* err, size_t errcap) {
    memset(out, 0, sizeof(*out));
    if (len < 22) { _err(err, errcap, "pt: file too small for zip"); return 0; }
    uint64_t scan_start = len > 22 + 65536 ? len - 22 - 65536 : 0;
    uint64_t eocd = UINT64_MAX;
    for (uint64_t i = len - 22 + 1; i-- > scan_start;) {
        if (memcmp(base + i, "PK\x05\x06", 4) == 0) { eocd = i; break; }
        if (i == scan_start) break;
    }
    if (eocd == UINT64_MAX) { _err(err, errcap, "pt: not a zip archive (legacy torch.save unsupported)"); return 0; }
    uint32_t count = _rd_le16(base + eocd + 10);
    uint32_t cd_size = _rd_le32(base + eocd + 12);
    uint32_t cd_off = _rd_le32(base + eocd + 16);
    if (count > 100000 || (uint64_t)cd_off + cd_size > len) {
        _err(err, errcap, "pt: zip central directory out of range");
        return 0;
    }
    uint64_t pos = cd_off;
    for (uint32_t i = 0; i < count; i++) {
        if (pos + 46 > len || memcmp(base + pos, "PK\x01\x02", 4) != 0) {
            _err(err, errcap, "pt: malformed zip central directory");
            _zip_free(out);
            return 0;
        }
        uint16_t method = _rd_le16(base + pos + 10);
        uint32_t comp = _rd_le32(base + pos + 20);
        uint32_t uncomp = _rd_le32(base + pos + 24);
        uint16_t nlen = _rd_le16(base + pos + 28);
        uint16_t elen = _rd_le16(base + pos + 30);
        uint16_t clen = _rd_le16(base + pos + 32);
        uint32_t local = _rd_le32(base + pos + 42);
        if (pos + 46 + nlen + elen + clen > len || (uint64_t)local + 30 > len) {
            _err(err, errcap, "pt: zip entry out of range");
            _zip_free(out);
            return 0;
        }
        char* name = (char*)malloc((size_t)nlen + 1);
        if (!name) { _err(err, errcap, "out of memory"); _zip_free(out); return 0; }
        memcpy(name, base + pos + 46, nlen);
        name[nlen] = 0;
        if (memcmp(base + local, "PK\x03\x04", 4) != 0 ||
            _rd_le16(base + local + 26) != nlen) {
            free(name);
            _err(err, errcap, "pt: zip local header mismatch");
            _zip_free(out);
            return 0;
        }
        uint64_t data_off = (uint64_t)local + 30 + _rd_le16(base + local + 26) + _rd_le16(base + local + 28);
        if (data_off + comp > len || (method == 0 && comp != uncomp)) {
            free(name);
            _err(err, errcap, "pt: zip entry data out of range");
            _zip_free(out);
            return 0;
        }
        if (out->n >= out->cap) {
            int ncap = out->cap ? out->cap * 2 : 32;
            ZipEntry* ne = (ZipEntry*)realloc(out->e, (size_t)ncap * sizeof(ZipEntry));
            if (!ne) { free(name); _err(err, errcap, "out of memory"); _zip_free(out); return 0; }
            out->e = ne;
            out->cap = ncap;
        }
        ZipEntry* e = &out->e[out->n];
        memset(e, 0, sizeof(*e));
        e->name = name;
        if (method == 0) {
            e->data = base + data_off;
            e->len = comp;
        } else if (method == 8) {
            if (uncomp > (1u << 31)) {
                free(name);
                _err(err, errcap, "pt: zip entry too large");
                _zip_free(out);
                return 0;
            }
            e->owned = (uint8_t*)malloc(uncomp ? uncomp : 1);
            if (!e->owned || !_inflate_raw(base + data_off, comp, e->owned, uncomp)) {
                free(e->owned);
                e->owned = NULL;
                free(name);
                _err(err, errcap, "pt: deflate decompression failed");
                _zip_free(out);
                return 0;
            }
            e->data = e->owned;
            e->len = uncomp;
        } else {
            free(name);
            _err(err, errcap, "pt: unsupported zip compression method");
            _zip_free(out);
            return 0;
        }
        out->n++;
        pos += 46 + nlen + elen + clen;
    }
    return 1;
}
static int _zip_ends_with(const char* s, const char* suf) {
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && strcmp(s + a - b, suf) == 0;
}
static int _zip_find_key(ZipList* z, const char* key) {
    if (!z || !key) return -1;
    for (int i = 0; i < z->n; i++) {
        const char* nm = z->e[i].name;
        size_t a = strlen(nm);
        const char* slash = strrchr(nm, '/');
        const char* base = slash ? slash + 1 : nm;
        if (strcmp(nm, key) == 0 || strcmp(base, key) == 0) return i;
        if (a > 5 && _zip_ends_with(nm, "/data/") == 0) { /* fallthrough */ }
        (void)a;
    }
    return -1;
}

// ---- pickle subset VM (state_dicts) ----------------------------------------
typedef enum { PV_NULL, PV_INT, PV_FLOAT, PV_STR, PV_BYTES, PV_LIST, PV_TUPLE, PV_DICT, PV_GLOBAL, PV_STORAGE, PV_TENSOR } PVKind;
typedef struct PVal PVal;
struct PVal {
    PVKind kind;
    int64_t i;
    double f;
    char* s;                 // STR/BYTES payload (owned, NUL-terminated copy)
    uint64_t slen;
    PVal** items;            // LIST/TUPLE elements; DICT pairs (k,v,k,v,...)
    int64_t n;               // entries in items (DICT: 2 per pair, k,v,...)
    int64_t cap;
    char* mod;               // GLOBAL
    char* name;
    char* key;               // STORAGE: zip entry key (owned) or NULL (inline)
    int dtype_hint;          // STORAGE/TENSOR dtype (KXDT_*), 0 = unknown -> KXDT_F32 is 0; see _pv_dtype_known
    PVal* storage;           // TENSOR
    int64_t offset;          // TENSOR element offset in storage
    int64_t* shape;
    int64_t ndim;
    int64_t* stride;         // TENSOR, NULL = contiguous
};
typedef struct {
    ZipList* zip;
    PVal** all;
    int64_t n_all, cap_all;
    PVal** memo;
    int64_t n_memo, cap_memo;
    int64_t memo_count; // occupied slots (CPython MEMOIZE uses len(memo))
} PParser;
static PVal* _pv_new(PParser* p, PVKind kind) {
    PVal* v = (PVal*)calloc(1, sizeof(PVal));
    if (!v) return NULL;
    v->kind = kind;
    v->dtype_hint = KXDT_UNKNOWN;
    if (p->n_all >= p->cap_all) {
        int64_t ncap = p->cap_all ? p->cap_all * 2 : 64;
        PVal** na = (PVal**)realloc(p->all, (size_t)ncap * sizeof(PVal*));
        if (!na) { free(v); return NULL; }
        p->all = na;
        p->cap_all = ncap;
    }
    p->all[p->n_all++] = v;
    return v;
}
static void _pv_free_all(PParser* p) {
    for (int64_t i = 0; i < p->n_all; i++) {
        PVal* v = p->all[i];
        free(v->s);
        free(v->items);
        free(v->mod);
        free(v->name);
        free(v->key);
        free(v->shape);
        free(v->stride);
        free(v);
    }
    free(p->all);
    free(p->memo);
    memset(p, 0, sizeof(*p));
}
static int _pv_push_item(PVal* c, PVal* item) {
    if (c->n >= c->cap) {
        int64_t ncap = c->cap ? c->cap * 2 : 8;
        PVal** ni = (PVal**)realloc(c->items, (size_t)ncap * sizeof(PVal*));
        if (!ni) return 0;
        c->items = ni;
        c->cap = ncap;
    }
    c->items[c->n++] = item;
    return 1;
}
static int _pv_dict_set(PVal* d, PVal* k, PVal* v) {
    for (int64_t i = 0; i + 1 < d->n; i += 2) {
        PVal* kk = d->items[i];
        if (kk && kk->kind == PV_STR && k && k->kind == PV_STR &&
            kk->slen == k->slen && memcmp(kk->s, k->s, (size_t)k->slen) == 0) {
            d->items[i + 1] = v;
            return 1;
        }
    }
    if (!_pv_push_item(d, k)) return 0;
    if (!_pv_push_item(d, v)) { d->n--; return 0; }
    return 1;
}
static char* _pv_strndup(const uint8_t* s, uint64_t n) {
    char* r = (char*)malloc((size_t)n + 1);
    if (!r) return NULL;
    memcpy(r, s, (size_t)n);
    r[n] = 0;
    return r;
}
static int _pv_dtype_from_name(const char* mod, const char* name) {
    char buf[256];
    snprintf(buf, sizeof(buf), "%s.%s", mod ? mod : "", name ? name : "");
    if (strstr(buf, "BFloat16")) return KXDT_BF16;
    if (strstr(buf, "FloatStorage") || strstr(buf, "FloatTensor")) return KXDT_F32;
    if (strstr(buf, "DoubleStorage") || strstr(buf, "DoubleTensor")) return KXDT_F64;
    if (strstr(buf, "HalfStorage") || strstr(buf, "HalfTensor")) return KXDT_F16;
    if (strstr(buf, "LongStorage") || strstr(buf, "LongTensor")) return KXDT_I64;
    if (strstr(buf, "IntStorage") || strstr(buf, "IntTensor")) return KXDT_I32;
    if (strstr(buf, "BoolStorage") || strstr(buf, "BoolTensor")) return KXDT_U8;
    if (strstr(buf, "ByteStorage") || strstr(buf, "ByteTensor")) return KXDT_U8;
    if (strstr(buf, "CharStorage") || strstr(buf, "CharTensor")) return KXDT_I8;
    return KXDT_UNKNOWN;
}
static int _pv_entry_exists(PParser* p, const char* key) {
    return _zip_find_key(p->zip, key) >= 0;
}
static PVal* _pv_storage_from_pid(PParser* p, PVal* pid, int depth) {
    PVal* st = _pv_new(p, PV_STORAGE);
    if (!st || depth > 8 || !pid) return st;
    // Walk the pid searching for a storage key (string matching a zip
    // entry basename, or an int) and a dtype-bearing storage class.
    PVal* stack[64];
    int sp = 0;
    stack[sp++] = pid;
    while (sp > 0) {
        PVal* v = stack[--sp];
        if (!v) continue;
        if (v->kind == PV_STR) {
            if (st->dtype_hint == KXDT_UNKNOWN) {
                int dt = _pv_dtype_from_name("", v->s);
                if (dt != KXDT_UNKNOWN) st->dtype_hint = dt;
            }
            if (!st->key && _pv_entry_exists(p, v->s)) st->key = strdup(v->s);
        } else if (v->kind == PV_GLOBAL) {
            int dt = _pv_dtype_from_name(v->mod, v->name);
            if (st->dtype_hint == KXDT_UNKNOWN && dt != KXDT_UNKNOWN) st->dtype_hint = dt;
        } else if (v->kind == PV_INT) {
            if (!st->key) {
                char buf[32];
                snprintf(buf, sizeof(buf), "%lld", (long long)v->i);
                if (_pv_entry_exists(p, buf)) st->key = strdup(buf);
            }
        } else if (v->kind == PV_TUPLE || v->kind == PV_LIST) {
            for (int64_t i = 0; i < v->n && sp < 60; i++) stack[sp++] = v->items[i];
        }
    }
    return st;
}
static PVal* _pv_apply(PParser* p, PVal* callable, PVal* args, char* err, size_t errcap);
static int _pv_tuple_ints(PVal* t, int64_t** out, int64_t* n_out) {
    if (!t || t->kind != PV_TUPLE) return 0;
    if (t->n > 8) return 0;
    int64_t* a = (int64_t*)malloc((size_t)(t->n > 0 ? t->n : 1) * sizeof(int64_t));
    if (!a) return 0;
    for (int64_t i = 0; i < t->n; i++) {
        if (!t->items[i] || t->items[i]->kind != PV_INT) { free(a); return 0; }
        a[i] = t->items[i]->i;
    }
    *out = a;
    *n_out = t->n;
    return 1;
}
static PVal* _pv_make_tensor(PParser* p, PVal* storage, PVal* args, char* err, size_t errcap) {
    PVal* t = _pv_new(p, PV_TENSOR);
    if (!t) { _err(err, errcap, "pt: out of memory"); return NULL; }
    t->storage = storage;
    t->dtype_hint = storage ? storage->dtype_hint : KXDT_UNKNOWN;
    if (args && args->kind == PV_TUPLE && args->n >= 4) {
        PVal* off = args->items[1];
        if (off && off->kind == PV_INT) t->offset = off->i;
        int64_t* dims = NULL, nd = 0;
        if (!_pv_tuple_ints(args->items[2], &dims, &nd)) {
            _err(err, errcap, "pt: bad tensor shape in pickle");
            return NULL;
        }
        t->shape = dims;
        t->ndim = nd;
        PVal* strd = args->items[3];
        if (strd && strd->kind == PV_TUPLE) {
            int64_t* st = NULL, ns = 0;
            if (!_pv_tuple_ints(strd, &st, &ns) || ns != nd) {
                free(st);
                _err(err, errcap, "pt: bad tensor stride in pickle");
                return NULL;
            }
            t->stride = st;
        }
    }
    return t;
}
static PVal* _pv_apply(PParser* p, PVal* callable, PVal* args, char* err, size_t errcap) {
    if (!callable || callable->kind != PV_GLOBAL) {
        _err(err, errcap, "pt: pickle REDUCE on non-callable");
        return NULL;
    }
    const char* name = callable->name ? callable->name : "";
    if (strcmp(name, "_rebuild_tensor_v2") == 0 || strcmp(name, "_rebuild_tensor") == 0) {
        if (!args || args->kind != PV_TUPLE || args->n < 3) {
            _err(err, errcap, "pt: bad _rebuild_tensor args");
            return NULL;
        }
        PVal* storage = args->items[0];
        if (storage && storage->kind == PV_BYTES) {
            PVal* st = _pv_new(p, PV_STORAGE);
            if (!st) { _err(err, errcap, "pt: out of memory"); return NULL; }
            st->s = _pv_strndup((const uint8_t*)storage->s, storage->slen);
            st->slen = storage->slen;
            storage = st;
        }
        if (!storage || storage->kind != PV_STORAGE) {
            _err(err, errcap, "pt: tensor storage is not a storage reference");
            return NULL;
        }
        return _pv_make_tensor(p, storage, args, err, errcap);
    }
    if (strcmp(name, "_rebuild_parameter") == 0 || strcmp(name, "_rebuild_parameter_with_state") == 0) {
        if (args && args->kind == PV_TUPLE && args->n >= 1) return args->items[0];
        _err(err, errcap, "pt: bad _rebuild_parameter args");
        return NULL;
    }
    if (strstr(name, "_rebuild_meta") || strstr(name, "_rebuild_qtensor") || strstr(name, "_rebuild_sparse")) {
        _err(err, errcap, "pt: meta/quantized/sparse tensors unsupported");
        return NULL;
    }
    if (strcmp(name, "OrderedDict") == 0) {
        PVal* d = _pv_new(p, PV_DICT);
        if (!d) { _err(err, errcap, "pt: out of memory"); return NULL; }
        if (args && args->kind == PV_TUPLE && args->n >= 1) {
            PVal* a0 = args->items[0];
            if (a0 && (a0->kind == PV_LIST || a0->kind == PV_TUPLE)) {
                for (int64_t i = 0; i < a0->n; i++) {
                    PVal* pair = a0->items[i];
                    if (pair && pair->kind == PV_TUPLE && pair->n == 2)
                        _pv_dict_set(d, pair->items[0], pair->items[1]);
                }
            } else if (a0 && a0->kind == PV_DICT) {
                for (int64_t i = 0; i + 1 < a0->n; i += 2)
                    _pv_dict_set(d, a0->items[i], a0->items[i + 1]);
            }
        }
        return d;
    }
    if (strstr(name, "UntypedStorage") || strcmp(name, "_load_from_bytes") == 0 ||
        strstr(name, "TypedStorage") || strcmp(name, "_new_with_bytes") == 0) {
        PVal* st = _pv_new(p, PV_STORAGE);
        if (!st) { _err(err, errcap, "pt: out of memory"); return NULL; }
        st->dtype_hint = _pv_dtype_from_name(callable->mod, name);
        if (args && args->kind == PV_TUPLE && args->n >= 1) {
            PVal* a0 = args->items[0];
            if (a0 && a0->kind == PV_BYTES) {
                st->s = _pv_strndup((const uint8_t*)a0->s, a0->slen);
                st->slen = a0->slen;
            } else if (a0 && a0->kind == PV_STR) {
                st->key = strdup(a0->s);
            } else if (a0 && a0->kind == PV_INT) {
                char buf[32];
                snprintf(buf, sizeof(buf), "%lld", (long long)a0->i);
                st->key = strdup(buf);
            }
        }
        return st;
    }
    if (strcmp(name, "_reconstructor") == 0) {
        return _pv_new(p, PV_DICT);
    }
    if (strcmp(name, "dict") == 0) {
        PVal* d = _pv_new(p, PV_DICT);
        if (!d) { _err(err, errcap, "pt: out of memory"); return NULL; }
        if (args && args->kind == PV_TUPLE && args->n >= 1 && args->items[0] && args->items[0]->kind == PV_DICT) {
            PVal* a0 = args->items[0];
            for (int64_t i = 0; i + 1 < a0->n; i += 2) _pv_dict_set(d, a0->items[i], a0->items[i + 1]);
        }
        return d;
    }
    if (strcmp(name, "list") == 0 || strcmp(name, "tuple") == 0 || strcmp(name, "set") == 0 || strcmp(name, "frozenset") == 0) {
        PVal* lst = _pv_new(p, strcmp(name, "tuple") == 0 ? PV_TUPLE : PV_LIST);
        if (!lst) { _err(err, errcap, "pt: out of memory"); return NULL; }
        if (args && args->kind == PV_TUPLE && args->n >= 1) {
            PVal* a0 = args->items[0];
            if (a0 && (a0->kind == PV_LIST || a0->kind == PV_TUPLE || a0->kind == PV_DICT)) {
                int64_t m = a0->n;
                int64_t step = (a0->kind == PV_DICT) ? 2 : 1;
                for (int64_t i = 0; i < m; i += step) {
                    if (!_pv_push_item(lst, a0->items[i])) { _err(err, errcap, "pt: out of memory"); return NULL; }
                }
            }
        }
        return lst;
    }
    {
        char buf[256];
        snprintf(buf, sizeof(buf), "pt: unsupported pickle callable %s.%s",
                 callable->mod ? callable->mod : "", name);
        _err(err, errcap, buf);
    }
    return NULL;
}

// Cursor helpers over the pickle byte stream (every read bounds-checked).
typedef struct { const uint8_t* base; uint64_t len; uint64_t pos; } _PCur;
static int _pc_u8(_PCur* c, uint8_t* out) {
    if (c->pos >= c->len) return 0;
    *out = c->base[c->pos++];
    return 1;
}
static const uint8_t* _pc_bytes(_PCur* c, uint64_t n) {
    if (n > c->len - c->pos) return NULL;
    const uint8_t* r = c->base + c->pos;
    c->pos += n;
    return r;
}
static int _pc_line(_PCur* c, const uint8_t** out, uint64_t* n_out) {
    uint64_t start = c->pos;
    while (c->pos < c->len && c->base[c->pos] != '\n') c->pos++;
    if (c->pos >= c->len) return 0;
    *out = c->base + start;
    *n_out = c->pos - start;
    c->pos++;
    if (*n_out > 0 && (*out)[*n_out - 1] == '\r') { (*n_out)--; }
    return 1;
}
static int _pc_u32le(_PCur* c, uint32_t* out) {
    const uint8_t* p = _pc_bytes(c, 4);
    if (!p) return 0;
    *out = _rd_le32(p);
    return 1;
}
static int _pc_u64le(_PCur* c, uint64_t* out) {
    const uint8_t* p = _pc_bytes(c, 8);
    if (!p) return 0;
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
    *out = v;
    return 1;
}
static int _pc_line_i64(_PCur* c, int64_t* out) {
    const uint8_t* p;
    uint64_t n;
    if (!_pc_line(c, &p, &n)) return 0;
    char buf[64];
    if (n >= sizeof(buf)) return 0;
    memcpy(buf, p, (size_t)n);
    buf[n] = 0;
    char* end = NULL;
    long long v = strtoll(buf, &end, 10);
    if (!end || *end != 0) return 0;
    *out = (int64_t)v;
    return 1;
}
static int _pc_line_str(PParser* p, _PCur* c, char** out, uint64_t* n_out) {
    const uint8_t* ptr;
    uint64_t n;
    if (!_pc_line(c, &ptr, &n)) return 0;
    *out = _pv_strndup(ptr, n);
    if (!*out) return 0;
    *n_out = n;
    return 1;
}

static int _pv_memo_set(PParser* p, int64_t idx, PVal* v) {
    if (idx < 0 || idx > (1 << 24)) return 0;
    if (idx >= p->n_memo) {
        int64_t ncap = p->n_memo ? p->n_memo : 64;
        while (ncap <= idx) ncap *= 2;
        PVal** nm = (PVal**)realloc(p->memo, (size_t)ncap * sizeof(PVal*));
        if (!nm) return 0;
        memset(nm + p->n_memo, 0, (size_t)(ncap - p->n_memo) * sizeof(PVal*));
        p->memo = nm;
        p->n_memo = ncap;
    }
    if (!p->memo[idx]) p->memo_count++;
    p->memo[idx] = v;
    return 1;
}

static int _pt_pickle_parse(PParser* p, const uint8_t* buf, uint64_t len, PVal** result, char* err, size_t errcap) {
    _PCur c;
    c.base = buf; c.len = len; c.pos = 0;
    PVal** stack = NULL;
    int64_t sp = 0, cap = 0;
    int64_t pid_depth = -1;
    int ok = 0;
    PVal* result_v = NULL;
#define PV_PUSH(v) do { \
        if (sp >= cap) { int64_t nc_ = cap ? cap * 2 : 64; PVal** ns_ = (PVal**)realloc(stack, (size_t)nc_ * sizeof(PVal*)); if (!ns_) { _err(err, errcap, "pt: out of memory"); goto done; } stack = ns_; cap = nc_; } \
        stack[sp++] = (v); } while (0)
#define PV_FAIL(msg) do { _err(err, errcap, (msg)); goto done; } while (0)
#define PV_MARK_FIND() ({ int64_t mi_ = -1; for (int64_t i_ = sp - 1; i_ >= 0; i_--) { if (stack[i_] == (PVal*)(uintptr_t)1) { mi_ = i_; break; } } mi_; })
    while (c.pos < c.len) {
        if (pid_depth >= 0 && sp == pid_depth + 1 && c.base[c.pos] == '\n') {
            c.pos++;
            PVal* pid = stack[sp - 1];
            PVal* st = _pv_storage_from_pid(p, pid, 0);
            if (!st) PV_FAIL("pt: out of memory");
            stack[sp - 1] = st;
            pid_depth = -1;
            continue;
        }
        uint8_t op;
        if (!_pc_u8(&c, &op)) PV_FAIL("pt: truncated pickle");
        switch (op) {
            case 0x80: { uint8_t v; if (!_pc_u8(&c, &v)) PV_FAIL("pt: truncated pickle"); break; }
            case 0x95: { uint64_t v; if (!_pc_u64le(&c, &v)) PV_FAIL("pt: truncated pickle"); break; }
            case '.': {
                if (sp < 1) PV_FAIL("pt: pickle STOP with empty stack");
                result_v = stack[sp - 1];
                ok = 1;
                goto done;
            }
            case '(': PV_PUSH((PVal*)(uintptr_t)1); break;
            case '0': if (sp < 1) PV_FAIL("pt: pickle stack underflow"); sp--; break;
            case '1': {
                int64_t mi = PV_MARK_FIND();
                if (mi < 0) PV_FAIL("pt: POP_MARK without MARK");
                sp = mi;
                break;
            }
            case '2': { if (sp < 1) PV_FAIL("pt: pickle stack underflow"); PVal* topv = stack[sp - 1]; PV_PUSH(topv); break; }
            case 'N': { PVal* v = _pv_new(p, PV_NULL); if (!v) PV_FAIL("pt: out of memory"); PV_PUSH(v); break; }
            case 0x88: case 0x89: { PVal* v = _pv_new(p, PV_INT); if (!v) PV_FAIL("pt: out of memory"); v->i = (op == 0x88); PV_PUSH(v); break; }
            case 'I': {
                const uint8_t* lp; uint64_t ln;
                PVal* v = _pv_new(p, PV_INT);
                if (!v) PV_FAIL("pt: out of memory");
                if (!_pc_line(&c, &lp, &ln)) PV_FAIL("pt: truncated pickle INT");
                if (ln == 2 && lp[0] == '0' && lp[1] == '1') v->i = 1;
                else if (ln == 2 && lp[0] == '0' && lp[1] == '0') v->i = 0;
                else if (ln == 1 && lp[0] == '0') v->i = 0;
                else {
                    char tmp[64];
                    if (ln >= sizeof(tmp)) PV_FAIL("pt: pickle INT too long");
                    memcpy(tmp, lp, (size_t)ln); tmp[ln] = 0;
                    char* end = NULL;
                    v->i = (int64_t)strtoll(tmp, &end, 10);
                    if (!end || *end != 0) PV_FAIL("pt: bad pickle INT");
                }
                PV_PUSH(v);
                break;
            }
            case 'J': { uint32_t v; if (!_pc_u32le(&c, &v)) PV_FAIL("pt: truncated pickle"); PVal* pv = _pv_new(p, PV_INT); if (!pv) PV_FAIL("pt: out of memory"); pv->i = (int32_t)v; PV_PUSH(pv); break; }
            case 'K': { uint8_t v; if (!_pc_u8(&c, &v)) PV_FAIL("pt: truncated pickle"); PVal* pv = _pv_new(p, PV_INT); if (!pv) PV_FAIL("pt: out of memory"); pv->i = v; PV_PUSH(pv); break; }
            case 'M': { const uint8_t* bp = _pc_bytes(&c, 2); if (!bp) PV_FAIL("pt: truncated pickle"); PVal* pv = _pv_new(p, PV_INT); if (!pv) PV_FAIL("pt: out of memory"); pv->i = _rd_le16(bp); PV_PUSH(pv); break; }
            case 0x8a: case 0x8b: {
                uint64_t n;
                if (op == 0x8a) { uint8_t v8; if (!_pc_u8(&c, &v8)) PV_FAIL("pt: truncated pickle"); n = v8; }
                else { uint32_t v32; if (!_pc_u32le(&c, &v32)) PV_FAIL("pt: truncated pickle"); n = v32; }
                if (n > 1024) PV_FAIL("pt: pickle LONG too large");
                const uint8_t* bp = _pc_bytes(&c, n);
                if (!bp) PV_FAIL("pt: truncated pickle");
                PVal* pv = _pv_new(p, PV_INT);
                if (!pv) PV_FAIL("pt: out of memory");
                // Little-endian two's-complement LONG. Only the low 8
                // bytes can contribute to an i64; bytes past them must be
                // a proper sign extension of byte 7 (else out of range).
                // (Accumulating in __int128 overflowed signed on long
                // encodings - caught by the fuzz replay.)
                uint64_t lo = 0;
                uint64_t nb = n < 8 ? n : 8;
                for (uint64_t i = 0; i < nb; i++) lo |= (uint64_t)bp[i] << (8 * i);
                int64_t val = 0;
                if (n == 0) {
                    val = 0;
                } else if (n > 8) {
                    int neg = (bp[n - 1] >> 7) & 1;
                    if (((bp[7] >> 7) & 1) != neg) PV_FAIL("pt: pickle LONG out of range");
                    uint8_t ext = neg ? 0xFF : 0x00;
                    for (uint64_t i = 8; i < n; i++)
                        if (bp[i] != ext) PV_FAIL("pt: pickle LONG out of range");
                    val = (int64_t)lo;
                } else if (bp[n - 1] & 0x80) {
                    val = (n == 8) ? (int64_t)lo : (int64_t)lo - (int64_t)(1ULL << (8 * n));
                } else {
                    if (n == 8 && lo > (uint64_t)INT64_MAX) PV_FAIL("pt: pickle LONG out of range");
                    val = (int64_t)lo;
                }
                pv->i = val;
                PV_PUSH(pv);
                break;
            }
            case 'L': { int64_t v; if (!_pc_line_i64(&c, &v)) PV_FAIL("pt: bad pickle LONG"); PVal* pv = _pv_new(p, PV_INT); if (!pv) PV_FAIL("pt: out of memory"); pv->i = v; PV_PUSH(pv); break; }
            case 'F': {
                const uint8_t* lp; uint64_t ln;
                if (!_pc_line(&c, &lp, &ln)) PV_FAIL("pt: truncated pickle");
                char tmp[128];
                if (ln >= sizeof(tmp)) PV_FAIL("pt: pickle FLOAT too long");
                memcpy(tmp, lp, (size_t)ln); tmp[ln] = 0;
                PVal* pv = _pv_new(p, PV_FLOAT);
                if (!pv) PV_FAIL("pt: out of memory");
                pv->f = strtod(tmp, NULL);
                PV_PUSH(pv);
                break;
            }
            case 'G': {
                const uint8_t* bp = _pc_bytes(&c, 8);
                if (!bp) PV_FAIL("pt: truncated pickle");
                uint64_t bits = _rd_le64(bp);
                uint64_t be = 0;
                for (int i = 0; i < 8; i++) be = (be << 8) | ((bits >> (i * 8)) & 0xff);
                // _rd_le64 already assembled little-endian; bytes on the
                // wire are big-endian IEEE754: reassemble directly.
                uint64_t dbits = 0;
                for (int i = 0; i < 8; i++) dbits = (dbits << 8) | bp[i];
                (void)be;
                PVal* pv = _pv_new(p, PV_FLOAT);
                if (!pv) PV_FAIL("pt: out of memory");
                memcpy(&pv->f, &dbits, 8);
                PV_PUSH(pv);
                break;
            }
            case 'S': case 'V': case 'U': case 'T': case 'X': case 0x8c: case 0x8d: case 'C': case 'B': case 0x8e: case 0x96: {
                const uint8_t* data = NULL;
                uint64_t n = 0;
                int is_bytes = (op == 'C' || op == 'B' || op == 0x8e || op == 0x96);
                if (op == 'S' || op == 'V') {
                    if (!_pc_line(&c, &data, &n)) PV_FAIL("pt: truncated pickle string");
                    // Protocol-0 STRING is a quoted repr; take the payload
                    // between quotes with simple escape handling below.
                    if (op == 'S' && n >= 2 && (data[0] == '\'' || data[0] == '\"')) {
                        uint8_t quote = data[0];
                        // find closing quote (last byte)
                        PVal* pv = _pv_new(p, is_bytes ? PV_BYTES : PV_STR);
                        if (!pv) PV_FAIL("pt: out of memory");
                        uint64_t capn = n;
                        pv->s = (char*)malloc((size_t)capn + 1);
                        if (!pv->s) PV_FAIL("pt: out of memory");
                        uint64_t w = 0;
                        for (uint64_t i = 1; i + 1 < n; i++) {
                            uint8_t ch = data[i];
                            if (ch == '\\' && i + 1 < n - 1) {
                                uint8_t e = data[i + 1];
                                i++;
                                if (e == 'n') pv->s[w++] = '\n';
                                else if (e == 't') pv->s[w++] = '\t';
                                else if (e == 'r') pv->s[w++] = '\r';
                                else if (e == '\\') pv->s[w++] = '\\';
                                else if (e == '\'') pv->s[w++] = '\'';
                                else if (e == '\"') pv->s[w++] = '\"';
                                else if (e == 'x' && i + 2 < n) {
                                    char hb[3] = {(char)data[i + 1], (char)data[i + 2], 0};
                                    pv->s[w++] = (char)strtol(hb, NULL, 16);
                                    i += 2;
                                } else pv->s[w++] = (char)e;
                                (void)quote;
                            } else pv->s[w++] = (char)ch;
                        }
                        pv->s[w] = 0;
                        pv->slen = w;
                        PV_PUSH(pv);
                        break;
                    }
                    PVal* pv = _pv_new(p, is_bytes ? PV_BYTES : PV_STR);
                    if (!pv) PV_FAIL("pt: out of memory");
                    pv->s = _pv_strndup(data, n);
                    if (!pv->s) PV_FAIL("pt: out of memory");
                    pv->slen = n;
                    PV_PUSH(pv);
                    break;
                }
                if (op == 'U' || op == 'C' || op == 0x8c) { uint8_t v8; if (!_pc_u8(&c, &v8)) PV_FAIL("pt: truncated pickle"); n = v8; }
                else if (op == 'T' || op == 'X' || op == 'B') { uint32_t v32; if (!_pc_u32le(&c, &v32)) PV_FAIL("pt: truncated pickle"); n = v32; }
                else { if (!_pc_u64le(&c, &n)) PV_FAIL("pt: truncated pickle"); }
                if (n > (1u << 31)) PV_FAIL("pt: pickle string too large");
                data = _pc_bytes(&c, n);
                if (!data) PV_FAIL("pt: truncated pickle string data");
                PVal* pv = _pv_new(p, is_bytes ? PV_BYTES : PV_STR);
                if (!pv) PV_FAIL("pt: out of memory");
                pv->s = _pv_strndup(data, n);
                if (!pv->s) PV_FAIL("pt: out of memory");
                pv->slen = n;
                PV_PUSH(pv);
                break;
            }
            case ']': case ')': case '}': case 0x8f: {
                PVKind k = (op == ']') ? PV_LIST : (op == ')') ? PV_TUPLE : (op == '}') ? PV_DICT : PV_LIST;
                PVal* v = _pv_new(p, k);
                if (!v) PV_FAIL("pt: out of memory");
                PV_PUSH(v);
                break;
            }
            case 'a': {
                PVal* item = sp >= 1 ? stack[--sp] : NULL;
                if (!item || sp < 1) PV_FAIL("pt: pickle APPEND underflow");
                PVal* lst = stack[sp - 1];
                if (!lst || (lst->kind != PV_LIST && lst->kind != PV_TUPLE)) PV_FAIL("pt: pickle APPEND on non-list");
                if (!_pv_push_item(lst, item)) PV_FAIL("pt: out of memory");
                break;
            }
            case 'e': case 0x90: case 'l': case 't': case 'd': case 0x91: {
                int64_t mi = PV_MARK_FIND();
                if (mi < 0) PV_FAIL("pt: pickle MARK container without MARK");
                if (op == 'e' || op == 0x90) {
                    PVal* lst = mi > 0 ? stack[mi - 1] : NULL;
                    if (!lst || lst->kind != PV_LIST) PV_FAIL("pt: pickle APPENDS on non-list");
                    for (int64_t i = mi + 1; i < sp; i++)
                        if (!_pv_push_item(lst, stack[i])) PV_FAIL("pt: out of memory");
                    sp = mi;
                } else {
                    PVKind k = (op == 'l') ? PV_LIST : (op == 't') ? PV_TUPLE : (op == 'd') ? PV_DICT : PV_LIST;
                    PVal* v = _pv_new(p, k);
                    if (!v) PV_FAIL("pt: out of memory");
                    if (k == PV_DICT) {
                        if (((sp - mi - 1) & 1) != 0) PV_FAIL("pt: pickle DICT odd items");
                        for (int64_t i = mi + 1; i < sp; i += 2)
                            if (!_pv_dict_set(v, stack[i], stack[i + 1])) PV_FAIL("pt: out of memory");
                    } else {
                        for (int64_t i = mi + 1; i < sp; i++)
                            if (!_pv_push_item(v, stack[i])) PV_FAIL("pt: out of memory");
                    }
                    sp = mi;
                    PV_PUSH(v);
                }
                break;
            }
            case 0x85: case 0x86: case 0x87: {
                int64_t m = op - 0x84; // TUPLE1=0x85 -> 1
                if (sp < m) PV_FAIL("pt: pickle TUPLEn underflow");
                PVal* v = _pv_new(p, PV_TUPLE);
                if (!v) PV_FAIL("pt: out of memory");
                for (int64_t i = sp - m; i < sp; i++)
                    if (!_pv_push_item(v, stack[i])) PV_FAIL("pt: out of memory");
                sp -= m;
                PV_PUSH(v);
                break;
            }
            case 's': {
                if (sp < 3) PV_FAIL("pt: pickle SETITEM underflow");
                PVal* val = stack[--sp];
                PVal* key = stack[--sp];
                PVal* d = stack[sp - 1];
                if (!d || d->kind != PV_DICT) PV_FAIL("pt: pickle SETITEM on non-dict");
                if (!_pv_dict_set(d, key, val)) PV_FAIL("pt: out of memory");
                break;
            }
            case 'u': {
                int64_t mi = PV_MARK_FIND();
                if (mi < 1) PV_FAIL("pt: pickle SETITEMS bad stack");
                PVal* d = stack[mi - 1];
                if (!d || d->kind != PV_DICT) PV_FAIL("pt: pickle SETITEMS on non-dict");
                if (((sp - mi - 1) & 1) != 0) PV_FAIL("pt: pickle SETITEMS odd items");
                for (int64_t i = mi + 1; i < sp; i += 2)
                    if (!_pv_dict_set(d, stack[i], stack[i + 1])) PV_FAIL("pt: out of memory");
                sp = mi;
                break;
            }
            case 'g': case 'p': {
                int64_t idx;
                if (!_pc_line_i64(&c, &idx)) PV_FAIL("pt: bad pickle memo index");
                if (op == 'p') {
                    if (sp < 1) PV_FAIL("pt: pickle PUT underflow");
                    if (!_pv_memo_set(p, idx, stack[sp - 1])) PV_FAIL("pt: out of memory");
                } else {
                    if (idx < 0 || idx >= p->n_memo || !p->memo[idx]) PV_FAIL("pt: pickle GET unknown memo");
                    PV_PUSH(p->memo[idx]);
                }
                break;
            }
            case 'h': case 'q': {
                uint8_t v8;
                if (!_pc_u8(&c, &v8)) PV_FAIL("pt: truncated pickle");
                if (op == 'q') {
                    if (sp < 1) PV_FAIL("pt: pickle PUT underflow");
                    if (!_pv_memo_set(p, v8, stack[sp - 1])) PV_FAIL("pt: out of memory");
                } else {
                    if (v8 >= p->n_memo || !p->memo[v8]) PV_FAIL("pt: pickle GET unknown memo");
                    PV_PUSH(p->memo[v8]);
                }
                break;
            }
            case 'j': case 'r': {
                uint32_t v32;
                if (!_pc_u32le(&c, &v32)) PV_FAIL("pt: truncated pickle");
                if (op == 'r') {
                    if (sp < 1) PV_FAIL("pt: pickle PUT underflow");
                    if (!_pv_memo_set(p, v32, stack[sp - 1])) PV_FAIL("pt: out of memory");
                } else {
                    if (v32 >= (uint32_t)p->n_memo || !p->memo[v32]) PV_FAIL("pt: pickle GET unknown memo");
                    PV_PUSH(p->memo[v32]);
                }
                break;
            }
            case 0x94: {
                if (sp < 1) PV_FAIL("pt: pickle MEMOIZE underflow");
                // CPython MEMOIZE stores at len(memo): the occupied count.
                if (!_pv_memo_set(p, p->memo_count, stack[sp - 1])) PV_FAIL("pt: out of memory");
                break;
            }
            case 'c': {
                char* mod = NULL, *nm = NULL;
                uint64_t mn = 0, nn = 0;
                if (!_pc_line_str(p, &c, &mod, &mn) || !_pc_line_str(p, &c, &nm, &nn)) {
                    free(mod); free(nm);
                    PV_FAIL("pt: truncated pickle GLOBAL");
                }
                PVal* v = _pv_new(p, PV_GLOBAL);
                if (!v) { free(mod); free(nm); PV_FAIL("pt: out of memory"); }
                v->mod = mod;
                v->name = nm;
                PV_PUSH(v);
                break;
            }
            case 0x93: {
                if (sp < 2) PV_FAIL("pt: pickle STACK_GLOBAL underflow");
                PVal* nm = stack[--sp];
                PVal* mod = stack[--sp];
                PVal* v = _pv_new(p, PV_GLOBAL);
                if (!v) PV_FAIL("pt: out of memory");
                v->mod = (mod && mod->kind == PV_STR) ? _pv_strndup((const uint8_t*)mod->s, mod->slen) : strdup("");
                v->name = (nm && nm->kind == PV_STR) ? _pv_strndup((const uint8_t*)nm->s, nm->slen) : strdup("");
                if (!v->mod || !v->name) PV_FAIL("pt: out of memory");
                PV_PUSH(v);
                break;
            }
            case 'R': {
                if (sp < 2) PV_FAIL("pt: pickle REDUCE underflow");
                PVal* args = stack[--sp];
                PVal* callable = stack[--sp];
                PVal* r = _pv_apply(p, callable, args, err, errcap);
                if (!r) goto done;
                PV_PUSH(r);
                break;
            }
            case 'b': {
                if (sp < 2) PV_FAIL("pt: pickle BUILD underflow");
                PVal* state = stack[--sp];
                PVal* obj = stack[sp - 1];
                if (obj && obj->kind == PV_DICT) {
                    PVal* items = state;
                    if (state && state->kind == PV_TUPLE && state->n >= 2) items = state->items[1];
                    if (items && (items->kind == PV_LIST || items->kind == PV_TUPLE)) {
                        for (int64_t i = 0; i < items->n; i++) {
                            PVal* pair = items->items[i];
                            if (pair && pair->kind == PV_TUPLE && pair->n == 2)
                                _pv_dict_set(obj, pair->items[0], pair->items[1]);
                        }
                    } else if (items && items->kind == PV_DICT) {
                        for (int64_t i = 0; i + 1 < items->n; i += 2)
                            _pv_dict_set(obj, items->items[i], items->items[i + 1]);
                    }
                }
                break;
            }
            case 'i': {
                char* mod = NULL, *nm = NULL;
                uint64_t mn = 0, nn = 0;
                if (!_pc_line_str(p, &c, &mod, &mn) || !_pc_line_str(p, &c, &nm, &nn)) {
                    free(mod); free(nm);
                    PV_FAIL("pt: truncated pickle INST");
                }
                int64_t mi = PV_MARK_FIND();
                if (mi < 0) { free(mod); free(nm); PV_FAIL("pt: pickle INST without MARK"); }
                PVal* args = _pv_new(p, PV_TUPLE);
                PVal* callable = _pv_new(p, PV_GLOBAL);
                if (!args || !callable) { free(mod); free(nm); PV_FAIL("pt: out of memory"); }
                callable->mod = mod;
                callable->name = nm;
                for (int64_t i = mi + 1; i < sp; i++)
                    if (!_pv_push_item(args, stack[i])) PV_FAIL("pt: out of memory");
                sp = mi;
                PVal* r = _pv_apply(p, callable, args, err, errcap);
                if (!r) goto done;
                PV_PUSH(r);
                break;
            }
            case 'o': {
                int64_t mi = PV_MARK_FIND();
                if (mi < 0 || mi + 1 >= sp) PV_FAIL("pt: pickle OBJ bad stack");
                PVal* callable = stack[mi + 1];
                PVal* args = _pv_new(p, PV_TUPLE);
                if (!args) PV_FAIL("pt: out of memory");
                for (int64_t i = mi + 2; i < sp; i++)
                    if (!_pv_push_item(args, stack[i])) PV_FAIL("pt: out of memory");
                sp = mi;
                PVal* r = _pv_apply(p, callable, args, err, errcap);
                if (!r) goto done;
                PV_PUSH(r);
                break;
            }
            case 0x81: {
                if (sp < 2) PV_FAIL("pt: pickle NEWOBJ underflow");
                PVal* args = stack[--sp];
                PVal* callable = stack[--sp];
                PVal* r = _pv_apply(p, callable, args, err, errcap);
                if (!r) goto done;
                PV_PUSH(r);
                break;
            }
            case 0x92: {
                if (sp < 3) PV_FAIL("pt: pickle NEWOBJ_EX underflow");
                sp--; // kwargs (unsupported content, ignored)
                PVal* args = stack[--sp];
                PVal* callable = stack[--sp];
                PVal* r = _pv_apply(p, callable, args, err, errcap);
                if (!r) goto done;
                PV_PUSH(r);
                break;
            }
            case 'P': {
                if (c.pos >= c.len) PV_FAIL("pt: truncated pickle PERSISTENT_ID");
                uint8_t peek = c.base[c.pos];
                int line_like = (peek >= '0' && peek <= '9') || peek == '-' ||
                                (peek >= 'a' && peek <= 'z') || (peek >= 'A' && peek <= 'Z') || peek == '_';
                if (line_like) {
                    const uint8_t* lp; uint64_t ln;
                    if (!_pc_line(&c, &lp, &ln)) PV_FAIL("pt: truncated pickle PERSISTENT_ID");
                    PVal* pid = _pv_new(p, PV_STR);
                    if (!pid) PV_FAIL("pt: out of memory");
                    pid->s = _pv_strndup(lp, ln);
                    if (!pid->s) PV_FAIL("pt: out of memory");
                    pid->slen = ln;
                    PVal* st = _pv_storage_from_pid(p, pid, 0);
                    if (!st) PV_FAIL("pt: out of memory");
                    PV_PUSH(st);
                } else {
                    // Inline pickled pid object terminated by '\n': the
                    // main loop converts it when the terminator is seen.
                    pid_depth = sp;
                }
                break;
            }
            default: {
                char buf[80];
                snprintf(buf, sizeof(buf), "pt: unsupported pickle opcode 0x%02x", op);
                PV_FAIL(buf);
            }
        }
    }
done:
    free(stack);
    if (ok) *result = result_v;
    return ok;
#undef PV_PUSH
#undef PV_FAIL
#undef PV_MARK_FIND
}

static int _pt_emit_tensor(KxTensorSource* src, PParser* p, ZipList* zip,
                           const char* full_name, PVal* t, char* err, size_t errcap) {
    (void)p;
    PVal* storage = t->storage;
    if (!storage || storage->kind != PV_STORAGE) {
        _err(err, errcap, "pt: tensor has no storage reference");
        return 0;
    }
    const uint8_t* sdata = NULL;
    uint64_t slen = 0;
    int inline_storage = 0;
    if (storage->key) {
        int idx = _zip_find_key(zip, storage->key);
        if (idx < 0) {
            _errf(err, errcap, "pt: storage entry missing for tensor (key %s)", storage->key);
            return 0;
        }
        sdata = zip->e[idx].data;
        slen = zip->e[idx].len;
    } else if (storage->s) {
        sdata = (const uint8_t*)storage->s;
        slen = storage->slen;
        inline_storage = 1;
    } else {
        _err(err, errcap, "pt: tensor storage has no key or inline data");
        return 0;
    }
    int64_t ndim = t->ndim;
    if (ndim < 0 || ndim > 8) { _err(err, errcap, "pt: tensor rank out of range"); return 0; }
    __int128 numel128 = 1;
    for (int64_t i = 0; i < ndim; i++) {
        if (t->shape[i] < 0) { _err(err, errcap, "pt: negative tensor dim"); return 0; }
        numel128 *= t->shape[i];
    }
    if (numel128 > ((__int128)1 << 40)) { _err(err, errcap, "pt: tensor too large"); return 0; }
    uint64_t numel = (uint64_t)numel128;
    int dtype = t->dtype_hint;
    if (dtype == KXDT_UNKNOWN) {
        // UntypedStorage without a typed hint: only an exact f32 fit is
        // unambiguous enough to accept (the overwhelmingly common case).
        __int128 need32 = (__int128)(t->offset >= 0 ? t->offset : -1) * 4 + numel128 * 4;
        if (t->offset >= 0 && need32 == (__int128)slen) dtype = KXDT_F32;
        else {
            _err(err, errcap, "pt: tensor dtype unknown (untyped storage without hint)");
            return 0;
        }
    }
    int esz = _elem_size(dtype);
    if (esz <= 0) {
        char dbuf[64];
        snprintf(dbuf, sizeof(dbuf), "pt: unsupported tensor dtype %d", dtype);
        _err(err, errcap, dbuf);
        return 0;
    }
    if (t->offset < 0) { _err(err, errcap, "pt: negative storage offset"); return 0; }
    __int128 off_bytes128 = (__int128)t->offset * esz;
    __int128 need128 = off_bytes128 + numel128 * esz;
    if (need128 > (__int128)slen) {
        _errf(err, errcap, "pt: tensor data out of storage bounds: %s", full_name);
        return 0;
    }
    uint64_t off_bytes = (uint64_t)off_bytes128;
    // Contiguity check when strides are present.
    int contiguous = 1;
    if (t->stride && ndim > 0) {
        __int128 expect = 1;
        for (int64_t i = ndim - 1; i >= 0; i--) {
            if (t->shape[i] < 0 || t->stride[i] < 0) { contiguous = 0; break; }
            if (t->shape[i] > 1 && (__int128)t->stride[i] != expect) contiguous = 0;
            expect *= t->shape[i] > 0 ? t->shape[i] : 1;
        }
    }
    const void* dataptr = NULL;
    uint64_t nbytes = numel * (uint64_t)esz;
    if (contiguous) {
        // Zip entry offsets need not be element-aligned; consumers cast
        // borrowed data to float*, so misaligned storage is copied to an
        // owned aligned buffer instead of being borrowed.
        int misaligned = esz > 1 && ((uintptr_t)(sdata + off_bytes) % (uintptr_t)esz) != 0;
        if (inline_storage || misaligned) {
            uint8_t* copy = (uint8_t*)malloc(nbytes ? (size_t)nbytes : 1);
            if (!copy || !_src_own(src, copy)) { free(copy); _err(err, errcap, "out of memory"); return 0; }
            if (nbytes) memcpy(copy, sdata + off_bytes, (size_t)nbytes);
            dataptr = copy;
        } else {
            dataptr = sdata + off_bytes;
        }
    } else {
        uint8_t* copy = (uint8_t*)malloc(nbytes ? (size_t)nbytes : 1);
        if (!copy || !_src_own(src, copy)) { free(copy); _err(err, errcap, "out of memory"); return 0; }
        uint8_t* dst = copy;
        for (uint64_t flat = 0; flat < numel; flat++) {
            uint64_t rem = flat;
            __int128 src_elem = t->offset;
            int64_t coords[8];
            for (int64_t i = ndim - 1; i >= 0; i--) {
                int64_t dim = t->shape[i] > 0 ? t->shape[i] : 1;
                coords[i] = (int64_t)(rem % (uint64_t)dim);
                rem /= (uint64_t)dim;
            }
            for (int64_t i = 0; i < ndim; i++) src_elem += (__int128)coords[i] * t->stride[i];
            __int128 src_byte = src_elem * esz;
            if (src_byte < 0 || src_byte + esz > (__int128)slen) {
                _errf(err, errcap, "pt: strided tensor out of bounds: %s", full_name);
                return 0;
            }
            memcpy(dst, sdata + (uint64_t)src_byte, (size_t)esz);
            dst += esz;
        }
        dataptr = copy;
    }
    return _src_add_tensor(src, full_name, dtype, t->shape, ndim, dataptr, nbytes, err, errcap);
}

static int _pt_emit_dict(KxTensorSource* src, PParser* p, ZipList* zip,
                         const char* prefix, PVal* d, int depth, char* err, size_t errcap) {
    if (depth > 64) { _err(err, errcap, "pt: state_dict nesting too deep"); return 0; }
    if (!d || d->kind != PV_DICT) {
        _err(err, errcap, "pt: top-level pickle is not a state_dict");
        return 0;
    }
    for (int64_t i = 0; i + 1 < d->n; i += 2) {
        PVal* k = d->items[i];
        PVal* v = d->items[i + 1];
        if (!k || k->kind != PV_STR) {
            _err(err, errcap, "pt: state_dict key is not a string");
            return 0;
        }
        char full[2048];
        size_t need = (prefix ? strlen(prefix) : 0) + 1 + strlen(k->s) + 1;
        if (need > sizeof(full)) { _err(err, errcap, "pt: tensor name too long"); return 0; }
        if (prefix && *prefix) snprintf(full, sizeof(full), "%s.%s", prefix, k->s);
        else snprintf(full, sizeof(full), "%s", k->s);
        if (v && v->kind == PV_TENSOR) {
            if (!_pt_emit_tensor(src, p, zip, full, v, err, errcap)) return 0;
        } else if (v && v->kind == PV_DICT) {
            if (!_pt_emit_dict(src, p, zip, full, v, depth + 1, err, errcap)) return 0;
        } else {
            _errf(err, errcap, "pt: state_dict value is not a tensor: %s", full);
            return 0;
        }
    }
    return 1;
}

static int _parse_pt(KxTensorSource* src, const char* path, char* err, size_t errcap) {
    KxFileMap fm;
    if (!_map_open(&fm, path, err, errcap)) return 0;
    const uint8_t* base = (const uint8_t*)fm.map;
    if (fm.len < 4 || memcmp(base, "PK\x03\x04", 4) != 0) {
        _err(err, errcap, "pt: not a zip-format torch.save file (legacy .pt unsupported)");
        _map_close(&fm);
        return 0;
    }
    ZipList zip;
    if (!_zip_parse(base, fm.len, &zip, err, errcap)) {
        _map_close(&fm);
        return 0;
    }
    int pkl_idx = -1;
    for (int i = 0; i < zip.n; i++) {
        if (_zip_ends_with(zip.e[i].name, "data.pkl")) { pkl_idx = i; break; }
    }
    if (pkl_idx < 0) {
        _err(err, errcap, "pt: zip has no data.pkl entry (not a torch.save state_dict?)");
        _zip_free(&zip);
        _map_close(&fm);
        return 0;
    }
    PParser parser;
    memset(&parser, 0, sizeof(parser));
    parser.zip = &zip;
    PVal* result = NULL;
    int ok = _pt_pickle_parse(&parser, zip.e[pkl_idx].data, zip.e[pkl_idx].len, &result, err, errcap);
    if (ok) ok = _pt_emit_dict(src, &parser, &zip, "", result, 0, err, errcap);
    _pv_free_all(&parser);
    if (!ok) {
        _zip_free(&zip);
        _map_close(&fm);
        return 0;
    }
    // Register the mmap (borrowed tensor bytes point into it) and take
    // ownership of inflated entry buffers.
    if (src->n_files >= src->files_cap) {
        int ncap = src->files_cap ? src->files_cap * 2 : 4;
        KxFileMap* nf = (KxFileMap*)realloc(src->files, (size_t)ncap * sizeof(KxFileMap));
        if (!nf) {
            _err(err, errcap, "out of memory");
            _zip_free(&zip);
            _map_close(&fm);
            return 0;
        }
        src->files = nf;
        src->files_cap = ncap;
    }
    src->files[src->n_files++] = fm;
    for (int i = 0; i < zip.n; i++) {
        if (zip.e[i].owned) {
            if (!_src_own(src, zip.e[i].owned)) {
                _err(err, errcap, "out of memory");
                zip.e[i].owned = NULL;
                _zip_free(&zip);
                return 0;
            }
            zip.e[i].owned = NULL;
        }
    }
    _zip_free(&zip);
    return 1;
}

// ---- open dispatch -------------------------------------------------------------------------

static int _path_exists(const char* p) {
    struct stat st;
    return stat(p, &st) == 0;
}
static int _is_dir(const char* p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}
static void _join(char* buf, size_t cap, const char* dir, const char* leaf) {
    snprintf(buf, cap, "%s/%s", dir, leaf);
}

int kx_source_open(const char* path, KxTensorSource** out, char* err, size_t errcap) {
    if (!out) return 0;
    *out = NULL;
    if (!path || !*path) { _err(err, errcap, "empty path"); return 0; }
    KxTensorSource* src = NULL;
    char full[4096];
    if (_is_dir(path)) {
        _join(full, sizeof(full), path, "model.safetensors.index.json");
        if (_path_exists(full)) {
            src = _src_new("safetensors");
            if (src && _parse_st_index(src, path, full, err, errcap)) { *out = src; return 1; }
            goto fail;
        }
        _join(full, sizeof(full), path, "model.safetensors");
        if (_path_exists(full)) {
            src = _src_new("safetensors");
            if (src && _parse_safetensors(src, full, err, errcap)) { *out = src; return 1; }
            goto fail;
        }
        _join(full, sizeof(full), path, "weights.kx");
        if (_path_exists(full)) {
            src = _src_new("kx");
            if (src && _parse_kx(src, full, err, errcap)) { *out = src; return 1; }
            goto fail;
        }
        _join(full, sizeof(full), path, "model.gguf");
        if (_path_exists(full)) {
            src = _src_new("gguf");
            if (src && _parse_gguf(src, full, err, errcap)) { *out = src; return 1; }
            goto fail;
        }
        {
            static const char* pt_names[] = {"pytorch_model.bin", "model.pt", "model.pth", "weights.pt"};
            for (size_t pi2 = 0; pi2 < sizeof(pt_names) / sizeof(pt_names[0]); pi2++) {
                _join(full, sizeof(full), path, pt_names[pi2]);
                if (_path_exists(full)) {
                    src = _src_new("pytorch");
                    if (src && _parse_pt(src, full, err, errcap)) { *out = src; return 1; }
                    goto fail;
                }
            }
        }
        // sole *.gguf in directory
        {
            DIR* d = opendir(path);
            char found[4096];
            int nfound = 0;
            if (d) {
                struct dirent* ent;
                while ((ent = readdir(d)) != NULL) {
                    size_t nl = strlen(ent->d_name);
                    if (nl > 5 && strcmp(ent->d_name + nl - 5, ".gguf") == 0) {
                        _join(found, sizeof(found), path, ent->d_name);
                        nfound++;
                    }
                }
                closedir(d);
            }
            if (nfound == 1) {
                src = _src_new("gguf");
                if (src && _parse_gguf(src, found, err, errcap)) { *out = src; return 1; }
                goto fail;
            }
            _err(err, errcap, "directory contains no model.safetensors / weights.kx / *.gguf / *.pt");
            return 0;
        }
    }
    if (!_path_exists(path)) {
        _errf(err, errcap, "no such file: %s", path);
        return 0;
    }
    // peek magic
    {
        FILE* f = fopen(path, "rb");
        unsigned char magic[4] = {0, 0, 0, 0};
        if (f) { size_t got = fread(magic, 1, 4, f); (void)got; fclose(f); }
        if (memcmp(magic, "GGUF", 4) == 0) {
            src = _src_new("gguf");
            if (src && _parse_gguf(src, path, err, errcap)) { *out = src; return 1; }
            goto fail;
        }
        if (memcmp(magic, "KXCF", 4) == 0) {
            src = _src_new("kx");
            if (src && _parse_kx(src, path, err, errcap)) { *out = src; return 1; }
            goto fail;
        }
        size_t plen = strlen(path);
        if (memcmp(magic, "PK\x03\x04", 4) == 0 &&
            ((plen > 3 && strcmp(path + plen - 3, ".pt") == 0) ||
             (plen > 4 && strcmp(path + plen - 4, ".pth") == 0) ||
             (plen > 4 && strcmp(path + plen - 4, ".bin") == 0))) {
            src = _src_new("pytorch");
            if (src && _parse_pt(src, path, err, errcap)) { *out = src; return 1; }
            goto fail;
        }
        if (plen > 5 && strcmp(path + plen - 5, ".json") == 0) {
            // sharded index by path: dir = parent
            char dirtmp[4096];
            snprintf(dirtmp, sizeof(dirtmp), "%s", path);
            char* slash = strrchr(dirtmp, '/');
            const char* dir = ".";
            if (slash) { *slash = '\0'; dir = dirtmp; }
            src = _src_new("safetensors");
            if (src && _parse_st_index(src, dir, path, err, errcap)) { *out = src; return 1; }
            goto fail;
        }
        src = _src_new("safetensors");
        if (src && _parse_safetensors(src, path, err, errcap)) { *out = src; return 1; }
        goto fail;
    }
fail:
    if (src) kx_source_close(src);
    else if (err && errcap && !err[0]) _err(err, errcap, "out of memory");
    return 0;
}

void kx_source_close(KxTensorSource* src) {
    if (!src) return;
    for (int i = 0; i < src->n_files; i++) _map_close(&src->files[i]);
    free(src->files);
    for (int i = 0; i < src->n_tensors; i++) {
        free(src->tensors[i].name);
        free(src->tensors[i].shape);
    }
    free(src->tensors);
    for (int i = 0; i < src->n_doms; i++) json_free(src->doms[i]);
    free(src->doms);
    for (int i = 0; i < src->n_kvs; i++) {
        free(src->kvs[i].key);
        free(src->kvs[i].s);
        if (src->kvs[i].arr_strs) {
            for (uint64_t q = 0; q < src->kvs[i].arr_len; q++) free(src->kvs[i].arr_strs[q]);
            free(src->kvs[i].arr_strs);
        }
    }
    free(src->kvs);
    for (int i = 0; i < src->n_owned; i++) free(src->owned[i]);
    free(src->owned);
    free(src);
}

const char* kx_source_format(KxTensorSource* src) { return src ? src->format : ""; }
int kx_source_count(KxTensorSource* src) { return src ? src->n_tensors : 0; }
const KxTensorInfo* kx_source_tensor(KxTensorSource* src, int idx) {
    if (!src || idx < 0 || idx >= src->n_tensors) return NULL;
    return &src->tensors[idx];
}
int kx_source_find(KxTensorSource* src, const char* name) {
    if (!src || !name) return -1;
    for (int i = 0; i < src->n_tensors; i++)
        if (strcmp(src->tensors[i].name, name) == 0) return i;
    return -1;
}

static const GgufKV* _find_kv(KxTensorSource* src, const char* key) {
    if (!src || !key) return NULL;
    for (int i = 0; i < src->n_kvs; i++)
        if (src->kvs[i].key && strcmp(src->kvs[i].key, key) == 0) return &src->kvs[i];
    return NULL;
}
static double _kv_num_at(const GgufKV* kv, uint64_t idx) {
    if (!kv) return 0.0;
    if (kv->type == 9) {
        if (!kv->arr || idx >= kv->arr_len) return 0.0;
        GgufKV tmp;
        memset(&tmp, 0, sizeof(tmp));
        int sz = _kv_type_size(kv->arr_type);
        if (sz <= 0) return 0.0;
        _kv_store_num(&tmp, kv->arr_type, (const uint8_t*)kv->arr + idx * (uint64_t)sz);
        return (tmp.type == 6 || tmp.type == 12) ? tmp.f : (double)tmp.i;
    }
    return (kv->type == 6 || kv->type == 12) ? kv->f : (double)kv->i;
}

int64_t kx_source_meta_i64(KxTensorSource* src, const char* key, int64_t dflt) {
    if (!src) return dflt;
    const GgufKV* kv = _find_kv(src, key);
    if (kv) return (int64_t)_kv_num_at(kv, 0);
    if (src->meta_json) {
        const JVal* v = json_obj_get(src->meta_json, key);
        if (v) return (int64_t)json_as_num(v, (double)dflt);
    }
    return dflt;
}
double kx_source_meta_f64(KxTensorSource* src, const char* key, double dflt) {
    if (!src) return dflt;
    const GgufKV* kv = _find_kv(src, key);
    if (kv) return _kv_num_at(kv, 0);
    if (src->meta_json) {
        const JVal* v = json_obj_get(src->meta_json, key);
        if (v) return json_as_num(v, dflt);
    }
    return dflt;
}
const char* kx_source_meta_str(KxTensorSource* src, const char* key, const char* dflt) {
    if (!src) return dflt;
    const GgufKV* kv = _find_kv(src, key);
    if (kv && kv->type == 8 && kv->s) return kv->s;
    if (src->meta_json) {
        const JVal* v = json_obj_get(src->meta_json, key);
        const char* s = json_as_str(v, NULL);
        if (s) return s;
    }
    return dflt;
}

// ---- dequantizers -------------------------------------------------------------------------

static float _h2f(uint16_t h) {
    int sign = (h >> 15) & 1;
    int exp = (h >> 10) & 0x1F;
    int frac = h & 0x3FF;
    float v;
    if (exp == 0) {
        v = (float)frac * (1.0f / 16777216.0f); // subnormal: frac * 2^-14 * 2^-10
    } else if (exp == 31) {
        v = frac ? (0.0f / 0.0f) : (1.0f / 0.0f);
    } else {
        v = (1.0f + (float)frac / 1024.0f);
        int e = exp - 15;
        while (e > 0) { v *= 2.0f; e--; }
        while (e < 0) { v *= 0.5f; e++; }
    }
    return sign ? -v : v;
}


// K-quant super-block dequantizers (256 elements/block), following the
// ggml/gguf-py reference layouts exactly (sub-block scale/min unpacking
// and the interleaved nibble layouts are the subtle parts).
static void _k_scale_min(const uint8_t* scales12, float d, float dmin, float* d_all, float* dm_all) {
    const uint8_t* db = scales12;
    const uint8_t* mb = scales12 + 4;
    const uint8_t* md = scales12 + 8;
    for (int j = 0; j < 4; j++) {
        d_all[j] = d * (float)(db[j] & 0x3F);
        dm_all[j] = dmin * (float)(mb[j] & 0x3F);
        d_all[4 + j] = d * (float)((md[j] & 0x0F) | ((db[j] >> 2) & 0x30));
        dm_all[4 + j] = dmin * (float)((md[j] >> 4) | ((mb[j] >> 2) & 0x30));
    }
}

static int _deq_q2k(const uint8_t* s, float* dst, int64_t n) {
    int64_t blocks = n / 256;
    for (int64_t b = 0; b < blocks; b++) {
        const uint8_t* blk = s + b * 84;
        const uint8_t* scales = blk;
        const uint8_t* qs = blk + 16;
        uint16_t dh, mh;
        memcpy(&dh, blk + 80, 2);
        memcpy(&mh, blk + 82, 2);
        float d = _h2f(dh), dmin = _h2f(mh);
        for (int64_t e = 0; e < 256; e++) {
            int sub = (int)(e >> 4);
            float dl = d * (float)(scales[sub] & 0xF);
            float ml = dmin * (float)(scales[sub] >> 4);
            uint64_t byte = (uint64_t)((e >> 7) * 32 + (e & 31));
            int shift = 2 * (int)((e >> 5) & 3);
            float q = (float)((qs[byte] >> shift) & 3);
            dst[b * 256 + e] = dl * q - ml;
        }
    }
    return 1;
}

static int _deq_q3k(const uint8_t* s, float* dst, int64_t n) {
    int64_t blocks = n / 256;
    for (int64_t b = 0; b < blocks; b++) {
        const uint8_t* blk = s + b * 110;
        const uint8_t* hmask = blk;
        const uint8_t* qs = blk + 32;
        const uint8_t* scales = blk + 96;
        uint16_t dh;
        memcpy(&dh, blk + 108, 2);
        float d = _h2f(dh);
        float dl[16];
        for (int i = 0; i < 16; i++) {
            int lval = (i < 8) ? (scales[i] & 0xF) : (scales[i - 8] >> 4);
            int hval = (scales[8 + (i & 3)] >> (2 * (i >> 2))) & 3;
            int s6 = lval | (hval << 4);
            int signed_s = (int)(int8_t)(uint8_t)s6 - 32;
            dl[i] = d * (float)signed_s;
        }
        for (int64_t e = 0; e < 256; e++) {
            uint64_t byte = (uint64_t)((e >> 7) * 32 + (e & 31));
            int shift = 2 * (int)((e >> 5) & 3);
            int ql = (qs[byte] >> shift) & 3;
            int qh = ((hmask[e & 31] >> (e >> 5)) & 1) ^ 1;
            int q = ql - (qh << 2);
            dst[b * 256 + e] = dl[e >> 4] * (float)q;
        }
    }
    return 1;
}

static int _deq_q4k(const uint8_t* s, float* dst, int64_t n) {
    int64_t blocks = n / 256;
    for (int64_t b = 0; b < blocks; b++) {
        const uint8_t* blk = s + b * 144;
        uint16_t dh, mh;
        memcpy(&dh, blk, 2);
        memcpy(&mh, blk + 2, 2);
        float dall[8], dmall[8];
        _k_scale_min(blk + 4, _h2f(dh), _h2f(mh), dall, dmall);
        const uint8_t* qs = blk + 16;
        for (int64_t e = 0; e < 256; e++) {
            uint64_t byte = (uint64_t)((e >> 6) * 32 + (e & 31));
            int shift = 4 * (int)((e >> 5) & 1);
            float q = (float)((qs[byte] >> shift) & 0xF);
            dst[b * 256 + e] = dall[e >> 5] * q - dmall[e >> 5];
        }
    }
    return 1;
}

static int _deq_q5k(const uint8_t* s, float* dst, int64_t n) {
    int64_t blocks = n / 256;
    for (int64_t b = 0; b < blocks; b++) {
        const uint8_t* blk = s + b * 176;
        uint16_t dh, mh;
        memcpy(&dh, blk, 2);
        memcpy(&mh, blk + 2, 2);
        float dall[8], dmall[8];
        _k_scale_min(blk + 4, _h2f(dh), _h2f(mh), dall, dmall);
        const uint8_t* qh = blk + 16;
        const uint8_t* qs = blk + 48;
        for (int64_t e = 0; e < 256; e++) {
            uint64_t byte = (uint64_t)((e >> 6) * 32 + (e & 31));
            int shift = 4 * (int)((e >> 5) & 1);
            float q = (float)(((qs[byte] >> shift) & 0xF) | (((qh[e & 31] >> (e >> 5)) & 1) << 4));
            dst[b * 256 + e] = dall[e >> 5] * q - dmall[e >> 5];
        }
    }
    return 1;
}

static int _deq_q6k(const uint8_t* s, float* dst, int64_t n) {
    int64_t blocks = n / 256;
    for (int64_t b = 0; b < blocks; b++) {
        const uint8_t* blk = s + b * 210;
        const uint8_t* ql = blk;
        const uint8_t* qh = blk + 128;
        const int8_t* scales = (const int8_t*)(blk + 192);
        uint16_t dh;
        memcpy(&dh, blk + 208, 2);
        float d = _h2f(dh);
        for (int64_t e = 0; e < 256; e++) {
            uint64_t byte_l = (uint64_t)((e >> 7) * 64 + (e & 63));
            int shift_l = 4 * (int)((e >> 6) & 1);
            uint64_t byte_h = (uint64_t)((e >> 7) * 32 + (e & 31));
            int shift_h = 2 * (int)((e >> 5) & 3);
            int q = (int)(((ql[byte_l] >> shift_l) & 0xF) | (((qh[byte_h] >> shift_h) & 3) << 4));
            int signed_q = (int)(int8_t)(uint8_t)q - 32;
            dst[b * 256 + e] = (signed_q * (d * (float)scales[e >> 4]));
        }
    }
    return 1;
}

int kx_dequant_gguf(const void* srcv, int dtype, float* dst, int64_t n) {
    if (!srcv || !dst || n < 0) return 0;
    const uint8_t* s = (const uint8_t*)srcv;
    if (dtype == KXDT_F32) { memcpy(dst, s, (size_t)n * 4); return 1; }
    if (dtype == KXDT_BF16) {
        const uint16_t* h = (const uint16_t*)s;
        for (int64_t i = 0; i < n; i++) {
            uint32_t bits = ((uint32_t)h[i]) << 16;
            float fv;
            memcpy(&fv, &bits, 4);
            dst[i] = fv;
        }
        return 1;
    }
    if (dtype == KXDT_F16) {
        const uint16_t* h = (const uint16_t*)s;
        for (int64_t i = 0; i < n; i++) dst[i] = _h2f(h[i]);
        return 1;
    }
    if (n % 32 != 0) return 0;
    int64_t blocks = n / 32;
    if (dtype == KXDT_Q8_0) {
        for (int64_t b = 0; b < blocks; b++) {
            const uint8_t* blk = s + b * 34;
            uint16_t sh;
            memcpy(&sh, blk, 2);
            float scale = _h2f(sh);
            const int8_t* q = (const int8_t*)(blk + 2);
            for (int i = 0; i < 32; i++) dst[b * 32 + i] = (float)q[i] * scale;
        }
        return 1;
    }
    if (dtype == KXDT_Q4_0) {
        for (int64_t b = 0; b < blocks; b++) {
            const uint8_t* blk = s + b * 18;
            uint16_t sh;
            memcpy(&sh, blk, 2);
            float scale = _h2f(sh);
            for (int i = 0; i < 32; i++) {
                // ggml Q4_0 layout: first 16 values are low nibbles of the
                // 16 packed bytes, next 16 are the high nibbles.
                uint8_t byte = blk[2 + (i & 15)];
                int nib = (i < 16) ? (byte & 0xF) : (byte >> 4);
                dst[b * 32 + i] = (float)(nib - 8) * scale;
            }
        }
        return 1;
    }
    if (dtype == KXDT_Q2_K) return _deq_q2k(s, dst, n);
    if (dtype == KXDT_Q3_K) return _deq_q3k(s, dst, n);
    if (dtype == KXDT_Q4_K) return _deq_q4k(s, dst, n);
    if (dtype == KXDT_Q5_K) return _deq_q5k(s, dst, n);
    if (dtype == KXDT_Q6_K) return _deq_q6k(s, dst, n);
    if (dtype == KXDT_Q4_1) {
        for (int64_t b = 0; b < blocks; b++) {
            const uint8_t* blk = s + b * 20;
            uint16_t sh, mh;
            memcpy(&sh, blk, 2);
            memcpy(&mh, blk + 2, 2);
            float d = _h2f(sh), m = _h2f(mh);
            for (int i = 0; i < 32; i++) {
                uint8_t byte = blk[4 + (i & 15)];
                int nib = (i < 16) ? (byte & 0xF) : (byte >> 4);
                dst[b * 32 + i] = (float)nib * d + m;
            }
        }
        return 1;
    }
    return 0;
}

// ---- native KXCF writer ---------------------------------------------------------------------

int kx_write_native(const char* path, const char* config_json,
                    const KxWriteTensor* tensors, int n_tensors,
                    char* err, size_t errcap) {
    if (!path || !tensors || n_tensors < 0) { _err(err, errcap, "kx write: bad args"); return 0; }
    size_t plen = strlen(path);
    char* tmp = (char*)malloc(plen + 5);
    if (!tmp) { _err(err, errcap, "out of memory"); return 0; }
    snprintf(tmp, plen + 5, "%s.tmp", path);
    FILE* f = fopen(tmp, "wb");
    if (!f) { free(tmp); _errf(err, errcap, "kx write: cannot open %s", tmp); return 0; }
    int ok = 1;
    uint32_t version = 1;
    uint32_t cfg_len = config_json ? (uint32_t)strlen(config_json) : 0;
    if (fwrite("KXCF", 1, 4, f) != 4) ok = 0;
    if (ok && fwrite(&version, 4, 1, f) != 1) ok = 0;
    if (ok && fwrite(&cfg_len, 4, 1, f) != 1) ok = 0;
    if (ok && cfg_len > 0 && fwrite(config_json, 1, cfg_len, f) != cfg_len) ok = 0;
    for (int i = 0; ok && i < n_tensors; i++) {
        const KxWriteTensor* t = &tensors[i];
        int esz = _elem_size(t->dtype);
        if (esz <= 0 || t->ndim < 0 || t->ndim > 8) { _err(err, errcap, "kx write: bad tensor descriptor"); ok = 0; break; }
        uint64_t numel = 1;
        for (int64_t d = 0; d < t->ndim; d++) numel *= (uint64_t)(t->shape[d] > 0 ? t->shape[d] : 0);
        if (t->ndim == 0) numel = 1;
        uint64_t nbytes = 0;
        if (!_checked_mul_u128(numel, (uint64_t)esz, UINT64_MAX, &nbytes)) { _err(err, errcap, "kx write: size overflow"); ok = 0; break; }
        uint32_t nl = (uint32_t)strlen(t->name);
        uint32_t nd = (uint32_t)t->ndim;
        uint32_t dt = (uint32_t)t->dtype;
        if (fwrite(&nl, 4, 1, f) != 1) ok = 0;
        if (ok && fwrite(t->name, 1, nl, f) != nl) ok = 0;
        if (ok && fwrite(&nd, 4, 1, f) != 1) ok = 0;
        if (ok && fwrite(&dt, 4, 1, f) != 1) ok = 0;
        for (int64_t d = 0; ok && d < t->ndim; d++) {
            int64_t sv = t->shape[d];
            if (fwrite(&sv, 8, 1, f) != 1) ok = 0;
        }
        if (ok && fwrite(&nbytes, 8, 1, f) != 1) ok = 0;
        if (ok && nbytes > 0 && fwrite(t->data, 1, (size_t)nbytes, f) != (size_t)nbytes) ok = 0;
    }
    if (fclose(f) != 0) ok = 0;
    if (!ok) { remove(tmp); free(tmp); if (!err || !err[0]) _err(err, errcap, "kx write: io failure"); return 0; }
    extern int64_t flt_rename(const char* old_path, const char* new_path);
    if (!flt_rename(tmp, path)) {
        remove(tmp);
        free(tmp);
        _err(err, errcap, "kx write: rename failed");
        return 0;
    }
    free(tmp);
    return 1;
}



int64_t kx_save_native4(const char* path, const char* config_json,
                        const char* n1, void* t1, const char* n2, void* t2,
                        const char* n3, void* t3, const char* n4, void* t4) {
    if (!path) { fprintf(stderr, "kx_save_native4: invalid path\n"); return 0; }
    const char* names[4] = {n1, n2, n3, n4};
    void* tensors[4] = {t1, t2, t3, t4};
    KxWriteTensor wt[4];
    int n = 0;
    for (int i = 0; i < 4; i++) {
        if (!names[i] || !names[i][0]) continue;
        FlintTensor* t = (FlintTensor*)tensors[i];
        if (!t || t->ndim < 0 || t->ndim > 8) {
            fprintf(stderr, "kx_save_native4: bad tensor for name %s\n", names[i]);
            return 0;
        }
        for (int j = 0; j < n; j++) {
            if (strcmp(wt[j].name, names[i]) == 0) {
                fprintf(stderr, "kx_save_native4: duplicate tensor name %s\n", names[i]);
                return 0;
            }
        }
        wt[n].name = names[i];
        wt[n].dtype = (t->dtype == FLT_F32) ? KXDT_F32 : KXDT_F64;
        wt[n].shape = t->shape;
        wt[n].ndim = t->ndim;
        wt[n].data = (t->dtype == FLT_F32) ? (const void*)t->data32 : (const void*)t->data;
        n++;
    }
    if (n == 0) { fprintf(stderr, "kx_save_native4: no tensors given\n"); return 0; }
    char errbuf[256];
    errbuf[0] = 0;
    int ok = kx_write_native(path, (config_json && config_json[0]) ? config_json : NULL,
                             wt, n, errbuf, sizeof(errbuf));
    if (!ok) fprintf(stderr, "kx_save_native4: %s\n", errbuf[0] ? errbuf : "write failed");
    return ok ? 1 : 0;
}

// ---- named state_dict save/load (Batch 12) ---------------------------------
// Registry arrays are FlintValue arrays: names (strings) parallel to
// tensors (i64 pointer bits). Save bundles them into one atomic KXCF
// file with an embedded config; load copies by name into existing
// parameter tensors (strict: every name must exist with equal shape,
// dense dtypes only; element values convert across dtypes).
static double _sd_f16(uint16_t h) {
    uint32_t sign = (h >> 15) & 1;
    uint32_t exp = (h >> 10) & 0x1f;
    uint32_t frac = h & 0x3ff;
    double v;
    if (exp == 0) v = (double)frac * 5.9604644775390625e-08; // subnormal: frac * 2^-24
    else if (exp == 31) v = frac ? NAN : INFINITY;
    else v = (1.0 + (double)frac / 1024.0) * exp2((double)exp - 15.0);
    return sign ? -v : v;
}
static double _sd_elem(int dtype, const uint8_t* p) {
    switch (dtype) {
        case KXDT_F32: { float v; memcpy(&v, p, 4); return v; }
        case KXDT_F64: { double v; memcpy(&v, p, 8); return v; }
        case KXDT_F16: { uint16_t v; memcpy(&v, p, 2); return _sd_f16(v); }
        case KXDT_BF16: { uint16_t h; memcpy(&h, p, 2); uint32_t bits = (uint32_t)h << 16; float v; memcpy(&v, &bits, 4); return v; }
        case KXDT_I8: { int8_t v; memcpy(&v, p, 1); return v; }
        case KXDT_U8: { uint8_t v; memcpy(&v, p, 1); return v; }
        case KXDT_I32: { int32_t v; memcpy(&v, p, 4); return v; }
        case KXDT_I64: { int64_t v; memcpy(&v, p, 8); return v; }
        default: return NAN;
    }
}
int64_t kx_save_state_dict(const char* path, const char* config_json,
                           void* names_arr_v, void* tensors_arr_v) {
    FlintValue* names_arr = (FlintValue*)names_arr_v;
    FlintValue* tensors_arr = (FlintValue*)tensors_arr_v;
    if (!path || !names_arr || !tensors_arr) { fprintf(stderr, "kx_save_state_dict: invalid args\n"); return 0; }
    int64_t n = flint_value_len(names_arr);
    if (n <= 0 || n != flint_value_len(tensors_arr)) { fprintf(stderr, "kx_save_state_dict: name/tensor count mismatch\n"); return 0; }
    KxWriteTensor* wt = (KxWriteTensor*)calloc((size_t)n, sizeof(KxWriteTensor));
    if (!wt) return 0;
    int ok = 1;
    for (int64_t i = 0; ok && i < n; i++) {
        const char* name = flint_value_as_str(flint_value_at(names_arr, i), NULL);
        FlintTensor* t = (FlintTensor*)(uintptr_t)flint_value_as_i64(flint_value_at(tensors_arr, i), 0);
        if (!name || !name[0] || !t || t->ndim < 0 || t->ndim > 8) {
            fprintf(stderr, "kx_save_state_dict: bad entry %lld\n", (long long)i);
            ok = 0;
            break;
        }
        for (int64_t j = 0; j < i; j++) {
            if (strcmp(wt[j].name, name) == 0) {
                fprintf(stderr, "kx_save_state_dict: duplicate name %s\n", name);
                ok = 0;
                break;
            }
        }
        if (!ok) break;
        wt[i].name = name;
        wt[i].dtype = (t->dtype == FLT_F32) ? KXDT_F32 : KXDT_F64;
        wt[i].shape = t->shape;
        wt[i].ndim = t->ndim;
        wt[i].data = (t->dtype == FLT_F32) ? (const void*)t->data32 : (const void*)t->data;
    }
    if (ok) {
        char errbuf[256];
        errbuf[0] = 0;
        ok = kx_write_native(path, (config_json && config_json[0]) ? config_json : NULL,
                             wt, (int)n, errbuf, sizeof(errbuf));
        if (!ok) fprintf(stderr, "kx_save_state_dict: %s\n", errbuf[0] ? errbuf : "write failed");
    }
    free(wt);
    return ok ? 1 : 0;
}
int64_t kx_load_state_dict(const char* path, void* names_arr_v, void* tensors_arr_v) {
    FlintValue* names_arr = (FlintValue*)names_arr_v;
    FlintValue* tensors_arr = (FlintValue*)tensors_arr_v;
    if (!path || !names_arr || !tensors_arr) { fprintf(stderr, "kx_load_state_dict: invalid args\n"); return -1; }
    int64_t n = flint_value_len(names_arr);
    if (n <= 0 || n != flint_value_len(tensors_arr)) { fprintf(stderr, "kx_load_state_dict: name/tensor count mismatch\n"); return -1; }
    char errbuf[256];
    errbuf[0] = 0;
    KxTensorSource* src = NULL;
    if (!kx_source_open(path, &src, errbuf, sizeof(errbuf))) {
        fprintf(stderr, "kx_load_state_dict: %s\n", errbuf[0] ? errbuf : "open failed");
        return -1;
    }
    int64_t loaded = 0;
    for (int64_t i = 0; i < n; i++) {
        const char* name = flint_value_as_str(flint_value_at(names_arr, i), NULL);
        FlintTensor* t = (FlintTensor*)(uintptr_t)flint_value_as_i64(flint_value_at(tensors_arr, i), 0);
        int idx = name ? kx_source_find(src, name) : -1;
        const KxTensorInfo* ti = idx >= 0 ? kx_source_tensor(src, idx) : NULL;
        int esz = ti ? _elem_size(ti->dtype) : 0;
        if (!name || !t || !ti || esz <= 0 || ti->ndim != t->ndim) {
            fprintf(stderr, "kx_load_state_dict: missing/mismatched tensor %s\n", name ? name : "(null)");
            kx_source_close(src);
            return -1;
        }
        __int128 numel = 1;
        for (int64_t d = 0; d < ti->ndim; d++) {
            if (ti->shape[d] != t->shape[d]) numel = -1;
            numel *= ti->shape[d];
        }
        if (ti->ndim == 0) numel = 1;
        if (numel != t->size || (__int128)ti->nbytes != numel * esz) {
            fprintf(stderr, "kx_load_state_dict: shape mismatch for %s\n", name);
            kx_source_close(src);
            return -1;
        }
        const uint8_t* base = (const uint8_t*)ti->data;
        for (int64_t e = 0; e < t->size; e++) {
            double v = _sd_elem(ti->dtype, base + (uint64_t)e * (uint64_t)esz);
            if (t->dtype == FLT_F32) t->data32[e] = (float)v;
            else t->data[e] = v;
        }
        loaded++;
    }
    kx_source_close(src);
    return loaded;
}

int64_t kx_source_meta_arr_len(KxTensorSource* src, const char* key) {
    if (!src || !key) return 0;
    const GgufKV* kv = _find_kv(src, key);
    if (kv) {
        if (kv->type == 9) return (int64_t)kv->arr_len;
        return 0;
    }
    if (src->meta_json) {
        const JVal* v = json_obj_get(src->meta_json, key);
        if (v && v->type == J_ARR) return v->n;
    }
    return 0;
}

const char* kx_source_meta_str_at(KxTensorSource* src, const char* key, int64_t idx) {
    if (!src || !key || idx < 0) return NULL;
    const GgufKV* kv = _find_kv(src, key);
    if (kv) {
        if (kv->type == 9 && kv->arr_type == 8 && kv->arr_strs && (uint64_t)idx < kv->arr_len)
            return kv->arr_strs[idx];
        return NULL;
    }
    if (src->meta_json) {
        const JVal* v = json_obj_get(src->meta_json, key);
        if (v && v->type == J_ARR && idx < v->n) return json_as_str(v->items[idx], NULL);
    }
    return NULL;
}

double kx_source_meta_num_at(KxTensorSource* src, const char* key, int64_t idx, double dflt) {
    if (!src || !key || idx < 0) return dflt;
    const GgufKV* kv = _find_kv(src, key);
    if (kv) {
        if (kv->type == 9) return _kv_num_at(kv, (uint64_t)idx);
        return idx == 0 ? _kv_num_at(kv, 0) : dflt;
    }
    if (src->meta_json) {
        const JVal* v = json_obj_get(src->meta_json, key);
        if (v && v->type == J_ARR && idx < v->n) return json_as_num(v->items[idx], dflt);
        if (v && idx == 0) return json_as_num(v, dflt);
    }
    return dflt;
}
