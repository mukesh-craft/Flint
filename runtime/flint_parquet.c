// flint_parquet.c - native Parquet subset reader. See flint_parquet.h.
// Scope: flat schemas, DATA_PAGE_V1, PLAIN and (RLE_)PLAIN_DICTIONARY
// encodings, UNCOMPRESSED and SNAPPY (raw block) codecs. Everything
// else (nested/repeated fields, DATA_PAGE_V2, other codecs/encodings)
// is a clear error at open/read time. One row group is decoded at a
// time; no dataset-sized allocation exists anywhere. Thrift compact,
// RLE/bit-packed hybrid, snappy and every plain value are decoded with
// explicit bounds checks against the real buffer/page/file lengths.

#include "flint_parquet.h"
#include "flint_data.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PQ_MAX_FOOTER_BYTES ((size_t)64 * 1024 * 1024)
#define PQ_MAX_CHUNK_BYTES  ((int64_t)256 * 1024 * 1024)
#define PQ_MAX_PAGE_BYTES   ((int64_t)256 * 1024 * 1024)
#define PQ_MAX_FIELDS       ((int64_t)4096)
#define PQ_MAX_GROUPS       ((int64_t)100000)
#define PQ_MAX_VALUES       ((int64_t)1 << 31)
#define PQ_THRIFT_MAX_DEPTH 32

static void _pq_err(const char* fmt, ...) {
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof(tmp), fmt ? fmt : "", ap);
    va_end(ap);
    kx_data_set_error("%s", tmp);
}

// ---- thrift compact reader -----------------------------------------------------

typedef struct { const uint8_t* base; size_t len; size_t pos; int err; } Trd;

static uint64_t _trd_varint(Trd* r) {
    uint64_t v = 0;
    int shift = 0;
    for (int i = 0; i < 10; i++) {
        if (r->pos >= r->len) { r->err = 1; return 0; }
        uint8_t b = r->base[r->pos++];
        if (shift < 64) v |= (uint64_t)(b & 0x7Fu) << shift;
        if (!(b & 0x80u)) return v;
        shift += 7;
        if (shift >= 64) { r->err = 1; return 0; }
    }
    r->err = 1;
    return 0;
}
static int64_t _trd_zigzag(Trd* r) {
    uint64_t v = _trd_varint(r);
    return (int64_t)((v >> 1) ^ (uint64_t)(-(int64_t)(v & 1u)));
}
// 1 = field, 0 = STOP, -1 = error
static int _trd_next_field(Trd* r, int32_t* last_id, int32_t* fid, int32_t* ctype) {
    if (r->pos >= r->len) { r->err = 1; return -1; }
    uint8_t hdr = r->base[r->pos++];
    if (hdr == 0) return 0;
    int delta = (hdr >> 4) & 0xF;
    *ctype = hdr & 0xF;
    if (delta == 0) {
        int64_t id = _trd_zigzag(r);
        if (r->err) return -1;
        *fid = (int32_t)id;
    } else {
        *fid = *last_id + delta;
    }
    *last_id = *fid;
    return 1;
}
static void _trd_skip_value(Trd* r, int ctype, int depth);
static void _trd_skip_struct(Trd* r, int depth) {
    int32_t last = 0, fid = 0, ct = 0;
    int rc;
    if (depth > PQ_THRIFT_MAX_DEPTH) { r->err = 1; return; }
    while ((rc = _trd_next_field(r, &last, &fid, &ct)) == 1) {
        _trd_skip_value(r, ct, depth + 1);
        if (r->err) return;
    }
    if (rc < 0) r->err = 1;
}
static void _trd_skip_value(Trd* r, int ctype, int depth) {
    if (depth > PQ_THRIFT_MAX_DEPTH) { r->err = 1; return; }
    switch (ctype) {
        case 1: case 2: break; // boolean carried in the field header
        case 3: // byte: one raw byte
            if (r->pos + 1 > r->len) r->err = 1; else r->pos += 1;
            break;
        case 4: case 5: case 6: (void)_trd_zigzag(r); break;
        case 7: // double: 8 bytes
            if (r->pos + 8 > r->len) r->err = 1; else r->pos += 8;
            break;
        case 8: { // binary
            uint64_t n = _trd_varint(r);
            if (r->err || n > r->len - r->pos) r->err = 1;
            else r->pos += (size_t)n;
            break;
        }
        case 9: case 10: { // list/set
            if (r->pos >= r->len) { r->err = 1; break; }
            uint8_t lh = r->base[r->pos++];
            int etype = lh & 0xF;
            uint64_t sz = (lh >> 4) & 0xF;
            if (sz == 15) sz = _trd_varint(r);
            if (r->err || sz > 100000000u) { r->err = 1; break; }
            for (uint64_t i = 0; i < sz && !r->err; i++) _trd_skip_value(r, etype, depth + 1);
            break;
        }
        case 11: { // map
            uint64_t sz = _trd_varint(r);
            if (r->err || sz == 0) break;
            if (r->pos >= r->len || sz > 100000000u) { r->err = 1; break; }
            uint8_t kv = r->base[r->pos++];
            int kt = (kv >> 4) & 0xF, vt = kv & 0xF;
            for (uint64_t i = 0; i < sz && !r->err; i++) {
                _trd_skip_value(r, kt, depth + 1);
                _trd_skip_value(r, vt, depth + 1);
            }
            break;
        }
        case 12: _trd_skip_struct(r, depth + 1); break;
        case 13: // UUID: 16 raw bytes
            if (r->pos + 16 > r->len) r->err = 1; else r->pos += 16;
            break;
        default: r->err = 1; break;
    }
}
static int64_t _trd_read_i64(Trd* r, int ctype) {
    if (ctype == 4 || ctype == 5 || ctype == 6) return _trd_zigzag(r);
    if (ctype == 1) return 1;
    if (ctype == 2) return 0;
    if (ctype == 3) {
        if (r->pos >= r->len) { r->err = 1; return 0; }
        return (int8_t)r->base[r->pos++];
    }
    _trd_skip_value(r, ctype, 0);
    return 0;
}
static char* _trd_read_string(Trd* r) {
    uint64_t n = _trd_varint(r);
    if (r->err || n > (uint64_t)(r->len - r->pos) || n > (64u << 20)) { r->err = 1; return NULL; }
    char* s = (char*)malloc((size_t)n + 1);
    if (!s) { r->err = 1; return NULL; }
    memcpy(s, r->base + r->pos, (size_t)n);
    s[n] = '\0';
    r->pos += (size_t)n;
    return s;
}
static int64_t _trd_list_header(Trd* r, int* etype) {
    if (r->pos >= r->len) { r->err = 1; return 0; }
    uint8_t lh = r->base[r->pos++];
    *etype = lh & 0xF;
    uint64_t sz = (lh >> 4) & 0xF;
    if (sz == 15) sz = _trd_varint(r);
    if (r->err || sz > 100000000u) { r->err = 1; return 0; }
    return (int64_t)sz;
}

