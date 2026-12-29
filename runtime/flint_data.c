// flint_data.c - Keryx data pipelines (Batch 8). See flint_data.h.
// Streaming-first: readers hold one record at a time (plus the bounded
// shuffle window); batch tensors stream row by row. Errors carry the
// record index; skip_bad counts and resyncs where the format allows.

#include "flint_data.h"
#include "flint_tensor.h"

// Incremental SHA-256 (runtime/flint_crypto.c, Batch 9 streaming hash).
extern void* flint_sha256_ctx_new(void);
extern void flint_sha256_ctx_update(void* ctx, const void* data, size_t len);
extern char* flint_sha256_ctx_hex(void* ctx);
extern void flint_sha256_ctx_free(void* ctx);
#include "flint_json.h"
#include "flint_parquet.h"

#include <math.h>
#include <stdarg.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char g_data_err[512] = "";
void kx_data_set_error(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_data_err, sizeof(g_data_err), fmt ? fmt : "", ap);
    va_end(ap);
}
static void _derr(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_data_err, sizeof(g_data_err), fmt ? fmt : "", ap);
    va_end(ap);
}
const char* kx_data_last_error(void) { return g_data_err; }

// ---- buffered char reader -------------------------------------------------------

typedef struct {
    FILE* f;
    unsigned char buf[8192];
    size_t pos, len;
    int pb;
    int has_pb;
    int eof;
} Bread;

static int _bread_getc(Bread* b) {
    if (b->has_pb) { b->has_pb = 0; return b->pb; }
    if (b->pos >= b->len) {
        if (b->eof) return -1;
        b->len = fread(b->buf, 1, sizeof(b->buf), b->f);
        b->pos = 0;
        if (b->len == 0) { b->eof = 1; return -1; }
    }
    return b->buf[b->pos++];
}
static void _bread_ungetc(Bread* b, int c) {
    b->pb = c;
    b->has_pb = 1;
}

#define KX_MAX_LINE_BYTES ((size_t)16 << 20) // per-record field/line cap (Batch 9 resource bound)

// growable string buffer
typedef struct { char* data; size_t len, cap; } StrBuf;
static int _sb_putc(StrBuf* s, char c) {
    if (s->len + 2 > s->cap) {
        if (s->cap > SIZE_MAX / 2) return 0;
        size_t nc = s->cap ? s->cap * 2 : 64;
        char* nb = (char*)realloc(s->data, nc);
        if (!nb) return 0;
        s->data = nb;
        s->cap = nc;
    }
    s->data[s->len++] = c;
    s->data[s->len] = '\0';
    return 1;
}
static int _sb_puts(StrBuf* s, const char* t) {
    while (*t) { if (!_sb_putc(s, *t++)) return 0; }
    return 1;
}
static void _sb_clear(StrBuf* s) {
    s->len = 0;
    if (s->data) s->data[0] = '\0';
}

// ---- record ----------------------------------------------------------------------

static KxRecord* _record_new(int64_t ncols) {
    if (ncols < 0) return NULL;
    KxRecord* r = (KxRecord*)calloc(1, sizeof(KxRecord));
    if (!r) return NULL;
    r->cols = (char**)calloc((size_t)(ncols > 0 ? ncols : 1), sizeof(char*));
    if (!r->cols) { free(r); return NULL; }
    r->ncols = ncols;
    for (int64_t i = 0; i < ncols; i++) {
        r->cols[i] = strdup("");
        if (!r->cols[i]) { kx_record_free(r); return NULL; }
    }
    return r;
}

// Deep copy with full cleanup on any allocation failure (returns NULL).
static KxRecord* _record_copy(const KxRecord* src) {
    if (!src) return NULL;
    KxRecord* r = _record_new(src->ncols);
    if (!r) return NULL;
    for (int64_t i = 0; i < src->ncols; i++) {
        free(r->cols[i]);
        r->cols[i] = strdup(src->cols[i] ? src->cols[i] : "");
        if (!r->cols[i]) { kx_record_free(r); return NULL; }
    }
    return r;
}

void kx_record_free(KxRecord* rec) {
    if (!rec) return;
    for (int64_t i = 0; i < rec->ncols; i++) free(rec->cols[i]);
    free(rec->cols);
    free(rec);
}

const char* kx_record_get(const KxRecord* rec, int64_t col) {
    if (!rec || col < 0 || col >= rec->ncols || !rec->cols[col]) return "";
    return rec->cols[col];
}

static int _parse_f64_strict(const char* s, double* out) {
    if (!s) return 0;
    while (*s == ' ' || *s == '\t') s++;
    if (!*s) return 0;
    char* end = NULL;
    errno = 0;
    double v = strtod(s, &end);
    if (end == s) return 0;
    if (errno == ERANGE && (v == HUGE_VAL || v == -HUGE_VAL)) return 0;
    while (*end == ' ' || *end == '\t' || *end == '\r') end++;
    if (*end != '\0') return 0;
    *out = v;
    return 1;
}

