// flint_infer.c - Keryx inference engine (Batch 7). See flint_infer.h.
// Memory discipline: every allocation is checked, every loader failure
// frees what it built, KV blocks come from a budgeted pool, and the hot
// forward path works in preallocated workspace buffers (no per-token
// allocation except sampling scratch growth). Weights stay packed for
// quantized sources; f32 weights are copied once at load (source mmap
// is closed right after) so models outlive their files.

#include "flint_infer.h"
#include "flint_tensor.h"
#include "flint_metal.h"
#include "flint_formats.h"
#include "flint_json.h"
#include "flint_nn.h"

#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <ctype.h>
#include <sys/stat.h>

#if defined(__APPLE__)
#define KX_WEAK __attribute__((weak_import))
#else
#define KX_WEAK __attribute__((weak))
#endif
extern int kx_metal_available(void) KX_WEAK;
extern int kx_metal_matmul_f32(uint32_t M, uint32_t K, uint32_t N, const float* A, const float* B, float* C, int transB) KX_WEAK;
extern int kx_metal_matmul_bias_act_f32(uint32_t M, uint32_t K, uint32_t N, const float* A, const float* B, const float* bias, float* C, int transB, int act) KX_WEAK;
extern int kx_metal_matmul_f16(uint32_t M, uint32_t K, uint32_t N, const uint16_t* A, const uint16_t* B, float* C, int transB) KX_WEAK;
extern int kx_metal_matmul_w8_f32(uint32_t M, uint32_t K, uint32_t N, const float* A, const int8_t* W, const float* scale, const float* bias, float* C, int act) KX_WEAK;
extern int kx_metal_matmul_w4_f32(uint32_t M, uint32_t K, uint32_t N, const float* A, const uint8_t* W, const float* scale, const float* bias, float* C, int act) KX_WEAK;
extern int kx_metal_matmul_ggufq_f32(uint32_t M, uint32_t K, uint32_t N, const float* A, const uint8_t* W, const float* bias, float* C, int act, int kind) KX_WEAK;
extern int kx_metal_gemv_f32(uint32_t rows, uint32_t K, const float* W, const float* x, const float* bias, float* y, int act) KX_WEAK;
extern int kx_metal_softmax_rows_f32(uint32_t M, uint32_t N, const float* x, float* out, float scale) KX_WEAK;
extern int kx_metal_act_f32(uint32_t n, const float* a, float* o, int act) KX_WEAK;
extern int kx_metal_rmsnorm_f32(uint32_t M, uint32_t N, const float* x, const float* gain, float eps, float* out) KX_WEAK;
extern int kx_metal_embedding_f32(uint32_t num, uint32_t dim, uint32_t tableRows, const float* table, const int32_t* idx, float* out) KX_WEAK;

static char g_err[512] = "";
static void _set_err(const char* msg) {
    snprintf(g_err, sizeof(g_err), "%s", msg ? msg : "inference error");
}
static void _set_errf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_err, sizeof(g_err), fmt, ap);
    va_end(ap);
}
const char* kx_last_error(void) { return g_err; }

static int64_t _now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static int _checked_mul64(uint64_t a, uint64_t b, uint64_t maxv, uint64_t* out) {
    __uint128_t r = (__uint128_t)a * b;
    if (r > maxv) return 0;
    *out = (uint64_t)r;
    return 1;
}

static uint64_t _rng_next(uint64_t* st) {
    uint64_t x = *st;
    if (x == 0) x = 0x9E3779B97F4A7C15ULL;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *st = x;
    return x * 0x2545F4914F6CDD1DULL;
}
static double _rng_uniform(uint64_t* st) {
    return (double)(_rng_next(st) >> 11) * (1.0 / 9007199254740992.0);
}

// ---- string->int64 hash map (open addressing, owned keys) --------------------------

typedef struct {
    char** keys;
    int64_t* vals;
    uint8_t* used;
    int cap;
    int n;
} StrMap;

static uint64_t _sm_hash(const char* s, size_t n) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) { h ^= (uint8_t)s[i]; h *= 1099511628211ULL; }
    return h;
}
static int _sm_init(StrMap* m, int cap_pow2) {
    m->cap = cap_pow2;
    m->n = 0;
    m->keys = (char**)calloc((size_t)cap_pow2, sizeof(char*));
    m->vals = (int64_t*)calloc((size_t)cap_pow2, sizeof(int64_t));
    m->used = (uint8_t*)calloc((size_t)cap_pow2, 1);
    return m->keys && m->vals && m->used;
}
static void _sm_free(StrMap* m) {
    if (!m) return;
    for (int i = 0; i < m->cap; i++) free(m->keys[i]);
    free(m->keys); free(m->vals); free(m->used);
    memset(m, 0, sizeof(*m));
}
static void _sm_put(StrMap* m, const char* key, size_t klen, int64_t val) {
    if (m->n * 2 > m->cap) return; // load factor guard: callers size generously
    uint64_t h = _sm_hash(key, klen);
    int slot = (int)(h & (uint64_t)(m->cap - 1));
    while (m->used[slot]) {
        if (strlen(m->keys[slot]) == klen && memcmp(m->keys[slot], key, klen) == 0) {
            m->vals[slot] = val;
            return;
        }
        slot = (slot + 1) & (m->cap - 1);
    }
    char* kc = (char*)malloc(klen + 1);
    if (!kc) return;
    memcpy(kc, key, klen);
    kc[klen] = '\0';
    m->keys[slot] = kc;
    m->vals[slot] = val;
    m->used[slot] = 1;
    m->n++;
}
static int _sm_get(StrMap* m, const char* key, size_t klen, int64_t* out) {
    if (!m->cap) return 0;
    uint64_t h = _sm_hash(key, klen);
    int slot = (int)(h & (uint64_t)(m->cap - 1));
    while (m->used[slot]) {
        if (strlen(m->keys[slot]) == klen && memcmp(m->keys[slot], key, klen) == 0) {
            *out = m->vals[slot];
            return 1;
        }
        slot = (slot + 1) & (m->cap - 1);
    }
    return 0;
}

// ---- tokenizer ---------------------------------------------------------------------------

typedef struct {
    char* text;
    int64_t id;
    int special;
} AddedTok;

typedef struct Tokenizer {
    int mode; // 0 byte fallback, 1 BPE, 2 WordPiece, 3 Unigram/SentencePiece
    float* scores;      // mode 3: per-id unigram scores (owned) or NULL
    int sp_style;       // mode 3: apply the sentencepiece space transform
    int64_t max_piece_cp; // longest vocab piece in codepoints (DP window)
    // BPE structures
    StrMap vocab;      // token string -> id
    StrMap merges;     // "A\0B" (len incl nul) -> rank
    char** id2tok;     // index = id (NULL holes allowed)
    int64_t n_vocab;   // max id + 1
    AddedTok* added;
    int n_added;
    int64_t bos_id, eos_id, unk_id;
    // byte <-> GPT2-unicode tables
    unsigned byte2cp[256];
    int cp2byte[1 << 16]; // -1 default; only BMP cps the byte map uses (< 0x300)
    int cp_map_built;
} Tokenizer;

static void _tok_build_byte_map(Tokenizer* tk) {
    if (tk->cp_map_built) return;
    tk->cp_map_built = 1;
    for (int i = 0; i < (1 << 16); i++) tk->cp2byte[i] = -1;
    int bs[256];
    int nb = 0;
    for (int i = 33; i <= 126; i++) bs[nb++] = i;
    for (int i = 161; i <= 172; i++) bs[nb++] = i;
    for (int i = 174; i <= 255; i++) bs[nb++] = i;
    int in_bs[256] = {0};
    for (int i = 0; i < nb; i++) in_bs[bs[i]] = 1;
    int n = 0;
    for (int b = 0; b < 256; b++) {
        unsigned cp;
        if (in_bs[b]) cp = (unsigned)b;
        else cp = 256u + (unsigned)(n++);
        tk->byte2cp[b] = cp;
        tk->cp2byte[cp] = b;
    }
}

static void _tok_compute_max_piece(Tokenizer* tk);

static Tokenizer* _tok_new(int mode) {
    Tokenizer* tk = (Tokenizer*)calloc(1, sizeof(Tokenizer));
    if (!tk) return NULL;
    tk->mode = mode;
    tk->bos_id = tk->eos_id = tk->unk_id = -1;
    _tok_build_byte_map(tk);
    return tk;
}

static void _tok_free(Tokenizer* tk) {
    if (!tk) return;
    _sm_free(&tk->vocab);
    _sm_free(&tk->merges);
    for (int64_t i = 0; i < tk->n_vocab; i++) free(tk->id2tok[i]);
    free(tk->id2tok);
    for (int i = 0; i < tk->n_added; i++) free(tk->added[i].text);
    free(tk->added);
    free(tk->scores);
    free(tk);
}

static int _sm_sized(StrMap* m, int64_t expect) {
    int cap = 1024;
    while (cap < expect * 4 + 1024) cap *= 2;
    return _sm_init(m, cap);
}

// Load tokenizer.json (HF tokenizers format, byte-level BPE). Returns NULL
// on any structural problem (caller may fall back to byte mode only when
// explicitly requested by the loader, never silently for a model that
// shipped a tokenizer).
static Tokenizer* _tok_load_json(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    if (fsz <= 0 || fsz > (1 << 28)) { fclose(f); return NULL; }
    fseek(f, 0, SEEK_SET);
    char* text = (char*)malloc((size_t)fsz);
    if (!text) { fclose(f); return NULL; }
    if (fread(text, 1, (size_t)fsz, f) != (size_t)fsz) { free(text); fclose(f); return NULL; }
    fclose(f);
    JVal* dom = flint_json_parse_dom(text, (size_t)fsz);
    free(text);
    if (!dom) return NULL;
    const JVal* model = json_obj_get(dom, "model");
    const JVal* vocab = model ? json_obj_get(model, "vocab") : NULL;
    const JVal* merges = model ? json_obj_get(model, "merges") : NULL;
    if (vocab && vocab->type == J_ARR) {
        // HF Unigram: vocab is [[token, score], ...] in id order.
        Tokenizer* tk = _tok_new(3);
        if (!tk) { json_free(dom); return NULL; }
        tk->sp_style = 0;
        tk->n_vocab = vocab->n;
        tk->id2tok = (char**)calloc((size_t)(vocab->n > 0 ? vocab->n : 1), sizeof(char*));
        tk->scores = (float*)malloc((size_t)(vocab->n > 0 ? vocab->n : 1) * sizeof(float));
        if (!tk->id2tok || !tk->scores || !_sm_sized(&tk->vocab, vocab->n)) {
            _tok_free(tk);
            json_free(dom);
            return NULL;
        }
        for (int i = 0; i < vocab->n; i++) {
            const JVal* e = vocab->items[i];
            const char* tok = (e && e->type == J_ARR && e->n >= 1) ? json_as_str(e->items[0], "") : "";
            double sc = (e && e->type == J_ARR && e->n >= 2) ? json_as_num(e->items[1], -20.0) : -20.0;
            tk->id2tok[i] = strdup(tok);
            tk->scores[i] = (float)sc;
            int64_t existing = -1;
            if (!_sm_get(&tk->vocab, tok, strlen(tok), &existing))
                _sm_put(&tk->vocab, tok, strlen(tok), i);
        }
        const JVal* added_u = json_obj_get(dom, "added_tokens");
        if (added_u && added_u->type == J_ARR) {
            for (int i = 0; i < added_u->n; i++) {
                const JVal* at = added_u->items[i];
                const char* content = json_as_str(json_obj_get(at, "content"), NULL);
                double idv = json_as_num(json_obj_get(at, "id"), -1.0);
                if (!content || idv < 0) continue;
                if (strcmp(content, "<s>") == 0) tk->bos_id = (int64_t)idv;
                else if (strcmp(content, "</s>") == 0) tk->eos_id = (int64_t)idv;
                else if (strcmp(content, "<unk>") == 0) tk->unk_id = (int64_t)idv;
            }
        }
        tk->added = (AddedTok*)calloc(1, sizeof(AddedTok));
        tk->n_added = 0;
        _tok_compute_max_piece(tk);
        json_free(dom);
        return tk;
    }
    if (!vocab || vocab->type != J_OBJ) { json_free(dom); return NULL; }
    Tokenizer* tk = _tok_new(1);
    if (!tk) { json_free(dom); return NULL; }
    if (!_sm_sized(&tk->vocab, vocab->n) || (merges && merges->type == J_ARR && !_sm_sized(&tk->merges, merges->n))) {
        _tok_free(tk);
        json_free(dom);
        return NULL;
    }
    int64_t max_id = -1;
    for (int i = 0; i < vocab->n; i++) {
        double dv = json_as_num(vocab->items[i], -1.0);
        if (dv < 0) continue;
        int64_t id = (int64_t)dv;
        _sm_put(&tk->vocab, vocab->keys[i], strlen(vocab->keys[i]), id);
        if (id > max_id) max_id = id;
        if (id > (1 << 22)) { _tok_free(tk); json_free(dom); return NULL; }
    }
    tk->n_vocab = max_id + 1;
    tk->id2tok = (char**)calloc((size_t)(tk->n_vocab > 0 ? tk->n_vocab : 1), sizeof(char*));
    if (!tk->id2tok) { _tok_free(tk); json_free(dom); return NULL; }
    for (int i = 0; i < vocab->n; i++) {
        double dv = json_as_num(vocab->items[i], -1.0);
        if (dv < 0) continue;
        int64_t id = (int64_t)dv;
        free(tk->id2tok[id]);
        tk->id2tok[id] = strdup(vocab->keys[i]);
    }
    if (merges && merges->type == J_ARR) {
        for (int i = 0; i < merges->n; i++) {
            const char* ms = json_as_str(merges->items[i], NULL);
            if (!ms) continue;
            const char* sp = strrchr(ms, ' ');
            if (!sp) continue;
            size_t la = (size_t)(sp - ms);
            size_t lb = strlen(sp + 1);
            char* key = (char*)malloc(la + 1 + lb);
            if (!key) continue;
            memcpy(key, ms, la);
            key[la] = '\0';
            memcpy(key + la + 1, sp + 1, lb);
            _sm_put(&tk->merges, key, la + 1 + lb, i);
            free(key);
        }
    }
    const JVal* added = json_obj_get(dom, "added_tokens");
    if (added && added->type == J_ARR) {
        tk->added = (AddedTok*)calloc((size_t)(added->n > 0 ? added->n : 1), sizeof(AddedTok));
        for (int i = 0; i < added->n; i++) {
            const JVal* at = added->items[i];
            const char* content = json_as_str(json_obj_get(at, "content"), NULL);
            double idv = json_as_num(json_obj_get(at, "id"), -1.0);
            if (!content || idv < 0) continue;
            AddedTok* slot = &tk->added[tk->n_added++];
            slot->text = strdup(content);
            slot->id = (int64_t)idv;
            slot->special = json_as_bool(json_obj_get(at, "special"), 0);
            if (strcmp(content, "<s>") == 0) tk->bos_id = slot->id;
            else if (strcmp(content, "</s>") == 0) tk->eos_id = slot->id;
            else if (strcmp(content, "<unk>") == 0) tk->unk_id = slot->id;
        }
    }
    {
        const char* mtype = model ? json_as_str(json_obj_get(model, "type"), "BPE") : "BPE";
        if (mtype && strcmp(mtype, "WordPiece") == 0) {
            tk->mode = 2;
            int64_t uid = -1;
            if (_sm_get(&tk->vocab, "[UNK]", 5, &uid)) tk->unk_id = uid;
        }
    }
    _tok_compute_max_piece(tk);
    if (tk->unk_id < 0) {
        // byte-level vocabs usually carry <unk> or use id 0 fallback
        int64_t v0 = -1;
        if (tk->id2tok && tk->n_vocab > 0 && tk->id2tok[0]) v0 = 0;
        tk->unk_id = v0;
    }
    json_free(dom);
    return tk;
}

static Tokenizer* _tok_byte_mode(void) {
    Tokenizer* tk = _tok_new(0);
    if (!tk) return NULL;
    tk->bos_id = -1;
    tk->eos_id = 257;
    tk->unk_id = 258;
    return tk;
}

// dynamic int64 id buffer
typedef struct { int64_t* data; int64_t n, cap; } IdBuf;
static int _ids_push(IdBuf* b, int64_t v) {
    if (b->n >= b->cap) {
        int64_t nc = b->cap ? b->cap * 2 : 64;
        int64_t* nb = (int64_t*)realloc(b->data, (size_t)nc * sizeof(int64_t));
        if (!nb) return 0;
        b->data = nb;
        b->cap = nc;
    }
    b->data[b->n++] = v;
    return 1;
}

