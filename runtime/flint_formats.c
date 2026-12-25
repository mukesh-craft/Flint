// flint_formats.c - see flint_formats.h. Parsers treat files as
// untrusted: mmap-backed, every offset/count bounds-checked, overflow
// checks via __int128 before any allocation sized by file contents.

#include "flint_formats.h"
#include "flint_json.h"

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
};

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
    JVal* dom = json_parse((const char*)base + 8, (size_t)hlen);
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
    JVal* dom = json_parse((const char*)fm.map, (size_t)fm.len);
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
        JVal* dom = json_parse((const char*)base + r.pos, cfg_len);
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
        if (!_src_add_tensor(src, namebuf, (int)dtype, shapebuf, ndim,
                             base + r.pos, nbytes, err, errcap)) { ok = 0; break; }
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
            _err(err, errcap, "directory contains no model.safetensors / weights.kx / *.gguf");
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