// ---- snappy (raw block) -----------------------------------------------------------

static int _pq_snappy(const uint8_t* src, size_t slen, uint8_t* dst, size_t cap) {
    size_t pos = 0, produced = 0;
    uint64_t want = 0;
    int shift = 0;
    for (int i = 0; i < 10; i++) {
        if (pos >= slen) return 0;
        uint8_t b = src[pos++];
        if (shift < 64) want |= (uint64_t)(b & 0x7Fu) << shift;
        if (!(b & 0x80u)) break;
        shift += 7;
        if (i == 9) return 0;
    }
    if (want != (uint64_t)cap) return 0;
    while (pos < slen) {
        uint8_t tag = src[pos++];
        int kind = tag & 3;
        if (kind == 0) {
            size_t litlen = tag >> 2;
            if (litlen >= 60) {
                int extra = (int)(litlen - 59);
                if (pos + (size_t)extra > slen || extra > 4) return 0;
                uint64_t v = 0;
                for (int i = 0; i < extra; i++) v |= (uint64_t)src[pos++] << (8 * i);
                litlen = (size_t)v + 1;
            } else {
                litlen += 1;
            }
            if (pos + litlen > slen || produced + litlen > cap) return 0;
            memcpy(dst + produced, src + pos, litlen);
            pos += litlen;
            produced += litlen;
        } else {
            size_t copy_len, off;
            if (kind == 1) {
                if (pos >= slen) return 0;
                copy_len = ((tag >> 2) & 7u) + 4;
                off = ((size_t)(tag >> 5) << 8) | src[pos++];
            } else if (kind == 2) {
                if (pos + 2 > slen) return 0;
                copy_len = (tag >> 2) + 1;
                off = (size_t)src[pos] | ((size_t)src[pos + 1] << 8);
                pos += 2;
            } else {
                if (pos + 4 > slen) return 0;
                copy_len = (tag >> 2) + 1;
                off = (size_t)src[pos] | ((size_t)src[pos + 1] << 8) |
                      ((size_t)src[pos + 2] << 16) | ((size_t)src[pos + 3] << 24);
                pos += 4;
            }
            if (off == 0 || off > produced || produced + copy_len > cap) return 0;
            for (size_t i = 0; i < copy_len; i++) {
                dst[produced] = dst[produced - off];
                produced++;
            }
        }
    }
    return produced == cap;
}

// ---- RLE / bit-packed hybrid ---------------------------------------------------------

static int _pq_rle_decode(const uint8_t* src, size_t slen, int bitwidth, int64_t nvalues,
                          uint64_t* out, size_t* consumed) {
    if (bitwidth < 0 || bitwidth > 32 || nvalues < 0) return 0;
    size_t pos = 0;
    int64_t produced = 0;
    int bytes_per_val = (bitwidth + 7) / 8;
    uint64_t mask = bitwidth >= 64 ? UINT64_MAX : ((bitwidth == 0) ? 0 : ((1ULL << bitwidth) - 1ULL));
    while (produced < nvalues) {
        if (pos >= slen) return 0;
        uint64_t header = 0;
        int shift = 0;
        for (int i = 0; i < 10; i++) {
            if (pos >= slen) return 0;
            uint8_t b = src[pos++];
            if (shift < 64) header |= (uint64_t)(b & 0x7Fu) << shift;
            if (!(b & 0x80u)) break;
            shift += 7;
            if (i == 9) return 0;
        }
        if ((header & 1u) == 0) { // RLE run
            uint64_t count = header >> 1;
            if (pos + (size_t)bytes_per_val > slen) return 0;
            uint64_t v = 0;
            for (int i = 0; i < bytes_per_val; i++) v |= (uint64_t)src[pos + i] << (8 * i);
            pos += (size_t)bytes_per_val;
            for (uint64_t i = 0; i < count && produced < nvalues; i++) out[produced++] = v & mask;
            if (count > (uint64_t)(nvalues - produced) && produced >= nvalues) {
                // run overruns the expected count only via padding checks by caller
            }
        } else { // bit-packed run: groups of 8, LSB-first
            uint64_t groups = header >> 1;
            uint64_t total = groups * 8;
            if (groups > (uint64_t)PQ_MAX_VALUES / 8u) return 0;
            uint64_t acc = 0;
            int accbits = 0;
            size_t bytepos = pos;
            for (uint64_t i = 0; i < total; i++) {
                if (bitwidth > 0) {
                    while (accbits < bitwidth) {
                        if (bytepos >= slen) return 0;
                        acc |= (uint64_t)src[bytepos++] << accbits;
                        accbits += 8;
                    }
                }
                uint64_t v = acc & mask;
                if (bitwidth > 0) { acc >>= bitwidth; accbits -= bitwidth; }
                if (produced < nvalues) out[produced++] = v;
            }
            pos = bytepos;
        }
    }
    *consumed = pos;
    return 1;
}