// UTF-8 decode one codepoint at s[pos..len); returns bytes consumed (0 on bad).
static int _utf8_decode(const char* s, size_t len, size_t pos, unsigned* cp) {
    if (pos >= len) return 0;
    unsigned char c = (unsigned char)s[pos];
    if (c < 0x80) { *cp = c; return 1; }
    if (c >= 0xC2 && c <= 0xDF && pos + 1 < len) {
        *cp = ((c & 0x1F) << 6) | (unsigned char)s[pos + 1] & 0x3F;
        return 2;
    }
    if (c >= 0xE0 && c <= 0xEF && pos + 2 < len) {
        *cp = ((c & 0x0F) << 12) | (((unsigned char)s[pos + 1] & 0x3F) << 6) | ((unsigned char)s[pos + 2] & 0x3F);
        return 3;
    }
    if (c >= 0xF0 && c <= 0xF4 && pos + 3 < len) {
        *cp = ((c & 0x07) << 18) | (((unsigned char)s[pos + 1] & 0x3F) << 12) |
              (((unsigned char)s[pos + 2] & 0x3F) << 6) | ((unsigned char)s[pos + 3] & 0x3F);
        return 4;
    }
    return 0;
}
static int _utf8_encode(unsigned cp, char* out) {
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    if (cp < 0x800) { out[0] = (char)(0xC0 | (cp >> 6)); out[1] = (char)(0x80 | (cp & 0x3F)); return 2; }
    if (cp < 0x10000) { out[0] = (char)(0xE0 | (cp >> 12)); out[1] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[2] = (char)(0x80 | (cp & 0x3F)); return 3; }
    out[0] = (char)(0xF0 | (cp >> 18)); out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

static int _cp_class(unsigned cp) {
    if (cp == ' ') return 0;
    if ((cp >= '0' && cp <= '9')) return 2;
    if ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z') || cp >= 0x80) return 1;
    return 3;
}

// BPE-encode one pre-token chunk (bytes in GPT2 unicode space).
// Repeatedly merge every occurrence of the lowest-rank adjacent pair.
static int _bpe_chunk(Tokenizer* tk, const char* s, size_t len, IdBuf* out) {
    char** syms = NULL;
    int64_t nsym = 0, cap = 0;
    size_t pos = 0;
    while (pos < len) {
        unsigned char byte = (unsigned char)s[pos++];
        unsigned cp = tk->byte2cp[byte];
        char buf[8];
        int bl = _utf8_encode(cp, buf);
        if (nsym >= cap) {
            cap = cap ? cap * 2 : 32;
            syms = (char**)realloc(syms, (size_t)cap * sizeof(char*));
            if (!syms) return 0;
        }
        char* piece = (char*)malloc((size_t)bl + 1);
        if (!piece) goto oom;
        memcpy(piece, buf, (size_t)bl);
        piece[bl] = '\0';
        syms[nsym++] = piece;
    }
    for (;;) {
        // find adjacent pair with minimum merge rank
        int64_t minrank = -1;
        char *pa = NULL, *pb = NULL;
        for (int64_t i = 0; i + 1 < nsym; i++) {
            size_t la = strlen(syms[i]), lb = strlen(syms[i + 1]);
            char* key = (char*)malloc(la + 1 + lb);
            if (!key) goto oom;
            memcpy(key, syms[i], la);
            key[la] = '\0';
            memcpy(key + la + 1, syms[i + 1], lb);
            int64_t rank = -1;
            int found = _sm_get(&tk->merges, key, la + 1 + lb, &rank);
            free(key);
            if (found && (minrank < 0 || rank < minrank)) {
                minrank = rank;
                pa = syms[i];
                pb = syms[i + 1];
            }
        }
        if (minrank < 0 || !pa) break;
        size_t la = strlen(pa), lb = strlen(pb);
        char* merged_tpl = (char*)malloc(la + lb + 1);
        if (!merged_tpl) goto oom;
        memcpy(merged_tpl, pa, la);
        memcpy(merged_tpl + la, pb, lb + 1);
        char** next = (char**)malloc((size_t)(nsym > 0 ? nsym : 1) * sizeof(char*));
        if (!next) { free(merged_tpl); goto oom; }
        int64_t w = 0;
        for (int64_t i = 0; i < nsym; ) {
            if (i + 1 < nsym && strcmp(syms[i], pa) == 0 && strcmp(syms[i + 1], pb) == 0) {
                char* m = strdup(merged_tpl);
                if (!m) { free(merged_tpl); for (int64_t q = 0; q < w; q++) free(next[q]); free(next); goto oom; }
                next[w++] = m;
                free(syms[i]);
                free(syms[i + 1]);
                i += 2;
            } else {
                next[w++] = syms[i++];
            }
        }
        free(syms);
        free(merged_tpl);
        syms = next;
        nsym = w;
    }
    for (int64_t i = 0; i < nsym; i++) {
        int64_t id = -1;
        if (!_sm_get(&tk->vocab, syms[i], strlen(syms[i]), &id)) id = tk->unk_id;
        if (id >= 0) _ids_push(out, id);
        free(syms[i]);
    }
    free(syms);
    return 1;
oom:
    for (int64_t i = 0; i < nsym; i++) free(syms[i]);
    free(syms);
    return 0;
}

// ---- tokenizer encode/decode -----------------------------------------------------

static int _tok_encode_bpe_segment(Tokenizer* tk, const char* s, size_t len, IdBuf* out) {
    size_t pos = 0;
    while (pos < len) {
        size_t chunk_start = pos;
        unsigned cp = 0;
        int clen = _utf8_decode(s, len, pos, &cp);
        if (clen == 0) clen = 1;
        int cls = _cp_class(cp);
        if (cls == 0) {
            pos += (size_t)clen;
            if (pos < len) {
                unsigned cp2 = 0;
                int l2 = _utf8_decode(s, len, pos, &cp2);
                if (l2 > 0 && _cp_class(cp2) != 0) {
                    int c0 = _cp_class(cp2);
                    while (pos < len) {
                        int l3 = _utf8_decode(s, len, pos, &cp2);
                        if (l3 == 0) break;
                        if (_cp_class(cp2) != c0) break;
                        pos += (size_t)l3;
                    }
                } else {
                    while (pos < len) {
                        int l2b = _utf8_decode(s, len, pos, &cp2);
                        if (l2b == 0 || _cp_class(cp2) != 0) break;
                        pos += (size_t)l2b;
                    }
                }
            }
        } else {
            int c0 = cls;
            while (pos < len) {
                unsigned cp2 = 0;
                int l2 = _utf8_decode(s, len, pos, &cp2);
                if (l2 == 0) { pos++; continue; }
                if (_cp_class(cp2) != c0) break;
                pos += (size_t)l2;
            }
        }
        if (!_bpe_chunk(tk, s + chunk_start, pos - chunk_start, out)) return 0;
    }
    return 1;
}

static int _tok_try_added(Tokenizer* tk, const char* s, size_t len, int64_t* id_out, size_t* used) {
    size_t best_len = 0;
    int64_t best_id = -1;
    for (int i = 0; i < tk->n_added; i++) {
        size_t tl = strlen(tk->added[i].text);
        if (tl > best_len && tl <= len && memcmp(s, tk->added[i].text, tl) == 0) {
            best_len = tl;
            best_id = tk->added[i].id;
        }
    }
    if (best_id >= 0) { *id_out = best_id; *used = best_len; return 1; }
    return 0;
}


static void _tok_compute_max_piece(Tokenizer* tk) {
    tk->max_piece_cp = 1;
    for (int64_t i = 0; i < tk->n_vocab; i++) {
        const char* piece = tk->id2tok ? tk->id2tok[i] : NULL;
        if (!piece) continue;
        int64_t cnt = 0;
        size_t len = strlen(piece), pos = 0;
        while (pos < len) {
            unsigned cp = 0;
            int cl = _utf8_decode(piece, len, pos, &cp);
            pos += cl > 0 ? (size_t)cl : 1;
            cnt++;
        }
        if (cnt > tk->max_piece_cp) tk->max_piece_cp = cnt;
    }
    if (tk->max_piece_cp > 256) tk->max_piece_cp = 256;
}

static int _tok_is_space_cp(unsigned cp) {
    return cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r';
}

// WordPiece encode (BERT-style greedy longest-match, ## continuations).
static int64_t* _tok_encode_wordpiece(Tokenizer* tk, const char* text, int64_t* n_out) {
    IdBuf buf;
    memset(&buf, 0, sizeof(buf));
    size_t len = strlen(text);
    size_t pos = 0;
    while (pos < len) {
        unsigned cp = 0;
        int cl = _utf8_decode(text, len, pos, &cp);
        if (cl == 0) cl = 1;
        if (_tok_is_space_cp(cp)) { pos += (size_t)cl; continue; }
        // one word: [pos, wend) over non-space codepoints
        size_t wstart = pos;
        size_t wend = pos;
        int64_t ncps = 0;
        while (wend < len) {
            unsigned c2 = 0;
            int l2 = _utf8_decode(text, len, wend, &c2);
            if (l2 == 0) l2 = 1;
            if (_tok_is_space_cp(c2)) break;
            wend += (size_t)l2;
            ncps++;
        }
        pos = wend;
        if (ncps > 100) {
            if (tk->unk_id >= 0) _ids_push(&buf, tk->unk_id);
            continue;
        }
        // greedy longest match over byte offsets of this word
        IdBuf word_ids;
        memset(&word_ids, 0, sizeof(word_ids));
        int ok = 1;
        size_t cur = wstart;
        int first = 1;
        while (cur < wend && ok) {
            int64_t best_id = -1;
            size_t best_end = cur;
            // try longest substring first: walk end from wend down
            // (byte-level: substrings must end on codepoint boundaries;
            //  wend is a boundary and we shrink by codepoints from left
            //  offsets precomputed below via re-decode per candidate)
            size_t cand_end = wend;
            while (cand_end > cur && best_id < 0) {
                size_t sublen = cand_end - cur;
                char* key = (char*)malloc(sublen + 3);
                if (!key) { ok = 0; break; }
                size_t koff = 0;
                if (!first) { key[koff++] = '#'; key[koff++] = '#'; }
                memcpy(key + koff, text + cur, sublen);
                koff += sublen;
                int64_t id = -1;
                if (_sm_get(&tk->vocab, key, koff, &id)) {
                    best_id = id;
                    best_end = cand_end;
                }
                free(key);
                if (best_id >= 0) break;
                // shrink cand_end by one codepoint from the left side:
                // find prev boundary by scanning from cur
                size_t p2 = cur;
                size_t prev_end = cand_end;
                while (p2 < cand_end) {
                    size_t save = p2;
                    unsigned tc = 0;
                    int tl = _utf8_decode(text, len, p2, &tc);
                    if (tl == 0) tl = 1;
                    p2 += (size_t)tl;
                    if (p2 >= cand_end) { prev_end = save; break; }
                }
                if (prev_end == cand_end) break;
                cand_end = prev_end;
            }
            if (best_id < 0) { ok = 0; break; }
            _ids_push(&word_ids, best_id);
            cur = best_end;
            first = 0;
        }
        if (ok) {
            for (int64_t i = 0; i < word_ids.n; i++) _ids_push(&buf, word_ids.data[i]);
        } else if (tk->unk_id >= 0) {
            _ids_push(&buf, tk->unk_id);
        }
        free(word_ids.data);
    }
    *n_out = buf.n;
    if (!buf.data) { buf.data = (int64_t*)malloc(sizeof(int64_t)); *n_out = 0; }
    return buf.data;
}

// Unigram encode (SentencePiece/HF Unigram): Viterbi over codepoints.
static int64_t* _tok_encode_unigram(Tokenizer* tk, const char* text, int64_t* n_out) {
    // optional sentencepiece transform: prepend marker, spaces -> marker
    char* src = NULL;
    size_t slen = strlen(text);
    if (tk->sp_style) {
        size_t cap = slen * 4 + 8;
        src = (char*)malloc(cap);
        if (!src) return NULL;
        size_t w = 0;
        memcpy(src + w, "\xE2\x96\x81", 3);
        w += 3;
        for (size_t i = 0; i < slen; i++) {
            if (text[i] == ' ') {
                memcpy(src + w, "\xE2\x96\x81", 3);
                w += 3;
            } else src[w++] = text[i];
        }
        slen = w;
    } else {
        src = (char*)malloc(slen + 1);
        if (!src) return NULL;
        memcpy(src, text, slen + 1);
    }
    // codepoint arrays
    int64_t capcp = 64, ncp = 0;
    unsigned* cps = (unsigned*)malloc((size_t)capcp * sizeof(unsigned));
    size_t* boff = (size_t*)malloc((size_t)(capcp + 1) * sizeof(size_t));
    if (!cps || !boff) { free(cps); free(boff); free(src); return NULL; }
    size_t pos = 0;
    while (pos < slen) {
        unsigned cp = 0;
        int cl = _utf8_decode(src, slen, pos, &cp);
        if (cl == 0) { cp = (unsigned char)src[pos]; cl = 1; }
        if (ncp >= capcp) {
            capcp *= 2;
            cps = (unsigned*)realloc(cps, (size_t)capcp * sizeof(unsigned));
            boff = (size_t*)realloc(boff, (size_t)(capcp + 1) * sizeof(size_t));
            if (!cps || !boff) { free(cps); free(boff); free(src); return NULL; }
        }
        cps[ncp] = cp;
        boff[ncp] = pos;
        ncp++;
        pos += (size_t)cl;
    }
    boff[ncp] = slen;
    if (ncp == 0) { free(cps); free(boff); free(src); *n_out = 0; return (int64_t*)malloc(sizeof(int64_t)); }
    double* best = (double*)malloc((size_t)(ncp + 1) * sizeof(double));
    int64_t* prev = (int64_t*)malloc((size_t)(ncp + 1) * sizeof(int64_t));
    int64_t* tokid = (int64_t*)malloc((size_t)(ncp + 1) * sizeof(int64_t));
    if (!best || !prev || !tokid) { free(best); free(prev); free(tokid); free(cps); free(boff); free(src); return NULL; }
    for (int64_t i = 0; i <= ncp; i++) { best[i] = -1e100; prev[i] = -1; tokid[i] = -2; }
    best[0] = 0.0;
    int64_t maxlen = tk->max_piece_cp > 0 ? tk->max_piece_cp : 16;
    const double UNK_COST = -20.0;
    for (int64_t i = 0; i < ncp; i++) {
        if (best[i] <= -1e99) continue;
        int64_t lim = ncp - i < maxlen ? ncp - i : maxlen;
        for (int64_t L = 1; L <= lim; L++) {
            const char* sub = src + boff[i];
            size_t sublen = boff[i + L] - boff[i];
            int64_t id = -1;
            if (_sm_get(&tk->vocab, sub, sublen, &id)) {
                double sc = tk->scores ? (double)tk->scores[id] : -1.0;
                double cand = best[i] + sc;
                if (cand > best[i + L] + 1e-12) {
                    best[i + L] = cand;
                    prev[i + L] = i;
                    tokid[i + L] = id;
                }
            }
        }
        // byte-fallback / unknown handling for cp at i (single codepoint)
        {
            unsigned cp = cps[i];
            char tmp[8];
            int cl = _utf8_encode(cp, tmp);
            int64_t cost = 0;
            int have_all = 1;
            for (int b = 0; b < cl; b++) {
                char name[8];
                snprintf(name, sizeof(name), "<0x%02X>", (unsigned char)tmp[b]);
                int64_t bid = -1;
                if (!_sm_get(&tk->vocab, name, strlen(name), &bid)) { have_all = 0; break; }
                cost += tk->scores ? (int64_t)(tk->scores[bid] * 1000.0) : -1000;
                (void)bid;
            }
            if (have_all) {
                double cand = best[i] + (double)cost / 1000.0;
                if (cand > best[i + 1] + 1e-12) {
                    best[i + 1] = cand;
                    prev[i + 1] = i;
                    tokid[i + 1] = -1; // byte-fallback marker
                }
            } else if (tk->unk_id >= 0) {
                double cand = best[i] + UNK_COST;
                if (cand > best[i + 1] + 1e-12) {
                    best[i + 1] = cand;
                    prev[i + 1] = i;
                    tokid[i + 1] = tk->unk_id;
                }
            }
        }
    }
    IdBuf rev;
    memset(&rev, 0, sizeof(rev));
    // backtrack into rev as (cp segment) markers: store token ids, with -1
    // expanded later in forward order (byte tokens in cp order)
    int64_t* seg_tok = NULL;
    int64_t* seg_cp = NULL;
    int64_t nseg = 0, segcap = 0;
    int cur = (int)ncp;
    int failed = prev[cur] < 0 && cur > 0;
    while (cur > 0 && !failed) {
        if (nseg >= segcap) { segcap = segcap ? segcap * 2 : 32; seg_tok = (int64_t*)realloc(seg_tok, (size_t)segcap * sizeof(int64_t)); seg_cp = (int64_t*)realloc(seg_cp, (size_t)segcap * sizeof(int64_t)); }
        seg_tok[nseg] = tokid[cur];
        seg_cp[nseg] = prev[cur];
        nseg++;
        cur = (int)prev[cur];
        if (cur < 0) { failed = nseg == 0; break; }
    }
    if (failed) {
        free(seg_tok); free(seg_cp); free(best); free(prev); free(tokid);
        free(cps); free(boff); free(src);
        return NULL;
    }
    for (int64_t s = nseg - 1; s >= 0; s--) {
        if (seg_tok[s] >= 0) {
            _ids_push(&rev, seg_tok[s]);
        } else {
            // byte fallback for codepoint seg_cp[s]
            unsigned cp = cps[seg_cp[s]];
            char tmp[8];
            int cl = _utf8_encode(cp, tmp);
            for (int b = 0; b < cl; b++) {
                char name[8];
                snprintf(name, sizeof(name), "<0x%02X>", (unsigned char)tmp[b]);
                int64_t bid = -1;
                if (_sm_get(&tk->vocab, name, strlen(name), &bid)) _ids_push(&rev, bid);
            }
        }
    }
    free(seg_tok); free(seg_cp);
    free(best); free(prev); free(tokid);
    free(cps); free(boff); free(src);
    *n_out = rev.n;
    if (!rev.data) rev.data = (int64_t*)malloc(sizeof(int64_t));
    return rev.data;
}

static int64_t* _tok_encode(Tokenizer* tk, const char* text, int64_t* n_out) {
    IdBuf buf;
    memset(&buf, 0, sizeof(buf));
    size_t len = strlen(text);
    if (tk->mode == 2) return _tok_encode_wordpiece(tk, text, n_out);
    if (tk->mode == 3) return _tok_encode_unigram(tk, text, n_out);
    if (tk->mode == 1 && tk->bos_id >= 0) _ids_push(&buf, tk->bos_id);
    size_t pos = 0;
    size_t seg_start = 0;
    while (pos < len) {
        int64_t aid = -1;
        size_t used = 0;
        int is_added = 0;
        if (tk->mode == 1) {
            seg_start = pos;
            // scan segment until next added-token literal
            size_t scan = pos;
            size_t seg_end = len;
            int64_t found_id = -1;
            size_t found_len = 0;
            while (scan < len) {
                int64_t cand_id = -1;
                size_t cand_len = 0;
                if (_tok_try_added(tk, text + scan, len - scan, &cand_id, &cand_len)) {
                    seg_end = scan;
                    found_id = cand_id;
                    found_len = cand_len;
                    break;
                }
                unsigned cp = 0;
                int cl = _utf8_decode(text, len, scan, &cp);
                scan += cl > 0 ? (size_t)cl : 1;
            }
            if (seg_end > seg_start) {
                if (!_tok_encode_bpe_segment(tk, text + seg_start, seg_end - seg_start, &buf)) {
                    free(buf.data);
                    return NULL;
                }
            }
            if (found_id >= 0) {
                _ids_push(&buf, found_id);
                pos = seg_end + found_len;
                is_added = 1;
            } else {
                pos = len;
            }
            (void)aid; (void)used;
            if (!is_added) break;
            continue;
        }
        // byte fallback mode: specials are the fixed literals
        const char* specials[3] = {"<s>", "</s>", "<unk>"};
        const int64_t sids[3] = {256, 257, 258};
        int matched = 0;
        for (int si = 0; si < 3; si++) {
            size_t tl = strlen(specials[si]);
            if (tl <= len - pos && memcmp(text + pos, specials[si], tl) == 0) {
                _ids_push(&buf, sids[si]);
                pos += tl;
                matched = 1;
                break;
            }
        }
        if (!matched) {
            _ids_push(&buf, (unsigned char)text[pos]);
            pos++;
        }
    }
    *n_out = buf.n;
    if (!buf.data) {
        buf.data = (int64_t*)malloc(sizeof(int64_t));
        *n_out = 0;
    }
    return buf.data;
}

static char* _tok_decode(Tokenizer* tk, const int64_t* ids, int64_t n) {
    size_t cap = 64, len = 0;
    char* out = (char*)malloc(cap);
    if (!out) return NULL;
    #define TOK_APPEND_BYTES(p, m) do { \
        if (len + (m) + 1 > cap) { while (len + (m) + 1 > cap) cap *= 2; \
            char* nb_ = (char*)realloc(out, cap); if (!nb_) { free(out); return NULL; } out = nb_; } \
        memcpy(out + len, (p), (m)); len += (m); } while (0)
    if (tk->mode == 2) {
        int first = 1;
        for (int64_t i = 0; i < n; i++) {
            int64_t id = ids[i];
            if (id < 0 || id >= tk->n_vocab || !tk->id2tok[id]) continue;
            const char* piece = tk->id2tok[id];
            if (piece[0] == '#' && piece[1] == '#') {
                TOK_APPEND_BYTES(piece + 2, strlen(piece + 2));
            } else {
                if (!first) { char sp = ' '; TOK_APPEND_BYTES(&sp, 1); }
                TOK_APPEND_BYTES(piece, strlen(piece));
            }
            first = 0;
        }
        out[len] = '\0';
        #undef TOK_APPEND_BYTES2
        return out;
    }
    if (tk->mode == 0) {
        for (int64_t i = 0; i < n; i++) {
            int64_t id = ids[i];
            if (id >= 0 && id < 256) {
                char b = (char)id;
                TOK_APPEND_BYTES(&b, 1);
            } else if (id == 256) TOK_APPEND_BYTES("<s>", 3);
            else if (id == 257) TOK_APPEND_BYTES("</s>", 4);
            else if (id == 258) TOK_APPEND_BYTES("<unk>", 5);
        }
        out[len] = '\0';
        return out;
    }
    // BPE: join pieces (with sentencepiece square replaced by space), then
    // map GPT2 unicode codepoints back to bytes.
    for (int64_t i = 0; i < n; i++) {
        int64_t id = ids[i];
        if (id < 0 || id >= tk->n_vocab || !tk->id2tok[id]) continue;
        const char* piece = tk->id2tok[id];
        if (tk->mode == 3 && piece[0] == '<' && piece[1] == '0' && piece[2] == 'x' &&
            piece[3] && piece[4] && piece[5] == '>') {
            int hv = 0;
            for (int q = 3; q < 5; q++) {
                char hc = piece[q];
                int hd = (hc >= '0' && hc <= '9') ? hc - '0' : (hc >= 'A' && hc <= 'F') ? hc - 'A' + 10 : (hc >= 'a' && hc <= 'f') ? hc - 'a' + 10 : -1;
                if (hd < 0) { hv = -1; break; }
                hv = hv * 16 + hd;
            }
            if (hv >= 0) {
                char bb = (char)hv;
                TOK_APPEND_BYTES(&bb, 1);
                continue;
            }
        }
        size_t plen = strlen(piece);
        for (size_t q = 0; q < plen; ) {
            if (q + 2 < plen && (unsigned char)piece[q] == 0xE2 &&
                (unsigned char)piece[q + 1] == 0x96 && (unsigned char)piece[q + 2] == 0x81) {
                char sp = ' ';
                TOK_APPEND_BYTES(&sp, 1);
                q += 3;
            } else {
                TOK_APPEND_BYTES(piece + q, 1);
                q++;
            }
        }
    }
    // byte-decode pass in place (never grows: each cp maps to <= its utf8 len... except cp<0x80 identity)
    {
        size_t r = 0, w = 0;
        while (r < len) {
            unsigned cp = 0;
            int cl = _utf8_decode(out, len, r, &cp);
            if (cl == 0) { out[w++] = out[r++]; continue; }
            if (cp < 65536 && tk->cp2byte[cp] >= 0) {
                out[w++] = (char)tk->cp2byte[cp];
            } else {
                memmove(out + w, out + r, (size_t)cl);
                w += (size_t)cl;
            }
            r += (size_t)cl;
        }
        len = w;
    }
    out[len] = '\0';
    #undef TOK_APPEND_BYTES
    return out;
}

// ---- linear layers ---------------------------------------------------------------------

enum { KX_LIN_F32 = 0, KX_LIN_W8 = 1, KX_LIN_W4 = 2, KX_LIN_Q8_0 = 3, KX_LIN_Q4_0 = 4, KX_LIN_Q4_1 = 5, KX_LIN_F16 = 6 };

typedef struct {
    int kind;
    void* w;            // owned packed/f32/f16 buffer, storage [out,in] for proj weights
    float* scale;       // per-out-channel (W8/W4 on-load quantized only)
    float* bias;        // owned or NULL
    int64_t in, out;
    int64_t bytes;      // resident bytes of w (+scale/bias counted by loader)
} KxLinear;

static void _lin_free(KxLinear* l) {
    if (!l) return;
    free(l->w);
    free(l->scale);
    free(l->bias);
    memset(l, 0, sizeof(*l));
}

static float _act_f(float x, int act_op) {
    switch (act_op) {
        case AG_RELU: return x > 0.0f ? x : 0.0f;
        case AG_GELU: return 0.5f * x * (1.0f + erff(x * 0.70710678f));
        case AG_SILU: return x / (1.0f + expf(-x));
        case AG_SIGMOID: return 1.0f / (1.0f + expf(-x));
        case AG_TANH: return tanhf(x);
        default: return x;
    }
}
static int _kx_act_of(int act_op) {
    switch (act_op) {
        case AG_RELU: return 1;
        case AG_GELU: return 2;
        case AG_SILU: return 3;
        case AG_SIGMOID: return 4;
        case AG_TANH: return 5;
        default: return 0;
    }
}

// CPU transposed matmul: C[MxN] = A[MxK] @ Bstored^T + bias + act,
// Bstored is [N,K] row-major.
static void _matmul_tb_cpu(const float* A, const float* B, const float* bias,
                           float* C, int64_t M, int64_t K, int64_t N, int act_op) {
    for (int64_t i = 0; i < M; i++) {
        for (int64_t j = 0; j < N; j++) {
            float s = 0.0f;
            const float* brow = B + j * K;
            const float* arow = A + i * K;
            for (int64_t k = 0; k < K; k++) s += arow[k] * brow[k];
            if (bias) s += bias[j];
            C[i * N + j] = _act_f(s, act_op);
        }
    }
}

static int _linear_apply(KxLinear* l, const float* x, float* out, int64_t rows, int act_op) {
    int64_t M = rows, K = l->in, N = l->out;
    int kxact = _kx_act_of(act_op);
    switch (l->kind) {
        case KX_LIN_F32:
            if (kx_metal_matmul_bias_act_f32 != NULL) {
                if (kx_metal_matmul_bias_act_f32((uint32_t)M, (uint32_t)K, (uint32_t)N,
                                                  x, (const float*)l->w, l->bias, out, 1, kxact))
                    return 1;
            }
            _matmul_tb_cpu(x, (const float*)l->w, l->bias, out, M, K, N, act_op);
            return 1;
        case KX_LIN_F16:
            if (kx_metal_matmul_f16 != NULL) {
                // f16 kernel has no bias/act epilogue: call then fix up.
                if (kx_metal_matmul_f16((uint32_t)M, (uint32_t)K, (uint32_t)N,
                                         (const uint16_t*)x, (const uint16_t*)l->w, out, 1)) {
                    if (l->bias || act_op) {
                        for (int64_t i = 0; i < M * N; i++) {
                            float v = out[i] + (l->bias ? l->bias[i % N] : 0.0f);
                            out[i] = _act_f(v, act_op);
                        }
                    }
                    return 1;
                }
            }
            {
                float* wd = (float*)malloc((size_t)(K * N) * sizeof(float));
                if (!wd) return 0;
                if (!kx_dequant_gguf(l->w, KXDT_F16, wd, K * N)) { free(wd); return 0; }
                _matmul_tb_cpu(x, wd, l->bias, out, M, K, N, act_op);
                free(wd);
                return 1;
            }
        case KX_LIN_W8:
            if (kx_metal_matmul_w8_f32 != NULL &&
                kx_metal_matmul_w8_f32((uint32_t)M, (uint32_t)K, (uint32_t)N, x,
                                        (const int8_t*)l->w, l->scale, l->bias, out, kxact))
                return 1;
            {
                float* wd = (float*)malloc((size_t)(K * N) * sizeof(float));
                if (!wd) return 0;
                for (int64_t j = 0; j < N; j++)
                    for (int64_t k = 0; k < K; k++)
                        wd[j * K + k] = (float)((const int8_t*)l->w)[j * K + k] * l->scale[j];
                _matmul_tb_cpu(x, wd, l->bias, out, M, K, N, act_op);
                free(wd);
                return 1;
            }
        case KX_LIN_W4:
            if (kx_metal_matmul_w4_f32 != NULL &&
                kx_metal_matmul_w4_f32((uint32_t)M, (uint32_t)K, (uint32_t)N, x,
                                        (const uint8_t*)l->w, l->scale, l->bias, out, kxact))
                return 1;
            {
                float* wd = (float*)malloc((size_t)(K * N) * sizeof(float));
                if (!wd) return 0;
                const uint8_t* wp = (const uint8_t*)l->w;
                int64_t khalf = (K + 1) / 2;
                for (int64_t j = 0; j < N; j++)
                    for (int64_t k = 0; k < K; k++) {
                        uint8_t byte = wp[j * khalf + (k >> 1)];
                        int nib = (k & 1) ? (byte >> 4) : (byte & 0xF);
                        int sv = nib >= 8 ? nib - 16 : nib;
                        wd[j * K + k] = (float)sv * l->scale[j];
                    }
                _matmul_tb_cpu(x, wd, l->bias, out, M, K, N, act_op);
                free(wd);
                return 1;
            }
        case KX_LIN_Q8_0: case KX_LIN_Q4_0: case KX_LIN_Q4_1: {
            int kind = l->kind == KX_LIN_Q8_0 ? 0 : l->kind == KX_LIN_Q4_0 ? 1 : 2;
            if (K % 32 == 0 && kx_metal_matmul_ggufq_f32 != NULL &&
                kx_metal_matmul_ggufq_f32((uint32_t)M, (uint32_t)K, (uint32_t)N, x,
                                           (const uint8_t*)l->w, l->bias, out, kxact, kind))
                return 1;
            float* wd = (float*)malloc((size_t)(K * N) * sizeof(float));
            if (!wd) return 0;
            int dt = l->kind == KX_LIN_Q8_0 ? KXDT_Q8_0 : l->kind == KX_LIN_Q4_0 ? KXDT_Q4_0 : KXDT_Q4_1;
            if (!kx_dequant_gguf(l->w, dt, wd, K * N)) { free(wd); return 0; }
            _matmul_tb_cpu(x, wd, l->bias, out, M, K, N, act_op);
            free(wd);
            return 1;
        }
        default:
            return 0;
    }
}

static int _quantize_w8(const float* w, int64_t out, int64_t in, int8_t** outw, float** outscale) {
    int8_t* qw = (int8_t*)malloc((size_t)(out * in));
    float* sc = (float*)malloc((size_t)out * sizeof(float));
    if (!qw || !sc) { free(qw); free(sc); return 0; }
    for (int64_t j = 0; j < out; j++) {
        float mx = 0.0f;
        for (int64_t k = 0; k < in; k++) mx = fmaxf(mx, fabsf(w[j * in + k]));
        float s = mx > 0.0f ? mx / 127.0f : 1.0f;
        sc[j] = s;
        for (int64_t k = 0; k < in; k++) {
            long q = lrintf(w[j * in + k] / s);
            if (q > 127) q = 127;
            if (q < -127) q = -127;
            qw[j * in + k] = (int8_t)q;
        }
    }
    *outw = qw;
    *outscale = sc;
    return 1;
}