int kx_record_get_f64(const KxRecord* rec, int64_t col, double* out) {
    if (!rec || col < 0 || col >= rec->ncols) return 0;
    return _parse_f64_strict(rec->cols[col], out);
}
int kx_record_get_i64(const KxRecord* rec, int64_t col, int64_t* out) {
    if (!out) return 0;
    double d = 0.0;
    if (!kx_record_get_f64(rec, col, &d)) return 0;
    if (!isfinite(d)) return 0;
    // Range-check BEFORE the cast: casting an out-of-range double to
    // int64_t is undefined behavior.
    if (d < -9223372036854775807.0 || d >= 9223372036854775808.0) return 0;
    if (d != (double)(int64_t)d) return 0;
    *out = (int64_t)d;
    return 1;
}

// ---- reader object ----------------------------------------------------------------

enum { RD_CSV = 0, RD_JSONL = 1, RD_TEXT = 2, RD_PARQUET = 3, RD_SHUFFLE = 4, RD_PREFETCH = 5 };

struct KxReader {
    int kind;
    Bread br;
    int64_t flags;
    int64_t skip_bad;
    int64_t bad_skipped;
    int64_t ncols;
    int64_t rec_index;
    KxRecord* cur;
    KxRecord* header;
    // shuffle
    KxReader* base;
    KxRecord** window;
    int64_t win_n, win_cap;
    uint64_t rng;
    char delim;          // ',' for CSV, '\t' for TSV
    int shuffle_err;     // base reader failed mid-shuffle: sticky error
    // parquet: KxParquetReader* (runtime/flint_parquet.c)
    void* pq;
    // prefetch: worker thread is the sole reader of base; the queue
    // and flags below are guarded by pref_mu. pref_rc is sticky
    // (0 = EOF, -1 = error) once pref_done is set.
    pthread_t pref_thr;
    pthread_mutex_t pref_mu;
    pthread_cond_t pref_not_full, pref_not_empty;
    KxRecord** pref_queue;
    int64_t pref_cap, pref_head, pref_count;
    int pref_stop, pref_done, pref_rc, pref_started;
};

static uint64_t _rng_next(uint64_t* st) {
    uint64_t x = *st;
    if (x == 0) x = 0x9E3779B97F4A7C15ULL;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    *st = x;
    return x * 0x2545F4914F6CDD1DULL;
}

// ---- CSV ----------------------------------------------------------------------------

static void _csv_discard_line(KxReader* r) {
    int c;
    while ((c = _bread_getc(&r->br)) >= 0 && c != '\n') { }
}

static int _csv_next_record(KxReader* r, KxRecord** out) {
    // returns 1 record, 0 EOF, -2 malformed (unterminated quote)
    StrBuf* fields = NULL;
    int64_t nfields = 0, fcap = 0;
    StrBuf cur;
    memset(&cur, 0, sizeof(cur));
    int in_quotes = 0;
    int field_started = 0; // any char (incl quote) consumed for this field
    int any_input = 0;
    for (;;) {
restart: ;
        int c = _bread_getc(&r->br);
        if (c < 0) {
            if (in_quotes) {
                for (int64_t i = 0; i < nfields; i++) free(fields[i].data);
                free(fields);
                free(cur.data);
                return -2;
            }
            if (!any_input && nfields == 0 && cur.len == 0) {
                free(cur.data);
                free(fields);
                return 0;
            }
            break;
        }
        any_input = 1;
        if (in_quotes) {
            if (c == '"') {
                int c2 = _bread_getc(&r->br);
                if (c2 == '"') {
                    if (!_sb_putc(&cur, '"') || cur.len > KX_MAX_LINE_BYTES) { _csv_discard_line(r); goto oom; }
                } else {
                    if (c2 >= 0) _bread_ungetc(&r->br, c2);
                    in_quotes = 0;
                }
            } else {
                if (!_sb_putc(&cur, (char)c) || cur.len > KX_MAX_LINE_BYTES) { _csv_discard_line(r); goto oom; }
            }
            continue;
        }
        if (c == '"' && cur.len == 0 && !field_started) {
            in_quotes = 1;
            field_started = 1;
            continue;
        }
        if (c == r->delim) {
            if (nfields >= fcap) { int64_t ncap = fcap ? fcap * 2 : 8; if (ncap > (1 << 20)) goto oom; StrBuf* nb = (StrBuf*)realloc(fields, (size_t)ncap * sizeof(StrBuf)); if (!nb) goto oom; fields = nb; fcap = ncap; }
            fields[nfields++] = cur;
            memset(&cur, 0, sizeof(cur));
            field_started = 0;
            continue;
        }
        if (c == '\r') {
            int c2 = _bread_getc(&r->br);
            if (c2 != '\n' && c2 >= 0) _bread_ungetc(&r->br, c2);
            break;
        }
        if (c == '\n') break;
        if (!_sb_putc(&cur, (char)c) || cur.len > KX_MAX_LINE_BYTES) { _csv_discard_line(r); goto oom; }
        field_started = 1;
    }
    // skip truly empty lines (single empty field from a blank line):
    // a blank line yields one empty field with no input chars beyond newline.
    if (nfields == 0 && cur.len == 0 && !field_started) {
        free(cur.data);
        free(fields);
        fields = NULL; nfields = 0; fcap = 0;
        memset(&cur, 0, sizeof(cur));
        field_started = 0; in_quotes = 0; any_input = 0;
        goto restart;
    }
    if (nfields >= fcap) { int64_t ncap = fcap ? fcap * 2 + 1 : 8; if (ncap > (1 << 20)) goto oom; StrBuf* nb = (StrBuf*)realloc(fields, (size_t)ncap * sizeof(StrBuf)); if (!nb) goto oom; fields = nb; fcap = ncap; }
    fields[nfields++] = cur;
    {
        KxRecord* rec = _record_new(nfields);
        if (!rec) goto oom;
        for (int64_t i = 0; i < nfields; i++) {
            free(rec->cols[i]);
            rec->cols[i] = fields[i].data ? fields[i].data : strdup("");
        }
        free(fields);
        *out = rec;
        return 1;
    }
oom:
    for (int64_t i = 0; i < nfields; i++) free(fields[i].data);
    free(fields);
    free(cur.data);
    return -2;
}