// ---- reader state -----------------------------------------------------------------

typedef struct {
    char* name;
    int32_t ptype;
    int32_t type_length;
    int32_t repetition; // 0 REQUIRED, 1 OPTIONAL (2 REPEATED rejected)
} PQField;

typedef struct {
    int32_t codec;
    int64_t num_values;
    int64_t total_compressed;
    int64_t data_offset;
    int64_t dict_offset;   // -1 when absent
    int64_t encoding_count;
} PQChunk;

struct KxParquetReader {
    FILE* f;
    PQField* fields;
    int64_t nfields;
    PQChunk* chunks;          // [ngroups * nfields]
    int64_t* group_rows;
    int64_t ngroups;
    int64_t cur_group;
    int64_t cur_row;
    int group_loaded;
    char*** group_cols;       // [field][row] for the loaded group
    int64_t group_nrows;
    int header_pending;
};

static void _pq_free_group(KxParquetReader* r) {
    if (!r || !r->group_cols) return;
    for (int64_t f = 0; f < r->nfields; f++) {
        if (!r->group_cols[f]) continue;
        for (int64_t i = 0; i < r->group_nrows; i++) free(r->group_cols[f][i]);
        free(r->group_cols[f]);
    }
    free(r->group_cols);
    r->group_cols = NULL;
    r->group_loaded = 0;
    r->group_nrows = 0;
}

static int _pq_reader_free(KxParquetReader* r) {
    if (!r) return 0;
    _pq_free_group(r);
    if (r->fields) {
        for (int64_t i = 0; i < r->nfields; i++) free(r->fields[i].name);
        free(r->fields);
    }
    free(r->chunks);
    free(r->group_rows);
    if (r->f) fclose(r->f);
    free(r);
    return 0;
}

// ---- footer parsing -----------------------------------------------------------------

static int _pq_parse_schema_element(Trd* r, PQField* out, int64_t* nchild, int* has_type) {
    memset(out, 0, sizeof(*out));
    out->ptype = -1;
    *nchild = 0;
    *has_type = 0;
    char* name = NULL;
    int32_t last = 0, fid = 0, ct = 0;
    int rc;
    while ((rc = _trd_next_field(r, &last, &fid, &ct)) == 1) {
        if (fid == 1) { out->ptype = (int32_t)_trd_read_i64(r, ct); *has_type = 1; }
        else if (fid == 2) out->type_length = (int32_t)_trd_read_i64(r, ct);
        else if (fid == 3) out->repetition = (int32_t)_trd_read_i64(r, ct);
        else if (fid == 4) { free(name); name = _trd_read_string(r); }
        else if (fid == 5) *nchild = _trd_read_i64(r, ct);
        else _trd_skip_value(r, ct, 0);
        if (r->err) break;
    }
    if (r->err || rc < 0) { free(name); return 0; }
    out->name = name;
    return 1;
}

static int _pq_parse_schema_list(KxParquetReader* r, Trd* tr) {
    int etype = 0;
    int64_t count = _trd_list_header(tr, &etype);
    if (tr->err || etype != 12 || count < 1 || count > PQ_MAX_FIELDS + 1) return 0;
    int64_t root_children = -1;
    for (int64_t i = 0; i < count; i++) {
        PQField field;
        int64_t nchild = 0;
        int has_type = 0;
        if (!_pq_parse_schema_element(tr, &field, &nchild, &has_type)) {
            for (int64_t k = 0; k < r->nfields; k++) free(r->fields[k].name);
            free(r->fields);
            r->fields = NULL; r->nfields = 0;
            return 0;
        }
        if (i == 0) {
            root_children = nchild;
            free(field.name);
            continue;
        }
        if (nchild != 0 || !has_type || !field.name || field.ptype < 0 || field.ptype > 7 ||
            field.repetition < 0 || field.repetition > 2 || field.type_length < 0 ||
            (field.ptype == 7 && field.type_length <= 0) || r->nfields >= PQ_MAX_FIELDS) {
            free(field.name);
            for (int64_t k = 0; k < r->nfields; k++) free(r->fields[k].name);
            free(r->fields);
            r->fields = NULL; r->nfields = 0;
            return 0;
        }
        if (field.repetition == 2) {
            _pq_err("parquet: repeated fields are not supported (column %s)", field.name);
            free(field.name);
            for (int64_t k = 0; k < r->nfields; k++) free(r->fields[k].name);
            free(r->fields);
            r->fields = NULL; r->nfields = 0;
            return 0;
        }
        PQField* nf = (PQField*)realloc(r->fields, (size_t)(r->nfields + 1) * sizeof(PQField));
        if (!nf) {
            free(field.name);
            for (int64_t k = 0; k < r->nfields; k++) free(r->fields[k].name);
            free(r->fields);
            r->fields = NULL; r->nfields = 0;
            return 0;
        }
        r->fields = nf;
        r->fields[r->nfields++] = field;
    }
    if (root_children != r->nfields) {
        for (int64_t k = 0; k < r->nfields; k++) free(r->fields[k].name);
        free(r->fields);
        r->fields = NULL; r->nfields = 0;
        return 0;
    }
    return 1;
}

