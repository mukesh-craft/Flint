// flint_bpe.c - byte-level BPE trainer. See flint_bpe.h.
// Sennrich-style iterative pair merging over DISTINCT pre-tokens
// (weighted by frequency). Pair counts are maintained
// incrementally with an inverted pair->words index and a lazy
// generation-stamped max-heap: per merge only the words containing
// the best pair are revisited (subtract old pairs, merge the
// sequence in place, add new pairs). Tie-breaking (highest count,
// then lexicographic token bytes) is total, so exports are
// byte-identical across runs. The corpus is streamed line by line.

#define _POSIX_C_SOURCE 200809L

#include "flint_bpe.h"
#include "flint_data.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>

#define BPE_DEFAULT_DISTINCT 2000000ULL
#define BPE_MAX_INITIAL      64000000ULL
#define BPE_MAX_WORD_BYTES   1024ULL
#define BPE_MAX_LINE_BYTES   (4u << 20)
#define BPE_MAX_MERGES_CAP   1000000LL

typedef struct { uint8_t* bytes; uint32_t len; } BpeTok;
typedef struct {
    uint8_t* bytes;
    uint32_t len;
    uint64_t freq;
    uint32_t* seq;
    uint32_t seq_len;
    uint32_t stamp;
} BpeWord;
typedef struct {
    uint32_t a, b;
    uint64_t count;
    uint32_t gen;
    uint32_t* words;
    uint32_t nwords, capwords;
    int used;
} BpePairSlot;
typedef struct { uint64_t count; uint32_t a, b, gen; } BpeHeapEnt;

typedef struct {
    BpeTok* toks; uint32_t ntoks, captoks;
    BpeWord* words; uint32_t nwords, capwords;
    int32_t* word_hash; uint32_t word_hash_cap;
    BpePairSlot* pairs; uint32_t pair_cap, pair_used;
    BpeHeapEnt* heap; uint32_t heap_len, heap_cap;
    uint32_t* merges_a; uint32_t* merges_b; int64_t merges_cap;
    int64_t max_merges, min_frequency;
    uint64_t max_distinct, total_initial;
    uint64_t words_seen, skipped_long;
    uint32_t cur_stamp;
    int failed;
} BpeTrain;

static void _bpe_fail(BpeTrain* tr, const char* msg) {
    tr->failed = 1;
    kx_data_set_error("%s", msg);
}