// ---- JSONL / text -----------------------------------------------------------------------

static void _json_write(StrBuf* s, const JVal* v) {
    if (!v) { _sb_puts(s, "null"); return; }
    switch (v->type) {
        case J_NULL: _sb_puts(s, "null"); break;
        case J_BOOL: _sb_puts(s, v->num ? "true" : "false"); break;
        case J_NUM: {
            char tmp[40];
            if (v->num == (double)(int64_t)v->num && fabs(v->num) < 9.0e15)
                snprintf(tmp, sizeof(tmp), "%lld", (long long)(int64_t)v->num);
            else
                snprintf(tmp, sizeof(tmp), "%.17g", v->num);
            _sb_puts(s, tmp);
            break;
        }
        case J_STR: {
            _sb_putc(s, '"');
            for (const char* p = v->str; p && *p; p++) {
                if (*p == '"' || *p == '\\') { _sb_putc(s, '\\'); _sb_putc(s, *p); }
                else if ((unsigned char)*p < 0x20) {
                    char tmp[8];
                    snprintf(tmp, sizeof(tmp), "\\u%04x", (unsigned char)*p);
                    _sb_puts(s, tmp);
                } else _sb_putc(s, *p);
            }
            _sb_putc(s, '"');
            break;
        }
        case J_ARR: {
            _sb_putc(s, '[');
            for (int i = 0; i < v->n; i++) {
                if (i) _sb_putc(s, ',');
                _json_write(s, v->items[i]);
            }
            _sb_putc(s, ']');
            break;
        }
        case J_OBJ: {
            _sb_putc(s, '{');
            for (int i = 0; i < v->n; i++) {
                if (i) _sb_putc(s, ',');
                JVal ks;
                memset(&ks, 0, sizeof(ks));
                ks.type = J_STR;
                ks.str = v->keys[i];
                _json_write(s, &ks);
                _sb_putc(s, ':');
                _json_write(s, v->items[i]);
            }
            _sb_putc(s, '}');
            break;
        }
    }
}

static int _read_line(Bread* b, StrBuf* line) {
    _sb_clear(line);
    int any = 0;
    for (;;) {
        int c = _bread_getc(b);
        if (c < 0) return any ? 1 : 0;
        any = 1;
        if (c == '\n') break;
        if (!_sb_putc(line, (char)c)) return -1;
        if (line->len > KX_MAX_LINE_BYTES) {
            // Resource bound: discard the rest of the line so
            // skip_bad resynchronises at the next record.
            int d;
            while ((d = _bread_getc(b)) >= 0 && d != '\n') { }
            return -1;
        }
    }
    if (line->len > 0 && line->data[line->len - 1] == '\r') {
        line->len--;
        line->data[line->len] = '\0';
    }
    return 1;
}

static char* _jval_to_string(const JVal* v) {
    if (!v) return strdup("");
    if (v->type == J_STR) return strdup(v->str ? v->str : "");
    StrBuf s;
    memset(&s, 0, sizeof(s));
    _json_write(&s, v);
    if (!s.data) return strdup("");
    return s.data;
}