static int _pq_parse_column_meta(Trd* r, PQChunk* chunk) {
    int32_t last = 0, fid = 0, ct = 0;
    int rc;
    chunk->dict_offset = -1;
    while ((rc = _trd_next_field(r, &last, &fid, &ct)) == 1) {
        if (fid == 2) { // encodings list<i32>
            int et = 0;
            int64_t n = _trd_list_header(r, &et);
            if (r->err) return 0;
            chunk->encoding_count = n;
            for (int64_t i = 0; i < n && !r->err; i++) (void)_trd_zigzag(r);
        } else if (fid == 3) { // path_in_schema list<string>
            int et = 0;
            int64_t n = _trd_list_header(r, &et);
            if (r->err) return 0;
            for (int64_t i = 0; i < n && !r->err; i++) { char* s = _trd_read_string(r); free(s); }
        } else if (fid == 4) chunk->codec = (int32_t)_trd_read_i64(r, ct);
        else if (fid == 5) chunk->num_values = _trd_read_i64(r, ct);
        else if (fid == 6) (void)_trd_read_i64(r, ct); // total_uncompressed_size (advisory)
        else if (fid == 7) chunk->total_compressed = _trd_read_i64(r, ct);
        else if (fid == 9) chunk->data_offset = _trd_read_i64(r, ct);
        else if (fid == 11) chunk->dict_offset = _trd_read_i64(r, ct);
        else _trd_skip_value(r, ct, 0);
        if (r->err) return 0;
    }
    return !r->err && rc == 0;
}

static int _pq_parse_row_groups(KxParquetReader* r, Trd* tr) {
    int et = 0;
    int64_t ng = _trd_list_header(tr, &et);
    if (tr->err || et != 12 || ng < 0 || ng > PQ_MAX_GROUPS) return 0;
    r->ngroups = ng;
    int64_t nf = r->nfields > 0 ? r->nfields : 1;
    r->chunks = (PQChunk*)calloc((size_t)(ng > 0 ? ng * nf : 1), sizeof(PQChunk));
    r->group_rows = (int64_t*)calloc((size_t)(ng > 0 ? ng : 1), sizeof(int64_t));
    if (!r->chunks || !r->group_rows) return 0;
    for (int64_t gi = 0; gi < ng; gi++) {
        int32_t last2 = 0, fid2 = 0, ct2 = 0;
        int rc2;
        int got_cols = 0, got_rows = 0;
        r->group_rows[gi] = -1;
        while ((rc2 = _trd_next_field(tr, &last2, &fid2, &ct2)) == 1) {
            if (fid2 == 1) { // columns list<ColumnChunk>
                int et2 = 0;
                int64_t ncol = _trd_list_header(tr, &et2);
                if (tr->err || et2 != 12 || ncol != r->nfields) return 0;
                got_cols = 1;
                for (int64_t ci = 0; ci < ncol; ci++) {
                    PQChunk chunk;
                    memset(&chunk, 0, sizeof(chunk));
                    chunk.dict_offset = -1;
                    chunk.data_offset = -1;
                    int32_t last3 = 0, fid3 = 0, ct3 = 0;
                    int rc3, got_meta = 0;
                    while ((rc3 = _trd_next_field(tr, &last3, &fid3, &ct3)) == 1) {
                        if (fid3 == 3) {
                            if (!_pq_parse_column_meta(tr, &chunk)) return 0;
                            got_meta = 1;
                        } else _trd_skip_value(tr, ct3, 0);
                        if (tr->err) return 0;
                    }
                    if (rc3 < 0 || !got_meta) return 0;
                    r->chunks[gi * r->nfields + ci] = chunk;
                }
            } else if (fid2 == 3) { // num_rows
                r->group_rows[gi] = _trd_read_i64(tr, ct2);
                got_rows = 1;
            } else {
                _trd_skip_value(tr, ct2, 0);
            }
            if (tr->err) return 0;
        }
        if (rc2 < 0 || !got_cols || !got_rows || r->group_rows[gi] < 0 ||
            r->group_rows[gi] > PQ_MAX_VALUES) return 0;
    }
    return 1;
}

static int _pq_parse_footer(KxParquetReader* r, const uint8_t* base, size_t len) {
    Trd tr;
    tr.base = base; tr.len = len; tr.pos = 0; tr.err = 0;
    int32_t last = 0, fid = 0, ct = 0;
    int rc, saw_schema = 0, saw_groups = 0;
    int64_t version = 1;
    while ((rc = _trd_next_field(&tr, &last, &fid, &ct)) == 1) {
        if (fid == 2) {
            if (saw_schema || r->nfields > 0) return 0;
            if (!_pq_parse_schema_list(r, &tr)) return 0;
            saw_schema = 1;
        } else if (fid == 4) {
            if (!saw_schema) { _pq_err("parquet: row groups precede schema in metadata"); return 0; }
            if (!_pq_parse_row_groups(r, &tr)) return 0;
            saw_groups = 1;
        } else if (fid == 1) {
            version = _trd_read_i64(&tr, ct); // writers emit 1 (2 accepted)
        } else {
            _trd_skip_value(&tr, ct, 0);
        }
        if (tr.err) return 0;
    }
    if (!tr.err && (version < 1 || version > 2)) {
        _pq_err("parquet: unsupported metadata version %lld", (long long)version);
        return 0;
    }
    return !tr.err && saw_schema && saw_groups && r->nfields > 0;
}

// ---- plain values -----------------------------------------------------------------

static char* _pq_fmt_i128(__int128 v) {
    char buf[48];
    int pos = (int)sizeof(buf) - 1;
    buf[pos] = '\0';
    int neg = v < 0;
    unsigned __int128 u = neg ? (unsigned __int128)(-v) : (unsigned __int128)v;
    if (u == 0) buf[--pos] = '0';
    while (u > 0) {
        buf[--pos] = (char)('0' + (int)(u % 10));
        u /= 10;
    }
    if (neg) buf[--pos] = '-';
    return strdup(buf + pos);
}