static int _quantize_w4(const float* w, int64_t out, int64_t in, uint8_t** outw, float** outscale) {
    int64_t khalf = (in + 1) / 2;
    uint8_t* qw = (uint8_t*)calloc((size_t)(out * khalf), 1);
    float* sc = (float*)malloc((size_t)out * sizeof(float));
    if (!qw || !sc) { free(qw); free(sc); return 0; }
    for (int64_t j = 0; j < out; j++) {
        float mx = 0.0f;
        for (int64_t k = 0; k < in; k++) mx = fmaxf(mx, fabsf(w[j * in + k]));
        float s = mx > 0.0f ? mx / 7.0f : 1.0f;
        sc[j] = s;
        for (int64_t k = 0; k < in; k++) {
            long q = lrintf(w[j * in + k] / s);
            if (q > 7) q = 7;
            if (q < -8) q = -8;
            uint32_t nib = (uint32_t)(q & 0xF);
            if (k & 1) qw[j * khalf + (k >> 1)] |= (uint8_t)(nib << 4);
            else qw[j * khalf + (k >> 1)] |= (uint8_t)nib;
        }
    }
    *outw = qw;
    *outscale = sc;
    return 1;
}


// ---- workspace + KV cache + forward + generation ---------------------------------

enum { WS_X, WS_H, WS_Q, WS_K, WS_V, WS_ATTN, WS_GATE, WS_UP, WS_FF, WS_TMP,
       WS_SCORES, WS_QTMP, WS_KTMP, WS_VTMP, WS_LOGITS, WS_KALL, WS_VALL, WS_NBUF };

typedef struct { float* k; float* v; } KVBlock;

typedef struct {
    int64_t n_layers, kv_dim, block_tokens, max_tokens;
    KVBlock** layer_blocks;   // [layer][block_idx]
    int64_t* layer_nblocks;
    KVBlock* free_list;
    int64_t free_n, free_cap;
    int64_t budget_bytes, used_bytes;
    int64_t cur_len;
} KxKVCache;

typedef struct {
    KxLinear q, k, v, o, gate, up, down;
    float* ln1;
    float* ln2;
    float* ln1b; // encoder bias (decoder: NULL)
    float* ln2b;
    float* q_norm; // optional QK-norm (Qwen3-style), per-head-dim vectors
    float* k_norm;
    KxLinear* exp_gate; // MoE experts (NULL unless n_experts > 0)
    KxLinear* exp_up;
    KxLinear* exp_down;
    KxLinear router;
} KxLayer;

typedef struct KxModel {
    char* arch;
    int is_encoder;
    int64_t hidden, n_layers, n_heads, n_kv_heads, head_dim, inter, vocab, ctx_len;
    double rope_theta, rms_eps;
    int rope_partial_pct;   // 100 = full rotary (phi uses less)
    int parallel_res;       // falcon-style parallel attn+mlp residual
    int norm_plus1;         // gemma: norm weights applied as (1+w)
    float embed_scale;      // gemma: sqrt(hidden) embedding scale
    float final_softcap;    // gemma2/3 final logit softcap (0 = off)
    float attn_softcap;     // gemma2 attention logit softcap (0 = off)
    int64_t n_experts;      // MoE (0 = dense)
    int64_t moe_topk;
    int moe_norm_topk;
    float* embed;
    int64_t embed_rows;
    int64_t pos_rows;
    float* pos_emb;
    float* final_norm;
    KxLinear lm;
    KxLayer* layers;
    Tokenizer* tok;
    KxKVCache* kv;
    float ws_bufs_dummy; // (workspace below is inline)
    float* ws[WS_NBUF];
    int64_t ws_caps[WS_NBUF];
    float* sample_buf;
    int64_t* sample_idx;
    int64_t cap_sample, cap_idx;
    int64_t weight_bytes;
    char format[16];
    char* quant_mode;
    double last_prefill_ms, last_decode_ms, last_ttft_ms;
    int64_t last_gen_tokens;
    // 1-entry prefix cache (deep-copied contiguous KV, budget-checked)
    int64_t* prefix_ids;
    int64_t prefix_len;
    float* prefix_k;
    float* prefix_v;
    char info_buf[1024];
    char profile_buf[1024];
} KxModel;

static int _ws_ensure(KxModel* m, int buf, int64_t n) {
    if (n <= m->ws_caps[buf]) return 1;
    int64_t nc = m->ws_caps[buf] ? m->ws_caps[buf] * 2 : 1024;
    while (nc < n) nc *= 2;
    float* nb = (float*)realloc(m->ws[buf], (size_t)nc * sizeof(float));
    if (!nb) return 0;
    m->ws[buf] = nb;
    m->ws_caps[buf] = nc;
    return 1;
}

static KxKVCache* _kv_new(int64_t n_layers, int64_t kv_dim, int64_t max_tokens, int64_t budget) {
    KxKVCache* kv = (KxKVCache*)calloc(1, sizeof(KxKVCache));
    if (!kv) return NULL;
    kv->n_layers = n_layers;
    kv->kv_dim = kv_dim;
    kv->block_tokens = 16;
    kv->max_tokens = max_tokens;
    kv->budget_bytes = budget;
    kv->layer_blocks = (KVBlock**)calloc((size_t)n_layers, sizeof(KVBlock*));
    kv->layer_nblocks = (int64_t*)calloc((size_t)n_layers, sizeof(int64_t));
    if (!kv->layer_blocks || !kv->layer_nblocks) { free(kv->layer_blocks); free(kv->layer_nblocks); free(kv); return NULL; }
    return kv;
}

static void _kv_free_all(KxKVCache* kv) {
    if (!kv) return;
    int64_t block_floats = kv->block_tokens * kv->kv_dim;
    for (int64_t l = 0; l < kv->n_layers; l++) {
        for (int64_t b = 0; b < kv->layer_nblocks[l]; b++) {
            free(kv->layer_blocks[l][b].k);
            free(kv->layer_blocks[l][b].v);
        }
        free(kv->layer_blocks[l]);
    }
    for (int64_t i = 0; i < kv->free_n; i++) {
        free(kv->free_list[i].k);
        free(kv->free_list[i].v);
    }
    (void)block_floats;
    free(kv->free_list);
    free(kv->layer_blocks);
    free(kv->layer_nblocks);
    free(kv);
}

static KVBlock* _kv_block(KxKVCache* kv, int64_t layer, int64_t block_idx, int alloc) {
    if (layer < 0 || layer >= kv->n_layers || block_idx < 0) return NULL;
    if (block_idx < kv->layer_nblocks[layer] && kv->layer_blocks[layer][block_idx].k) {
        return &kv->layer_blocks[layer][block_idx];
    }
    if (!alloc) return NULL;
    // grow per-layer table to block_idx+1
    KVBlock* arr = kv->layer_blocks[layer];
    int64_t need = block_idx + 1;
    if (need > kv->layer_nblocks[layer]) {
        int64_t ncap = kv->layer_nblocks[layer] ? kv->layer_nblocks[layer] * 2 : 16;
        while (ncap < need) ncap *= 2;
        KVBlock* na = (KVBlock*)realloc(arr, (size_t)ncap * sizeof(KVBlock));
        if (!na) return NULL;
        for (int64_t i = kv->layer_nblocks[layer]; i < ncap; i++) { na[i].k = NULL; na[i].v = NULL; }
        kv->layer_blocks[layer] = na;
        kv->layer_nblocks[layer] = ncap;
    }
    KVBlock blk;
    int64_t block_bytes = kv->block_tokens * kv->kv_dim * 4 * 2;
    if (kv->free_n > 0) {
        blk = kv->free_list[--kv->free_n];
    } else {
        if (kv->used_bytes + block_bytes > kv->budget_bytes) return NULL;
        blk.k = (float*)malloc((size_t)(kv->block_tokens * kv->kv_dim) * sizeof(float));
        blk.v = (float*)malloc((size_t)(kv->block_tokens * kv->kv_dim) * sizeof(float));
        if (!blk.k || !blk.v) { free(blk.k); free(blk.v); return NULL; }
        kv->used_bytes += block_bytes;
    }
    kv->layer_blocks[layer][block_idx] = blk;
    return &kv->layer_blocks[layer][block_idx];
}

static int _kv_append(KxKVCache* kv, int64_t layer, int64_t pos, const float* krow, const float* vrow) {
    int64_t blk = kv->block_tokens > 0 ? pos / kv->block_tokens : 0;
    int64_t off = kv->block_tokens > 0 ? pos % kv->block_tokens : 0;
    KVBlock* b = _kv_block(kv, layer, blk, 1);
    if (!b) return 0;
    memcpy(b->k + off * kv->kv_dim, krow, (size_t)kv->kv_dim * sizeof(float));
    memcpy(b->v + off * kv->kv_dim, vrow, (size_t)kv->kv_dim * sizeof(float));
    return 1;
}

static const float* _kv_row(KxKVCache* kv, int64_t layer, int64_t pos, int is_k) {
    int64_t blk = pos / kv->block_tokens;
    int64_t off = pos % kv->block_tokens;
    KVBlock* b = _kv_block(kv, layer, blk, 0);
    if (!b || !b->k) return NULL;
    return (is_k ? b->k : b->v) + off * kv->kv_dim;
}

// Gather one head's K (or V) rows [0,len) into contiguous out [len*hd].
static int _kv_gather_head(KxKVCache* kv, int64_t layer, int64_t head, int64_t hd,
                           int64_t len, int is_k, float* out) {
    for (int64_t p = 0; p < len; p++) {
        const float* row = _kv_row(kv, layer, p, is_k);
        if (!row) return 0;
        memcpy(out + p * hd, row + head * hd, (size_t)hd * sizeof(float));
    }
    return 1;
}

static void _kv_reset(KxKVCache* kv) {
    if (!kv) return;
    for (int64_t l = 0; l < kv->n_layers; l++) {
        for (int64_t b = 0; b < kv->layer_nblocks[l]; b++) {
            KVBlock blk = kv->layer_blocks[l][b];
            if (!blk.k) continue;
            if (kv->free_n >= kv->free_cap) {
                kv->free_cap = kv->free_cap ? kv->free_cap * 2 : 64;
                kv->free_list = (KVBlock*)realloc(kv->free_list, (size_t)kv->free_cap * sizeof(KVBlock));
            }
            kv->free_list[kv->free_n++] = blk;
            kv->layer_blocks[l][b].k = NULL;
            kv->layer_blocks[l][b].v = NULL;
        }
    }
    kv->cur_len = 0;
}

static void _layernorm_rows(const float* x, const float* gain, const float* bias,
                            float* out, int64_t rows, int64_t cols, double eps) {
    for (int64_t r = 0; r < rows; r++) {
        const float* row = x + r * cols;
        float* orow = out + r * cols;
        double mean = 0.0, var = 0.0;
        for (int64_t j = 0; j < cols; j++) mean += (double)row[j];
        mean /= (double)cols;
        for (int64_t j = 0; j < cols; j++) { double dv = (double)row[j] - mean; var += dv * dv; }
        var /= (double)cols;
        double inv = 1.0 / sqrt(var + eps);
        for (int64_t j = 0; j < cols; j++) {
            double g = gain ? (double)gain[j] : 1.0;
            double b = bias ? (double)bias[j] : 0.0;
            orow[j] = (float)(((double)row[j] - mean) * inv * g + b);
        }
    }
}

static void _rmsnorm_rows(const float* x, const float* gain, float* out,
                          int64_t rows, int64_t cols, double eps) {
    if (rows >= 32 && kx_metal_rmsnorm_f32 != NULL) {
        // Metal path copies through the pool; only worth it for prefill rows.
        if (kx_metal_rmsnorm_f32((uint32_t)rows, (uint32_t)cols, x, gain, (float)eps, out)) return;
    }
    for (int64_t r = 0; r < rows; r++) {
        const float* row = x + r * cols;
        float* orow = out + r * cols;
        double ms = 0.0;
        for (int64_t j = 0; j < cols; j++) ms += (double)row[j] * row[j];
        ms /= (double)cols;
        double inv = 1.0 / sqrt(ms + eps);
        for (int64_t j = 0; j < cols; j++)
            orow[j] = (float)((double)row[j] * inv * (gain ? (double)gain[j] : 1.0));
    }
}

static void _rope_buf(float* buf, int64_t tokens, int64_t heads, int64_t hd,
                      int64_t pos0, double theta, int partial_pct) {
    int64_t halfd = hd / 2;
    if (partial_pct < 100) halfd = halfd * partial_pct / 100;
    for (int64_t t = 0; t < tokens; t++) {
        int64_t pos = pos0 + t;
        for (int64_t h = 0; h < heads; h++) {
            float* row = buf + ((t * heads) + h) * hd;
            for (int64_t i = 0; i < halfd; i++) {
                double ang = (double)pos * pow(theta, -2.0 * (double)i / (double)hd);
                double c = cos(ang), s = sin(ang);
                float x0 = row[2 * i], x1 = row[2 * i + 1];
                row[2 * i] = (float)(x0 * c - x1 * s);
                row[2 * i + 1] = (float)(x0 * s + x1 * c);
            }
        }
    }
}

static void _matmul_nn_cpu(const float* A, const float* B, float* C,
                           int64_t M, int64_t K, int64_t N) {
    for (int64_t i = 0; i < M; i++)
        for (int64_t j = 0; j < N; j++) {
            float s = 0.0f;
            for (int64_t k = 0; k < K; k++) s += A[i * K + k] * B[k * N + j];
            C[i * N + j] = s;
        }
}

// Prefill attention for one head-slice loop over heads.
// q: [S, heads*hd], kall/vall: [S, kvh*hd] (either fresh K/V or gathered cache
// slices already contiguous per head via caller-provided gather buffers).
static int _attn_prefill(KxModel* m, const float* q, const float* kall, const float* vall,
                         int64_t Sq, int64_t Skv, int64_t pos0, int64_t causal, float* out) {
    int64_t heads = m->n_heads, kvh = m->n_kv_heads, hd = m->head_dim;
    float scale = 1.0f / sqrtf((float)hd);
    if (!_ws_ensure(m, WS_QTMP, Sq * hd) || !_ws_ensure(m, WS_KTMP, Skv * hd) ||
        !_ws_ensure(m, WS_VTMP, Skv * hd) || !_ws_ensure(m, WS_SCORES, Sq * Skv) ||
        !_ws_ensure(m, WS_TMP, Sq * hd))
        return 0;
    float* qh = m->ws[WS_QTMP];
    float* kh = m->ws[WS_KTMP];
    float* vh = m->ws[WS_VTMP];
    float* scores = m->ws[WS_SCORES];
    int64_t group = heads / (kvh > 0 ? kvh : 1);
    for (int64_t h = 0; h < heads; h++) {
        int64_t kvh_idx = kvh > 0 && group > 0 ? h / group : 0;
        for (int64_t t = 0; t < Sq; t++)
            memcpy(qh + t * hd, q + (t * heads + h) * hd, (size_t)hd * sizeof(float));
        for (int64_t t = 0; t < Skv; t++) {
            memcpy(kh + t * hd, kall + (t * kvh + kvh_idx) * hd, (size_t)hd * sizeof(float));
            memcpy(vh + t * hd, vall + (t * kvh + kvh_idx) * hd, (size_t)hd * sizeof(float));
        }
        if (kx_metal_matmul_f32 != NULL &&
            kx_metal_matmul_f32((uint32_t)Sq, (uint32_t)hd, (uint32_t)Skv, qh, kh, scores, 1)) {
            // ok
        } else {
            _matmul_tb_cpu(qh, kh, NULL, scores, Sq, hd, Skv, 0);
        }
        for (int64_t i = 0; i < Sq; i++) {
            float* row = scores + i * Skv;
            float mx = -1e30f;
            int64_t gpos = pos0 + i;
            for (int64_t j = 0; j < Skv; j++) {
                row[j] *= scale;
                if (m->attn_softcap > 0.0f) row[j] = m->attn_softcap * tanhf(row[j] / m->attn_softcap);
                if (causal && j > gpos) row[j] = -1e30f;
                if (row[j] > mx) mx = row[j];
            }
            float se = 0.0f;
            for (int64_t j = 0; j < Skv; j++) { row[j] = expf(row[j] - mx); se += row[j]; }
            float inv = se > 0.0f ? 1.0f / se : 0.0f;
            for (int64_t j = 0; j < Skv; j++) row[j] *= inv;
        }
        float* oh = m->ws[WS_TMP];
        if (kx_metal_matmul_f32 != NULL &&
            kx_metal_matmul_f32((uint32_t)Sq, (uint32_t)Skv, (uint32_t)hd, scores, vh, oh, 0)) {
            // ok
        } else {
            _matmul_nn_cpu(scores, vh, oh, Sq, Skv, hd);
        }
        for (int64_t t = 0; t < Sq; t++)
            memcpy(out + (t * heads + h) * hd, oh + t * hd, (size_t)hd * sizeof(float));
    }
    return 1;
}

static int _decoder_layer(KxModel* m, int64_t li, float* xbuf, int64_t S, int64_t pos0) {
    KxLayer* L = &m->layers[li];
    int64_t H = m->hidden;
    if (!_ws_ensure(m, WS_H, S * H) || !_ws_ensure(m, WS_Q, S * m->n_heads * m->head_dim) ||
        !_ws_ensure(m, WS_K, S * m->n_kv_heads * m->head_dim) ||
        !_ws_ensure(m, WS_V, S * m->n_kv_heads * m->head_dim) ||
        !_ws_ensure(m, WS_ATTN, S * m->n_heads * m->head_dim) ||
        !_ws_ensure(m, WS_GATE, S * m->inter) || !_ws_ensure(m, WS_UP, S * m->inter) ||
        !_ws_ensure(m, WS_FF, S * m->inter) || !_ws_ensure(m, WS_TMP, S * H))
        return 0;
    float* h = m->ws[WS_H];
    float* q = m->ws[WS_Q];
    float* knew = m->ws[WS_K];
    float* vnew = m->ws[WS_V];
    float* attn = m->ws[WS_ATTN];
    float* tmp = m->ws[WS_TMP];
    _rmsnorm_rows(xbuf, L->ln1, h, S, H, m->rms_eps);
    if (!_linear_apply(&L->q, h, q, S, 0)) return 0;
    if (!_linear_apply(&L->k, h, knew, S, 0)) return 0;
    if (!_linear_apply(&L->v, h, vnew, S, 0)) return 0;
    if (L->q_norm) _rmsnorm_rows(q, L->q_norm, q, S * m->n_heads, m->head_dim, m->rms_eps);
    if (L->k_norm) _rmsnorm_rows(knew, L->k_norm, knew, S * m->n_kv_heads, m->head_dim, m->rms_eps);
    _rope_buf(q, S, m->n_heads, m->head_dim, pos0, m->rope_theta, m->rope_partial_pct);
    _rope_buf(knew, S, m->n_kv_heads, m->head_dim, pos0, m->rope_theta, m->rope_partial_pct);
    int64_t kvd = m->n_kv_heads * m->head_dim;
    for (int64_t t = 0; t < S; t++) {
        if (!_kv_append(m->kv, li, pos0 + t, knew + t * kvd, vnew + t * kvd)) return 0;
    }
    int64_t cur_len = pos0 + S;
    if (S == 1) {
        // decode: single query against cached K/V per head
        if (!_ws_ensure(m, WS_KTMP, cur_len * m->head_dim) ||
            !_ws_ensure(m, WS_VTMP, cur_len * m->head_dim) ||
            !_ws_ensure(m, WS_SCORES, cur_len))
            return 0;
        float* kh = m->ws[WS_KTMP];
        float* vh = m->ws[WS_VTMP];
        float* scores = m->ws[WS_SCORES];
        float scale = 1.0f / sqrtf((float)m->head_dim);
        int64_t group = m->n_heads / (m->n_kv_heads > 0 ? m->n_kv_heads : 1);
        for (int64_t hd_i = 0; hd_i < m->n_heads; hd_i++) {
            int64_t kvh_idx = group > 0 ? hd_i / group : 0;
            if (!_kv_gather_head(m->kv, li, kvh_idx, m->head_dim, cur_len, 1, kh)) return 0;
            if (!_kv_gather_head(m->kv, li, kvh_idx, m->head_dim, cur_len, 0, vh)) return 0;
            const float* qrow = q + hd_i * m->head_dim;
            if (kx_metal_gemv_f32 != NULL &&
                kx_metal_gemv_f32((uint32_t)cur_len, (uint32_t)m->head_dim, kh, qrow, NULL, scores, 0)) {
                // ok
            } else {
                for (int64_t t = 0; t < cur_len; t++) {
                    float s = 0.0f;
                    for (int64_t d = 0; d < m->head_dim; d++) s += kh[t * m->head_dim + d] * qrow[d];
                    scores[t] = s;
                }
            }
            float mx = -1e30f;
            for (int64_t t = 0; t < cur_len; t++) {
                scores[t] *= scale;
                if (m->attn_softcap > 0.0f) scores[t] = m->attn_softcap * tanhf(scores[t] / m->attn_softcap);
                if (scores[t] > mx) mx = scores[t];
            }
            float se = 0.0f;
            for (int64_t t = 0; t < cur_len; t++) { scores[t] = expf(scores[t] - mx); se += scores[t]; }
            float inv = se > 0.0f ? 1.0f / se : 0.0f;
            float* orow = attn + hd_i * m->head_dim;
            for (int64_t d = 0; d < m->head_dim; d++) orow[d] = 0.0f;
            for (int64_t t = 0; t < cur_len; t++) {
                float wgt = scores[t] * inv;
                if (wgt == 0.0f) continue;
                for (int64_t d = 0; d < m->head_dim; d++) orow[d] += wgt * vh[t * m->head_dim + d];
            }
        }
    } else {
        if (!_ws_ensure(m, WS_KALL, cur_len * kvd) || !_ws_ensure(m, WS_VALL, cur_len * kvd))
            return 0;
        float* kall = m->ws[WS_KALL];
        float* vall = m->ws[WS_VALL];
        for (int64_t p = 0; p < cur_len; p++) {
            const float* kr = _kv_row(m->kv, li, p, 1);
            const float* vr = _kv_row(m->kv, li, p, 0);
            if (!kr || !vr) return 0;
            memcpy(kall + p * kvd, kr, (size_t)kvd * sizeof(float));
            memcpy(vall + p * kvd, vr, (size_t)kvd * sizeof(float));
        }
        if (!_attn_prefill(m, q, kall, vall, S, cur_len, pos0, 1, attn)) return 0;
    }
    if (!_linear_apply(&L->o, attn, tmp, S, 0)) return 0;
    if (m->parallel_res) {
        // Falcon-style: MLP reads the same ln1 output as attention;
        // both residuals add into the stream. Single norm per layer.
        float* gate = m->ws[WS_GATE];
        float* up = m->ws[WS_UP];
        float* ff = m->ws[WS_FF];
        if (!_linear_apply(&L->gate, h, gate, S, 0)) return 0;
        if (!_linear_apply(&L->up, h, up, S, 0)) return 0;
        for (int64_t i = 0; i < S * m->inter; i++)
            ff[i] = _act_f(gate[i], AG_SILU) * up[i];
        if (!_ws_ensure(m, WS_QTMP, S * H)) return 0;
        float* downout = m->ws[WS_QTMP];
        if (!_linear_apply(&L->down, ff, downout, S, 0)) return 0;
        for (int64_t i = 0; i < S * H; i++) xbuf[i] += tmp[i] + downout[i];
        return 1;
    }
    for (int64_t i = 0; i < S * H; i++) xbuf[i] += tmp[i];
    _rmsnorm_rows(xbuf, L->ln2, h, S, H, m->rms_eps);
    if (m->n_experts > 0) {
        int64_t E = m->n_experts, TOPK = m->moe_topk;
        if (TOPK < 1) TOPK = 1;
        if (E > 1024) { _set_err("moe: too many experts"); return 0; }
        if (!_ws_ensure(m, WS_SCORES, S * E)) return 0;
        float* rlog = m->ws[WS_SCORES];
        if (!_linear_apply(&L->router, h, rlog, S, 0)) return 0;
        for (int64_t t = 0; t < S; t++) {
            float* row = rlog + t * E;
            float mx = row[0];
            for (int64_t e = 1; e < E; e++) if (row[e] > mx) mx = row[e];
            float se = 0.0f;
            for (int64_t e = 0; e < E; e++) { row[e] = expf(row[e] - mx); se += row[e]; }
            float inv = se > 0.0f ? 1.0f / se : 0.0f;
            for (int64_t e = 0; e < E; e++) row[e] *= inv;
        }
        int64_t need = S * TOPK;
        if (need > m->cap_sample) {
            float* nb = (float*)realloc(m->sample_buf, (size_t)need * sizeof(float));
            int64_t* ni = (int64_t*)realloc(m->sample_idx, (size_t)need * sizeof(int64_t));
            if (!nb || !ni) { free(nb ? nb : m->sample_buf); return 0; }
            m->sample_buf = nb; m->sample_idx = ni; m->cap_sample = need; m->cap_idx = need;
        }
        int64_t* topk_idx = m->sample_idx;
        float* topk_w = m->sample_buf;
        for (int64_t t = 0; t < S; t++) {
            float* row = rlog + t * E;
            int64_t used[1024];
            for (int64_t e = 0; e < E; e++) used[e] = 0;
            double wsum = 0.0;
            for (int64_t kk = 0; kk < TOPK; kk++) {
                int64_t best = -1;
                for (int64_t e = 0; e < E; e++) {
                    if (used[e]) continue;
                    if (best < 0 || row[e] > row[best]) best = e;
                }
                if (best < 0) break;
                used[best] = 1;
                topk_idx[t * TOPK + kk] = best;
                topk_w[t * TOPK + kk] = row[best];
                wsum += row[best];
            }
            if (m->moe_norm_topk && wsum > 0.0) {
                for (int64_t kk = 0; kk < TOPK; kk++) topk_w[t * TOPK + kk] = (float)(topk_w[t * TOPK + kk] / wsum);
            }
        }
        for (int64_t e = 0; e < E; e++) {
            int64_t rows_sel[4096];
            float wsel[4096];
            int64_t cnt = 0;
            for (int64_t t = 0; t < S; t++) {
                for (int64_t kk = 0; kk < TOPK; kk++) {
                    if (topk_idx[t * TOPK + kk] == e) {
                        if (cnt >= 4096) { _set_err("moe: too many rows for expert"); return 0; }
                        rows_sel[cnt] = t;
                        wsel[cnt] = topk_w[t * TOPK + kk];
                        cnt++;
                    }
                }
            }
            if (cnt == 0) continue;
            if (!_ws_ensure(m, WS_GATE, cnt * H) || !_ws_ensure(m, WS_UP, cnt * m->inter) ||
                !_ws_ensure(m, WS_FF, cnt * m->inter) || !_ws_ensure(m, WS_TMP, cnt * H))
                return 0;
            float* gathered = m->ws[WS_GATE];
            float* gout = m->ws[WS_UP];
            float* uout = m->ws[WS_FF];
            float* dout = m->ws[WS_TMP];
            for (int64_t r = 0; r < cnt; r++)
                memcpy(gathered + r * H, h + rows_sel[r] * H, (size_t)H * sizeof(float));
            // gathered lives in WS_GATE; gate/up outputs must not alias it:
            // _linear_apply reads input fully before writing out (separate bufs).
            if (!_linear_apply(&L->exp_gate[e], gathered, gout, cnt, 0)) return 0;
            if (!_linear_apply(&L->exp_up[e], gathered, uout, cnt, 0)) return 0;
            for (int64_t i = 0; i < cnt * m->inter; i++)
                uout[i] = _act_f(gout[i], AG_SILU) * uout[i];
            if (!_linear_apply(&L->exp_down[e], uout, dout, cnt, 0)) return 0;
            for (int64_t r = 0; r < cnt; r++) {
                float wgt = wsel[r];
                float* dst = xbuf + rows_sel[r] * H;
                const float* src = dout + r * H;
                for (int64_t j = 0; j < H; j++) dst[j] += wgt * src[j];
            }
        }
        return 1;
    }
    float* gate = m->ws[WS_GATE];
    float* up = m->ws[WS_UP];
    float* ff = m->ws[WS_FF];
    if (!_linear_apply(&L->gate, h, gate, S, 0)) return 0;
    if (!_linear_apply(&L->up, h, up, S, 0)) return 0;
    for (int64_t i = 0; i < S * m->inter; i++)
        ff[i] = _act_f(gate[i], AG_SILU) * up[i];
    if (!_linear_apply(&L->down, ff, tmp, S, 0)) return 0;
    for (int64_t i = 0; i < S * H; i++) xbuf[i] += tmp[i];
    return 1;
}