static int _jsonl_next_record(KxReader* r, KxRecord** out) {
    StrBuf line;
    memset(&line, 0, sizeof(line));
    int rc;
    do {
        rc = _read_line(&r->br, &line);
        if (rc <= 0) { free(line.data); return rc == 0 ? 0 : -2; }
    } while (line.len == 0);
    JVal* dom = flint_json_parse_dom(line.data, line.len);
    free(line.data);
    if (!dom) return -2;
    KxRecord* rec = NULL;
    if (dom->type == J_OBJ) {
        // The first object fixes the schema (its keys, in order): later
        // objects are aligned to it by key, missing keys become "" and
        // extra keys are dropped. Without this the record carried only
        // values, so order-only drift silently misaligned columns and
        // no consumer could learn the column names at all.
        if (!r->header) {
            KxRecord* h = _record_new(dom->n);
            if (!h) { json_free(dom); return -2; }
            for (int i = 0; i < dom->n; i++) {
                free(h->cols[i]);
                h->cols[i] = strdup(dom->keys && dom->keys[i] ? dom->keys[i] : "");
            }
            r->header = h;
        }
        rec = _record_new(r->header->ncols);
        if (rec) for (int64_t i = 0; i < r->header->ncols; i++) {
            const JVal* v = json_obj_get(dom, r->header->cols[i]);
            rec->cols[i] = _jval_to_string(v); // NULL (missing) -> ""
        }
    } else if (dom->type == J_ARR) {
        rec = _record_new(dom->n);
        if (rec) for (int i = 0; i < dom->n; i++) {
            free(rec->cols[i]);
            rec->cols[i] = _jval_to_string(dom->items[i]);
        }
    } else {
        if (!r->header) {
            KxRecord* h = _record_new(1);
            if (!h) { json_free(dom); return -2; }
            free(h->cols[0]); h->cols[0] = strdup("value");
            r->header = h;
        }
        rec = _record_new(1);
        if (rec) { free(rec->cols[0]); rec->cols[0] = _jval_to_string(dom); }
    }
    json_free(dom);
    if (!rec) return -2;
    *out = rec;
    return 1;
}

static int _text_next_record(KxReader* r, KxRecord** out) {
    StrBuf line;
    memset(&line, 0, sizeof(line));
    int rc = _read_line(&r->br, &line);
    if (rc <= 0) { free(line.data); return rc == 0 ? 0 : -2; }
    KxRecord* rec = _record_new(1);
    if (!rec) { free(line.data); return -2; }
    free(rec->cols[0]);
    rec->cols[0] = line.data ? line.data : strdup("");
    *out = rec;
    return 1;
}

// ---- generic next + shuffle ------------------------------------------------------------------

static int _parquet_next_record(KxReader* r, KxRecord** out) {
    KxParquetReader* pr = (KxParquetReader*)r->pq;
    if (!pr) return -2;
    char** cols = NULL;
    int64_t ncols = 0;
    int rc = kx_parquet_reader_next(pr, &cols, &ncols);
    if (rc <= 0) return rc == 0 ? 0 : -2;
    KxRecord* rec = _record_new(ncols);
    if (!rec) {
        for (int64_t i = 0; i < ncols; i++) free(cols[i]);
        free(cols);
        return -2;
    }
    for (int64_t i = 0; i < ncols; i++) {
        free(rec->cols[i]);
        rec->cols[i] = cols[i]; // ownership transfer
    }
    free(cols);
    *out = rec;
    return 1;
}

static int _next_raw(KxReader* r, KxRecord** out) {
    switch (r->kind) {
        case RD_CSV: return _csv_next_record(r, out);
        case RD_JSONL: return _jsonl_next_record(r, out);
        case RD_TEXT: return _text_next_record(r, out);
        case RD_PARQUET: return _parquet_next_record(r, out);
        default: return 0;
    }
}

int kx_reader_next(KxReader* r) {
    if (!r) return -1;
    if (r->kind == RD_PREFETCH) {
        pthread_mutex_lock(&r->pref_mu);
        while (r->pref_count == 0 && !r->pref_done && !r->pref_stop)
            pthread_cond_wait(&r->pref_not_empty, &r->pref_mu);
        if (r->pref_count > 0) {
            KxRecord* rec = r->pref_queue[r->pref_head];
            r->pref_head = (r->pref_head + 1) % r->pref_cap;
            r->pref_count--;
            pthread_cond_signal(&r->pref_not_full);
            pthread_mutex_unlock(&r->pref_mu);
            kx_record_free(r->cur);
            r->cur = rec;
            r->ncols = rec->ncols;
            r->rec_index++;
            return 1;
        }
        int prc = r->pref_rc;
        pthread_mutex_unlock(&r->pref_mu);
        return prc; // sticky EOF (0) or error (-1)
    }
    if (r->kind == RD_SHUFFLE) {
        if (r->shuffle_err && r->win_n == 0) return -1;
        if (r->win_n == 0) {
            while (r->win_n < r->win_cap) {
                KxRecord* rec = NULL;
                int rc = kx_reader_next(r->base);
                if (rc < 0) { r->shuffle_err = 1; return -1; }
                if (rc == 0) break;
                rec = _record_copy(r->base->cur);
                if (!rec) { r->shuffle_err = 1; _derr("%s", "shuffle: out of memory"); return -1; }
                r->window[r->win_n++] = rec;
            }
            if (r->win_n == 0) return 0;
        }
        size_t idx = (size_t)(_rng_next(&r->rng) % (uint64_t)r->win_n);
        KxRecord* chosen = r->window[idx];
        // refill the slot from base, or swap-remove at EOF
        KxRecord* replacement = NULL;
        if (!r->shuffle_err) {
            int rc = kx_reader_next(r->base);
            if (rc == 1) replacement = _record_copy(r->base->cur);
            else if (rc < 0) r->shuffle_err = 1;
            if (rc == 1 && !replacement) r->shuffle_err = 1; // copy OOM: drain window, then error
        }
        if (replacement) {
            r->window[idx] = replacement;
        } else {
            r->window[idx] = r->window[r->win_n - 1];
            r->win_n--;
        }
        kx_record_free(r->cur);
        r->cur = chosen;
        r->ncols = chosen->ncols;
        r->rec_index++;
        return 1;
    }
    for (;;) {
        KxRecord* rec = NULL;
        int rc = _next_raw(r, &rec);
        if (rc == 1) {
            kx_record_free(r->cur);
            r->cur = rec;
            r->ncols = rec->ncols;
            r->rec_index++;
            return 1;
        }
        if (rc == 0) return 0;
        // malformed: parquet decode failures are group-level (not
        // resyncable per record) and already carry a specific error -
        // surface them as-is instead of looping or overwriting.
        if (r->kind == RD_PARQUET) return -1;
        if (r->skip_bad) {
            r->bad_skipped++;
            if (r->br.eof && r->kind != RD_PARQUET) return 0;
            continue;
        }
        char tmp[64];
        snprintf(tmp, sizeof(tmp), "%lld", (long long)r->rec_index);
        _derr("data record %s: malformed input", tmp);
        return -1;
    }
}