static char* _pq_plain_value(const uint8_t* p, size_t avail, int32_t ptype, int32_t type_length, size_t* consumed) {
    char tmp[64];
    switch (ptype) {
        case 1: { // INT32
            if (avail < 4) return NULL;
            uint32_t u = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
            int32_t v;
            memcpy(&v, &u, 4);
            *consumed = 4;
            snprintf(tmp, sizeof(tmp), "%d", v);
            return strdup(tmp);
        }
        case 2: { // INT64
            if (avail < 8) return NULL;
            uint64_t u = 0;
            for (int i = 0; i < 8; i++) u |= (uint64_t)p[i] << (8 * i);
            int64_t v;
            memcpy(&v, &u, 8);
            *consumed = 8;
            snprintf(tmp, sizeof(tmp), "%lld", (long long)v);
            return strdup(tmp);
        }
        case 3: { // INT96: 8-byte nanos-of-day + 4-byte Julian day (LE)
            if (avail < 12) return NULL;
            uint64_t nanos = 0;
            for (int i = 0; i < 8; i++) nanos |= (uint64_t)p[i] << (8 * i);
            uint32_t julian = (uint32_t)p[8] | ((uint32_t)p[9] << 8) | ((uint32_t)p[10] << 16) | ((uint32_t)p[11] << 24);
            *consumed = 12;
            __int128 total = (__int128)((int64_t)julian - 2440588) * (__int128)86400000000000ULL + (__int128)nanos;
            return _pq_fmt_i128(total);
        }
        case 4: { // FLOAT
            if (avail < 4) return NULL;
            uint32_t u = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
            float v;
            memcpy(&v, &u, 4);
            *consumed = 4;
            snprintf(tmp, sizeof(tmp), "%.9g", (double)v);
            return strdup(tmp);
        }
        case 5: { // DOUBLE
            if (avail < 8) return NULL;
            uint64_t u = 0;
            for (int i = 0; i < 8; i++) u |= (uint64_t)p[i] << (8 * i);
            double v;
            memcpy(&v, &u, 8);
            *consumed = 8;
            snprintf(tmp, sizeof(tmp), "%.17g", v);
            return strdup(tmp);
        }
        case 6: { // BYTE_ARRAY: u32 LE length + bytes
            if (avail < 4) return NULL;
            uint32_t n = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
            if ((uint64_t)n + 4 > (uint64_t)avail) return NULL;
            char* s = (char*)malloc((size_t)n + 1);
            if (!s) return NULL;
            memcpy(s, p + 4, n);
            s[n] = '\0';
            *consumed = 4 + (size_t)n;
            return s;
        }
        case 7: { // FIXED_LEN_BYTE_ARRAY
            if (type_length <= 0 || avail < (size_t)type_length) return NULL;
            char* s = (char*)malloc((size_t)type_length + 1);
            if (!s) return NULL;
            memcpy(s, p, (size_t)type_length);
            s[type_length] = '\0';
            *consumed = (size_t)type_length;
            return s;
        }
        default:
            return NULL;
    }
}

// ---- column chunk decoding ---------------------------------------------------------

static void _pq_free_str_array(char** arr, int64_t n) {
    if (!arr) return;
    for (int64_t i = 0; i < n; i++) free(arr[i]);
    free(arr);
}

typedef struct {
    int64_t page_type;
    int64_t uncomp_size;
    int64_t comp_size;
    int64_t num_values;   // data or dictionary page
    int64_t encoding;     // data or dictionary page
    int64_t def_encoding;
    int is_v2;
} PQPageHeader;

static int _pq_parse_page_header(const uint8_t* base, size_t len, size_t start, PQPageHeader* ph, size_t* hdr_len) {
    Trd tr;
    tr.base = base; tr.len = len; tr.pos = start; tr.err = 0;
    memset(ph, 0, sizeof(*ph));
    ph->page_type = -1;
    int32_t last = 0, fid = 0, ct = 0;
    int rc;
    while ((rc = _trd_next_field(&tr, &last, &fid, &ct)) == 1) {
        if (fid == 1) ph->page_type = _trd_read_i64(&tr, ct);
        else if (fid == 2) ph->uncomp_size = _trd_read_i64(&tr, ct);
        else if (fid == 3) ph->comp_size = _trd_read_i64(&tr, ct);
        else if (fid == 5 || fid == 7) { // data_page_header / dictionary_page_header
            int32_t l2 = 0, f2 = 0, c2 = 0;
            int r2;
            while ((r2 = _trd_next_field(&tr, &l2, &f2, &c2)) == 1) {
                if (f2 == 1) ph->num_values = _trd_read_i64(&tr, c2);
                else if (f2 == 2) ph->encoding = _trd_read_i64(&tr, c2);
                else if (fid == 5 && f2 == 3) ph->def_encoding = _trd_read_i64(&tr, c2);
                else _trd_skip_value(&tr, c2, 0);
                if (tr.err) break;
            }
            if (r2 < 0) tr.err = 1;
        } else if (fid == 8) { // data_page_header_v2
            ph->is_v2 = 1;
            _trd_skip_value(&tr, ct, 0);
        } else {
            _trd_skip_value(&tr, ct, 0);
        }
        if (tr.err) break;
    }
    if (tr.err || rc < 0 || ph->page_type < 0 || ph->uncomp_size < 0 || ph->comp_size < 0 ||
        ph->uncomp_size > PQ_MAX_PAGE_BYTES || ph->comp_size > PQ_MAX_PAGE_BYTES) return 0;
    *hdr_len = tr.pos - start;
    return 1;
}