static int _decoder_forward(KxModel* m, const int64_t* ids, int64_t S, int64_t pos0,
                            float* hidden_out, float* logits_out) {
    int64_t H = m->hidden;
    if (!_ws_ensure(m, WS_X, S * H)) return 0;
    float* x = m->ws[WS_X];
    for (int64_t t = 0; t < S; t++) {
        int64_t id = ids[t];
        if (id < 0 || id >= m->embed_rows) id = 0;
        memcpy(x + t * H, m->embed + id * H, (size_t)H * sizeof(float));
        if (m->embed_scale != 1.0f)
            for (int64_t j = 0; j < H; j++) x[t * H + j] *= m->embed_scale;
    }
    for (int64_t li = 0; li < m->n_layers; li++) {
        if (!_decoder_layer(m, li, x, S, pos0)) return 0;
    }
    if (hidden_out || logits_out) {
        if (!_ws_ensure(m, WS_H, S * H)) return 0;
        _rmsnorm_rows(x, m->final_norm, m->ws[WS_H], S, H, m->rms_eps);
        if (hidden_out) memcpy(hidden_out, m->ws[WS_H], (size_t)(S * H) * sizeof(float));
        if (logits_out) {
            if (!_ws_ensure(m, WS_TMP, H)) return 0;
            memcpy(m->ws[WS_TMP], m->ws[WS_H] + (S - 1) * H, (size_t)H * sizeof(float));
            if (!_linear_apply(&m->lm, m->ws[WS_TMP], logits_out, 1, 0)) return 0;
            if (m->final_softcap > 0.0f) {
                float c = m->final_softcap;
                for (int64_t j = 0; j < m->vocab; j++)
                    logits_out[j] = c * tanhf(logits_out[j] / c);
            }
        }
    }
    return 1;
}

static int _encoder_forward(KxModel* m, const int64_t* ids, int64_t S, float* hidden_out) {
    int64_t H = m->hidden;
    if (!_ws_ensure(m, WS_X, S * H) || !_ws_ensure(m, WS_H, S * H) ||
        !_ws_ensure(m, WS_Q, S * m->n_heads * m->head_dim) ||
        !_ws_ensure(m, WS_K, S * m->n_kv_heads * m->head_dim) ||
        !_ws_ensure(m, WS_V, S * m->n_kv_heads * m->head_dim) ||
        !_ws_ensure(m, WS_ATTN, S * H) || !_ws_ensure(m, WS_GATE, S * m->inter) ||
        !_ws_ensure(m, WS_FF, S * m->inter) || !_ws_ensure(m, WS_TMP, S * H))
        return 0;
    float* x = m->ws[WS_X];
    for (int64_t t = 0; t < S; t++) {
        int64_t id = ids[t];
        if (id < 0 || id >= m->embed_rows) id = 0;
        memcpy(x + t * H, m->embed + id * H, (size_t)H * sizeof(float));
        if (m->pos_emb && t < m->pos_rows)
            for (int64_t j = 0; j < H; j++) x[t * H + j] += m->pos_emb[t * H + j];
    }
    for (int64_t li = 0; li < m->n_layers; li++) {
        KxLayer* L = &m->layers[li];
        float* q = m->ws[WS_Q];
        float* knew = m->ws[WS_K];
        float* vnew = m->ws[WS_V];
        float* attn = m->ws[WS_ATTN];
        float* tmp = m->ws[WS_TMP];
        if (!_linear_apply(&L->q, x, q, S, 0)) return 0;
        if (!_linear_apply(&L->k, x, knew, S, 0)) return 0;
        if (!_linear_apply(&L->v, x, vnew, S, 0)) return 0;
        if (!_attn_prefill(m, q, knew, vnew, S, S, 0, 0, attn)) return 0;
        if (!_linear_apply(&L->o, attn, tmp, S, 0)) return 0;
        for (int64_t i = 0; i < S * H; i++) x[i] += tmp[i];
        _layernorm_rows(x, L->ln1, L->ln1b, m->ws[WS_H], S, H, m->rms_eps);
        memcpy(x, m->ws[WS_H], (size_t)(S * H) * sizeof(float)); // post-LN: stream becomes LN output
        // ff via gate slot as fc1 with gelu, down as fc2
        if (!_linear_apply(&L->gate, m->ws[WS_H], m->ws[WS_GATE], S, AG_GELU)) return 0;
        if (!_linear_apply(&L->down, m->ws[WS_GATE], tmp, S, 0)) return 0;
        for (int64_t i = 0; i < S * H; i++) x[i] += tmp[i];
        _layernorm_rows(x, L->ln2, L->ln2b, m->ws[WS_H], S, H, m->rms_eps);
        memcpy(x, m->ws[WS_H], (size_t)(S * H) * sizeof(float));
    }
    // mean pooling over tokens
    for (int64_t j = 0; j < H; j++) {
        double s = 0.0;
        for (int64_t t = 0; t < S; t++) s += x[t * H + j];
        hidden_out[j] = (float)(s / (double)(S > 0 ? S : 1));
    }
    return 1;
}

// ---- sampling ---------------------------------------------------------------------------

static int _idx_cmp_desc(const void* a, const void* b) {
    static const float* _probs = NULL;
    (void)_probs;
    const int64_t ia = *(const int64_t*)a, ib = *(const int64_t*)b;
    extern const float* _kx_sort_probs;
    float pa = _kx_sort_probs[ia], pb = _kx_sort_probs[ib];
    if (pa < pb) return 1;
    if (pa > pb) return -1;
    return 0;
}
const float* _kx_sort_probs = NULL;

static int _sample_token(KxModel* m, const float* logits, int64_t n,
                         const KxSampleParams* sp,
                         const int64_t* recent, int64_t n_recent,
                         uint64_t* rng) {
    if (n <= m->cap_sample) {
        // use existing buffer below
    }
    if (n > m->cap_sample) {
        float* nb = (float*)realloc(m->sample_buf, (size_t)n * sizeof(float));
        int64_t* ni = (int64_t*)realloc(m->sample_idx, (size_t)n * sizeof(int64_t));
        if (!nb || !ni) { free(nb ? nb : m->sample_buf); return 0; }
        m->sample_buf = nb;
        m->sample_idx = ni;
        m->cap_sample = n;
        m->cap_idx = n;
    }
    float* buf = m->sample_buf;
    memcpy(buf, logits, (size_t)n * sizeof(float));
    float penalty = sp ? sp->repeat_penalty : 1.0f;
    if (penalty != 1.0f && recent) {
        for (int64_t i = 0; i < n_recent; i++) {
            int64_t id = recent[i];
            if (id < 0 || id >= n) continue;
            int dup = 0;
            for (int64_t q = 0; q < i; q++) if (recent[q] == id) { dup = 1; break; }
            if (dup) continue;
            buf[id] = buf[id] > 0.0f ? buf[id] / penalty : buf[id] * penalty;
        }
    }
    float temp = sp ? sp->temperature : 0.0f;
    if (temp <= 0.0f) {
        int64_t best = 0;
        for (int64_t i = 1; i < n; i++) if (buf[i] > buf[best]) best = i;
        return best;
    }
    float mx = -1e30f;
    for (int64_t i = 0; i < n; i++) { buf[i] /= temp; if (buf[i] > mx) mx = buf[i]; }
    double sum = 0.0;
    for (int64_t i = 0; i < n; i++) { buf[i] = expf(buf[i] - mx); sum += buf[i]; }
    if (sum <= 0.0) return 0;
    int64_t* idx = m->sample_idx;
    for (int64_t i = 0; i < n; i++) idx[i] = i;
    int64_t kept = n;
    int64_t top_k = sp ? sp->top_k : 0;
    float top_p = sp ? sp->top_p : 1.0f;
    if (top_k > 0 && top_k < n) {
        // quickselect partition (descending by prob) - iterative nth via
        // simple repeated partition on index array
        int64_t lo = 0, hi = n - 1, target = top_k - 1;
        while (lo < hi) {
            float pivot = buf[idx[(lo + hi) / 2]];
            int64_t i = lo, j = hi;
            while (i <= j) {
                while (buf[idx[i]] > pivot) i++;
                while (buf[idx[j]] < pivot) j--;
                if (i <= j) {
                    int64_t tmp = idx[i]; idx[i] = idx[j]; idx[j] = tmp;
                    i++; j--;
                }
            }
            if (target <= j) hi = j;
            else if (target >= i) lo = i;
            else break;
        }
        kept = top_k;
    }
    if (top_p < 1.0f) {
        _kx_sort_probs = buf;
        qsort(idx, (size_t)kept, sizeof(int64_t), _idx_cmp_desc);
        double cum = 0.0;
        int64_t cut = kept;
        for (int64_t i = 0; i < kept; i++) {
            cum += (double)buf[idx[i]] / sum;
            if (cum >= (double)top_p) { cut = i + 1; break; }
        }
        kept = cut;
    }
    double total = 0.0;
    for (int64_t i = 0; i < kept; i++) total += buf[idx[i]];
    if (total <= 0.0) return idx[0];
    double r = _rng_uniform(rng) * total;
    for (int64_t i = 0; i < kept; i++) {
        r -= buf[idx[i]];
        if (r <= 0.0) return idx[i];
    }
    return idx[kept - 1];
}


// ---- prefix KV snapshot + generation core -----------------------------------------

static int _kv_save_prefix(KxModel* m, const int64_t* ids, int64_t len) {
    if (len <= 0 || !m->kv) return 0;
    int64_t kvd = m->n_kv_heads * m->head_dim;
    __uint128_t bytes = (__uint128_t)m->n_layers * (uint64_t)len * (uint64_t)kvd * 8;
    if (bytes > (uint64_t)(m->kv->budget_bytes / 2)) return 0;
    float* k = (float*)malloc((size_t)(m->n_layers * len * kvd) * sizeof(float));
    float* v = (float*)malloc((size_t)(m->n_layers * len * kvd) * sizeof(float));
    int64_t* idcopy = (int64_t*)malloc((size_t)len * sizeof(int64_t));
    if (!k || !v || !idcopy) { free(k); free(v); free(idcopy); return 0; }
    for (int64_t l = 0; l < m->n_layers; l++) {
        for (int64_t p = 0; p < len; p++) {
            const float* kr = _kv_row(m->kv, l, p, 1);
            const float* vr = _kv_row(m->kv, l, p, 0);
            if (!kr || !vr) { free(k); free(v); free(idcopy); return 0; }
            memcpy(k + (l * len + p) * kvd, kr, (size_t)kvd * sizeof(float));
            memcpy(v + (l * len + p) * kvd, vr, (size_t)kvd * sizeof(float));
        }
    }
    memcpy(idcopy, ids, (size_t)len * sizeof(int64_t));
    free(m->prefix_ids); free(m->prefix_k); free(m->prefix_v);
    m->prefix_ids = idcopy;
    m->prefix_k = k;
    m->prefix_v = v;
    m->prefix_len = len;
    return 1;
}

static int _kv_restore_prefix(KxModel* m, int64_t reuse) {
    if (reuse <= 0) return 1;
    int64_t kvd = m->n_kv_heads * m->head_dim;
    for (int64_t l = 0; l < m->n_layers; l++) {
        for (int64_t p = 0; p < reuse; p++) {
            const float* kr = m->prefix_k + (l * m->prefix_len + p) * kvd;
            const float* vr = m->prefix_v + (l * m->prefix_len + p) * kvd;
            if (!_kv_append(m->kv, l, p, kr, vr)) return 0;
        }
    }
    m->kv->cur_len = reuse;
    return 1;
}

static int _generate_core(KxModel* m, const int64_t* prompt_ids, int64_t n_prompt,
                          int64_t max_new, const KxSampleParams* sp,
                          IdBuf* gen_out, KxStreamCb cb, void* user) {
    if (m->is_encoder) { _set_err("generate is not supported for encoder models (use embed)"); return 0; }
    if (n_prompt <= 0 || max_new <= 0) { _set_err("empty prompt or max_tokens"); return 0; }
    if (n_prompt + max_new > m->ctx_len + 1) {
        _set_err("prompt + max_tokens exceeds model context length");
        return 0;
    }
    _kv_reset(m->kv);
    int64_t reuse = 0;
    if (m->prefix_ids && m->prefix_len > 0) {
        while (reuse < m->prefix_len && reuse < n_prompt && m->prefix_ids[reuse] == prompt_ids[reuse]) reuse++;
        if (reuse >= n_prompt) reuse = n_prompt - 1;
        if (reuse > 0 && !_kv_restore_prefix(m, reuse)) {
            _kv_reset(m->kv);
            reuse = 0;
        }
    }
    if (!_ws_ensure(m, WS_LOGITS, m->vocab)) return 0;
    float* logits = m->ws[WS_LOGITS];
    int64_t t_prefill0 = _now_ns();
    int64_t pos = reuse;
    if (pos < n_prompt) {
        if (!_decoder_forward(m, prompt_ids + pos, n_prompt - pos, pos, NULL, logits)) {
            _set_err("prefill forward failed (KV budget exceeded?)");
            return 0;
        }
        pos = n_prompt;
    }
    int64_t t_prefill1 = _now_ns();
    m->last_ttft_ms = (double)(t_prefill1 - t_prefill0) / 1e6;
    m->last_prefill_ms = m->last_ttft_ms;
    m->kv->cur_len = pos;

    IdBuf all;
    memset(&all, 0, sizeof(all));
    for (int64_t i = 0; i < n_prompt; i++) _ids_push(&all, prompt_ids[i]);

    uint64_t rng = sp && sp->seed ? sp->seed : 0x9E3779B97F4A7C15ULL ^ (uint64_t)n_prompt;
    int64_t steps = 0;
    for (int64_t step = 0; step < max_new; step++) {
        int64_t rep_n = sp ? sp->repeat_last_n : 0;
        const int64_t* recent = NULL;
        int64_t n_recent = 0;
        if (rep_n > 0 && all.n > 0) {
            n_recent = rep_n < all.n ? rep_n : all.n;
            recent = all.data + (all.n - n_recent);
        }
        int64_t tok = _sample_token(m, logits, m->vocab, sp, recent, n_recent, &rng);
        if (tok == m->tok->eos_id && m->tok->eos_id >= 0) break;
        _ids_push(gen_out, tok);
        _ids_push(&all, tok);
        steps++;
        if (cb) {
            char* piece = _tok_decode(m->tok, &tok, 1);
            cb(piece ? piece : "", tok, user);
            free(piece);
        }
        if (step + 1 >= max_new) break;
        int64_t pos1 = n_prompt + steps - 1;
        if (!_decoder_forward(m, &tok, 1, pos1, NULL, logits)) {
            _set_err("decode forward failed (KV budget exceeded?)");
            free(all.data);
            return 0;
        }
        m->kv->cur_len = pos1 + 1;
    }
    m->last_gen_tokens = gen_out->n;
    m->last_decode_ms = 0.0;
    {
        int64_t snap_len = m->kv->cur_len;
        if (snap_len > all.n) snap_len = all.n;
        if (snap_len > 0) _kv_save_prefix(m, all.data, snap_len);
    }
    free(all.data);
    return 1;
}

char* kx_model_generate(KxModel* m, const char* prompt, int64_t max_tokens,
                        const KxSampleParams* sp) {
    if (!m || !prompt) { _set_err("generate: bad args"); return NULL; }
    int64_t t0 = _now_ns();
    int64_t n_ids = 0;
    int64_t* ids = kx_model_encode(m, prompt, &n_ids);
    if (!ids) { _set_err("tokenize failed"); return NULL; }
    IdBuf gen;
    memset(&gen, 0, sizeof(gen));
    int ok = _generate_core(m, ids, n_ids, max_tokens, sp, &gen, NULL, NULL);
    free(ids);
    int64_t t1 = _now_ns();
    m->last_decode_ms = (double)(t1 - t0) / 1e6 - m->last_prefill_ms;
    if (m->last_decode_ms < 0) m->last_decode_ms = 0.0;
    if (!ok) { free(gen.data); return NULL; }
    char* text = _tok_decode(m->tok, gen.data, gen.n);
    free(gen.data);
    if (!text) _set_err("decode failed");
    return text;
}

int kx_model_generate_stream(KxModel* m, const char* prompt, int64_t max_tokens,
                             const KxSampleParams* sp, KxStreamCb cb, void* user) {
    if (!m || !prompt || !cb) { _set_err("generate_stream: bad args"); return 0; }
    int64_t n_ids = 0;
    int64_t* ids = kx_model_encode(m, prompt, &n_ids);
    if (!ids) return 0;
    IdBuf gen;
    memset(&gen, 0, sizeof(gen));
    int ok = _generate_core(m, ids, n_ids, max_tokens, sp, &gen, cb, user);
    free(ids);
    free(gen.data);
    return ok;
}

void* kx_model_logits(KxModel* m, const char* prompt) {
    if (!m || !prompt) { _set_err("logits: bad args"); return NULL; }
    int64_t n_ids = 0;
    int64_t* ids = kx_model_encode(m, prompt, &n_ids);
    if (!ids || n_ids <= 0) { free(ids); _set_err("logits: empty prompt"); return NULL; }
    if (m->is_encoder) {
        free(ids);
        return kx_model_embed(m, prompt);
    }
    _kv_reset(m->kv);
    if (!_ws_ensure(m, WS_LOGITS, m->vocab)) { free(ids); return NULL; }
    int okf = _decoder_forward(m, ids, n_ids, 0, NULL, m->ws[WS_LOGITS]);
    free(ids);
    if (!okf) { _set_err("logits forward failed"); return NULL; }
    m->kv->cur_len = 0;
    void* t = flt_create_f32_1d(m->vocab);
    if (!t) return NULL;
    memcpy(((FlintTensor*)t)->data32, m->ws[WS_LOGITS], (size_t)m->vocab * sizeof(float));
    return t;
}

void* kx_model_embed(KxModel* m, const char* text) {
    if (!m || !text) { _set_err("embed: bad args"); return NULL; }
    int64_t n_ids = 0;
    int64_t* ids = kx_model_encode(m, text, &n_ids);
    if (!ids || n_ids <= 0) { free(ids); _set_err("embed: empty text"); return NULL; }
    float* pooled = (float*)calloc((size_t)m->hidden, sizeof(float));
    if (!pooled) { free(ids); return NULL; }
    int ok = 0;
    if (m->is_encoder) {
        ok = _encoder_forward(m, ids, n_ids, pooled);
    } else {
        float* hidden = (float*)malloc((size_t)(n_ids * m->hidden) * sizeof(float));
        if (hidden) {
            _kv_reset(m->kv);
            ok = _decoder_forward(m, ids, n_ids, 0, hidden, NULL);
            if (ok) {
                for (int64_t t = 0; t < n_ids; t++)
                    for (int64_t j = 0; j < m->hidden; j++)
                        pooled[j] += hidden[t * m->hidden + j] / (float)n_ids;
            }
            free(hidden);
            m->kv->cur_len = 0;
        }
    }
    free(ids);
    if (!ok) { free(pooled); _set_err("embed forward failed"); return NULL; }
    void* t = flt_create_f32_1d(m->hidden);
    if (!t) { free(pooled); return NULL; }
    memcpy(((FlintTensor*)t)->data32, pooled, (size_t)m->hidden * sizeof(float));
    free(pooled);
    return t;
}

int64_t* kx_model_encode(KxModel* m, const char* text, int64_t* n_out) {
    if (!m || !text || !n_out) return NULL;
    return _tok_encode(m->tok, text, n_out);
}
char* kx_model_decode(KxModel* m, const int64_t* ids, int64_t n) {
    if (!m || !ids) return NULL;
    return _tok_decode(m->tok, ids, n);
}

// Standalone tokenizer.json decode for model families that carry
// their own tokenizer but no KxModel (Whisper, flint_models.c).
// Loads <dir>/tokenizer.json fresh, decodes, frees the tokenizer.
// Returns owned text (kx_str_free) or NULL with kx_last_error set.
char* kx_tokenizer_decode_dir(const char* dir, const int64_t* ids, int64_t n) {
    if (!dir || !*dir || !ids || n < 0) { _set_err("tokenizer decode: bad args"); return NULL; }
    char tokpath[4096];
    struct stat st;
    if (stat(dir, &st) == 0 && S_ISDIR(st.st_mode)) snprintf(tokpath, sizeof(tokpath), "%s/tokenizer.json", dir);
    else {
        char parent[4096];
        const char* slash = strrchr(dir, '/');
        if (!slash) snprintf(parent, sizeof(parent), ".");
        else {
            size_t dn = (size_t)(slash - dir);
            if (dn == 0) dn = 1;
            if (dn >= sizeof(parent)) dn = sizeof(parent) - 1;
            memcpy(parent, dir, dn);
            parent[dn] = '\0';
        }
        snprintf(tokpath, sizeof(tokpath), "%s/tokenizer.json", parent);
    }
    if (access(tokpath, F_OK) != 0) {
        _set_errf("no tokenizer.json in model directory (%s)", tokpath);
        return NULL;
    }
    Tokenizer* tk = _tok_load_json(tokpath);
    if (!tk) {
        _set_errf("cannot load tokenizer: %s", tokpath);
        return NULL;
    }
    char* out = _tok_decode(tk, ids, n);
    _tok_free(tk);
    if (!out) _set_err("tokenizer decode failed");
    return out;
}