const KxRecord* kx_reader_record(KxReader* r) { return r ? r->cur : NULL; }
const KxRecord* kx_reader_header(KxReader* r) { return r ? r->header : NULL; }
int64_t kx_reader_cols(KxReader* r) { return r ? r->ncols : -1; }
int64_t kx_reader_bad_skipped(KxReader* r) { return r ? r->bad_skipped : 0; }

// ---- parquet: native subset reader (runtime/flint_parquet.c) ----------------------
// Flat schemas, DATA_PAGE_V1, PLAIN/(RLE_)PLAIN_DICTIONARY encodings,
// UNCOMPRESSED and SNAPPY codecs; one row group resident at a time.
// Unsupported features are clear errors at open/read time.

int kx_parquet_open(KxReader* r, const char* path) {
    if (!r || !path || !*path) { _derr("parquet: bad args"); return 0; }
    if (r->kind != RD_PARQUET) { _derr("parquet: bad reader"); return 0; }
    KxParquetReader* pr = kx_parquet_reader_open(path);
    if (!pr) return 0; // specific reason already in kx_data_last_error()
    r->pq = pr;
    // The first parquet record is the column-name header row.
    r->flags |= KX_READER_HEADER;
    return 1;
}

void kx_parquet_close(KxReader* r) {
    if (!r) return;
    if (r->pq) { kx_parquet_reader_close((KxParquetReader*)r->pq); r->pq = NULL; }
}


// ---- open/close --------------------------------------------------------------------------------

static KxReader* _reader_alloc(int kind) {
    KxReader* r = (KxReader*)calloc(1, sizeof(KxReader));
    if (!r) return NULL;
    r->kind = kind;
    r->ncols = -1;
    return r;
}

static int _ext_is(const char* path, const char* ext) {
    size_t lp = strlen(path), le = strlen(ext);
    return lp > le && strcmp(path + lp - le, ext) == 0;
}

KxReader* kx_reader_open(const char* path, const char* format, int64_t flags, int64_t skip_bad) {
    if (!path || !*path) { _derr("%s", "empty path"); return NULL; }
    int kind = -1;
    const char* fmt = format;
    if (fmt && *fmt) {
        if (strcmp(fmt, "csv") == 0 || strcmp(fmt, "tsv") == 0) kind = RD_CSV;
        else if (strcmp(fmt, "jsonl") == 0 || strcmp(fmt, "ndjson") == 0) kind = RD_JSONL;
        else if (strcmp(fmt, "text") == 0 || strcmp(fmt, "txt") == 0) kind = RD_TEXT;
        else if (strcmp(fmt, "parquet") == 0) kind = RD_PARQUET;
        else { _derr("unknown reader format: %s", fmt); return NULL; }
    } else {
        if (_ext_is(path, ".csv") || _ext_is(path, ".tsv")) kind = RD_CSV;
        else if (_ext_is(path, ".jsonl") || _ext_is(path, ".ndjson")) kind = RD_JSONL;
        else if (_ext_is(path, ".parquet") || _ext_is(path, ".pq")) kind = RD_PARQUET;
        else kind = RD_TEXT;
    }
    KxReader* r = _reader_alloc(kind);
    if (!r) { _derr("%s", "out of memory"); return NULL; }
    r->flags = flags;
    r->skip_bad = skip_bad > 0 ? 1 : 0;
    r->delim = (kind == RD_CSV && (_ext_is(path, ".tsv") || (fmt && strcmp(fmt, "tsv") == 0))) ? '\t' : ',';
    if (kind == RD_PARQUET) {
        extern int kx_parquet_open(KxReader* r, const char* path);
        if (!kx_parquet_open(r, path)) {
            kx_reader_close(r);
            return NULL;
        }
    } else {
        r->br.f = fopen(path, "rb");
        if (!r->br.f) {
            _derr("cannot open data file: %s", path);
            free(r);
            return NULL;
        }
    }
    if (r->flags & KX_READER_HEADER) {
        int rc = kx_reader_next(r);
        if (rc < 0) {
            _derr("%s", "data header row malformed");
            kx_reader_close(r);
            return NULL;
        }
        if (rc == 1) {
            if (!r->header) { // JSONL sets its own schema header on first read
                KxRecord* h = _record_copy(r->cur);
                if (!h) { _derr("%s", "out of memory"); kx_reader_close(r); return NULL; }
                r->header = h;
            }
            kx_record_free(r->cur);
            r->cur = NULL;
        }
    }
    return r;
}