static int _pq_decode_column(KxParquetReader* r, int64_t group, int64_t field_idx, char*** out_rows) {
    PQField* field = &r->fields[field_idx];
    PQChunk* chunk = &r->chunks[group * r->nfields + field_idx];
    int64_t nrows = r->group_rows[group];
    char** rows = (char**)calloc((size_t)(nrows > 0 ? nrows : 1), sizeof(char*));
    if (!rows) { _pq_err("parquet: out of memory"); return 0; }
    for (int64_t i = 0; i < nrows; i++) {
        rows[i] = strdup("");
        if (!rows[i]) { _pq_free_str_array(rows, i); _pq_err("parquet: out of memory"); return 0; }
    }
    if (chunk->codec != 0 && chunk->codec != 1) {
        _pq_err("parquet: unsupported codec %d for column %s (supported: UNCOMPRESSED, SNAPPY)",
                (int)chunk->codec, field->name);
        _pq_free_str_array(rows, nrows);
        return 0;
    }
    int64_t start = chunk->dict_offset >= 0 ? chunk->dict_offset : chunk->data_offset;
    if (start < 0 || chunk->data_offset < start || chunk->total_compressed <= 0 ||
        chunk->total_compressed > PQ_MAX_CHUNK_BYTES) {
        _pq_err("parquet: bad column chunk offsets for %s", field->name);
        _pq_free_str_array(rows, nrows);
        return 0;
    }
    uint8_t* comp = (uint8_t*)malloc((size_t)chunk->total_compressed);
    if (!comp) { _pq_err("parquet: out of memory"); _pq_free_str_array(rows, nrows); return 0; }
    if (fseek(r->f, (long)start, SEEK_SET) != 0 ||
        fread(comp, 1, (size_t)chunk->total_compressed, r->f) != (size_t)chunk->total_compressed) {
        _pq_err("parquet: cannot read column chunk %s", field->name);
        free(comp);
        _pq_free_str_array(rows, nrows);
        return 0;
    }
    int64_t max_def = field->repetition == 1 ? 1 : 0;
    char** dict = NULL;
    int64_t dict_n = 0;
    int64_t rows_done = 0;
    size_t cpos = 0;
    size_t clen = (size_t)chunk->total_compressed;
    int failed = 0;
    while (cpos < clen && !failed) {
        PQPageHeader ph;
        size_t hdr_len = 0;
        if (!_pq_parse_page_header(comp, clen, cpos, &ph, &hdr_len)) {
            _pq_err("parquet: malformed page header (column %s)", field->name);
            failed = 1;
            break;
        }
        if (ph.is_v2 || ph.page_type == 3) { // DATA_PAGE_V2 == 3
            _pq_err("parquet: DATA_PAGE_V2 not supported (column %s)", field->name);
            failed = 1;
            break;
        }
        if (hdr_len + (size_t)ph.comp_size > clen - cpos) {
            _pq_err("parquet: page extends past column chunk (column %s)", field->name);
            failed = 1;
            break;
        }
        const uint8_t* page = comp + cpos + hdr_len;
        size_t plen = (size_t)ph.comp_size;
        uint8_t* decomp = NULL;
        const uint8_t* pdata = page;
        if (chunk->codec == 1) {
            decomp = (uint8_t*)malloc(ph.uncomp_size > 0 ? (size_t)ph.uncomp_size : 1);
            if (!decomp || !_pq_snappy(page, plen, decomp, (size_t)ph.uncomp_size)) {
                _pq_err("parquet: snappy decompress failed (column %s)", field->name);
                free(decomp);
                failed = 1;
                break;
            }
            pdata = decomp;
            plen = (size_t)ph.uncomp_size;
        } else if ((int64_t)plen != ph.uncomp_size) {
            _pq_err("parquet: uncompressed page size mismatch (column %s)", field->name);
            failed = 1;
            break;
        }
        cpos += hdr_len + (size_t)ph.comp_size;

        if (ph.page_type == 2) { // DICTIONARY_PAGE
            _pq_free_str_array(dict, dict_n);
            dict = NULL; dict_n = 0;
            if (ph.num_values < 0 || ph.num_values > PQ_MAX_VALUES) { failed = 1; free(decomp); break; }
            dict = (char**)calloc((size_t)(ph.num_values > 0 ? ph.num_values : 1), sizeof(char*));
            if (!dict) { _pq_err("parquet: out of memory"); failed = 1; free(decomp); break; }
            size_t off = 0;
            if (field->ptype == 0) { // BOOLEAN dictionary: bit-packed LSB
                size_t need = (size_t)((ph.num_values + 7) / 8);
                if (need > plen) { failed = 1; free(decomp); break; }
                for (int64_t i = 0; i < ph.num_values; i++) {
                    int bit = (pdata[(size_t)(i >> 3)] >> (i & 7)) & 1;
                    dict[i] = strdup(bit ? "true" : "false");
                    if (!dict[i]) { failed = 1; break; }
                }
                off += need;
            } else {
                for (int64_t i = 0; i < ph.num_values; i++) {
                    size_t consumed = 0;
                    if (off >= plen) { failed = 1; break; }
                    dict[i] = _pq_plain_value(pdata + off, plen - off, field->ptype, field->type_length, &consumed);
                    if (!dict[i] || consumed == 0) { failed = 1; break; }
                    off += consumed;
                }
            }
            if (!failed) dict_n = ph.num_values;
            free(decomp);
            continue;
        }
        if (ph.page_type != 0) {
            _pq_err("parquet: unsupported page type %lld (column %s)", (long long)ph.page_type, field->name);
            free(decomp);
            failed = 1;
            break;
        }
        // DATA_PAGE v1
        if (ph.num_values < 0 || ph.num_values > PQ_MAX_VALUES) { free(decomp); failed = 1; break; }
        {
            size_t off = 0;
            uint64_t* defs = NULL;
            int is_dict = (ph.encoding == 2 || ph.encoding == 8);
            if (!is_dict && ph.encoding != 0) {
                _pq_err("parquet: unsupported encoding %lld (column %s)", (long long)ph.encoding, field->name);
                free(decomp);
                failed = 1;
                break;
            }
            int64_t defined_count = ph.num_values;
            if (max_def > 0) {
                if (ph.def_encoding != 3) { // RLE(3) only for V1 levels in this subset
                    _pq_err("parquet: unsupported definition-level encoding %lld (column %s)",
                            (long long)ph.def_encoding, field->name);
                    free(decomp);
                    failed = 1;
                    break;
                }
                if (plen - off < 4) { free(decomp); failed = 1; break; }
                uint32_t llen = (uint32_t)pdata[off] | ((uint32_t)pdata[off + 1] << 8) |
                                ((uint32_t)pdata[off + 2] << 16) | ((uint32_t)pdata[off + 3] << 24);
                off += 4;
                if ((size_t)llen > plen - off) { free(decomp); failed = 1; break; }
                defs = (uint64_t*)malloc((size_t)(ph.num_values > 0 ? ph.num_values : 1) * sizeof(uint64_t));
                size_t used = 0;
                if (!defs || !_pq_rle_decode(pdata + off, llen, 1, ph.num_values, defs, &used)) {
                    _pq_err("parquet: bad definition levels (column %s)", field->name);
                    free(defs); free(decomp);
                    failed = 1;
                    break;
                }
                off += llen;
                defined_count = 0;
                for (int64_t i = 0; i < ph.num_values; i++) {
                    if (defs[i] > 1) {
                        _pq_err("parquet: definition level out of range (column %s)", field->name);
                        failed = 1;
                        break;
                    }
                    if (defs[i] == 1) defined_count++;
                }
                if (failed) { free(defs); free(decomp); break; }
            }
            uint64_t* indices = NULL;
            if (is_dict) {
                if (!dict || off >= plen) {
                    _pq_err("parquet: dictionary indices without dictionary (column %s)", field->name);
                    free(defs); free(decomp);
                    failed = 1;
                    break;
                }
                int bitwidth = pdata[off++];
                if (bitwidth > 32) {
                    _pq_err("parquet: dictionary bit width out of range (column %s)", field->name);
                    free(defs); free(decomp);
                    failed = 1;
                    break;
                }
                indices = (uint64_t*)malloc((size_t)(defined_count > 0 ? defined_count : 1) * sizeof(uint64_t));
                size_t used = 0;
                if (!indices || !_pq_rle_decode(pdata + off, plen - off, bitwidth, defined_count, indices, &used)) {
                    _pq_err("parquet: bad dictionary indices (column %s)", field->name);
                    free(indices); free(defs); free(decomp);
                    failed = 1;
                    break;
                }
                off += used;
            }
            int64_t ordinal = 0; // index among defined values
            for (int64_t vi = 0; vi < ph.num_values && !failed; vi++) {
                int present = defs ? (defs[vi] == 1) : 1;
                if (rows_done >= nrows) {
                    _pq_err("parquet: more values than rows in group (column %s)", field->name);
                    failed = 1;
                    break;
                }
                if (!present) { rows_done++; continue; }
                char* val = NULL;
                if (is_dict) {
                    uint64_t di = indices[ordinal++];
                    if (di >= (uint64_t)dict_n) {
                        _pq_err("parquet: dictionary index out of range (column %s)", field->name);
                        failed = 1;
                        break;
                    }
                    val = strdup(dict[di]);
                } else if (field->ptype == 0) { // BOOLEAN plain: bit-packed over defined values
                    size_t byte_idx = off + (size_t)(ordinal >> 3);
                    if (byte_idx >= plen) {
                        _pq_err("parquet: truncated boolean data (column %s)", field->name);
                        failed = 1;
                        break;
                    }
                    int bit = (pdata[byte_idx] >> (ordinal & 7)) & 1;
                    ordinal++;
                    val = strdup(bit ? "true" : "false");
                } else {
                    size_t consumed = 0;
                    if (off >= plen) {
                        _pq_err("parquet: truncated plain data (column %s)", field->name);
                        failed = 1;
                        break;
                    }
                    val = _pq_plain_value(pdata + off, plen - off, field->ptype, field->type_length, &consumed);
                    if (!val || consumed == 0 || off + consumed > plen) {
                        _pq_err("parquet: malformed plain value (column %s)", field->name);
                        free(val);
                        failed = 1;
                        break;
                    }
                    off += consumed;
                    ordinal++;
                }
                if (!val) { _pq_err("parquet: out of memory"); failed = 1; break; }
                free(rows[rows_done]);
                rows[rows_done] = val;
                rows_done++;
            }
            free(defs);
            free(indices);
        }
        free(decomp);
    }
    _pq_free_str_array(dict, dict_n);
    free(comp);
    if (!failed && rows_done != nrows) {
        _pq_err("parquet: column %s produced %lld values for %lld rows",
                field->name, (long long)rows_done, (long long)nrows);
        failed = 1;
    }
    if (failed) {
        _pq_free_str_array(rows, nrows);
        return 0;
    }
    *out_rows = rows;
    return 1;
}