const char* kx_model_info(KxModel* m) {
    if (!m) return "";
    snprintf(m->info_buf, sizeof(m->info_buf),
             "arch=%s format=%s layers=%lld hidden=%lld heads=%lld kv_heads=%lld vocab=%lld ctx=%lld quant=%s weights=%lldB device=%s",
             m->arch, m->format, (long long)m->n_layers, (long long)m->hidden,
             (long long)m->n_heads, (long long)m->n_kv_heads, (long long)m->vocab,
             (long long)m->ctx_len, m->quant_mode ? m->quant_mode : "none",
             (long long)m->weight_bytes,
             (kx_metal_available && kx_metal_available()) ? "metal" : "cpu");
    return m->info_buf;
}
const char* kx_model_profile(KxModel* m) {
    if (!m) return "";
    double tps = 0.0;
    if (m->last_decode_ms > 0.0 && m->last_gen_tokens > 0)
        tps = (double)m->last_gen_tokens / (m->last_decode_ms / 1000.0);
    snprintf(m->profile_buf, sizeof(m->profile_buf),
             "prefill_ms=%.3f ttft_ms=%.3f decode_ms=%.3f tokens=%lld tok_per_sec=%.2f",
             m->last_prefill_ms, m->last_ttft_ms, m->last_decode_ms,
             (long long)m->last_gen_tokens, tps);
    return m->profile_buf;
}
int64_t kx_model_memory_bytes(KxModel* m) {
    if (!m) return 0;
    int64_t extra = 0;
    if (m->kv) extra += m->kv->used_bytes;
    if (m->prefix_len > 0 && m->prefix_k)
        extra += m->n_layers * m->prefix_len * m->n_kv_heads * m->head_dim * 8;
    return m->weight_bytes + extra;
}

void kx_str_free(char* s) { free(s); }


// ---- weight loading ---------------------------------------------------------------------

static int _info_to_f32(const KxTensorInfo* ti, float** out, int64_t* numel_out) {
    __uint128_t numel = 1;
    for (int64_t d = 0; d < ti->ndim; d++) {
        if (ti->shape[d] < 0) return 0;
        numel *= (uint64_t)ti->shape[d];
    }
    if (ti->ndim == 0) numel = 1;
    if (numel > ((__uint128_t)1 << 40)) return 0;
    float* buf = (float*)malloc((size_t)(numel > 0 ? numel : 1) * sizeof(float));
    if (!buf) return 0;
    const void* s = ti->data;
    switch (ti->dtype) {
        case KXDT_F32: memcpy(buf, s, (size_t)numel * 4); break;
        case KXDT_F16: case KXDT_BF16: case KXDT_Q8_0: case KXDT_Q4_0: case KXDT_Q4_1:
        case KXDT_Q2_K: case KXDT_Q3_K: case KXDT_Q4_K: case KXDT_Q5_K: case KXDT_Q6_K:
            if (!kx_dequant_gguf(s, ti->dtype, buf, (int64_t)numel)) { free(buf); return 0; }
            break;
        case KXDT_I8: { const int8_t* p = (const int8_t*)s; for (uint64_t i = 0; i < numel; i++) buf[i] = (float)p[i]; break; }
        case KXDT_U8: { const uint8_t* p = (const uint8_t*)s; for (uint64_t i = 0; i < numel; i++) buf[i] = (float)p[i]; break; }
        case KXDT_I32: { const int32_t* p = (const int32_t*)s; for (uint64_t i = 0; i < numel; i++) buf[i] = (float)p[i]; break; }
        case KXDT_I64: { const int64_t* p = (const int64_t*)s; for (uint64_t i = 0; i < numel; i++) buf[i] = (float)p[i]; break; }
        case KXDT_F64: { const double* p = (const double*)s; for (uint64_t i = 0; i < numel; i++) buf[i] = (float)p[i]; break; }
        default: free(buf); return 0;
    }
    *out = buf;
    if (numel_out) *numel_out = (int64_t)numel;
    return 1;
}

static const KxTensorInfo* _find_first(KxTensorSource* src, const char* const* names, int nnames, int* idx_out) {
    for (int i = 0; i < nnames; i++) {
        int idx = kx_source_find(src, names[i]);
        if (idx >= 0) {
            if (idx_out) *idx_out = idx;
            return kx_source_tensor(src, idx);
        }
    }
    return NULL;
}

static int _load_linear(KxModel* m, KxLinear* lin, KxTensorSource* src,
                        const char* const* wnames, int nw,
                        const char* const* bnames, int nb,
                        const char* const* snames, int ns,
                        const char* quant_mode, int64_t expect_in, int64_t expect_out) {
    memset(lin, 0, sizeof(*lin));
    const KxTensorInfo* ti = _find_first(src, wnames, nw, NULL);
    if (!ti) {
        _set_errf("missing weight tensor: %s (architecture mapping incomplete)", wnames[0]);
        return 0;
    }
    if (ti->ndim != 2) {
        _set_errf("weight %s is not 2D", ti->name);
        return 0;
    }
    int64_t out_d = ti->shape[0], in_d = ti->shape[1];
    if ((expect_in > 0 && in_d != expect_in) || (expect_out > 0 && out_d != expect_out)) {
        _set_errf("weight %s shape mismatch vs config", ti->name);
        return 0;
    }
    lin->in = in_d;
    lin->out = out_d;
    if (nb > 0) {
        const KxTensorInfo* bt = _find_first(src, bnames, nb, NULL);
        if (bt) {
            float* bb = NULL;
            int64_t bn = 0;
            if (!_info_to_f32(bt, &bb, &bn) || bn != out_d) {
                free(bb);
                _set_errf("bias %s has wrong size", bt->name);
                return 0;
            }
            lin->bias = bb;
            m->weight_bytes += bn * 4;
        }
    }
    int want_q8 = quant_mode && strcmp(quant_mode, "int8") == 0;
    int want_q4 = quant_mode && strcmp(quant_mode, "int4") == 0;
    switch (ti->dtype) {
        case KXDT_BF16: {
            if (want_q8 || want_q4) {
                float* fw = NULL;
                if (!_info_to_f32(ti, &fw, NULL)) { _set_err("weight conversion failed"); return 0; }
                int ok = want_q8
                    ? _quantize_w8(fw, out_d, in_d, (int8_t**)&lin->w, &lin->scale)
                    : _quantize_w4(fw, out_d, in_d, (uint8_t**)&lin->w, &lin->scale);
                free(fw);
                if (!ok) { _set_err("on-load quantization failed (OOM)"); _lin_free(lin); return 0; }
                lin->kind = want_q8 ? KX_LIN_W8 : KX_LIN_W4;
                lin->bytes = (int64_t)ti->nbytes;
            } else {
                float* fw = NULL;
                int64_t rn = 0;
                if (!_info_to_f32(ti, &fw, &rn)) { _set_err("bf16 conversion failed"); return 0; }
                lin->kind = KX_LIN_F32;
                lin->w = fw;
                lin->bytes = rn * 4;
            }
            break;
        }
        case KXDT_F32: case KXDT_F16: {
            if (want_q8 || want_q4) {
                float* fw = NULL;
                if (!_info_to_f32(ti, &fw, NULL)) { _set_err("weight conversion failed"); return 0; }
                int ok = want_q8
                    ? _quantize_w8(fw, out_d, in_d, (int8_t**)&lin->w, &lin->scale)
                    : _quantize_w4(fw, out_d, in_d, (uint8_t**)&lin->w, &lin->scale);
                free(fw);
                if (!ok) { _set_err("on-load quantization failed (OOM)"); _lin_free(lin); return 0; }
                lin->kind = want_q8 ? KX_LIN_W8 : KX_LIN_W4;
                lin->bytes = (int64_t)ti->nbytes;
            } else if (ti->dtype == KXDT_F32) {
                lin->kind = KX_LIN_F32;
                lin->w = malloc((size_t)ti->nbytes);
                if (!lin->w) { _set_err("out of memory"); _lin_free(lin); return 0; }
                memcpy(lin->w, ti->data, (size_t)ti->nbytes);
                lin->bytes = (int64_t)ti->nbytes;
            } else {
                lin->kind = KX_LIN_F16;
                lin->w = malloc((size_t)ti->nbytes);
                if (!lin->w) { _set_err("out of memory"); _lin_free(lin); return 0; }
                memcpy(lin->w, ti->data, (size_t)ti->nbytes);
                lin->bytes = (int64_t)ti->nbytes;
            }
            break;
        }
        case KXDT_I8: {
            const KxTensorInfo* st = snames ? _find_first(src, snames, ns, NULL) : NULL;
            if (!st) {
                _set_errf("int8 weight %s has no scale tensor", ti->name);
                return 0;
            }
            float* sc = NULL;
            int64_t sn = 0;
            if (!_info_to_f32(st, &sc, &sn) || sn != out_d) {
                free(sc);
                _set_err("int8 scale tensor has wrong size");
                return 0;
            }
            lin->kind = KX_LIN_W8;
            lin->scale = sc;
            lin->w = malloc((size_t)ti->nbytes);
            if (!lin->w) { _set_err("out of memory"); _lin_free(lin); return 0; }
            memcpy(lin->w, ti->data, (size_t)ti->nbytes);
            lin->bytes = (int64_t)ti->nbytes + sn * 4;
            break;
        }
        case KXDT_Q2_K: case KXDT_Q3_K: case KXDT_Q4_K: case KXDT_Q5_K: case KXDT_Q6_K: {
            if (in_d % 32 != 0) {
                _set_errf("gguf quantized weight %s width not multiple of 32", ti->name);
                return 0;
            }
            float* fw = NULL;
            int64_t rn = 0;
            if (!_info_to_f32(ti, &fw, &rn)) { _set_err("k-quant dequantize failed"); return 0; }
            if (want_q8 || want_q4) {
                int ok = want_q8
                    ? _quantize_w8(fw, out_d, in_d, (int8_t**)&lin->w, &lin->scale)
                    : _quantize_w4(fw, out_d, in_d, (uint8_t**)&lin->w, &lin->scale);
                free(fw);
                if (!ok) { _set_err("on-load quantization failed (OOM)"); _lin_free(lin); return 0; }
                lin->kind = want_q8 ? KX_LIN_W8 : KX_LIN_W4;
                lin->bytes = (int64_t)ti->nbytes;
            } else {
                lin->kind = KX_LIN_F32;
                lin->w = fw;
                lin->bytes = rn * 4;
            }
            break;
        }
        case KXDT_Q8_0: case KXDT_Q4_0: case KXDT_Q4_1: {
            if (in_d % 32 != 0) {
                _set_errf("gguf quantized weight %s width not multiple of 32", ti->name);
                return 0;
            }
            lin->kind = ti->dtype == KXDT_Q8_0 ? KX_LIN_Q8_0 : ti->dtype == KXDT_Q4_0 ? KX_LIN_Q4_0 : KX_LIN_Q4_1;
            lin->w = malloc((size_t)ti->nbytes);
            if (!lin->w) { _set_err("out of memory"); _lin_free(lin); return 0; }
            memcpy(lin->w, ti->data, (size_t)ti->nbytes);
            lin->bytes = (int64_t)ti->nbytes;
            break;
        }
        default:
            _set_errf("unsupported weight dtype %d for %s", ti->dtype, ti->name);
            return 0;
    }
    m->weight_bytes += lin->bytes;
    return 1;
}

static int _load_vec(KxModel* m, float** out, KxTensorSource* src,
                     const char* const* names, int nnames, int64_t expect_len) {
    const KxTensorInfo* ti = _find_first(src, names, nnames, NULL);
    if (!ti) {
        _set_errf("missing tensor: %s", names[0]);
        return 0;
    }
    float* buf = NULL;
    int64_t n = 0;
    if (!_info_to_f32(ti, &buf, &n)) {
        _set_errf("cannot convert tensor %s to f32", ti->name);
        return 0;
    }
    if (expect_len > 0 && n != expect_len) {
        free(buf);
        _set_errf("tensor %s has wrong length", ti->name);
        return 0;
    }
    *out = buf;
    m->weight_bytes += n * 4;
    return 1;
}

// ---- config -----------------------------------------------------------------------------

static int64_t _cfg_i64(const JVal* cfg, KxTensorSource* src, const char* jkey,
                        const char* gkey, int64_t dflt) {
    if (cfg) {
        const JVal* v = json_obj_get(cfg, jkey);
        if (v && v->type == J_NUM) return (int64_t)v->num;
    }
    // Embedded JSON config (KXCF meta / safetensors __metadata__) uses
    // the JSON keys; GGUF keys are the fallback spelling.
    int64_t r = kx_source_meta_i64(src, jkey, INT64_MIN);
    if (r != INT64_MIN) return r;
    r = kx_source_meta_i64(src, gkey, INT64_MIN);
    if (r != INT64_MIN) return r;
    return dflt;
}
static double _cfg_f64(const JVal* cfg, KxTensorSource* src, const char* jkey,
                       const char* gkey, double dflt) {
    if (cfg) {
        const JVal* v = json_obj_get(cfg, jkey);
        if (v && v->type == J_NUM) return v->num;
    }
    double rj = kx_source_meta_f64(src, jkey, NAN);
    if (!isnan(rj)) return rj;
    return kx_source_meta_f64(src, gkey, dflt);
}
static int _cfg_bool(const JVal* cfg, KxTensorSource* src, const char* jkey,
                     const char* gkey, int dflt) {
    if (cfg) {
        const JVal* v = json_obj_get(cfg, jkey);
        if (v && v->type == J_BOOL) return (int)v->num;
    }
    int64_t rj = kx_source_meta_i64(src, jkey, INT64_MIN);
    if (rj != INT64_MIN) return (int)rj;
    return (int)kx_source_meta_i64(src, gkey, dflt);
}

static void _parent_dir(const char* path, char* buf, size_t cap) {
    const char* slash = strrchr(path, '/');
    if (!slash) { snprintf(buf, cap, "."); return; }
    size_t n = (size_t)(slash - path);
    if (n == 0) n = 1;
    if (n >= cap) n = cap - 1;
    memcpy(buf, path, n);
    buf[n] = '\0';
}

static JVal* _read_json_file(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz <= 0 || sz > (1 << 28)) { fclose(f); return NULL; }
    fseek(f, 0, SEEK_SET);
    char* buf = (char*)malloc((size_t)sz);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return NULL; }
    fclose(f);
    JVal* dom = flint_json_parse_dom(buf, (size_t)sz);
    free(buf);
    return dom;
}

static int _name_contains_ci(const char* s, const char* needle) {
    if (!s || !needle) return 0;
    size_t nl = strlen(needle);
    for (const char* p = s; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i] &&
               (tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i]))) i++;
        if (i == nl) return 1;
    }
    return 0;
}

// LoRA merge for one linear (PEFT naming, unquantized bases only).
static int _lora_merge_linear(KxModel* m, KxLinear* lin, KxTensorSource* adsrc,
                              int64_t layer, const char* proj, float alpha_over_r) {
    (void)m;
    if (lin->kind != KX_LIN_F32 && lin->kind != KX_LIN_F16) {
        _set_err("LoRA merge requires unquantized base weights");
        return 0;
    }
    char nameA[512], nameB[512];
    snprintf(nameA, sizeof(nameA), "base_model.model.model.layers.%lld.%s.lora_A.default.weight", (long long)layer, proj);
    snprintf(nameB, sizeof(nameB), "base_model.model.model.layers.%lld.%s.lora_B.default.weight", (long long)layer, proj);
    int ia = kx_source_find(adsrc, nameA);
    if (ia < 0) {
        snprintf(nameA, sizeof(nameA), "model.layers.%lld.%s.lora_A.weight", (long long)layer, proj);
        snprintf(nameB, sizeof(nameB), "model.layers.%lld.%s.lora_B.weight", (long long)layer, proj);
        ia = kx_source_find(adsrc, nameA);
        if (ia < 0) return 1;
    }
    int ib = kx_source_find(adsrc, nameB);
    if (ib < 0) { _set_err("LoRA adapter missing lora_B"); return 0; }
    const KxTensorInfo* ta = kx_source_tensor(adsrc, ia);
    const KxTensorInfo* tb = kx_source_tensor(adsrc, ib);
    if (ta->ndim != 2 || tb->ndim != 2) { _set_err("LoRA tensors must be 2D"); return 0; }
    int64_t r = ta->shape[0], in_d = ta->shape[1];
    if (tb->shape[0] != lin->out || tb->shape[1] != r || in_d != lin->in) {
        _set_err("LoRA adapter shape mismatch");
        return 0;
    }
    float *fa = NULL, *fb = NULL;
    if (!_info_to_f32(ta, &fa, NULL) || !_info_to_f32(tb, &fb, NULL)) {
        free(fa); free(fb);
        _set_err("LoRA conversion failed");
        return 0;
    }
    float* fw = (float*)malloc((size_t)(lin->out * lin->in) * sizeof(float));
    if (!fw) { free(fa); free(fb); _set_err("LoRA merge OOM"); return 0; }
    if (lin->kind == KX_LIN_F32) {
        memcpy(fw, lin->w, (size_t)(lin->out * lin->in) * sizeof(float));
    } else {
        if (!kx_dequant_gguf(lin->w, KXDT_F16, fw, lin->out * lin->in)) {
            free(fw); free(fa); free(fb);
            _set_err("LoRA base conversion failed");
            return 0;
        }
    }
    for (int64_t o = 0; o < lin->out; o++) {
        for (int64_t k = 0; k < lin->in; k++) {
            float s = 0.0f;
            for (int64_t rr = 0; rr < r; rr++)
                s += fb[o * r + rr] * fa[rr * in_d + k];
            fw[o * lin->in + k] += alpha_over_r * s;
        }
    }
    free(fa); free(fb);
    free(lin->w);
    lin->w = fw;
    lin->kind = KX_LIN_F32;
    return 1;
}

static int _apply_lora(KxModel* m, KxTensorSource* adsrc, const char* dir) {
    char cfgpath[4096];
    snprintf(cfgpath, sizeof(cfgpath), "%s/adapter_config.json", dir);
    double alpha = 16.0;
    JVal* cfg = _read_json_file(cfgpath);
    if (cfg) {
        alpha = json_as_num(json_obj_get(cfg, "lora_alpha"), alpha);
        json_free(cfg);
    }
    for (int64_t li = 0; li < m->n_layers; li++) {
        KxLayer* L = &m->layers[li];
        struct { KxLinear* lin; const char* proj; } projs[7] = {
            {&L->q, "self_attn.q_proj"}, {&L->k, "self_attn.k_proj"},
            {&L->v, "self_attn.v_proj"}, {&L->o, "self_attn.o_proj"},
            {&L->gate, "mlp.gate_proj"}, {&L->up, "mlp.up_proj"},
            {&L->down, "mlp.down_proj"},
        };
        for (int pi = 0; pi < 7; pi++) {
            char probe[512];
            snprintf(probe, sizeof(probe), "base_model.model.model.layers.%lld.%s.lora_A.default.weight",
                     (long long)li, projs[pi].proj);
            int ia = kx_source_find(adsrc, probe);
            if (ia < 0) {
                snprintf(probe, sizeof(probe), "model.layers.%lld.%s.lora_A.weight",
                         (long long)li, projs[pi].proj);
                ia = kx_source_find(adsrc, probe);
            }
            if (ia < 0) continue;
            const KxTensorInfo* ta = kx_source_tensor(adsrc, ia);
            double rr = ta->ndim == 2 && ta->shape[0] > 0 ? (double)ta->shape[0] : 16.0;
            if (!_lora_merge_linear(m, projs[pi].lin, adsrc, li, projs[pi].proj, (float)(alpha / rr)))
                return 0;
        }
    }
    return 1;
}


static int _fmt4(char bufs[][512], const char* const* fmts, int64_t idx, const char** out_names, int* out_n) {
    int n = 0;
    for (int i = 0; fmts[i]; i++) {
        int w = snprintf(bufs[n], 512, fmts[i], (long long)idx);
        if (w > 0 && w < 512) { out_names[n] = bufs[n]; n++; }
    }
    *out_n = n;
    return n > 0;
}


static int _load_norm_vec(KxModel* m, float** out, KxTensorSource* src,
                          const char* const* names, int nnames, int64_t expect_len) {
    if (!_load_vec(m, out, src, names, nnames, expect_len)) return 0;
    if (m->norm_plus1) {
        for (int64_t i = 0; i < expect_len; i++) (*out)[i] += 1.0f;
    }
    return 1;
}