void kx_reader_close(KxReader* r) {
    if (!r) return;
    if (r->kind == RD_PREFETCH) {
        pthread_mutex_lock(&r->pref_mu);
        r->pref_stop = 1;
        pthread_cond_broadcast(&r->pref_not_full);
        pthread_cond_broadcast(&r->pref_not_empty);
        pthread_mutex_unlock(&r->pref_mu);
        if (r->pref_started) pthread_join(r->pref_thr, NULL);
        for (int64_t i = 0; i < r->pref_count; i++)
            kx_record_free(r->pref_queue[(r->pref_head + i) % r->pref_cap]);
        free(r->pref_queue);
        pthread_mutex_destroy(&r->pref_mu);
        pthread_cond_destroy(&r->pref_not_full);
        pthread_cond_destroy(&r->pref_not_empty);
        if (r->base) kx_reader_close(r->base);
    } else if (r->kind == RD_SHUFFLE) {
        for (int64_t i = 0; i < r->win_n; i++) kx_record_free(r->window[i]);
        free(r->window);
        if (r->base) kx_reader_close(r->base);
    } else if (r->kind == RD_PARQUET) {
        extern void kx_parquet_close(KxReader* r);
        kx_parquet_close(r);
    } else if (r->br.f) {
        fclose(r->br.f);
    }
    kx_record_free(r->cur);
    kx_record_free(r->header);
    free(r);
}

KxReader* kx_reader_shuffle(KxReader* base, int64_t window, uint64_t seed) {
    if (!base || window < 1 || window > (1 << 20)) { _derr("%s", "shuffle: window must be in [1, 2^20]"); return NULL; }
    KxReader* r = _reader_alloc(RD_SHUFFLE);
    if (!r) return NULL;
    r->base = base;
    r->win_cap = window;
    r->window = (KxRecord**)calloc((size_t)window, sizeof(KxRecord*));
    if (!r->window) { free(r); return NULL; }
    r->rng = seed ? seed : 0x9E3779B97F4A7C15ULL;
    // prefill window eagerly at wrap time? No: fill lazily on first next()
    // (records buffered only bounded by window either way).
    return r;
}

// ---- Flint wrappers -------------------------------------------------------------------------------

KxReader* kx_open_csv(const char* path, int64_t skip_bad) {
    return kx_reader_open(path, "csv", KX_READER_HEADER, skip_bad);
}
KxReader* kx_open_jsonl(const char* path, int64_t skip_bad) {
    return kx_reader_open(path, "jsonl", 0, skip_bad);
}
KxReader* kx_open_text(const char* path) {
    return kx_reader_open(path, "text", 0, 0);
}
KxReader* kx_open_parquet(const char* path, int64_t skip_bad) {
    return kx_reader_open(path, "parquet", 0, skip_bad);
}
void kx_close_reader(KxReader* r) { kx_reader_close(r); }
int64_t kx_read_next(KxReader* r) { return kx_reader_next(r); }
double kx_record_f64(KxReader* r, int64_t col) {
    double v = 0.0;
    if (!r || !r->cur) return NAN;
    if (!kx_record_get_f64(r->cur, col, &v)) return NAN;
    return v;
}
int64_t kx_record_i64(KxReader* r, int64_t col) {
    int64_t v = 0;
    if (!r || !r->cur) return 0;
    if (!kx_record_get_i64(r->cur, col, &v)) return 0;
    return v;
}
const char* kx_record_str(KxReader* r, int64_t col) {
    if (!r || !r->cur) return "";
    return kx_record_get(r->cur, col);
}
int64_t kx_reader_ncols(KxReader* r) { return kx_reader_cols(r); }
// Header accessors for Flint consumers (DataFrame bridge): borrowed
// strings, "" when there is no header or the column is out of range.
int64_t kx_reader_header_ncols(KxReader* r) {
    return (r && r->header) ? r->header->ncols : 0;
}
const char* kx_reader_header_str(KxReader* r, int64_t col) {
    if (!r || !r->header || col < 0 || col >= r->header->ncols) return "";
    return r->header->cols[col] ? r->header->cols[col] : "";
}
int64_t kx_reader_bad(KxReader* r) { return kx_reader_bad_skipped(r); }
KxReader* kx_reader_shuffle_wrap(KxReader* r, int64_t window, int64_t seed) {
    return kx_reader_shuffle(r, window, (uint64_t)seed);
}
// ---- prefetch worker -----------------------------------------------------------
// Sole reader of the base reader after wrapping. Blocks only on the
// bounded queue (signalled on close) or on base file IO.