static int _pq_load_group(KxParquetReader* r, int64_t group) {
    _pq_free_group(r);
    int64_t nrows = r->group_rows[group];
    r->group_cols = (char***)calloc((size_t)(r->nfields > 0 ? r->nfields : 1), sizeof(char**));
    if (!r->group_cols) { _pq_err("parquet: out of memory"); return 0; }
    r->group_nrows = nrows;
    r->group_loaded = 1;
    for (int64_t f = 0; f < r->nfields; f++) {
        if (!_pq_decode_column(r, group, f, &r->group_cols[f])) {
            _pq_free_group(r);
            return 0;
        }
    }
    return 1;
}

KxParquetReader* kx_parquet_reader_open(const char* path) {
    if (!path || !*path) { _pq_err("parquet: empty path"); return NULL; }
    KxParquetReader* r = (KxParquetReader*)calloc(1, sizeof(KxParquetReader));
    if (!r) { _pq_err("parquet: out of memory"); return NULL; }
    r->header_pending = 1;
    r->f = fopen(path, "rb");
    if (!r->f) {
        _pq_err("parquet: cannot open %s", path);
        free(r);
        return NULL;
    }
    unsigned char magic[4];
    if (fread(magic, 1, 4, r->f) != 4 || memcmp(magic, "PAR1", 4) != 0) {
        _pq_err("parquet: bad magic in %s", path);
        _pq_reader_free(r);
        return NULL;
    }
    if (fseek(r->f, 0, SEEK_END) != 0) { _pq_reader_free(r); return NULL; }
    long fsz = ftell(r->f);
    if (fsz < 12) {
        _pq_err("parquet: file too small");
        _pq_reader_free(r);
        return NULL;
    }
    unsigned char tail[8];
    if (fseek(r->f, fsz - 8, SEEK_SET) != 0 || fread(tail, 1, 8, r->f) != 8 ||
        memcmp(tail + 4, "PAR1", 4) != 0) {
        _pq_err("parquet: bad footer magic in %s", path);
        _pq_reader_free(r);
        return NULL;
    }
    uint32_t flen = (uint32_t)tail[0] | ((uint32_t)tail[1] << 8) | ((uint32_t)tail[2] << 16) | ((uint32_t)tail[3] << 24);
    if (flen == 0 || (uint64_t)flen > (uint64_t)(fsz - 8) || (size_t)flen > PQ_MAX_FOOTER_BYTES) {
        _pq_err("parquet: bad footer length");
        _pq_reader_free(r);
        return NULL;
    }
    uint8_t* fbuf = (uint8_t*)malloc(flen);
    if (!fbuf) { _pq_err("parquet: out of memory"); _pq_reader_free(r); return NULL; }
    if (fseek(r->f, fsz - 8 - (long)flen, SEEK_SET) != 0 || fread(fbuf, 1, flen, r->f) != flen) {
        _pq_err("parquet: cannot read footer");
        free(fbuf);
        _pq_reader_free(r);
        return NULL;
    }
    int ok = _pq_parse_footer(r, fbuf, flen);
    free(fbuf);
    if (!ok) {
        if (kx_data_last_error()[0] == '\0')
            _pq_err("parquet: malformed metadata");
        else if (strstr(kx_data_last_error(), "parquet:") == NULL)
            _pq_err("parquet: malformed metadata (nested schemas, DATA_PAGE_V2 and other codecs/encodings unsupported)");
        _pq_reader_free(r);
        return NULL;
    }
    // Validate every chunk range against the file size up front.
    for (int64_t g = 0; g < r->ngroups; g++) {
        for (int64_t f = 0; f < r->nfields; f++) {
            PQChunk* c = &r->chunks[g * r->nfields + f];
            if (c->codec != 0 && c->codec != 1) {
                _pq_err("parquet: unsupported codec %d for column %s (supported: UNCOMPRESSED, SNAPPY)",
                        (int)c->codec, r->fields[f].name);
                _pq_reader_free(r);
                return NULL;
            }
            int64_t start = c->dict_offset >= 0 ? c->dict_offset : c->data_offset;
            if (start < 0 || c->data_offset < start || c->total_compressed <= 0 ||
                c->total_compressed > PQ_MAX_CHUNK_BYTES ||
                start > (int64_t)fsz - c->total_compressed) {
                _pq_err("parquet: column chunk range outside file (column %s)", r->fields[f].name);
                _pq_reader_free(r);
                return NULL;
            }
        }
    }
    return r;
}