static int _build_llama(KxModel* m, KxTensorSource* src, const JVal* cfg, const char* quant) {
    m->hidden = _cfg_i64(cfg, src, "hidden_size", "llama.embedding_length", -1);
    m->n_layers = _cfg_i64(cfg, src, "num_hidden_layers", "llama.block_count", -1);
    m->n_heads = _cfg_i64(cfg, src, "num_attention_heads", "llama.attention.head_count", -1);
    m->n_kv_heads = _cfg_i64(cfg, src, "num_key_value_heads", "llama.attention.head_count_kv", m->n_heads);
    m->head_dim = _cfg_i64(cfg, src, "head_dim", "llama.attention.head_dim",
                            (m->hidden > 0 && m->n_heads > 0) ? m->hidden / m->n_heads : -1);
    m->inter = _cfg_i64(cfg, src, "intermediate_size", "llama.feed_forward_length", -1);
    int64_t vocab_cfg = _cfg_i64(cfg, src, "vocab_size", "llama.vocab_size", -1);
    m->ctx_len = _cfg_i64(cfg, src, "max_position_embeddings", "llama.context_length", 4096);
    m->rope_theta = _cfg_f64(cfg, src, "rope_theta", "rope.freq_base", 10000.0);
    m->rms_eps = _cfg_f64(cfg, src, "rms_norm_eps", "llama.attention.layer_norm_rms_epsilon", 1e-5);
    int tie = _cfg_bool(cfg, src, "tie_word_embeddings", "tie_word_embeddings", 0);
    int tie_explicit = cfg && json_obj_get(cfg, "tie_word_embeddings") != NULL;
    if (m->hidden <= 0 || m->n_layers <= 0 || m->n_heads <= 0 || m->n_kv_heads <= 0 ||
        m->head_dim <= 0 || m->inter <= 0 || m->ctx_len <= 0) {
        _set_err("incomplete llama config (hidden/layers/heads/intermediate/context)");
        return 0;
    }
    if (m->n_heads % m->n_kv_heads != 0) {
        _set_err("llama config: num_attention_heads must be a multiple of num_key_value_heads");
        return 0;
    }
    {
        double prf = _cfg_f64(cfg, src, "partial_rotary_factor", "", -1.0);
        int64_t rdim = _cfg_i64(cfg, src, "rotary_dim", "", -1);
        m->rope_partial_pct = 100;
        if (rdim > 0 && m->head_dim > 0) m->rope_partial_pct = (int)((rdim * 100) / m->head_dim);
        else if (prf > 0.0) m->rope_partial_pct = (int)(prf * 100.0 + 0.5);
        if (m->rope_partial_pct < 0) m->rope_partial_pct = 0;
        if (m->rope_partial_pct > 100) m->rope_partial_pct = 100;
        m->final_softcap = (float)_cfg_f64(cfg, src, "final_logit_softcapping", "", 0.0);
        m->attn_softcap = (float)_cfg_f64(cfg, src, "attn_logit_softcapping", "", 0.0);
        m->embed_scale = m->norm_plus1 ? (float)sqrt((double)m->hidden) : 1.0f;
        int64_t nexp = _cfg_i64(cfg, src, "num_local_experts", "num_experts", 0);
        if (nexp <= 0) nexp = _cfg_i64(cfg, src, "num_experts", "num_experts", 0);
        m->n_experts = nexp;
        m->moe_topk = _cfg_i64(cfg, src, "num_experts_per_tok", "moe.topk", 2);
        m->moe_norm_topk = _cfg_bool(cfg, src, "norm_topk_prob", "", m->moe_norm_topk);
        if (m->n_experts > 0 && strcmp(kx_source_format(src), "gguf") == 0) {
            _set_err("GGUF MoE stacked expert tensors are not supported yet (use safetensors)");
            return 0;
        }
    }
    {
        const char* names[] = {"model.embed_tokens.weight", "tok_embeddings.weight",
                               "embed_tokens.weight", "token_embd.weight",
                               "model.language_model.embed_tokens.weight", "model.embed_token.weight"};
        const KxTensorInfo* ti = _find_first(src, names, 5, NULL);
        if (!ti || ti->ndim != 2 || ti->shape[1] != m->hidden) {
            _set_err("missing or malformed embedding weight (model.embed_tokens.weight)");
            return 0;
        }
        if (!_info_to_f32(ti, &m->embed, NULL)) { _set_err("embedding conversion failed"); return 0; }
        m->embed_rows = ti->shape[0];
        m->weight_bytes += (int64_t)ti->nbytes;
    }
    m->vocab = vocab_cfg > 0 ? vocab_cfg : m->embed_rows;
    if (vocab_cfg > 0 && m->embed_rows != vocab_cfg) {
        _set_err("config vocab_size disagrees with embedding rows");
        return 0;
    }
    m->layers = (KxLayer*)calloc((size_t)m->n_layers, sizeof(KxLayer));
    if (!m->layers) { _set_err("out of memory"); return 0; }
    char nbuf[4][512];
    const char* cand[4];
    int nc = 0;
    const char* qfmts[] = {"model.layers.%lld.self_attn.q_proj.weight", "blk.%lld.attn_q.weight",
                           "layers.%lld.self_attn.q_proj.weight", "model.layers.%lld.attention.wq.weight", NULL};
    const char* kfmts[] = {"model.layers.%lld.self_attn.k_proj.weight", "blk.%lld.attn_k.weight",
                           "layers.%lld.self_attn.k_proj.weight", "model.layers.%lld.attention.wk.weight", NULL};
    const char* vfmts[] = {"model.layers.%lld.self_attn.v_proj.weight", "blk.%lld.attn_v.weight",
                           "layers.%lld.self_attn.v_proj.weight", "model.layers.%lld.attention.wv.weight", NULL};
    const char* ofmts[] = {"model.layers.%lld.self_attn.o_proj.weight", "blk.%lld.attn_output.weight",
                           "layers.%lld.self_attn.o_proj.weight", "model.layers.%lld.attention.wo.weight", NULL};
    const char* gfmts[] = {"model.layers.%lld.mlp.gate_proj.weight", "blk.%lld.ffn_gate.weight",
                           "layers.%lld.mlp.gate_proj.weight", "model.layers.%lld.feed_forward.w1.weight", NULL};
    const char* ufmts[] = {"model.layers.%lld.mlp.up_proj.weight", "blk.%lld.ffn_up.weight",
                           "layers.%lld.mlp.up_proj.weight", "model.layers.%lld.feed_forward.w3.weight", NULL};
    const char* dfmts[] = {"model.layers.%lld.mlp.down_proj.weight", "blk.%lld.ffn_down.weight",
                           "layers.%lld.mlp.down_proj.weight", "model.layers.%lld.feed_forward.w2.weight", NULL};
    const char* ln1fmts[] = {"model.layers.%lld.input_layernorm.weight", "blk.%lld.attn_norm.weight",
                             "layers.%lld.input_layernorm.weight", NULL};
    const char* ln2fmts[] = {"model.layers.%lld.post_attention_layernorm.weight", "blk.%lld.ffn_norm.weight",
                             "layers.%lld.post_attention_layernorm.weight", NULL};
    for (int64_t li = 0; li < m->n_layers; li++) {
        KxLayer* L = &m->layers[li];
        _fmt4(nbuf, ln1fmts, li, cand, &nc);
        if (!_load_norm_vec(m, &L->ln1, src, cand, nc, m->hidden)) return 0;
        _fmt4(nbuf, qfmts, li, cand, &nc);
        if (!_load_linear(m, &L->q, src, cand, nc, NULL, 0, NULL, 0, quant, m->hidden, m->n_heads * m->head_dim)) return 0;
        _fmt4(nbuf, kfmts, li, cand, &nc);
        if (!_load_linear(m, &L->k, src, cand, nc, NULL, 0, NULL, 0, quant, m->hidden, m->n_kv_heads * m->head_dim)) return 0;
        _fmt4(nbuf, vfmts, li, cand, &nc);
        if (!_load_linear(m, &L->v, src, cand, nc, NULL, 0, NULL, 0, quant, m->hidden, m->n_kv_heads * m->head_dim)) return 0;
        _fmt4(nbuf, ofmts, li, cand, &nc);
        if (!_load_linear(m, &L->o, src, cand, nc, NULL, 0, NULL, 0, quant, m->n_heads * m->head_dim, m->hidden)) return 0;
        {
            char qb[512], kb[512];
            snprintf(qb, sizeof(qb), "model.layers.%lld.self_attn.q_norm.weight", (long long)li);
            snprintf(kb, sizeof(kb), "model.layers.%lld.self_attn.k_norm.weight", (long long)li);
            const char* qn[1] = {qb};
            const char* kn_[1] = {kb};
            if (kx_source_find(src, qb) >= 0) {
                if (!_load_vec(m, &L->q_norm, src, qn, 1, m->head_dim)) return 0;
            }
            if (kx_source_find(src, kb) >= 0) {
                if (!_load_vec(m, &L->k_norm, src, kn_, 1, m->head_dim)) return 0;
            }
        }
        _fmt4(nbuf, ln2fmts, li, cand, &nc);
        if (!m->parallel_res && !_load_norm_vec(m, &L->ln2, src, cand, nc, m->hidden)) return 0;
        if (m->n_experts > 0) {
            L->exp_gate = (KxLinear*)calloc((size_t)m->n_experts, sizeof(KxLinear));
            L->exp_up = (KxLinear*)calloc((size_t)m->n_experts, sizeof(KxLinear));
            L->exp_down = (KxLinear*)calloc((size_t)m->n_experts, sizeof(KxLinear));
            if (!L->exp_gate || !L->exp_up || !L->exp_down) { _set_err("out of memory (moe)"); return 0; }
            {
                char rb0[512], rb1[512], rb2[512];
                const char* rnames[3];
                snprintf(rb0, sizeof(rb0), "model.layers.%lld.block_sparse_moe.gate.weight", (long long)li);
                rnames[0] = rb0;
                snprintf(rb1, sizeof(rb1), "model.layers.%lld.mlp.gate.weight", (long long)li);
                rnames[1] = rb1;
                snprintf(rb2, sizeof(rb2), "blk.%lld.ffn_gate_inp.weight", (long long)li);
                rnames[2] = rb2;
                if (!_load_linear(m, &L->router, src, rnames, 3, NULL, 0, NULL, 0, quant, m->hidden, m->n_experts)) return 0;
            }
            for (int64_t e = 0; e < m->n_experts; e++) {
                char eb[3][512];
                const char* en[1];
                snprintf(eb[0], sizeof(eb[0]), "model.layers.%lld.block_sparse_moe.experts.%lld.w1.weight", (long long)li, (long long)e);
                snprintf(eb[1], sizeof(eb[1]), "model.layers.%lld.mlp.experts.%lld.gate_proj.weight", (long long)li, (long long)e);
                en[0] = eb[0];
                if (kx_source_find(src, eb[0]) < 0 && kx_source_find(src, eb[1]) >= 0) en[0] = eb[1];
                if (!_load_linear(m, &L->exp_gate[e], src, en, 1, NULL, 0, NULL, 0, quant, m->hidden, m->inter)) return 0;
                snprintf(eb[0], sizeof(eb[0]), "model.layers.%lld.block_sparse_moe.experts.%lld.w3.weight", (long long)li, (long long)e);
                snprintf(eb[1], sizeof(eb[1]), "model.layers.%lld.mlp.experts.%lld.up_proj.weight", (long long)li, (long long)e);
                en[0] = eb[0];
                if (kx_source_find(src, eb[0]) < 0 && kx_source_find(src, eb[1]) >= 0) en[0] = eb[1];
                if (!_load_linear(m, &L->exp_up[e], src, en, 1, NULL, 0, NULL, 0, quant, m->hidden, m->inter)) return 0;
                snprintf(eb[0], sizeof(eb[0]), "model.layers.%lld.block_sparse_moe.experts.%lld.w2.weight", (long long)li, (long long)e);
                snprintf(eb[1], sizeof(eb[1]), "model.layers.%lld.mlp.experts.%lld.down_proj.weight", (long long)li, (long long)e);
                en[0] = eb[0];
                if (kx_source_find(src, eb[0]) < 0 && kx_source_find(src, eb[1]) >= 0) en[0] = eb[1];
                if (!_load_linear(m, &L->exp_down[e], src, en, 1, NULL, 0, NULL, 0, quant, m->inter, m->hidden)) return 0;
            }
        } else {
            _fmt4(nbuf, gfmts, li, cand, &nc);
            if (!_load_linear(m, &L->gate, src, cand, nc, NULL, 0, NULL, 0, quant, m->hidden, m->inter)) return 0;
            _fmt4(nbuf, ufmts, li, cand, &nc);
            if (!_load_linear(m, &L->up, src, cand, nc, NULL, 0, NULL, 0, quant, m->hidden, m->inter)) return 0;
            _fmt4(nbuf, dfmts, li, cand, &nc);
            if (!_load_linear(m, &L->down, src, cand, nc, NULL, 0, NULL, 0, quant, m->inter, m->hidden)) return 0;
        }
    }
    {
        const char* names[] = {"model.norm.weight", "norm.weight", "output_norm.weight"};
        if (!_load_norm_vec(m, &m->final_norm, src, names, 3, m->hidden)) return 0;
    }
    {
        const char* names[] = {"lm_head.weight", "output.weight"};
        const KxTensorInfo* ti = _find_first(src, names, 2, NULL);
        if (ti) {
            if (!_load_linear(m, &m->lm, src, names, 2, NULL, 0, NULL, 0, quant, m->hidden, vocab_cfg > 0 ? vocab_cfg : 0))
                return 0;
            m->vocab = m->lm.out;
        } else if (tie || !tie_explicit) {
            m->lm.kind = KX_LIN_F32;
            m->lm.w = m->embed; // borrowed (tied): freed via embed, not here
            m->lm.in = m->hidden;
            m->lm.out = m->embed_rows;
            m->vocab = m->embed_rows;
        } else {
            _set_err("missing lm_head.weight and tie_word_embeddings=false");
            return 0;
        }
    }
    return 1;
}

static int _build_bert(KxModel* m, KxTensorSource* src, const JVal* cfg, const char* quant) {
    m->hidden = _cfg_i64(cfg, src, "hidden_size", "bert.embedding_length", -1);
    m->n_layers = _cfg_i64(cfg, src, "num_hidden_layers", "bert.block_count", -1);
    m->n_heads = _cfg_i64(cfg, src, "num_attention_heads", "bert.attention.head_count", -1);
    m->n_kv_heads = m->n_heads;
    m->head_dim = (m->hidden > 0 && m->n_heads > 0) ? m->hidden / m->n_heads : -1;
    m->inter = _cfg_i64(cfg, src, "intermediate_size", "bert.feed_forward_length", -1);
    int64_t vocab_cfg = _cfg_i64(cfg, src, "vocab_size", "bert.vocab_size", -1);
    m->ctx_len = _cfg_i64(cfg, src, "max_position_embeddings", "bert.context_length", 512);
    m->rms_eps = _cfg_f64(cfg, src, "layer_norm_eps", "bert.layer_norm_eps", 1e-12);
    if (m->hidden <= 0 || m->n_layers <= 0 || m->n_heads <= 0 || m->inter <= 0 ||
        m->head_dim <= 0 || m->hidden % m->n_heads != 0) {
        _set_err("incomplete bert config (hidden/layers/heads/intermediate)");
        return 0;
    }
    m->is_encoder = 1;
    {
        const char* names[] = {"embeddings.word_embeddings.weight", "model.embeddings.word_embeddings.weight",
                               "word_embeddings.weight", "embeddings.weight", "token_embd.weight"};
        const KxTensorInfo* ti = _find_first(src, names, 5, NULL);
        if (!ti || ti->ndim != 2 || ti->shape[1] != m->hidden) {
            _set_err("missing or malformed embedding weight (embeddings.word_embeddings.weight)");
            return 0;
        }
        if (!_info_to_f32(ti, &m->embed, NULL)) { _set_err("embedding conversion failed"); return 0; }
        m->embed_rows = ti->shape[0];
        m->weight_bytes += (int64_t)ti->nbytes;
    }
    m->vocab = vocab_cfg > 0 ? vocab_cfg : m->embed_rows;
    {
        const char* names[] = {"embeddings.position_embeddings.weight", "model.embeddings.position_embeddings.weight",
                               "position_embeddings.weight"};
        const KxTensorInfo* ti = _find_first(src, names, 3, NULL);
        if (ti) {
            float* buf = NULL;
            int64_t n = 0;
            if (!_info_to_f32(ti, &buf, &n) || n % m->hidden != 0) {
                free(buf);
                _set_err("malformed position embedding");
                return 0;
            }
            m->pos_emb = buf;
            m->pos_rows = n / m->hidden;
            m->weight_bytes += n * 4;
        }
    }
    m->layers = (KxLayer*)calloc((size_t)m->n_layers, sizeof(KxLayer));
    if (!m->layers) { _set_err("out of memory"); return 0; }
    const char* pfxs[] = {"encoder.layer.%lld.", "model.encoder.layer.%lld.", "layers.%lld."};
    for (int64_t li = 0; li < m->n_layers; li++) {
        KxLayer* L = &m->layers[li];
        // try each prefix for the full block; first prefix that resolves q wins
        int built = 0;
        for (int pi = 0; pi < 3 && !built; pi++) {
            char pre[64];
            snprintf(pre, sizeof(pre), pfxs[pi], (long long)li);
            char nb1[512], nb2[512], nb3[512], nb4[512];
            const char* one[1];
            const char* suf_and_norm = "attention.output.LayerNorm.weight";
            const char* suf_and_norm_b = "attention.output.LayerNorm.bias";
            const char* suf_out_norm = "output.LayerNorm.weight";
            const char* suf_out_norm_b = "output.LayerNorm.bias";
            (void)suf_and_norm; (void)suf_and_norm_b; (void)suf_out_norm; (void)suf_out_norm_b;
            // probe q existence under this prefix
            snprintf(nb1, sizeof(nb1), "%sattention.self.query.weight", pre);
            one[0] = nb1;
            if (!_find_first(src, one, 1, NULL)) continue;
            // ln1 (attention output LN)
            snprintf(nb1, sizeof(nb1), "%sattention.output.LayerNorm.weight", pre);
            one[0] = nb1;
            if (!_load_vec(m, &L->ln1, src, one, 1, m->hidden)) return 0;
            snprintf(nb1, sizeof(nb1), "%sattention.output.LayerNorm.bias", pre);
            one[0] = nb1;
            if (!_load_vec(m, &L->ln1b, src, one, 1, m->hidden)) return 0;
            struct { KxLinear* lin; const char* w; const char* b; int64_t ei, eo; } projs[4] = {
                {&L->q, "attention.self.query", NULL, m->hidden, m->hidden},
                {&L->k, "attention.self.key", NULL, m->hidden, m->hidden},
                {&L->v, "attention.self.value", NULL, m->hidden, m->hidden},
                {&L->o, "attention.output.dense", NULL, m->hidden, m->hidden},
            };
            const char* bsuf[4] = {".bias", ".bias", ".bias", ".bias"};
            for (int q = 0; q < 4; q++) {
                snprintf(nb1, sizeof(nb1), "%s%s.weight", pre, projs[q].w);
                snprintf(nb2, sizeof(nb2), "%s%s%s", pre, projs[q].w, bsuf[q]);
                const char* wn[1] = {nb1};
                const char* bn[1] = {nb2};
                if (!_load_linear(m, projs[q].lin, src, wn, 1, bn, 1, NULL, 0, quant,
                                  projs[q].ei, projs[q].eo)) return 0;
            }
            snprintf(nb1, sizeof(nb1), "%soutput.LayerNorm.weight", pre);
            one[0] = nb1;
            if (!_load_vec(m, &L->ln2, src, one, 1, m->hidden)) return 0;
            snprintf(nb1, sizeof(nb1), "%soutput.LayerNorm.bias", pre);
            one[0] = nb1;
            if (!_load_vec(m, &L->ln2b, src, one, 1, m->hidden)) return 0;
            snprintf(nb1, sizeof(nb1), "%sintermediate.dense.weight", pre);
            snprintf(nb2, sizeof(nb2), "%sintermediate.dense.bias", pre);
            { const char* wn[1] = {nb1}; const char* bn[1] = {nb2};
              if (!_load_linear(m, &L->gate, src, wn, 1, bn, 1, NULL, 0, quant, m->hidden, m->inter)) return 0; }
            snprintf(nb1, sizeof(nb1), "%soutput.dense.weight", pre);
            snprintf(nb2, sizeof(nb2), "%soutput.dense.bias", pre);
            { const char* wn[1] = {nb1}; const char* bn[1] = {nb2};
              if (!_load_linear(m, &L->down, src, wn, 1, bn, 1, NULL, 0, quant, m->inter, m->hidden)) return 0; }
            built = 1;
            (void)nb3; (void)nb4;
        }
        if (!built) {
            _set_errf("bert layer %lld weights not found (encoder.layer.* naming)", "layer");
            return 0;
        }
    }
    return 1;
}

static Tokenizer* _load_tokenizer_for(const char* path, KxTensorSource* src, int* hard_fail) {
    *hard_fail = 0;
    char dir[4096];
    struct stat st;
    if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) snprintf(dir, sizeof(dir), "%s", path);
    else _parent_dir(path, dir, sizeof(dir));
    char tokpath[4096];
    snprintf(tokpath, sizeof(tokpath), "%s/tokenizer.json", dir);
    if (access(tokpath, F_OK) == 0) {
        Tokenizer* tk = _tok_load_json(tokpath);
        if (!tk) *hard_fail = 1;
        return tk;
    }
    if (strcmp(kx_source_format(src), "gguf") == 0) {
        const char* model_kind = kx_source_meta_str(src, "tokenizer.ggml.model", "");
        if (model_kind && strcmp(model_kind, "llama") == 0) {
            // SentencePiece unigram from GGUF token/score arrays.
            int64_t ntok = kx_source_meta_arr_len(src, "tokenizer.ggml.tokens");
            if (ntok <= 0) {
                _set_err("gguf: llama tokenizer metadata missing token array");
                *hard_fail = 1;
                return NULL;
            }
            Tokenizer* tk = _tok_new(3);
            if (!tk) { *hard_fail = 1; return NULL; }
            tk->sp_style = 1;
            tk->n_vocab = ntok;
            tk->id2tok = (char**)calloc((size_t)ntok, sizeof(char*));
            tk->scores = (float*)malloc((size_t)ntok * sizeof(float));
            int cap = 1024;
            while (cap < ntok * 4 + 1024) cap *= 2;
            if (!tk->id2tok || !tk->scores || !_sm_init(&tk->vocab, cap)) {
                _tok_free(tk);
                *hard_fail = 1;
                return NULL;
            }
            for (int64_t i = 0; i < ntok; i++) {
                const char* piece = kx_source_meta_str_at(src, "tokenizer.ggml.tokens", i);
                if (!piece) piece = "";
                tk->id2tok[i] = strdup(piece);
                tk->scores[i] = (float)kx_source_meta_num_at(src, "tokenizer.ggml.scores", i, -20.0);
                int64_t existing = -1;
                if (!_sm_get(&tk->vocab, piece, strlen(piece), &existing))
                    _sm_put(&tk->vocab, piece, strlen(piece), i);
            }
            tk->bos_id = (int)kx_source_meta_i64(src, "tokenizer.ggml.bos_token_id", -1);
            tk->eos_id = (int)kx_source_meta_i64(src, "tokenizer.ggml.eos_token_id", -1);
            tk->unk_id = (int)kx_source_meta_i64(src, "tokenizer.ggml.unknown_token_id", -1);
            if (tk->bos_id < 0) { int64_t v = -1; if (_sm_get(&tk->vocab, "<s>", 3, &v)) tk->bos_id = v; }
            if (tk->eos_id < 0) { int64_t v = -1; if (_sm_get(&tk->vocab, "</s>", 4, &v)) tk->eos_id = v; }
            if (tk->unk_id < 0) { int64_t v = -1; if (_sm_get(&tk->vocab, "<unk>", 5, &v)) tk->unk_id = v; }
            _tok_compute_max_piece(tk);
            return tk;
        }
        int64_t ntok = kx_source_meta_arr_len(src, "tokenizer.ggml.tokens");
        if (ntok > 0) {
            Tokenizer* tk = _tok_new(1);
            if (!tk) { *hard_fail = 1; return NULL; }
            int cap = 1024;
            while (cap < ntok * 4 + 1024) cap *= 2;
            if (!_sm_init(&tk->vocab, cap)) { _tok_free(tk); *hard_fail = 1; return NULL; }
            tk->n_vocab = ntok;
            tk->id2tok = (char**)calloc((size_t)ntok, sizeof(char*));
            if (!tk->id2tok) { _tok_free(tk); *hard_fail = 1; return NULL; }
            for (int64_t i = 0; i < ntok; i++) {
                const char* piece = kx_source_meta_str_at(src, "tokenizer.ggml.tokens", i);
                if (!piece) piece = "";
                tk->id2tok[i] = strdup(piece);
                _sm_put(&tk->vocab, piece, strlen(piece), i);
            }
            int64_t nmerges = kx_source_meta_arr_len(src, "tokenizer.ggml.merges");
            if (nmerges > 0) {
                int mcap = 1024;
                while (mcap < nmerges * 4 + 1024) mcap *= 2;
                if (!_sm_init(&tk->merges, mcap)) { _tok_free(tk); *hard_fail = 1; return NULL; }
                for (int64_t i = 0; i < nmerges; i++) {
                    const char* ms = kx_source_meta_str_at(src, "tokenizer.ggml.merges", i);
                    if (!ms) continue;
                    const char* sp = strrchr(ms, ' ');
                    if (!sp) continue;
                    size_t la = (size_t)(sp - ms), lb = strlen(sp + 1);
                    char* key = (char*)malloc(la + 1 + lb);
                    if (!key) continue;
                    memcpy(key, ms, la);
                    key[la] = '\0';
                    memcpy(key + la + 1, sp + 1, lb);
                    _sm_put(&tk->merges, key, la + 1 + lb, i);
                    free(key);
                }
            }
            tk->bos_id = (int)kx_source_meta_i64(src, "tokenizer.ggml.bos_token_id", -1);
            tk->eos_id = (int)kx_source_meta_i64(src, "tokenizer.ggml.eos_token_id", -1);
            tk->unk_id = (int)kx_source_meta_i64(src, "tokenizer.ggml.unknown_token_id", -1);
            if (tk->unk_id < 0) {
                int64_t uid = -1;
                if (_sm_get(&tk->vocab, "<unk>", 5, &uid)) tk->unk_id = uid;
            }
            return tk;
        }
    }
    return _tok_byte_mode();
}

KxModel* kx_model_load_budget(const char* path, const char* quant, const char* device, int64_t max_weight_bytes) {
    KxModel* m = kx_model_load(path, quant, device);
    if (!m) return NULL;
    if (max_weight_bytes > 0 && m->weight_bytes > max_weight_bytes) {
        _set_errf("model load: weight bytes %lld exceeds budget %lld",
                  (long long)m->weight_bytes, (long long)max_weight_bytes);
        kx_model_free(m);
        return NULL;
    }
    return m;
}