static void* _prefetch_worker(void* arg) {
    KxReader* r = (KxReader*)arg;
    for (;;) {
        pthread_mutex_lock(&r->pref_mu);
        while (r->pref_count >= r->pref_cap && !r->pref_stop)
            pthread_cond_wait(&r->pref_not_full, &r->pref_mu);
        if (r->pref_stop) {
            pthread_mutex_unlock(&r->pref_mu);
            break;
        }
        pthread_mutex_unlock(&r->pref_mu);
        int rc = kx_reader_next(r->base);
        if (rc != 1) {
            pthread_mutex_lock(&r->pref_mu);
            r->pref_rc = rc;
            r->pref_done = 1;
            pthread_cond_broadcast(&r->pref_not_empty);
            pthread_mutex_unlock(&r->pref_mu);
            break;
        }
        KxRecord* copy = _record_copy(r->base->cur);
        pthread_mutex_lock(&r->pref_mu);
        if (r->pref_stop) {
            pthread_mutex_unlock(&r->pref_mu);
            kx_record_free(copy);
            break;
        }
        if (!copy) {
            r->pref_rc = -1;
            r->pref_done = 1;
            pthread_cond_broadcast(&r->pref_not_empty);
            pthread_mutex_unlock(&r->pref_mu);
            break;
        }
        r->pref_queue[(r->pref_head + r->pref_count) % r->pref_cap] = copy;
        r->pref_count++;
        pthread_cond_signal(&r->pref_not_empty);
        pthread_mutex_unlock(&r->pref_mu);
    }
    return NULL;
}

KxReader* kx_reader_prefetch(KxReader* base, int64_t capacity) {
    if (!base || capacity < 1 || capacity > 4096) {
        _derr("%s", "prefetch: capacity must be in [1, 4096]");
        return NULL;
    }
    KxReader* r = _reader_alloc(RD_PREFETCH);
    if (!r) return NULL;
    r->base = base;
    r->pref_cap = capacity;
    r->pref_queue = (KxRecord**)calloc((size_t)capacity, sizeof(KxRecord*));
    if (!r->pref_queue) { free(r); return NULL; } // base not consumed
    if (pthread_mutex_init(&r->pref_mu, NULL) != 0) {
        free(r->pref_queue); free(r);
        _derr("%s", "prefetch: mutex init failed");
        return NULL;
    }
    if (pthread_cond_init(&r->pref_not_full, NULL) != 0 ||
        pthread_cond_init(&r->pref_not_empty, NULL) != 0) {
        pthread_mutex_destroy(&r->pref_mu);
        free(r->pref_queue); free(r);
        _derr("%s", "prefetch: condvar init failed");
        return NULL;
    }
    if (pthread_create(&r->pref_thr, NULL, _prefetch_worker, r) != 0) {
        pthread_mutex_destroy(&r->pref_mu);
        pthread_cond_destroy(&r->pref_not_full);
        pthread_cond_destroy(&r->pref_not_empty);
        free(r->pref_queue); free(r);
        _derr("%s", "prefetch: cannot start worker thread");
        return NULL;
    }
    r->pref_started = 1;
    return r;
}

KxReader* kx_reader_prefetch_wrap(KxReader* r, int64_t capacity) {
    return kx_reader_prefetch(r, capacity);
}

void* kx_read_batch(KxReader* r, int64_t cols, int64_t max_rows) {
    if (!r || cols <= 0 || max_rows <= 0) return NULL;
    int64_t total = 0;
    if (__builtin_mul_overflow(max_rows, cols, &total) || total > ((int64_t)1 << 28)) {
        _derr("read_batch: %lld x %lld exceeds the 2^28 element cap", (long long)max_rows, (long long)cols);
        return NULL;
    }
    FlintTensor* out = (FlintTensor*)flt_create_f32_2d(max_rows, cols);
    if (!out) return NULL;
    int64_t rows = 0;
    while (rows < max_rows) {
        int rc = kx_reader_next(r);
        if (rc < 0) { flt_destroy(out); return NULL; }
        if (rc == 0) break;
        for (int64_t c = 0; c < cols; c++) {
            double v = NAN;
            if (r->cur && c < r->cur->ncols) {
                double parsed = 0.0;
                if (_parse_f64_strict(r->cur->cols[c], &parsed)) v = parsed;
            }
            out->data32[rows * cols + c] = (float)v;
        }
        rows++;
    }
    out->shape[0] = rows;
    out->size = rows * cols;
    return out;
}