void kx_parquet_reader_close(KxParquetReader* r) {
    (void)_pq_reader_free(r);
}

int64_t kx_parquet_reader_ncols(KxParquetReader* r) {
    return r ? r->nfields : -1;
}

int kx_parquet_reader_next(KxParquetReader* r, char*** cols_out, int64_t* ncols_out) {
    if (!r || !cols_out || !ncols_out) return -1;
    *cols_out = NULL;
    *ncols_out = 0;
    if (r->header_pending) {
        r->header_pending = 0;
        char** cols = (char**)calloc((size_t)(r->nfields > 0 ? r->nfields : 1), sizeof(char*));
        if (!cols) { _pq_err("parquet: out of memory"); return -1; }
        for (int64_t f = 0; f < r->nfields; f++) {
            cols[f] = strdup(r->fields[f].name ? r->fields[f].name : "");
            if (!cols[f]) {
                _pq_free_str_array(cols, f);
                _pq_err("parquet: out of memory");
                return -1;
            }
        }
        *cols_out = cols;
        *ncols_out = r->nfields;
        return 1;
    }
    for (;;) {
        if (r->cur_group >= r->ngroups) return 0;
        if (!r->group_loaded) {
            if (!_pq_load_group(r, r->cur_group)) return -1;
            r->cur_row = 0;
        }
        if (r->cur_row >= r->group_nrows) {
            _pq_free_group(r);
            r->cur_group++;
            r->cur_row = 0;
            continue;
        }
        char** cols = (char**)calloc((size_t)(r->nfields > 0 ? r->nfields : 1), sizeof(char*));
        if (!cols) { _pq_err("parquet: out of memory"); return -1; }
        int64_t badidx = -1;
        for (int64_t f = 0; f < r->nfields; f++) {
            const char* v = (r->group_cols[f] && r->group_cols[f][r->cur_row])
                                ? r->group_cols[f][r->cur_row] : "";
            cols[f] = strdup(v);
            if (!cols[f]) { badidx = f; break; }
        }
        if (badidx >= 0) {
            _pq_free_str_array(cols, badidx);
            _pq_err("parquet: out of memory");
            return -1;
        }
        r->cur_row++;
        *cols_out = cols;
        *ncols_out = r->nfields;
        return 1;
    }
}