static uint64_t _bpe_hash_bytes(const uint8_t* p, size_t n) {
    uint64_t h = 1469598103934665603ULL ^ (uint64_t)n;
    for (size_t i = 0; i < n; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}
static uint64_t _bpe_hash_pair(uint32_t a, uint32_t b) {
    uint64_t x = ((uint64_t)a << 32) | (uint64_t)b;
    x ^= x >> 33; x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return x;
}

static int _bpe_tok_cmp(BpeTrain* tr, uint32_t x, uint32_t y) {
    BpeTok* tx = &tr->toks[x];
    BpeTok* ty = &tr->toks[y];
    uint32_t m = tx->len < ty->len ? tx->len : ty->len;
    int c = m ? memcmp(tx->bytes, ty->bytes, m) : 0;
    if (c != 0) return c;
    if (tx->len < ty->len) return -1;
    if (tx->len > ty->len) return 1;
    return 0;
}

// ---- token store ----------------------------------------------------------------

static int _bpe_tok_push(BpeTrain* tr, const uint8_t* bytes, uint32_t len) {
    if (tr->ntoks >= tr->captoks) {
        uint32_t nc = tr->captoks ? tr->captoks * 2 : 1024;
        if (nc < tr->captoks) { _bpe_fail(tr, "bpe: token store overflow"); return 0; }
        BpeTok* nb = (BpeTok*)realloc(tr->toks, (size_t)nc * sizeof(BpeTok));
        if (!nb) { _bpe_fail(tr, "bpe: out of memory"); return 0; }
        tr->toks = nb;
        tr->captoks = nc;
    }
    uint8_t* copy = (uint8_t*)malloc(len > 0 ? len : 1);
    if (!copy) { _bpe_fail(tr, "bpe: out of memory"); return 0; }
    if (len) memcpy(copy, bytes, len);
    tr->toks[tr->ntoks].bytes = copy;
    tr->toks[tr->ntoks].len = len;
    tr->ntoks++;
    return 1;
}

// ---- heap (lazy max-heap by count, then lexicographic bytes) --------------------

static int _bpe_ent_better(BpeTrain* tr, const BpeHeapEnt* x, const BpeHeapEnt* y) {
    if (x->count != y->count) return x->count > y->count;
    int c = _bpe_tok_cmp(tr, x->a, y->a);
    if (c != 0) return c < 0;
    return _bpe_tok_cmp(tr, x->b, y->b) < 0;
}
static void _bpe_heap_push(BpeTrain* tr, BpeHeapEnt e) {
    if (tr->heap_len >= tr->heap_cap) {
        uint32_t nc = tr->heap_cap ? tr->heap_cap * 2 : 1024;
        BpeHeapEnt* nb = (BpeHeapEnt*)realloc(tr->heap, (size_t)nc * sizeof(BpeHeapEnt));
        if (!nb) { _bpe_fail(tr, "bpe: out of memory"); return; }
        tr->heap = nb;
        tr->heap_cap = nc;
    }
    uint32_t i = tr->heap_len++;
    tr->heap[i] = e;
    while (i > 0) {
        uint32_t p = (i - 1) / 2;
        if (!_bpe_ent_better(tr, &tr->heap[i], &tr->heap[p])) break;
        BpeHeapEnt t = tr->heap[i]; tr->heap[i] = tr->heap[p]; tr->heap[p] = t;
        i = p;
    }
}
static int _bpe_heap_pop(BpeTrain* tr, BpeHeapEnt* out) {
    if (tr->heap_len == 0) return 0;
    *out = tr->heap[0];
    tr->heap_len--;
    if (tr->heap_len == 0) return 1;
    tr->heap[0] = tr->heap[tr->heap_len];
    uint32_t i = 0;
    for (;;) {
        uint32_t l = i * 2 + 1, r = l + 1, best = i;
        if (l < tr->heap_len && _bpe_ent_better(tr, &tr->heap[l], &tr->heap[best])) best = l;
        if (r < tr->heap_len && _bpe_ent_better(tr, &tr->heap[r], &tr->heap[best])) best = r;
        if (best == i) break;
        BpeHeapEnt t = tr->heap[i]; tr->heap[i] = tr->heap[best]; tr->heap[best] = t;
        i = best;
    }
    return 1;
}

// ---- pair map (open addressing) + inverted index --------------------------------

static int32_t _bpe_pair_find(BpeTrain* tr, uint32_t a, uint32_t b) {
    if (tr->pair_cap == 0) return -1;
    uint32_t mask = tr->pair_cap - 1;
    uint32_t i = (uint32_t)_bpe_hash_pair(a, b) & mask;
    while (tr->pairs[i].used) {
        if (tr->pairs[i].a == a && tr->pairs[i].b == b) return (int32_t)i;
        i = (i + 1) & mask;
    }
    return -1;
}
static int _bpe_pair_grow(BpeTrain* tr) {
    uint32_t nc = tr->pair_cap ? tr->pair_cap * 2 : 1024;
    BpePairSlot* nb = (BpePairSlot*)calloc(nc, sizeof(BpePairSlot));
    if (!nb) { _bpe_fail(tr, "bpe: out of memory"); return 0; }
    uint32_t mask = nc - 1;
    for (uint32_t i = 0; i < tr->pair_cap; i++) {
        if (!tr->pairs[i].used) continue;
        uint32_t j = (uint32_t)_bpe_hash_pair(tr->pairs[i].a, tr->pairs[i].b) & mask;
        while (nb[j].used) j = (j + 1) & mask;
        nb[j] = tr->pairs[i];
    }
    free(tr->pairs);
    tr->pairs = nb;
    tr->pair_cap = nc;
    return 1;
}
static int32_t _bpe_pair_slot(BpeTrain* tr, uint32_t a, uint32_t b) {
    int32_t f = _bpe_pair_find(tr, a, b);
    if (f >= 0) return f;
    if ((uint64_t)(tr->pair_used + 1) * 10 > (uint64_t)tr->pair_cap * 7) {
        if (!_bpe_pair_grow(tr)) return -1;
    }
    uint32_t mask = tr->pair_cap - 1;
    uint32_t i = (uint32_t)_bpe_hash_pair(a, b) & mask;
    while (tr->pairs[i].used) i = (i + 1) & mask;
    memset(&tr->pairs[i], 0, sizeof(BpePairSlot));
    tr->pairs[i].a = a;
    tr->pairs[i].b = b;
    tr->pairs[i].used = 1;
    tr->pair_used++;
    return (int32_t)i;
}

// delta may be negative (subtract freq). word_id >= 0 appends the
// word to the inverted list (duplicates allowed; merges dedupe
// via stamps). Pushes a heap entry whenever the count is > 0.
static void _bpe_pair_add(BpeTrain* tr, uint32_t a, uint32_t b, int64_t delta, int32_t word_id) {
    if (tr->failed || delta == 0) return;
    int32_t si = _bpe_pair_slot(tr, a, b);
    if (si < 0) return;
    BpePairSlot* s = &tr->pairs[si];
    if (delta < 0) {
        uint64_t d = (uint64_t)(-delta);
        if (s->count < d) { _bpe_fail(tr, "bpe: internal pair count underflow"); return; }
        s->count -= d;
    } else {
        s->count += (uint64_t)delta;
    }
    s->gen++;
    if (delta > 0 && word_id >= 0) {
        if (s->nwords >= s->capwords) {
            uint32_t nc = s->capwords ? s->capwords * 2 : 4;
            uint32_t* nw = (uint32_t*)realloc(s->words, (size_t)nc * sizeof(uint32_t));
            if (!nw) { _bpe_fail(tr, "bpe: out of memory"); return; }
            s->words = nw;
            s->capwords = nc;
        }
        s->words[s->nwords++] = (uint32_t)word_id;
    }
    if (s->count > 0) {
        BpeHeapEnt e;
        e.count = s->count; e.a = a; e.b = b; e.gen = s->gen;
        _bpe_heap_push(tr, e);
    }
}

// ---- word frequency store --------------------------------------------------------

static int _bpe_word_hash_grow(BpeTrain* tr) {
    uint32_t nc = tr->word_hash_cap ? tr->word_hash_cap * 2 : 1024;
    int32_t* nb = (int32_t*)calloc(nc, sizeof(int32_t));
    if (!nb) { _bpe_fail(tr, "bpe: out of memory"); return 0; }
    uint32_t mask = nc - 1;
    for (uint32_t i = 0; i < tr->nwords; i++) {
        uint32_t j = (uint32_t)_bpe_hash_bytes(tr->words[i].bytes, tr->words[i].len) & mask;
        while (nb[j] != 0) j = (j + 1) & mask;
        nb[j] = (int32_t)(i + 1);
    }
    free(tr->word_hash);
    tr->word_hash = nb;
    tr->word_hash_cap = nc;
    return 1;
}

static void _bpe_count_word(BpeTrain* tr, const uint8_t* bytes, size_t len) {
    if (tr->failed || len == 0) return;
    tr->words_seen++;
    if (len > BPE_MAX_WORD_BYTES) {
        tr->skipped_long++;
        return;
    }
    if (tr->word_hash_cap == 0 && !_bpe_word_hash_grow(tr)) return;
    uint32_t mask = tr->word_hash_cap - 1;
    uint32_t i = (uint32_t)_bpe_hash_bytes(bytes, len) & mask;
    while (tr->word_hash[i] != 0) {
        BpeWord* w = &tr->words[tr->word_hash[i] - 1];
        if (w->len == len && memcmp(w->bytes, bytes, len) == 0) {
            if (w->freq >= (1ULL << 62)) {
                _bpe_fail(tr, "bpe: corpus too large (word frequency overflow)");
                return;
            }
            w->freq++;
            return;
        }
        i = (i + 1) & mask;
    }
    // new distinct word: enforce caps before inserting
    if ((uint64_t)tr->nwords >= tr->max_distinct) {
        _bpe_fail(tr, "bpe: distinct word cap exceeded");
        return;
    }
    if (tr->total_initial + (uint64_t)len > BPE_MAX_INITIAL) {
        _bpe_fail(tr, "bpe: initial symbol cap exceeded");
        return;
    }
    if ((uint64_t)(tr->nwords + 1) * 10 > (uint64_t)tr->word_hash_cap * 7) {
        if (!_bpe_word_hash_grow(tr)) return;
        mask = tr->word_hash_cap - 1;
        i = (uint32_t)_bpe_hash_bytes(bytes, len) & mask;
        while (tr->word_hash[i] != 0) i = (i + 1) & mask;
    }
    if (tr->nwords >= tr->capwords) {
        uint32_t nc = tr->capwords ? tr->capwords * 2 : 1024;
        BpeWord* nw = (BpeWord*)realloc(tr->words, (size_t)nc * sizeof(BpeWord));
        if (!nw) { _bpe_fail(tr, "bpe: out of memory"); return; }
        tr->words = nw;
        tr->capwords = nc;
    }
    uint8_t* copy = (uint8_t*)malloc(len);
    if (!copy) { _bpe_fail(tr, "bpe: out of memory"); return; }
    memcpy(copy, bytes, len);
    BpeWord* w = &tr->words[tr->nwords];
    memset(w, 0, sizeof(*w));
    w->bytes = copy;
    w->len = (uint32_t)len;
    w->freq = 1;
    tr->word_hash[i] = (int32_t)(tr->nwords + 1);
    tr->nwords++;
    tr->total_initial += (uint64_t)len;
}

// ---- pre-tokenizer + corpus streaming --------------------------------------------

static int _bpe_class(uint8_t b) {
    if (b == ' ' || b == '\t' || b == '\n' || b == '\r' || b == '\v' || b == '\f') return 0;
    if ((b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z') || b >= 0x80) return 1;
    if (b >= '0' && b <= '9') return 2;
    return 3;
}
static int _bpe_is_letter(uint8_t b) { return _bpe_class(b) == 1; }
static uint8_t _bpe_lower(uint8_t b) {
    return (b >= 'A' && b <= 'Z') ? (uint8_t)(b - 'A' + 'a') : b;
}
// Length of a GPT-2-style contraction at s (s[0] is the quote), or 0.
static size_t _bpe_contraction_len(const uint8_t* s, size_t n) {
    if (n < 2 || s[0] != '\'') return 0;
    uint8_t c1 = _bpe_lower(s[1]);
    if (c1 == 's' || c1 == 't' || c1 == 'm' || c1 == 'd') {
        if (n == 2 || !_bpe_is_letter(s[2])) return 2;
        return 0;
    }
    if (n >= 3) {
        uint8_t c2 = _bpe_lower(s[2]);
        int ok = (c1 == 'r' && c2 == 'e') || (c1 == 'v' && c2 == 'e') || (c1 == 'l' && c2 == 'l');
        if (ok && (n == 3 || !_bpe_is_letter(s[3]))) return 3;
    }
    return 0;
}

static void _bpe_emit(BpeTrain* tr, const uint8_t* s, size_t len, int pending_space) {
    if (!pending_space) {
        _bpe_count_word(tr, s, len);
        return;
    }
    uint8_t* tmp = (uint8_t*)malloc(len + 1);
    if (!tmp) { _bpe_fail(tr, "bpe: out of memory"); return; }
    tmp[0] = ' ';
    if (len) memcpy(tmp + 1, s, len);
    _bpe_count_word(tr, tmp, len + 1);
    free(tmp);
}

// Simplified GPT-2-pattern pre-tokenization over one special-free
// segment: class runs (letters incl. >=0x80, digits, punctuation,
// whitespace); a single trailing space of a whitespace run attaches
// to the following token; contractions split off as own pre-tokens.
static void _bpe_pretok_segment(BpeTrain* tr, const uint8_t* s, size_t n) {
    size_t i = 0;
    int pending_space = 0;
    while (i < n && !tr->failed) {
        int cls = _bpe_class(s[i]);
        if (cls == 0) {
            size_t j = i;
            while (j < n && _bpe_class(s[j]) == 0) j++;
            if (j < n && s[j - 1] == ' ') {
                if (j - i > 1) _bpe_emit(tr, s + i, j - i - 1, 0);
                pending_space = 1;
            } else {
                _bpe_emit(tr, s + i, j - i, 0);
                pending_space = 0;
            }
            i = j;
            continue;
        }
        if (s[i] == '\'') {
            size_t clen = _bpe_contraction_len(s + i, n - i);
            if (clen > 0) {
                _bpe_emit(tr, s + i, clen, pending_space);
                pending_space = 0;
                i += clen;
                continue;
            }
        }
        size_t j = i;
        while (j < n && s[j] != '\'' && _bpe_class(s[j]) == cls) j++;
        _bpe_emit(tr, s + i, j - i, pending_space);
        pending_space = 0;
        i = j;
    }
}

static int _bpe_scan_corpus(BpeTrain* tr, const char* path,
                            const char* const* specials, int64_t n_specials) {
    FILE* f = fopen(path, "rb");
    if (!f) {
        kx_data_set_error("bpe: cannot open corpus: %s", path);
        return 0;
    }
    char* line = NULL;
    size_t cap = 0;
    ssize_t r;
    while ((r = getline(&line, &cap, f)) >= 0) {
        if ((size_t)r > BPE_MAX_LINE_BYTES) {
            kx_data_set_error("bpe: corpus line exceeds 4 MiB cap");
            free(line);
            fclose(f);
            return 0;
        }
        const uint8_t* s = (const uint8_t*)line;
        size_t len = (size_t)r;
        size_t seg = 0, i = 0;
        while (i < len && !tr->failed) {
            size_t bestlen = 0;
            for (int64_t k = 0; k < n_specials; k++) {
                size_t sl = strlen(specials[k]);
                if (sl > bestlen && sl <= len - i && memcmp(s + i, specials[k], sl) == 0)
                    bestlen = sl;
            }
            if (bestlen > 0) {
                if (i > seg) _bpe_pretok_segment(tr, s + seg, i - seg);
                i += bestlen;
                seg = i;
            } else {
                i++;
            }
        }
        if (!tr->failed && len > seg) _bpe_pretok_segment(tr, s + seg, len - seg);
        if (tr->failed) {
            free(line);
            fclose(f);
            return 0;
        }
    }
    free(line);
    if (ferror(f)) {
        kx_data_set_error("bpe: error reading corpus: %s", path);
        fclose(f);
        return 0;
    }
    fclose(f);
    return 1;
}

// ---- trainer lifecycle -----------------------------------------------------------

static void _bpe_trainer_free(BpeTrain* tr) {
    if (!tr) return;
    for (uint32_t i = 0; i < tr->ntoks; i++) free(tr->toks[i].bytes);
    free(tr->toks);
    for (uint32_t i = 0; i < tr->nwords; i++) {
        free(tr->words[i].bytes);
        free(tr->words[i].seq);
    }
    free(tr->words);
    free(tr->word_hash);
    for (uint32_t i = 0; i < tr->pair_cap; i++) free(tr->pairs[i].words);
    free(tr->pairs);
    free(tr->heap);
    free(tr->merges_a);
    free(tr->merges_b);
    free(tr);
}

static int _bpe_train_loop(BpeTrain* tr) {
    // Initial symbol sequences + pair counts.
    for (uint32_t wi = 0; wi < tr->nwords && !tr->failed; wi++) {
        BpeWord* w = &tr->words[wi];
        w->seq = (uint32_t*)malloc((size_t)w->len * sizeof(uint32_t));
        if (!w->seq) { _bpe_fail(tr, "bpe: out of memory"); return 0; }
        w->seq_len = w->len;
        for (uint32_t i = 0; i < w->len; i++) w->seq[i] = w->bytes[i];
        if (w->freq > (uint64_t)INT64_MAX / 2) {
            _bpe_fail(tr, "bpe: corpus too large (frequency overflow)");
            return 0;
        }
        for (uint32_t i = 0; i + 1 < w->seq_len; i++)
            _bpe_pair_add(tr, w->seq[i], w->seq[i + 1], (int64_t)w->freq, (int32_t)wi);
    }
    if (tr->failed) return 0;
    int64_t done = 0;
    while (done < tr->max_merges) {
        BpeHeapEnt top;
        int found = 0;
        while (_bpe_heap_pop(tr, &top)) {
            int32_t si = _bpe_pair_find(tr, top.a, top.b);
            if (si < 0) continue;
            BpePairSlot* s = &tr->pairs[si];
            if (s->gen != top.gen || s->count != top.count || s->count == 0) continue;
            found = 1;
            break;
        }
        if (!found) break;
        int32_t si = _bpe_pair_find(tr, top.a, top.b);
        if (si < 0) break;
        if (tr->pairs[si].count < (uint64_t)tr->min_frequency) break;
        uint32_t a = top.a, b = top.b;
        uint32_t new_id = tr->ntoks;
        {
            uint32_t la = tr->toks[a].len, lb = tr->toks[b].len;
            uint8_t* joined = (uint8_t*)malloc((size_t)la + lb);
            if (!joined) { _bpe_fail(tr, "bpe: out of memory"); return 0; }
            memcpy(joined, tr->toks[a].bytes, la);
            memcpy(joined + la, tr->toks[b].bytes, lb);
            int ok = _bpe_tok_push(tr, joined, la + lb);
            free(joined);
            if (!ok) return 0;
        }
        // Snapshot the inverted list (it can grow during processing).
        uint32_t* wl = NULL;
        uint32_t nwl = 0;
        BpePairSlot* slot = &tr->pairs[si];
        if (slot->nwords > 0) {
            wl = (uint32_t*)malloc((size_t)slot->nwords * sizeof(uint32_t));
            if (!wl) { _bpe_fail(tr, "bpe: out of memory"); return 0; }
            memcpy(wl, slot->words, (size_t)slot->nwords * sizeof(uint32_t));
            nwl = slot->nwords;
        }
        tr->cur_stamp++;
        if (tr->cur_stamp == UINT32_MAX) {
            for (uint32_t i = 0; i < tr->nwords; i++) tr->words[i].stamp = 0;
            tr->cur_stamp = 1;
        }
        for (uint32_t li = 0; li < nwl && !tr->failed; li++) {
            uint32_t wi = wl[li];
            if (wi >= tr->nwords) continue;
            BpeWord* w = &tr->words[wi];
            if (w->stamp == tr->cur_stamp) continue;
            w->stamp = tr->cur_stamp;
            int64_t freq = (int64_t)w->freq;
            for (uint32_t i = 0; i + 1 < w->seq_len; i++)
                _bpe_pair_add(tr, w->seq[i], w->seq[i + 1], -freq, -1);
            uint32_t wr = 0;
            for (uint32_t i = 0; i < w->seq_len;) {
                if (i + 1 < w->seq_len && w->seq[i] == a && w->seq[i + 1] == b) {
                    w->seq[wr++] = new_id;
                    i += 2;
                } else {
                    w->seq[wr++] = w->seq[i++];
                }
            }
            w->seq_len = wr;
            for (uint32_t i = 0; i + 1 < w->seq_len; i++)
                _bpe_pair_add(tr, w->seq[i], w->seq[i + 1], freq, (int32_t)wi);
        }
        free(wl);
        if (tr->failed) return 0;
        tr->merges_a[done] = a;
        tr->merges_b[done] = b;
        done++;
    }
    return 1;
}

// ---- export -----------------------------------------------------------------------

static void _bpe_cp_map(int cp[256]) {
    int next = 256;
    for (int b = 0; b < 256; b++) {
        if ((b >= 33 && b <= 126) || (b >= 161 && b <= 172) || (b >= 174 && b <= 255))
            cp[b] = b;
        else
            cp[b] = next++;
    }
}

// Render token bytes via bytes-to-unicode as UTF-8. Returns malloc'd.
static char* _bpe_render(const int cp[256], const uint8_t* bytes, uint32_t len) {
    char* out = (char*)malloc((size_t)len * 3 + 1);
    if (!out) return NULL;
    size_t o = 0;
    for (uint32_t i = 0; i < len; i++) {
        int c = cp[bytes[i]];
        if (c < 0x80) {
            out[o++] = (char)c;
        } else if (c < 0x800) {
            out[o++] = (char)(0xC0 | (c >> 6));
            out[o++] = (char)(0x80 | (c & 0x3F));
        } else {
            out[o++] = (char)(0xE0 | (c >> 12));
            out[o++] = (char)(0x80 | ((c >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (c & 0x3F));
        }
    }
    out[o] = '\0';
    return out;
}

static int _bpe_write_json_str(FILE* f, const char* s) {
    if (fputc('"', f) == EOF) return 0;
    for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
        int c = *p;
        if (c == '"' || c == '\\') {
            if (fputc('\\', f) == EOF || fputc(c, f) == EOF) return 0;
        } else if (c < 0x20) {
            if (fprintf(f, "\\u%04x", c) < 0) return 0;
        } else if (fputc(c, f) == EOF) return 0;
    }
    return fputc('"', f) != EOF;
}

static int _bpe_write_vocab_obj(BpeTrain* tr, FILE* f, const int cp[256],
                                const char* const* specials, int64_t nsp) {
    if (fputc('{', f) == EOF) return 0;
    int first = 1;
    int64_t id = 0;
    for (int64_t i = 0; i < nsp; i++, id++) {
        if (!first && fputc(',', f) == EOF) return 0;
        first = 0;
        if (!_bpe_write_json_str(f, specials[i])) return 0;
        if (fprintf(f, ":%lld", (long long)id) < 0) return 0;
    }
    for (uint32_t t = 0; t < tr->ntoks; t++, id++) {
        char* r = _bpe_render(cp, tr->toks[t].bytes, tr->toks[t].len);
        if (!r) return 0;
        int ok = 1;
        if (!first && fputc(',', f) == EOF) ok = 0;
        first = 0;
        if (ok && !_bpe_write_json_str(f, r)) ok = 0;
        if (ok && fprintf(f, ":%lld", (long long)id) < 0) ok = 0;
        free(r);
        if (!ok) return 0;
    }
    return fputc('}', f) != EOF;
}

static int _bpe_export(BpeTrain* tr, const char* vocab_path, const char* merges_path,
                       const char* tokjson_path, const char* const* specials,
                       int64_t nsp, int64_t merges_done) {
    int cp[256];
    _bpe_cp_map(cp);
    int ok = 1;
    FILE* fv = fopen(vocab_path, "wb");
    if (!fv) { kx_data_set_error("bpe: cannot write vocab: %s", vocab_path); return 0; }
    if (!_bpe_write_vocab_obj(tr, fv, cp, specials, nsp)) ok = 0;
    if (fclose(fv) != 0) ok = 0;
    FILE* fm = NULL;
    if (ok) {
        fm = fopen(merges_path, "wb");
        if (!fm) { kx_data_set_error("bpe: cannot write merges: %s", merges_path); ok = 0; }
    }
    if (ok) {
        if (fputs("#version: 0.2\n", fm) == EOF) ok = 0;
        for (int64_t i = 0; i < merges_done && ok; i++) {
            char* ra = _bpe_render(cp, tr->toks[tr->merges_a[i]].bytes, tr->toks[tr->merges_a[i]].len);
            char* rb = _bpe_render(cp, tr->toks[tr->merges_b[i]].bytes, tr->toks[tr->merges_b[i]].len);
            if (!ra || !rb) ok = 0;
            if (ok && (fputs(ra, fm) == EOF || fputc(' ', fm) == EOF || fputs(rb, fm) == EOF || fputc('\n', fm) == EOF)) ok = 0;
            free(ra); free(rb);
        }
        if (fclose(fm) != 0) ok = 0;
    }
    if (ok && tokjson_path) {
        FILE* fj = fopen(tokjson_path, "wb");
        if (!fj) { kx_data_set_error("bpe: cannot write tokenizer json: %s", tokjson_path); ok = 0; }
        else {
            if (fputs("{\"version\":\"1.0\",\"model\":{\"type\":\"BPE\",\"vocab\":", fj) == EOF) ok = 0;
            if (ok && !_bpe_write_vocab_obj(tr, fj, cp, specials, nsp)) ok = 0;
            if (ok && fputs(",\"merges\":[", fj) == EOF) ok = 0;
            for (int64_t i = 0; i < merges_done && ok; i++) {
                char* ra = _bpe_render(cp, tr->toks[tr->merges_a[i]].bytes, tr->toks[tr->merges_a[i]].len);
                char* rb = _bpe_render(cp, tr->toks[tr->merges_b[i]].bytes, tr->toks[tr->merges_b[i]].len);
                if (!ra || !rb) ok = 0;
                if (ok) {
                    if (i > 0 && fputc(',', fj) == EOF) ok = 0;
                    if (ok && fputc('[', fj) == EOF) ok = 0;
                    if (ok && !_bpe_write_json_str(fj, ra)) ok = 0;
                    if (ok && fputc(',', fj) == EOF) ok = 0;
                    if (ok && !_bpe_write_json_str(fj, rb)) ok = 0;
                    if (ok && fputc(']', fj) == EOF) ok = 0;
                }
                free(ra); free(rb);
            }
            if (ok && fputs("],\"byte_fallback\":false,\"unk_token\":null}}", fj) == EOF) ok = 0;
            if (fclose(fj) != 0) ok = 0;
        }
    }
    if (!ok) {
        unlink(vocab_path);
        unlink(merges_path);
        if (tokjson_path) unlink(tokjson_path);
        if (kx_data_last_error()[0] != '\0' && strstr(kx_data_last_error(), "bpe:") == NULL)
            kx_data_set_error("bpe: failed writing output files");
        else if (kx_data_last_error()[0] == '\0')
            kx_data_set_error("bpe: failed writing output files");
    }
    return ok;
}

int64_t kx_bpe_train_default(const char* corpus_path,
                             const char* vocab_path,
                             const char* merges_path,
                             int64_t max_merges,
                             int64_t min_frequency) {
    const char* sp[1] = {"<|endoftext|>"};
    return kx_bpe_train(corpus_path, vocab_path, merges_path, NULL,
                        max_merges, min_frequency, 0, sp, 1, NULL);
}

int kx_bpe_train(const char* corpus_path,
                 const char* vocab_path,
                 const char* merges_path,
                 const char* tokenizer_json_path,
                 int64_t max_merges,
                 int64_t min_frequency,
                 int64_t max_distinct_words,
                 const char* const* specials,
                 int64_t n_specials,
                 KxBpeTrainStats* stats_out) {
    if (!corpus_path || !*corpus_path || !vocab_path || !*vocab_path ||
        !merges_path || !*merges_path) {
        kx_data_set_error("bpe: corpus/vocab/merges paths required");
        return 0;
    }
    if (strcmp(vocab_path, merges_path) == 0) {
        kx_data_set_error("bpe: vocab and merges paths must differ");
        return 0;
    }
    if (max_merges < 0 || max_merges > BPE_MAX_MERGES_CAP) {
        kx_data_set_error("bpe: max_merges must be in [0, 1000000]");
        return 0;
    }
    if (min_frequency < 1) {
        kx_data_set_error("bpe: min_frequency must be >= 1");
        return 0;
    }
    if (n_specials < 0 || (n_specials > 0 && !specials)) {
        kx_data_set_error("bpe: bad specials arguments");
        return 0;
    }
    if (!specials) n_specials = 0;
    for (int64_t i = 0; i < n_specials; i++) {
        if (!specials[i] || !*specials[i] || strchr(specials[i], '\n') || strchr(specials[i], '\r')) {
            kx_data_set_error("bpe: specials must be non-empty and contain no newline");
            return 0;
        }
    }
    BpeTrain* tr = (BpeTrain*)calloc(1, sizeof(BpeTrain));
    if (!tr) { kx_data_set_error("bpe: out of memory"); return 0; }
    tr->max_merges = max_merges;
    tr->min_frequency = min_frequency;
    tr->max_distinct = max_distinct_words > 0 ? (uint64_t)max_distinct_words : BPE_DEFAULT_DISTINCT;
    if (max_merges > 0) {
        tr->merges_a = (uint32_t*)malloc((size_t)max_merges * sizeof(uint32_t));
        tr->merges_b = (uint32_t*)malloc((size_t)max_merges * sizeof(uint32_t));
        if (!tr->merges_a || !tr->merges_b) {
            kx_data_set_error("bpe: out of memory");
            _bpe_trainer_free(tr);
            return 0;
        }
        tr->merges_cap = max_merges;
    }
    for (int b = 0; b < 256 && !tr->failed; b++) {
        uint8_t byte = (uint8_t)b;
        _bpe_tok_push(tr, &byte, 1);
    }
    int ok = !_bpe_scan_corpus(tr, corpus_path, specials, n_specials) ? 0 : 1;
    int64_t merges_done = 0;
    if (ok) ok = _bpe_train_loop(tr);
    if (ok) {
        // merges_done = tokens created beyond the initial 256.
        merges_done = tr->ntoks >= 256 ? (int64_t)(tr->ntoks - 256) : 0;
        ok = _bpe_export(tr, vocab_path, merges_path, tokenizer_json_path,
                         specials, n_specials, merges_done);
    }
    if (ok && stats_out) {
        stats_out->merges_done = merges_done;
        stats_out->vocab_size = (int64_t)n_specials + (int64_t)tr->ntoks;
        stats_out->words_seen = tr->words_seen;
        stats_out->distinct_words = tr->nwords;
        stats_out->skipped_long = tr->skipped_long;
    }
    _bpe_trainer_free(tr);
    return ok;
}