// ---- tensor helpers ------------------------------------------------------------------------------

static double _tget(FlintTensor* t, int64_t i) {
    if (!t || i < 0) return 0.0;
    if (t->dtype == FLT_F32) return t->data32 ? (double)t->data32[i] : 0.0;
    return t->data ? t->data[i] : 0.0;
}

void* kx_pad_ids(void* ids_, int64_t len, int64_t pad_id) {
    FlintTensor* ids = (FlintTensor*)ids_;
    if (!ids || len < 0 || len > ((int64_t)1 << 28)) return NULL;
    FlintTensor* out = (FlintTensor*)flt_create_1d(len > 0 ? len : 1);
    if (!out) return NULL;
    out->size = len;
    for (int64_t i = 0; i < len; i++)
        out->data[i] = i < ids->size ? _tget(ids, i) : (double)pad_id;
    return out;
}

void* kx_attention_mask(void* ids_, int64_t len) {
    FlintTensor* ids = (FlintTensor*)ids_;
    if (!ids || len < 0 || len > ((int64_t)1 << 28)) return NULL;
    FlintTensor* out = (FlintTensor*)flt_create_f32_1d(len > 0 ? len : 1);
    if (!out) return NULL;
    out->size = len;
    for (int64_t i = 0; i < len; i++)
        out->data32[i] = i < ids->size ? 1.0f : 0.0f;
    return out;
}

void* kx_tensor_rows(void* t_, int64_t start, int64_t end) {
    FlintTensor* t = (FlintTensor*)t_;
    if (!t || !t->shape || t->ndim != 2) return NULL;
    int64_t rows = t->shape[0], cols = t->shape[1];
    if (rows < 0 || cols < 0) return NULL;
    if (t->dtype == FLT_F32 && !t->data32) return NULL;
    if (t->dtype == FLT_F64 && !t->data) return NULL;
    int64_t total = 0;
    if (__builtin_mul_overflow(rows, cols, &total) || t->size < total) return NULL;
    if (start < 0) start = 0;
    if (end > rows) end = rows;
    if (end < start) end = start;
    int64_t shape[2] = {end - start, cols};
    FlintTensor* out = (FlintTensor*)flt_empty(2, shape, t->dtype == FLT_F32);
    if (!out) return NULL;
    int64_t n = (end - start) * cols; // <= total, which was checked above
    if (n > 0) {
        if (out->dtype == FLT_F32)
            memcpy(out->data32, t->data32 + (size_t)(start * cols), (size_t)n * sizeof(float));
        else
            memcpy(out->data, t->data + (size_t)(start * cols), (size_t)n * sizeof(double));
    }
    return out;
}


// ---- streaming SHA-256 file verification (Batch 9, hash-pinned inputs) --------
// Hashes in fixed 64 KiB chunks (never holds the file). The hex
// string is malloc'd (release with free()) or via kx_str_free.

char* kx_sha256_file_hex(const char* path) {
    if (!path || !*path) { _derr("%s", "sha256_file: empty path"); return NULL; }
    FILE* f = fopen(path, "rb");
    if (!f) {
        _derr("sha256_file: cannot open %s", path);
        return NULL;
    }
    void* ctx = flint_sha256_ctx_new();
    if (!ctx) {
        _derr("%s", "sha256_file: out of memory");
        fclose(f);
        return NULL;
    }
    unsigned char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
        flint_sha256_ctx_update(ctx, buf, n);
    if (ferror(f)) {
        _derr("sha256_file: read error on %s", path);
        flint_sha256_ctx_free(ctx);
        fclose(f);
        return NULL;
    }
    fclose(f);
    char* hex = flint_sha256_ctx_hex(ctx); // frees ctx
    if (!hex) _derr("%s", "sha256_file: out of memory");
    return hex;
}

int64_t kx_verify_sha256_file(const char* path, const char* expected_hex) {
    if (!path || !*path || !expected_hex) {
        _derr("%s", "verify_sha256: bad args");
        return 0;
    }
    // Validate pin format first: exactly 64 lowercase/uppercase hex.
    size_t elen = strlen(expected_hex);
    if (elen != 64) {
        _derr("%s", "verify_sha256: expected hash must be 64 hex chars");
        return 0;
    }
    for (size_t i = 0; i < 64; i++) {
        char c = expected_hex[i];
        int ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!ok) {
            _derr("%s", "verify_sha256: expected hash is not hex");
            return 0;
        }
    }
    char* actual = kx_sha256_file_hex(path);
    if (!actual) return 0;
    // Constant-time compare against the lowercased pin.
    unsigned int diff = 0;
    for (size_t i = 0; i < 64; i++) {
        char e = expected_hex[i];
        if (e >= 'A' && e <= 'F') e = (char)(e - 'A' + 'a');
        diff |= (unsigned int)((unsigned char)actual[i] ^ (unsigned char)e);
    }
    int match = (diff == 0);
    free(actual);
    if (!match) _derr("verify_sha256: hash mismatch for %s", path);
    return match ? 1 : 0;
}