KxModel* kx_model_load(const char* path, const char* quant, const char* device) {
    (void)device; // auto-selected Metal when available; see PLAN Batch 7 notes
    if (!path || !*path) { _set_err("load: empty path"); return NULL; }
    const char* qmode = quant && *quant ? quant : "none";
    if (strcmp(qmode, "none") != 0 && strcmp(qmode, "int8") != 0 && strcmp(qmode, "int4") != 0) {
        _set_err("load: quant must be none|int8|int4");
        return NULL;
    }
    char errbuf[512];
    errbuf[0] = '\0';
    KxTensorSource* src = NULL;
    if (!kx_source_open(path, &src, errbuf, sizeof(errbuf))) {
        _set_err(errbuf[0] ? errbuf : "failed to open model source");
        return NULL;
    }
    KxModel* m = (KxModel*)calloc(1, sizeof(KxModel));
    if (!m) { kx_source_close(src); _set_err("out of memory"); return NULL; }
    m->quant_mode = strdup(qmode);
    snprintf(m->format, sizeof(m->format), "%s", kx_source_format(src));

    char dir[4096];
    struct stat st;
    if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) snprintf(dir, sizeof(dir), "%s", path);
    else _parent_dir(path, dir, sizeof(dir));

    JVal* cfg = NULL;
    {
        char cfgpath[4096];
        snprintf(cfgpath, sizeof(cfgpath), "%s/config.json", dir);
        if (access(cfgpath, F_OK) == 0) cfg = _read_json_file(cfgpath);
    }
    const JVal* cfgroot = cfg;
    if (kx_source_format(src) && strcmp(kx_source_format(src), "kx") == 0) {
        // kx config lives in the file header (exposed as metadata JSON)
        if (!cfgroot) {
            // meta_json is internal; _cfg_* fall through to source meta
            cfgroot = kx_source_meta_i64(src, "__kx_probe__", 0) == 0 ? NULL : NULL;
        }
    }
    // architecture resolution
    char archbuf[128];
    archbuf[0] = '\0';
    if (cfg) {
        const JVal* archs = json_obj_get(cfg, "architectures");
        if (archs && archs->type == J_ARR && archs->n > 0)
            snprintf(archbuf, sizeof(archbuf), "%s", json_as_str(archs->items[0], ""));
        if (!archbuf[0])
            snprintf(archbuf, sizeof(archbuf), "%s", json_as_str(json_obj_get(cfg, "arch"), ""));
        if (!archbuf[0])
            snprintf(archbuf, sizeof(archbuf), "%s", json_as_str(json_obj_get(cfg, "architecture"), ""));
    }
    if (!archbuf[0] && kx_source_meta_arr_len(src, "architectures") > 0) {
        const char* arch0 = kx_source_meta_str_at(src, "architectures", 0);
        if (arch0) snprintf(archbuf, sizeof(archbuf), "%s", arch0);
    }
    if (!archbuf[0])
        snprintf(archbuf, sizeof(archbuf), "%s", kx_source_meta_str(src, "general.architecture", ""));
    if (!archbuf[0])
        snprintf(archbuf, sizeof(archbuf), "%s", kx_source_meta_str(src, "architecture", ""));
    if (!archbuf[0]) {
        _set_err("cannot determine model architecture (no config.json architectures[] or GGUF general.architecture)");
        kx_model_free(m);
        kx_source_close(src);
        json_free(cfg);
        return NULL;
    }
    if (_name_contains_ci(archbuf, "deepseek")) {
        _set_err("DeepSeek (MLA) architecture is not supported yet");
        kx_model_free(m);
        kx_source_close(src);
        json_free(cfg);
        return NULL;
    }
    int is_llama = _name_contains_ci(archbuf, "llama") ||
                   _name_contains_ci(archbuf, "mistral") ||
                   _name_contains_ci(archbuf, "qwen") ||
                   _name_contains_ci(archbuf, "phi") ||
                   _name_contains_ci(archbuf, "gemma") ||
                   _name_contains_ci(archbuf, "falcon") ||
                   _name_contains_ci(archbuf, "mixtral");
    int is_bert = _name_contains_ci(archbuf, "bert");
    if (!is_llama && !is_bert) {
        _set_errf("unsupported architecture '%s' (supported: llama-family decoders incl mistral/qwen/phi/gemma/mixtral, bert encoders)", archbuf);
        kx_model_free(m);
        kx_source_close(src);
        json_free(cfg);
        return NULL;
    }
    m->arch = strdup(archbuf);
    m->is_encoder = is_bert && !is_llama;
    m->norm_plus1 = _name_contains_ci(archbuf, "gemma");
    m->moe_norm_topk = _name_contains_ci(archbuf, "mixtral") ? 1 : 0;
    m->parallel_res = _name_contains_ci(archbuf, "falcon") ? _cfg_bool(cfg, src, "parallel_attn", "", 0) : 0;
    m->embed_scale = 1.0f;

    int hard_fail = 0;
    m->tok = _load_tokenizer_for(path, src, &hard_fail);
    if (!m->tok || hard_fail) {
        if (!g_err[0]) _set_err("failed to load tokenizer");
        kx_model_free(m);
        kx_source_close(src);
        json_free(cfg);
        return NULL;
    }

    int built = m->is_encoder
        ? _build_bert(m, src, cfgroot, qmode)
        : _build_llama(m, src, cfgroot, qmode);
    if (!built) {
        kx_model_free(m);
        kx_source_close(src);
        json_free(cfg);
        return NULL;
    }
    json_free(cfg);

    // LoRA adapter merge when present (llama-family only)
    {
        char adpath[4096];
        snprintf(adpath, sizeof(adpath), "%s/adapter_model.safetensors", dir);
        if (!m->is_encoder && access(adpath, F_OK) == 0) {
            KxTensorSource* adsrc = NULL;
            char ebuf2[512];
            ebuf2[0] = '\0';
            if (!kx_source_open(adpath, &adsrc, ebuf2, sizeof(ebuf2)) || !_apply_lora(m, adsrc, dir)) {
                if (adsrc) kx_source_close(adsrc);
                kx_model_free(m);
                kx_source_close(src);
                return NULL;
            }
            kx_source_close(adsrc);
        }
    }

    // KV cache budget
    {
        const char* envb = getenv("FLINT_KX_KV_BUDGET_MB");
        int64_t budget_mb = envb ? strtoll(envb, NULL, 10) : 512;
        if (budget_mb <= 0) budget_mb = 512;
        int64_t kvdim = m->n_kv_heads * m->head_dim;
        __uint128_t need = (__uint128_t)m->n_layers * (uint64_t)((m->ctx_len + 15) / 16 * 16) * (uint64_t)kvdim * 8;
        uint64_t budget = (uint64_t)budget_mb << 20;
        if (need < budget) budget = (uint64_t)need;
        if (budget == 0) budget = 16 * 1024 * 1024;
        m->kv = _kv_new(m->n_layers, kvdim, m->ctx_len, (int64_t)budget);
        if (!m->kv) {
            _set_err("out of memory allocating KV cache");
            kx_model_free(m);
            kx_source_close(src);
            return NULL;
        }
    }
    kx_source_close(src);
    return m;
}

void kx_model_free(KxModel* m) {
    if (!m) return;
    if (m->layers) {
        for (int64_t i = 0; i < m->n_layers; i++) {
            KxLayer* L = &m->layers[i];
            _lin_free(&L->q); _lin_free(&L->k); _lin_free(&L->v); _lin_free(&L->o);
            _lin_free(&L->gate); _lin_free(&L->up); _lin_free(&L->down);
            free(L->ln1); free(L->ln2); free(L->ln1b); free(L->ln2b);
            free(L->q_norm); free(L->k_norm);
            _lin_free(&L->router);
            for (int64_t e = 0; e < m->n_experts; e++) {
                if (L->exp_gate) _lin_free(&L->exp_gate[e]);
                if (L->exp_up) _lin_free(&L->exp_up[e]);
                if (L->exp_down) _lin_free(&L->exp_down[e]);
            }
            free(L->exp_gate); free(L->exp_up); free(L->exp_down);
        }
        free(m->layers);
    }
    // lm_head: tied weights borrow embed (do not free w)
    {
        void* saved_w = m->lm.w;
        int tied = (saved_w == m->embed);
        m->lm.w = NULL;
        _lin_free(&m->lm);
        if (!tied) { /* w already freed by _lin_free */ }
    }
    free(m->embed);
    free(m->pos_emb);
    free(m->final_norm);
    _tok_free(m->tok);
    _kv_free_all(m->kv);
    for (int i = 0; i < WS_NBUF; i++) free(m->ws[i]);
    free(m->sample_buf);
    free(m->sample_idx);
    free(m->prefix_ids);
    free(m->prefix_k);
    free(m->prefix_v);
    free(m->arch);
    free(m->quant_mode);
    free(m);
}



static float _h2f16(uint16_t h) {
    int sign = (h >> 15) & 1;
    int exp = (h >> 10) & 0x1F;
    int frac = h & 0x3FF;
    float v;
    if (exp == 0) v = (float)frac * (1.0f / 16777216.0f);
    else if (exp == 31) v = frac ? (0.0f / 0.0f) : (1.0f / 0.0f);
    else {
        v = (1.0f + (float)frac / 1024.0f);
        int e = exp - 15;
        while (e > 0) { v *= 2.0f; e--; }
        while (e < 0) { v *= 0.5f; e++; }
    }
    return sign ? -v : v;
}

static void _ox_strides_of(int64_t ndim, const int64_t* shape, int64_t* strides) {
    for (int64_t d = ndim - 1; d >= 0; d--)
        strides[d] = (d == ndim - 1) ? 1 : strides[d + 1] * (shape[d + 1] > 0 ? shape[d + 1] : 1);
}

// ---- ONNX import (minimal wire-format reader, supported-op subset) -----------------

typedef struct { const uint8_t* base; size_t len; size_t pos; int err; } PbRd;

static uint64_t _pb_varint(PbRd* r) {
    uint64_t v = 0;
    int shift = 0;
    for (int i = 0; i < 10; i++) {
        if (r->pos >= r->len) { r->err = 1; return 0; }
        uint8_t b = r->base[r->pos++];
        if (shift < 64) v |= (uint64_t)(b & 0x7F) << shift;
        if (!(b & 0x80)) return v;
        shift += 7;
        if (shift >= 64) { r->err = 1; return 0; }
    }
    r->err = 1;
    return 0;
}
static int _pb_tag(PbRd* r, int* field, int* wire) {
    uint64_t tag = _pb_varint(r);
    if (r->err) return 0;
    *field = (int)(tag >> 3);
    *wire = (int)(tag & 7);
    return 1;
}
static const uint8_t* _pb_bytes(PbRd* r, uint64_t* out_len) {
    uint64_t n = _pb_varint(r);
    if (r->err || n > r->len - r->pos) { r->err = 1; return NULL; }
    const uint8_t* p = r->base + r->pos;
    r->pos += (size_t)n;
    *out_len = n;
    return p;
}
static void _pb_skip(PbRd* r, int wire) {
    if (wire == 0) { _pb_varint(r); }
    else if (wire == 1) { if (r->pos + 8 > r->len) r->err = 1; else r->pos += 8; }
    else if (wire == 5) { if (r->pos + 4 > r->len) r->err = 1; else r->pos += 4; }
    else if (wire == 2) { uint64_t n = 0; _pb_bytes(r, &n); }
    else r->err = 1;
}

typedef struct { char* name; FlintTensor* t; int owned; } OnnxEntry;
typedef struct { char* name; double f; int64_t i; int64_t* ints; int64_t n_ints; } OnnxAttr;
typedef struct { char* op; char** inputs; int64_t n_in; char** outputs; int64_t n_out; OnnxAttr* attrs; int64_t n_attrs; } OnnxNode;

struct KxOnnxModel {
    OnnxEntry* env;
    int64_t n_env, cap_env;
    OnnxEntry* computed; // per-run outputs (freed at next run/free)
    int64_t n_computed, cap_computed;
    OnnxNode* nodes;
    int64_t n_nodes;
    char* first_input;
    char* first_output;
};

static void _onnx_env_put(KxOnnxModel* m, const char* name, FlintTensor* t, int owned, int computed) {
    OnnxEntry** arr = computed ? &m->computed : &m->env;
    int64_t* n = computed ? &m->n_computed : &m->n_env;
    int64_t* cap = computed ? &m->cap_computed : &m->cap_env;
    for (int64_t i = 0; i < *n; i++) {
        if (strcmp((*arr)[i].name, name) == 0) {
            if ((*arr)[i].owned && (*arr)[i].t) flt_destroy((*arr)[i].t);
            (*arr)[i].t = t;
            (*arr)[i].owned = owned;
            return;
        }
    }
    if (*n >= *cap) {
        *cap = *cap ? *cap * 2 : 16;
        *arr = (OnnxEntry*)realloc(*arr, (size_t)*cap * sizeof(OnnxEntry));
    }
    (*arr)[*n].name = strdup(name);
    (*arr)[*n].t = t;
    (*arr)[*n].owned = owned;
    (*n)++;
}
static FlintTensor* _onnx_env_get(KxOnnxModel* m, const char* name) {
    if (!name) return NULL;
    for (int64_t i = 0; i < m->n_computed; i++)
        if (strcmp(m->computed[i].name, name) == 0) return m->computed[i].t;
    for (int64_t i = 0; i < m->n_env; i++)
        if (strcmp(m->env[i].name, name) == 0) return m->env[i].t;
    return NULL;
}

static double _ox_get(FlintTensor* t, int64_t i) {
    return (t->dtype == FLT_F32) ? (double)t->data32[i] : t->data[i];
}
static void _ox_set(FlintTensor* t, int64_t i, double v) {
    if (t->dtype == FLT_F32) t->data32[i] = (float)v;
    else t->data[i] = v;
}

// ONNX TensorProto data_type -> convert to a FlintTensor (f32 for float
// types, f64 otherwise). raw_data / packed repeated fields supported.
static FlintTensor* _onnx_parse_tensor(const uint8_t* base, size_t len) {
    PbRd r;
    r.base = base; r.len = len; r.pos = 0; r.err = 0;
    int64_t dims[8];
    int64_t ndim = 0;
    int64_t dtype = 1; // FLOAT
    const uint8_t* raw = NULL;
    uint64_t raw_len = 0;
    // packed numeric payloads (collected as double values)
    double* vals = NULL;
    int64_t nvals = 0, vcap = 0;
    #define OX_PUSHVAL(v) do { if (nvals >= vcap) { int64_t ncv = vcap ? vcap*2 : 64; double* nv = (double*)realloc(vals, (size_t)ncv*sizeof(double)); if (!nv) { r.err = 1; break; } vals = nv; vcap = ncv; } vals[nvals++] = (v); } while (0)
    while (r.pos < r.len && !r.err) {
        int field = 0, wire = 0;
        if (!_pb_tag(&r, &field, &wire)) break;
        if (field == 1 && ndim < 8) {
            if (wire == 2) {
                uint64_t blen = 0;
                const uint8_t* sub = _pb_bytes(&r, &blen);
                PbRd sr; sr.base = sub; sr.len = (size_t)blen; sr.pos = 0; sr.err = 0;
                while (sr.pos < sr.len && ndim < 8) {
                    uint64_t v = _pb_varint(&sr);
                    dims[ndim++] = (int64_t)v;
                }
                if (sr.err) r.err = 1;
            } else if (wire == 0) {
                dims[ndim++] = (int64_t)_pb_varint(&r);
            } else r.err = 1;
        } else if (field == 2 && wire == 0) {
            dtype = (int64_t)_pb_varint(&r);
        } else if (field == 9 && wire == 2) {
            raw = _pb_bytes(&r, &raw_len);
        } else if (field == 4 && wire == 2) { // float_data packed
            uint64_t blen = 0;
            const uint8_t* sub = _pb_bytes(&r, &blen);
            if (!r.err && sub) {
                if (blen % 4 != 0) r.err = 1;
                for (uint64_t o = 0; o + 4 <= blen; o += 4) { float fv; memcpy(&fv, sub + o, 4); OX_PUSHVAL((double)fv); }
            }
        } else if (field == 5 && wire == 2) { // int32_data packed varint
            uint64_t blen = 0;
            const uint8_t* sub = _pb_bytes(&r, &blen);
            if (sub && !r.err) {
                PbRd sr; sr.base = sub; sr.len = (size_t)blen; sr.pos = 0; sr.err = 0;
                while (sr.pos < sr.len) OX_PUSHVAL((double)(int32_t)_pb_varint(&sr));
                if (sr.err) r.err = 1;
            }
        } else if (field == 7 && wire == 2) { // int64_data packed varint
            uint64_t blen = 0;
            const uint8_t* sub = _pb_bytes(&r, &blen);
            if (sub && !r.err) {
                PbRd sr; sr.base = sub; sr.len = (size_t)blen; sr.pos = 0; sr.err = 0;
                while (sr.pos < sr.len) OX_PUSHVAL((double)(int64_t)_pb_varint(&sr));
                if (sr.err) r.err = 1;
            }
        } else if (field == 11 && wire == 2) { // double_data packed
            uint64_t blen = 0;
            const uint8_t* sub = _pb_bytes(&r, &blen);
            if (!r.err && sub) {
                if (blen % 8 != 0) r.err = 1;
                for (uint64_t o = 0; o + 8 <= blen; o += 8) { double dv; memcpy(&dv, sub + o, 8); OX_PUSHVAL(dv); }
            }
        } else if (field == 14 && wire == 0) {
            int64_t loc = (int64_t)_pb_varint(&r);
            if (loc != 0) { free(vals); _set_err("onnx: external tensor data not supported"); return NULL; }
        } else {
            _pb_skip(&r, wire);
        }
    }
    if (r.err || ndim > 8) { free(vals); _set_err("onnx: malformed TensorProto"); return NULL; }
    __uint128_t numel128 = 1;
    for (int64_t d = 0; d < ndim; d++) {
        if (dims[d] < 0) { free(vals); _set_err("onnx: negative dim"); return NULL; }
        numel128 *= (uint64_t)dims[d];
        if (numel128 > ((__uint128_t)1 << 40)) { free(vals); _set_err("onnx: tensor dims too large"); return NULL; }
    }
    if (ndim == 0) numel128 = 1;
    int64_t numel = (int64_t)numel128;
    // Data must cover the declared numel: never let a crafted
    // header force an allocation far beyond the actual data.
    {
        uint64_t elem_bytes = 0;
        switch (dtype) {
            case 1: elem_bytes = 4; break;
            case 10: elem_bytes = 2; break;
            case 11: elem_bytes = 8; break;
            case 6: elem_bytes = 4; break;
            case 7: elem_bytes = 8; break;
            case 3: elem_bytes = 1; break;
            default: break;
        }
        if (raw) {
            if (elem_bytes == 0) { free(vals); _set_errf("onnx: unsupported tensor dtype %lld", (long long)dtype); return NULL; }
            __uint128_t need = numel128 * elem_bytes;
            if (need > raw_len) { free(vals); _set_err("onnx: raw tensor data shorter than declared dims"); return NULL; }
        } else if (vals) {
            if ((__uint128_t)(uint64_t)nvals < numel128) { free(vals); _set_err("onnx: tensor data shorter than declared dims"); return NULL; }
        } else if (numel128 != 0) {
            free(vals); _set_err("onnx: tensor has no data"); return NULL;
        }
    }
    int is_f32 = (dtype == 1 || dtype == 10);
    FlintTensor* t = (FlintTensor*)flt_empty((int)(ndim > 0 ? ndim : 1), ndim > 0 ? dims : (int64_t[]){1}, is_f32);
    if (!t) { free(vals); return NULL; }
    if (raw) {
        // interpret raw bytes by dtype (little-endian host order)
        switch (dtype) {
            case 1: if (raw_len >= (uint64_t)numel * 4) memcpy(t->data32, raw, (size_t)numel * 4); break;
            case 10: { const uint16_t* h = (const uint16_t*)raw; for (int64_t i = 0; i < numel; i++) t->data32[i] = _h2f16(h[i]); break; }
            case 11: { const double* dv = (const double*)raw; for (int64_t i = 0; i < numel; i++) t->data[i] = dv[i]; break; }
            case 6: { const int32_t* iv = (const int32_t*)raw; for (int64_t i = 0; i < numel; i++) t->data[i] = (double)iv[i]; break; }
            case 7: { const int64_t* iv = (const int64_t*)raw; for (int64_t i = 0; i < numel; i++) t->data[i] = (double)iv[i]; break; }
            case 3: { const uint8_t* iv = raw; for (int64_t i = 0; i < numel; i++) t->data[i] = (double)iv[i]; break; }
            default: break;
        }
    } else if (vals) {
        for (int64_t i = 0; i < numel && i < nvals; i++) _ox_set(t, i, vals[i]);
    }
    free(vals);
    #undef OX_PUSHVAL
    return t;
}

static void _onnx_parse_attr(const uint8_t* base, size_t len, OnnxAttr* at) {
    memset(at, 0, sizeof(*at));
    PbRd r;
    r.base = base; r.len = len; r.pos = 0; r.err = 0;
    while (r.pos < r.len && !r.err) {
        int field = 0, wire = 0;
        if (!_pb_tag(&r, &field, &wire)) break;
        if (field == 1 && wire == 2) {
            uint64_t nl = 0;
            const uint8_t* s = _pb_bytes(&r, &nl);
            if (s && !r.err) { at->name = (char*)malloc((size_t)nl + 1); memcpy(at->name, s, (size_t)nl); at->name[nl] = '\0'; }
        } else if (field == 2 && wire == 5) {
            if (r.pos + 4 > r.len) { r.err = 1; break; }
            float fv; memcpy(&fv, r.base + r.pos, 4); r.pos += 4; at->f = fv;
        } else if (field == 3 && wire == 0) {
            at->i = (int64_t)_pb_varint(&r);
        } else if (field == 8 && wire == 2) {
            uint64_t blen = 0;
            const uint8_t* sub = _pb_bytes(&r, &blen);
            if (sub && !r.err) {
                PbRd sr; sr.base = sub; sr.len = (size_t)blen; sr.pos = 0; sr.err = 0;
                int64_t cap = 0;
                while (sr.pos < sr.len && !sr.err) {
                    if (at->n_ints >= cap) { cap = cap ? cap * 2 : 8; at->ints = (int64_t*)realloc(at->ints, (size_t)cap * sizeof(int64_t)); }
                    at->ints[at->n_ints++] = (int64_t)_pb_varint(&sr);
                }
                if (sr.err) r.err = 1;
            }
        } else if (field == 8 && wire == 0) {
            at->ints = (int64_t*)realloc(at->ints, (size_t)(at->n_ints + 1) * sizeof(int64_t));
            at->ints[at->n_ints++] = (int64_t)_pb_varint(&r);
        } else {
            _pb_skip(&r, wire);
        }
    }
}

static const OnnxAttr* _onnx_attr(const OnnxNode* nd, const char* name) {
    for (int64_t i = 0; i < nd->n_attrs; i++)
        if (nd->attrs[i].name && strcmp(nd->attrs[i].name, name) == 0) return &nd->attrs[i];
    return NULL;
}

KxOnnxModel* kx_onnx_load(const char* path) {
    if (!path) { _set_err("onnx: empty path"); return NULL; }
    FILE* f = fopen(path, "rb");
    if (!f) { _set_errf("onnx: cannot open %s", path); return NULL; }
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    if (fsz <= 0 || fsz > (1L << 31)) { fclose(f); _set_err("onnx: bad file size"); return NULL; }
    fseek(f, 0, SEEK_SET);
    uint8_t* buf = (uint8_t*)malloc((size_t)fsz);
    if (!buf) { fclose(f); _set_err("out of memory"); return NULL; }
    if (fread(buf, 1, (size_t)fsz, f) != (size_t)fsz) { free(buf); fclose(f); _set_err("onnx: short read"); return NULL; }
    fclose(f);
    KxOnnxModel* m = (KxOnnxModel*)calloc(1, sizeof(KxOnnxModel));
    if (!m) { free(buf); _set_err("out of memory"); return NULL; }
    PbRd r;
    r.base = buf; r.len = (size_t)fsz; r.pos = 0; r.err = 0;
    const uint8_t* graph = NULL;
    size_t graph_len = 0;
    while (r.pos < r.len && !r.err) {
        int field = 0, wire = 0;
        if (!_pb_tag(&r, &field, &wire)) break;
        if (field == 7 && wire == 2) {
            uint64_t gl = 0;
            graph = _pb_bytes(&r, &gl);
            graph_len = (size_t)gl;
        } else _pb_skip(&r, wire);
    }
    if (r.err || !graph) {
        _set_err("onnx: no graph field (not a ModelProto?)");
        free(buf);
        kx_onnx_free(m);
        return NULL;
    }
    PbRd gr;
    gr.base = graph; gr.len = graph_len; gr.pos = 0; gr.err = 0;
    int failed = 0;
    while (gr.pos < gr.len && !gr.err && !failed) {
        int field = 0, wire = 0;
        if (!_pb_tag(&gr, &field, &wire)) break;
        if (field == 1 && wire == 2) { // node
            uint64_t nl = 0;
            const uint8_t* nb = _pb_bytes(&gr, &nl);
            if (!nb || gr.err) { failed = 1; break; }
            OnnxNode nd;
            memset(&nd, 0, sizeof(nd));
            PbRd nr;
            nr.base = nb; nr.len = (size_t)nl; nr.pos = 0; nr.err = 0;
            while (nr.pos < nr.len && !nr.err) {
                int nf = 0, nw2 = 0;
                if (!_pb_tag(&nr, &nf, &nw2)) break;
                if ((nf == 1 || nf == 2) && nw2 == 2) {
                    uint64_t sl = 0;
                    const uint8_t* sb = _pb_bytes(&nr, &sl);
                    if (!sb || nr.err) break;
                    char* name = (char*)malloc((size_t)sl + 1);
                    memcpy(name, sb, (size_t)sl);
                    name[sl] = '\0';
                    if (nf == 1) {
                        nd.inputs = (char**)realloc(nd.inputs, (size_t)(nd.n_in + 1) * sizeof(char*));
                        nd.inputs[nd.n_in++] = name;
                    } else {
                        nd.outputs = (char**)realloc(nd.outputs, (size_t)(nd.n_out + 1) * sizeof(char*));
                        nd.outputs[nd.n_out++] = name;
                    }
                } else if (nf == 4 && nw2 == 2) {
                    uint64_t sl = 0;
                    const uint8_t* sb = _pb_bytes(&nr, &sl);
                    if (sb && !nr.err) {
                        nd.op = (char*)malloc((size_t)sl + 1);
                        memcpy(nd.op, sb, (size_t)sl);
                        nd.op[sl] = '\0';
                    }
                } else if (nf == 5 && nw2 == 2) {
                    uint64_t al = 0;
                    const uint8_t* ab = _pb_bytes(&nr, &al);
                    if (!ab || nr.err) break;
                    nd.attrs = (OnnxAttr*)realloc(nd.attrs, (size_t)(nd.n_attrs + 1) * sizeof(OnnxAttr));
                    _onnx_parse_attr(ab, (size_t)al, &nd.attrs[nd.n_attrs++]);
                } else _pb_skip(&nr, nw2);
            }
            nd.op = nd.op ? nd.op : strdup("");
            m->nodes = (OnnxNode*)realloc(m->nodes, (size_t)(m->n_nodes + 1) * sizeof(OnnxNode));
            m->nodes[m->n_nodes++] = nd;
        } else if (field == 5 && wire == 2) { // initializer
            uint64_t tl = 0;
            const uint8_t* tb = _pb_bytes(&gr, &tl);
            if (!tb || gr.err) { failed = 1; break; }
            // tensor name: re-scan proto for field 8
            PbRd tr;
            tr.base = tb; tr.len = (size_t)tl; tr.pos = 0; tr.err = 0;
            char* tname = NULL;
            while (tr.pos < tr.len && !tr.err) {
                int tf = 0, tw = 0;
                if (!_pb_tag(&tr, &tf, &tw)) break;
                if (tf == 8 && tw == 2) {
                    uint64_t sl = 0;
                    const uint8_t* sb = _pb_bytes(&tr, &sl);
                    if (sb) { tname = (char*)malloc((size_t)sl + 1); memcpy(tname, sb, (size_t)sl); tname[sl] = '\0'; }
                } else _pb_skip(&tr, tw);
            }
            FlintTensor* tensor = _onnx_parse_tensor(tb, (size_t)tl);
            if (!tensor || !tname) {
                free(tname);
                if (tensor) flt_destroy(tensor);
                failed = 1;
                break;
            }
            _onnx_env_put(m, tname, tensor, 1, 0);
            free(tname);
        } else if ((field == 11 || field == 12) && wire == 2) { // graph input/output ValueInfo
            uint64_t vl = 0;
            const uint8_t* vb = _pb_bytes(&gr, &vl);
            if (!vb || gr.err) { failed = 1; break; }
            PbRd vr;
            vr.base = vb; vr.len = (size_t)vl; vr.pos = 0; vr.err = 0;
            char* vname = NULL;
            while (vr.pos < vr.len && !vr.err) {
                int vf = 0, vw = 0;
                if (!_pb_tag(&vr, &vf, &vw)) break;
                if (vf == 1 && vw == 2) {
                    uint64_t sl = 0;
                    const uint8_t* sb = _pb_bytes(&vr, &sl);
                    if (sb) { vname = (char*)malloc((size_t)sl + 1); memcpy(vname, sb, (size_t)sl); vname[sl] = '\0'; }
                } else _pb_skip(&vr, vw);
            }
            if (vname) {
                if (field == 11 && !m->first_input) m->first_input = vname;
                else if (field == 12 && !m->first_output) m->first_output = vname;
                else free(vname);
            }
        } else {
            _pb_skip(&gr, wire);
        }
    }
    free(buf);
    if (failed || gr.err || !m->first_output) {
        if (!g_err[0]) _set_err("onnx: malformed graph");
        kx_onnx_free(m);
        return NULL;
    }
    return m;
}

static FlintTensor* _ox_transpose_perm(FlintTensor* in, const int64_t* perm, int64_t ndim) {
    FlintTensor* t = (FlintTensor*)in;
    if (!t || ndim < 1 || ndim > 8) { _set_err("onnx: Transpose rank unsupported"); return NULL; }
    {
        int seen[8] = {0};
        for (int64_t d = 0; d < ndim; d++) {
            if (perm[d] < 0 || perm[d] >= ndim || seen[perm[d]]) { _set_err("onnx: invalid Transpose perm"); return NULL; }
            seen[perm[d]] = 1;
        }
    }
    int64_t out_shape[8];
    for (int64_t d = 0; d < ndim; d++) out_shape[d] = t->shape[perm[d]];
    FlintTensor* out = (FlintTensor*)flt_empty((int)ndim, out_shape, t->dtype == FLT_F32);
    if (!out) return NULL;
    int64_t in_str[8], out_str[8];
    _ox_strides_of(ndim, t->shape, in_str);
    _ox_strides_of(ndim, out_shape, out_str);
    for (int64_t flat = 0; flat < out->size; flat++) {
        int64_t rem = flat;
        int64_t coords[8];
        for (int64_t d = ndim - 1; d >= 0; d--) {
            int64_t dim = out_shape[d] > 0 ? out_shape[d] : 1;
            coords[d] = rem % dim;
            rem /= dim;
        }
        int64_t in_idx = 0;
        for (int64_t d = 0; d < ndim; d++) in_idx += coords[d] * in_str[perm[d]];
        _ox_set(out, flat, _ox_get(t, in_idx));
    }
    return out;
}

void* kx_onnx_run_first(KxOnnxModel* m, void* input_tensor) {
    if (!m || !input_tensor || !m->first_input) { _set_err("onnx run: bad args"); return NULL; }
    for (int64_t i = 0; i < m->n_computed; i++) {
        if (m->computed[i].owned && m->computed[i].t) flt_destroy(m->computed[i].t);
        free(m->computed[i].name);
    }
    m->n_computed = 0;
    _onnx_env_put(m, m->first_input, (FlintTensor*)input_tensor, 0, 0);
    for (int64_t ni = 0; ni < m->n_nodes; ni++) {
        OnnxNode* nd = &m->nodes[ni];
        FlintTensor* ins[16];
        int ok = nd->n_in <= 16;
        for (int64_t k = 0; k < nd->n_in && ok; k++) {
            ins[k] = _onnx_env_get(m, nd->inputs[k]);
            if (!ins[k] && nd->inputs[k][0] != '\0') ok = 0;
        }
        if (!ok || nd->n_out < 1) {
            _set_errf("onnx: unresolved inputs at node %lld (%s)", (long long)ni, nd->op);
            return NULL;
        }
        FlintTensor* out = NULL;
        int out_owned = 1;
        const char* op = nd->op;
        if (strcmp(op, "MatMul") == 0 && nd->n_in >= 2) {
            out = (FlintTensor*)flt_matmul(ins[0], ins[1]);
        } else if (strcmp(op, "Gemm") == 0 && nd->n_in >= 2) {
            const OnnxAttr* aa = _onnx_attr(nd, "alpha");
            const OnnxAttr* ab = _onnx_attr(nd, "beta");
            const OnnxAttr* ata = _onnx_attr(nd, "transA");
            const OnnxAttr* atb = _onnx_attr(nd, "transB");
            double alpha = aa ? aa->f : 1.0;
            double beta = ab ? ab->f : 1.0;
            FlintTensor* A = ins[0], *B = ins[1];
            FlintTensor* At = NULL, *Bt = NULL;
            if (ata && ata->i) { At = (FlintTensor*)flt_transpose(A, 0, 1); A = At; }
            if (atb && atb->i) { Bt = (FlintTensor*)flt_transpose(B, 0, 1); B = Bt; }
            FlintTensor* core = (FlintTensor*)flt_matmul(A, B);
            if (At) flt_destroy(At);
            if (Bt) flt_destroy(Bt);
            if (core) {
                FlintTensor* C = nd->n_in >= 3 ? ins[2] : NULL;
                if (alpha != 1.0) for (int64_t i = 0; i < core->size; i++) _ox_set(core, i, _ox_get(core, i) * alpha);
                if (C && beta != 0.0) {
                    if (beta == 1.0) {
                        FlintTensor* summed = (FlintTensor*)flt_add_tt(core, C);
                        flt_destroy(core);
                        core = summed;
                    } else {
                        for (int64_t i = 0; i < core->size; i++) {
                            double cv = C->size == core->size ? _ox_get(C, i)
                                        : C->size == 1 ? _ox_get(C, 0)
                                        : _ox_get(C, i % C->size);
                            _ox_set(core, i, _ox_get(core, i) + beta * cv);
                        }
                    }
                }
                out = core;
            }
        } else if (strcmp(op, "Add") == 0) out = (FlintTensor*)flt_add_tt(ins[0], ins[1]);
        else if (strcmp(op, "Sub") == 0) out = (FlintTensor*)flt_sub_tt(ins[0], ins[1]);
        else if (strcmp(op, "Mul") == 0) out = (FlintTensor*)flt_mul_tt(ins[0], ins[1]);
        else if (strcmp(op, "Div") == 0) out = (FlintTensor*)flt_div_tt(ins[0], ins[1]);
        else if (strcmp(op, "Relu") == 0) out = (FlintTensor*)flt_relu(ins[0]);
        else if (strcmp(op, "Sigmoid") == 0) out = (FlintTensor*)flt_sigmoid(ins[0]);
        else if (strcmp(op, "Tanh") == 0) out = (FlintTensor*)flt_tanh(ins[0]);
        else if (strcmp(op, "Exp") == 0) out = (FlintTensor*)flt_exp(ins[0]);
        else if (strcmp(op, "Log") == 0) out = (FlintTensor*)flt_log(ins[0]);
        else if (strcmp(op, "Sqrt") == 0) out = (FlintTensor*)flt_sqrt(ins[0]);
        else if (strcmp(op, "Gelu") == 0) out = (FlintTensor*)flt_gelu(ins[0]);
        else if (strcmp(op, "Silu") == 0) out = (FlintTensor*)flt_silu(ins[0]);
        else if (strcmp(op, "Identity") == 0) { out = ins[0]; out_owned = 0; }
        else if (strcmp(op, "Softmax") == 0) {
            const OnnxAttr* ax = _onnx_attr(nd, "axis");
            int64_t axis = ax ? ax->i : -1;
            if (axis != -1 && axis != ins[0]->ndim - 1) {
                _set_errf("onnx: Softmax axis %lld unsupported (last dim only)", (long long)axis);
                return NULL;
            }
            out = (FlintTensor*)flt_softmax(ins[0]);
        } else if (strcmp(op, "Reshape") == 0 && nd->n_in >= 2) {
            FlintTensor* st = ins[1];
            int64_t shp[8];
            int64_t nrd = st->size < 8 ? st->size : 8;
            __uint128_t prod = 1;
            int64_t neg_at = -1;
            for (int64_t d = 0; d < nrd; d++) {
                double dv = _ox_get(st, d);
                if (!(dv >= -1.0 && dv <= 9.0e18)) { _set_err("onnx: bad Reshape shape"); return NULL; }
                shp[d] = (int64_t)dv;
                if (shp[d] == -1) {
                    if (neg_at >= 0) { _set_err("onnx: multiple -1 in Reshape"); return NULL; }
                    neg_at = d;
                } else prod *= (uint64_t)shp[d];
            }
            if (neg_at >= 0) {
                if (prod == 0 || prod > (__uint128_t)INT64_MAX || ins[0]->size % (int64_t)prod != 0) { _set_err("onnx: bad Reshape -1"); return NULL; }
                shp[neg_at] = ins[0]->size / (int64_t)prod;
            } else if (prod != (__uint128_t)ins[0]->size) {
                _set_err("onnx: Reshape size mismatch");
                return NULL;
            }
            out = (FlintTensor*)flt_reshape(ins[0], (int)nrd, shp);
        } else if (strcmp(op, "Flatten") == 0) {
            const OnnxAttr* ax = _onnx_attr(nd, "axis");
            int64_t axis = ax ? ax->i : 1;
            if (axis < 0 || axis > ins[0]->ndim) { _set_err("onnx: Flatten axis out of range"); return NULL; }
            int64_t pre = 1, post = 1;
            for (int64_t d = 0; d < axis && d < ins[0]->ndim; d++) pre *= ins[0]->shape[d];
            for (int64_t d = axis; d < ins[0]->ndim; d++) post *= ins[0]->shape[d];
            int64_t shp[2] = {pre, post};
            out = (FlintTensor*)flt_reshape(ins[0], 2, shp);
        } else if (strcmp(op, "Transpose") == 0) {
            const OnnxAttr* pm = _onnx_attr(nd, "perm");
            int64_t ndim = ins[0]->ndim;
            int64_t perm[8];
            if (pm && pm->n_ints != ndim) { _set_err("onnx: Transpose perm length mismatch"); return NULL; }
            if (pm) {
                for (int64_t d = 0; d < ndim; d++) perm[d] = pm->ints[d];
            } else {
                for (int64_t d = 0; d < ndim; d++) perm[d] = ndim - 1 - d;
            }
            out = _ox_transpose_perm(ins[0], perm, ndim);
        } else if (strcmp(op, "Concat") == 0) {
            const OnnxAttr* ax = _onnx_attr(nd, "axis");
            int64_t axis = ax ? ax->i : 1;
            int64_t ndim = ins[0]->ndim;
            if (axis < 0) axis += ndim;
            if (ndim < 1 || ndim > 8 || axis < 0 || axis >= ndim) { _set_err("onnx: Concat axis out of range"); return NULL; }
            for (int64_t k = 0; k < nd->n_in; k++) {
                if (ins[k]->ndim != ndim) { _set_err("onnx: Concat input rank mismatch"); return NULL; }
                for (int64_t d = 0; d < ndim; d++)
                    if (d != axis && ins[k]->shape[d] != ins[0]->shape[d]) { _set_err("onnx: Concat shape mismatch"); return NULL; }
            }
            int64_t oshape[8];
            for (int64_t d = 0; d < ndim; d++) oshape[d] = ins[0]->shape[d];
            int64_t total_axis = 0;
            for (int64_t k = 0; k < nd->n_in; k++) total_axis += ins[k]->shape[axis];
            oshape[axis] = total_axis;
            out = (FlintTensor*)flt_empty((int)ndim, oshape, ins[0]->dtype == FLT_F32);
            if (out) {
                int64_t ostr[8];
                _ox_strides_of(ndim, oshape, ostr);
                int64_t offset = 0;
                for (int64_t k = 0; k < nd->n_in; k++) {
                    FlintTensor* src = ins[k];
                    int64_t sstr[8];
                    _ox_strides_of(ndim, src->shape, sstr);
                    for (int64_t flat = 0; flat < src->size; flat++) {
                        int64_t rem = flat;
                        int64_t coords[8];
                        for (int64_t d = ndim - 1; d >= 0; d--) {
                            int64_t dim = src->shape[d] > 0 ? src->shape[d] : 1;
                            coords[d] = rem % dim;
                            rem /= dim;
                        }
                        coords[axis] += offset;
                        int64_t oi = 0;
                        for (int64_t d = 0; d < ndim; d++) oi += coords[d] * ostr[d];
                        _ox_set(out, oi, _ox_get(src, flat));
                    }
                    offset += src->shape[axis];
                }
            }
        } else {
            _set_errf("onnx: unsupported op '%s' at node %lld", nd->op, (long long)ni);
            return NULL;
        }
        if (!out) {
            _set_errf("onnx: node %lld (%s) failed", (long long)ni, nd->op);
            return NULL;
        }
        _onnx_env_put(m, nd->outputs[0], out, out_owned, 1);
    }
    FlintTensor* result = _onnx_env_get(m, m->first_output);
    if (!result) _set_err("onnx: graph output not produced");
    return result;
}

void kx_onnx_free(KxOnnxModel* m) {
    if (!m) return;
    for (int64_t i = 0; i < m->n_env; i++) {
        free(m->env[i].name);
        if (m->env[i].owned && m->env[i].t) flt_destroy(m->env[i].t);
    }
    free(m->env);
    for (int64_t i = 0; i < m->n_computed; i++) {
        free(m->computed[i].name);
        if (m->computed[i].owned && m->computed[i].t) flt_destroy(m->computed[i].t);
    }
    free(m->computed);
    for (int64_t i = 0; i < m->n_nodes; i++) {
        OnnxNode* nd = &m->nodes[i];
        free(nd->op);
        for (int64_t k = 0; k < nd->n_in; k++) free(nd->inputs[k]);
        free(nd->inputs);
        for (int64_t k = 0; k < nd->n_out; k++) free(nd->outputs[k]);
        free(nd->outputs);
        for (int64_t k = 0; k < nd->n_attrs; k++) {
            free(nd->attrs[k].name);
            free(nd->attrs[k].ints);
        }
        free(nd->attrs);
    }
    free(m->nodes);
    free(m->first_input);
    free(m->first_output);
    free(m);
}

// ---- HTTP serve -----------------------------------------------------------------------------

static int _send_all(int fd, const char* buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t w = send(fd, buf + sent, len - sent, 0);
        if (w <= 0) return 0;
        sent += (size_t)w;
    }
    return 1;
}

static char* _json_escape(const char* s) {
    static const char hexd[] = "0123456789abcdef";
    size_t n = strlen(s);
    char* out = (char*)malloc(n * 6 + 1);
    if (!out) return NULL;
    size_t w = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
            case '"': out[w++] = '\\'; out[w++] = '"'; break;
            case '\\': out[w++] = '\\'; out[w++] = '\\'; break;
            case '\n': out[w++] = '\\'; out[w++] = 'n'; break;
            case '\r': out[w++] = '\\'; out[w++] = 'r'; break;
            case '\t': out[w++] = '\\'; out[w++] = 't'; break;
            default:
                if (c < 0x20) {
                    out[w++] = '\\'; out[w++] = 'u'; out[w++] = '0'; out[w++] = '0';
                    out[w++] = hexd[c >> 4]; out[w++] = hexd[c & 15];
                } else out[w++] = (char)c;
                break;
        }
    }
    out[w] = '\0';
    return out;
}

static long _find_sub(const char* hay, size_t hlen, const char* needle) {
    size_t nl = strlen(needle);
    if (nl == 0 || hlen < nl) return -1;
    for (size_t i = 0; i + nl <= hlen; i++)
        if (memcmp(hay + i, needle, nl) == 0) return (long)i;
    return -1;
}

int kx_model_serve(KxModel* m, int64_t port) {
    if (!m || port <= 0 || port > 65535) { _set_err("serve: bad args"); return 0; }
    signal(SIGPIPE, SIG_IGN);
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) { _set_err("serve: socket failed"); return 0; }
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    // Production default: loopback only. FLINT_KX_SERVE_BIND=0.0.0.0
    // opts into all interfaces (plain HTTP, unauthenticated - dev/LAN
    // use only; see flint_infer.h).
    const char* bindEnv = getenv("FLINT_KX_SERVE_BIND");
    int anyBind = bindEnv && strcmp(bindEnv, "0.0.0.0") == 0;
    addr.sin_addr.s_addr = htonl(anyBind ? INADDR_ANY : INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)port);
    if (bind(srv, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        _set_errf("serve: bind port %lld failed: %s", (long long)port, strerror(errno));
        close(srv);
        return 0;
    }
    if (listen(srv, 8) != 0) {
        _set_err("serve: listen failed");
        close(srv);
        return 0;
    }
    fprintf(stderr, "kx_serve listening on port %lld\n", (long long)port);
    fflush(stderr);
    for (;;) {
        int cli = accept(srv, NULL, NULL);
        if (cli < 0) continue;
        // read headers then body per Content-Length (bounded 4MB total)
        size_t cap = 65536, len = 0;
        char* req = (char*)malloc(cap);
        if (!req) { close(cli); continue; }
        long hdr_end = -1;
        long content_length = 0;
        int failed = 0;
        while (!failed) {
            if (len >= cap) {
                if (cap >= (4u << 20)) { failed = 1; break; }
                cap *= 2;
                req = (char*)realloc(req, cap);
                if (!req) { failed = 1; break; }
            }
            ssize_t r = recv(cli, req + len, cap - len, 0);
            if (r <= 0) { failed = 1; break; }
            len += (size_t)r;
            hdr_end = _find_sub(req, len, "\r\n\r\n");
            if (hdr_end >= 0) {
                // parse Content-Length (case-insensitive key search)
                const char* cl = NULL;
                for (size_t i = 0; i + 15 <= (size_t)hdr_end; i++) {
                    const char* want = "content-length:";
                    int match = 1;
                    for (int q = 0; q < 15; q++) {
                        if (tolower((unsigned char)req[i + q]) != want[q]) { match = 0; break; }
                    }
                    if (match) { cl = req + i + 15; break; }
                }
                if (cl) content_length = strtol(cl, NULL, 10);
                if (content_length < 0 || content_length > (4 << 20)) failed = 1;
                if ((size_t)hdr_end + 4 + (size_t)content_length <= len) break;
            }
        }
        int status = 200;
        const char* status_text = "OK";
        char* body = NULL;
        if (failed || hdr_end < 0) {
            status = 400; status_text = "Bad Request";
            body = strdup("{\"error\":\"bad request\"}");
        } else {
            // request line: METHOD SP PATH
            int is_post_generate = 0;
            if (len >= 14 && memcmp(req, "POST /generate", 14) == 0 &&
                (len == 14 || req[14] == ' ' || req[14] == '?')) is_post_generate = 1;
            const char* jtext = req + hdr_end + 4;
            size_t jlen = (size_t)content_length;
            JVal* dom = is_post_generate ? flint_json_parse_dom(jtext, jlen) : NULL;
            const char* prompt = dom ? json_as_str(json_obj_get(dom, "prompt"), NULL) : NULL;
            if (!is_post_generate) {
                status = 404; status_text = "Not Found";
                body = strdup("{\"error\":\"not found (POST /generate only)\"}");
            } else if (!prompt) {
                status = 400; status_text = "Bad Request";
                body = strdup("{\"error\":\"missing prompt\"}");
            } else {
                double mt = json_as_num(json_obj_get(dom, "max_tokens"), 128.0);
                double temp = json_as_num(json_obj_get(dom, "temperature"), 0.0);
                int64_t max_tokens = (int64_t)mt;
                if (max_tokens < 1) max_tokens = 1;
                if (max_tokens > 4096) max_tokens = 4096;
                KxSampleParams sp;
                memset(&sp, 0, sizeof(sp));
                sp.temperature = (float)temp;
                sp.repeat_penalty = 1.0f;
                sp.top_p = 1.0f;
                sp.seed = 12345;
                char* prompt_copy = strdup(prompt);
                char* text = kx_model_generate(m, prompt_copy, max_tokens, &sp);
                free(prompt_copy);
                if (!text) {
                    // Generic client error: kx_last_error() may embed
                    // server paths/tensor names and must never be
                    // reflected to remote callers (Batch 9 audit).
                    status = 500; status_text = "Internal Server Error";
                    body = strdup("{\"error\":\"generation failed\"}");
                } else {
                    char* esc = _json_escape(text);
                    size_t need = (esc ? strlen(esc) : 0) + 32;
                    body = (char*)malloc(need);
                    if (body) snprintf(body, need, "{\"text\":\"%s\"}", esc ? esc : "");
                    free(esc);
                    free(text);
                }
            }
            json_free(dom);
        }
        if (!body) body = strdup("{\"error\":\"internal\"}");
        char header[256];
        int hlen = snprintf(header, sizeof(header),
                            "HTTP/1.1 %d %s\r\nContent-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                            status, status_text, strlen(body));
        _send_all(cli, header, (size_t)hlen);
        _send_all(cli, body, strlen(body));
        free(body);
        free(req);
        close(cli);
    }
    return 0;
}

// ---- Flint-facing wrappers ------------------------------------------------------------------

void* flint_kx_load(const char* path, const char* quant) {
    return kx_model_load(path, quant, "auto");
}
void* flint_kx_load_budget(const char* path, const char* quant, int64_t max_weight_bytes) {
    return kx_model_load_budget(path, quant, "auto", max_weight_bytes);
}
char* flint_kx_generate(void* mp, const char* prompt, int64_t max_tokens) {
    KxSampleParams sp;
    memset(&sp, 0, sizeof(sp));
    sp.temperature = 0.0f;
    sp.repeat_penalty = 1.0f;
    sp.top_p = 1.0f;
    return kx_model_generate((KxModel*)mp, prompt, max_tokens, &sp);
}
void* flint_kx_logits(void* mp, const char* prompt) {
    return kx_model_logits((KxModel*)mp, prompt);
}
void* flint_kx_embed(void* mp, const char* text) {
    return kx_model_embed((KxModel*)mp, text);
}
void* flint_kx_onnx_run(void* mp, void* tensor) {
    return kx_onnx_run_first((KxOnnxModel*)mp, tensor);
}

void* flint_kx_encode(void* mp, const char* text) {
    KxModel* m = (KxModel*)mp;
    if (!m || !text) return NULL;
    int64_t n = 0;
    int64_t* ids = kx_model_encode(m, text, &n);
    if (!ids) return NULL;
    void* t = flt_create_1d(n > 0 ? n : 1);
    if (!t) { free(ids); return NULL; }
    FlintTensor* tt = (FlintTensor*)t;
    for (int64_t i = 0; i < n; i++) tt->data[i] = (double)ids[i];
    free(ids);
    return t;
}
