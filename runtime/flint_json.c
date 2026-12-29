// flint_json.c - see flint_json.h. Recursive descent, single pass,
// depth-capped; every read is bounds-checked against the input length.

#include "flint_json.h"

#include <stdlib.h>
#include <string.h>

#define JMAX_DEPTH 128

typedef struct {
    const char* s;
    size_t len;
    size_t pos;
    int failed;
} JParse;

static JVal* _jnew(JType t) {
    JVal* v = (JVal*)calloc(1, sizeof(JVal));
    if (v) v->type = t;
    return v;
}

static void _jskip(JParse* p) {
    while (p->pos < p->len) {
        char c = p->s[p->pos];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') p->pos++;
        else break;
    }
}

static int _jhex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Reads a \uXXXX escape at *pos (pointing just past 'u'); returns codepoint.
static int _juescape(JParse* p, unsigned* out) {
    if (p->pos + 4 > p->len) return 0;
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        int h = _jhex(p->s[p->pos + i]);
        if (h < 0) return 0;
        v = (v << 4) | (unsigned)h;
    }
    p->pos += 4;
    *out = v;
    return 1;
}

static void _jutf8(char* dst, size_t* n, unsigned cp) {
    if (cp < 0x80) {
        dst[(*n)++] = (char)cp;
    } else if (cp < 0x800) {
        dst[(*n)++] = (char)(0xC0 | (cp >> 6));
        dst[(*n)++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        dst[(*n)++] = (char)(0xE0 | (cp >> 12));
        dst[(*n)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        dst[(*n)++] = (char)(0x80 | (cp & 0x3F));
    } else {
        dst[(*n)++] = (char)(0xF0 | (cp >> 18));
        dst[(*n)++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        dst[(*n)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        dst[(*n)++] = (char)(0x80 | (cp & 0x3F));
    }
}

// Parse a string literal; returns malloc'd UTF-8 (caller owns) or NULL.
static char* _jstring(JParse* p) {
    if (p->pos >= p->len || p->s[p->pos] != '"') return NULL;
    p->pos++;
    size_t cap = 64, n = 0;
    char* buf = (char*)malloc(cap);
    if (!buf) return NULL;
    while (p->pos < p->len) {
        unsigned char c = (unsigned char)p->s[p->pos++];
        if (c == '"') {
            if (n + 1 >= cap) { cap *= 2; char* nb = (char*)realloc(buf, cap); if (!nb) { free(buf); return NULL; } buf = nb; }
            buf[n] = '\0';
            return buf;
        }
        if (c == '\\') {
            if (p->pos >= p->len) break;
            char e = p->s[p->pos++];
            unsigned cp = 0;
            int have_cp = 1;
            switch (e) {
                case '"': cp = '"'; break;
                case '\\': cp = '\\'; break;
                case '/': cp = '/'; break;
                case 'b': cp = '\b'; break;
                case 'f': cp = '\f'; break;
                case 'n': cp = '\n'; break;
                case 'r': cp = '\r'; break;
                case 't': cp = '\t'; break;
                case 'u': {
                    if (!_juescape(p, &cp)) { free(buf); return NULL; }
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        // high surrogate: a low surrogate must follow
                        if (p->pos + 6 > p->len || p->s[p->pos] != '\\' || p->s[p->pos + 1] != 'u') { free(buf); return NULL; }
                        p->pos += 2;
                        unsigned lo = 0;
                        if (!_juescape(p, &lo) || lo < 0xDC00 || lo > 0xDFFF) { free(buf); return NULL; }
                        cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
                    }
                    break;
                }
                default: free(buf); return NULL;
            }
            if (have_cp) {
                if (n + 8 >= cap) { while (n + 8 >= cap) cap *= 2; char* nb = (char*)realloc(buf, cap); if (!nb) { free(buf); return NULL; } buf = nb; }
                _jutf8(buf, &n, cp);
            }
            continue;
        }
        if (c < 0x20) { free(buf); return NULL; } // raw control char: malformed
        if (n + 2 >= cap) { cap *= 2; char* nb = (char*)realloc(buf, cap); if (!nb) { free(buf); return NULL; } buf = nb; }
        buf[n++] = (char)c;
    }
    free(buf);
    return NULL; // unterminated
}

static JVal* _jvalue(JParse* p, int depth);

static int _jpush(JVal* parent, char* key, JVal* child) {
    if (parent->n >= parent->cap) {
        int ncap = parent->cap ? parent->cap * 2 : 8;
        JVal** ni = (JVal**)realloc(parent->items, (size_t)ncap * sizeof(JVal*));
        if (!ni) return 0;
        parent->items = ni;
        if (parent->type == J_OBJ) {
            char** nk = (char**)realloc(parent->keys, (size_t)ncap * sizeof(char*));
            if (!nk) return 0;
            parent->keys = nk;
        }
        parent->cap = ncap;
    }
    if (parent->type == J_OBJ) parent->keys[parent->n] = key;
    parent->items[parent->n++] = child;
    return 1;
}

static JVal* _jvalue(JParse* p, int depth) {
    if (depth > JMAX_DEPTH || p->failed) return NULL;
    _jskip(p);
    if (p->pos >= p->len) return NULL;
    char c = p->s[p->pos];
    if (c == '{') {
        p->pos++;
        JVal* obj = _jnew(J_OBJ);
        if (!obj) return NULL;
        _jskip(p);
        if (p->pos < p->len && p->s[p->pos] == '}') { p->pos++; return obj; }
        for (;;) {
            _jskip(p);
            char* key = _jstring(p);
            if (!key) { json_free(obj); return NULL; }
            _jskip(p);
            if (p->pos >= p->len || p->s[p->pos] != ':') { free(key); json_free(obj); return NULL; }
            p->pos++;
            JVal* child = _jvalue(p, depth + 1);
            if (!child) { free(key); json_free(obj); return NULL; }
            if (!_jpush(obj, key, child)) { free(key); json_free(child); json_free(obj); return NULL; }
            _jskip(p);
            if (p->pos < p->len && p->s[p->pos] == ',') { p->pos++; continue; }
            if (p->pos < p->len && p->s[p->pos] == '}') { p->pos++; break; }
            json_free(obj);
            return NULL;
        }
        return obj;
    }
    if (c == '[') {
        p->pos++;
        JVal* arr = _jnew(J_ARR);
        if (!arr) return NULL;
        _jskip(p);
        if (p->pos < p->len && p->s[p->pos] == ']') { p->pos++; return arr; }
        for (;;) {
            JVal* child = _jvalue(p, depth + 1);
            if (!child) { json_free(arr); return NULL; }
            if (!_jpush(arr, NULL, child)) { json_free(child); json_free(arr); return NULL; }
            _jskip(p);
            if (p->pos < p->len && p->s[p->pos] == ',') { p->pos++; continue; }
            if (p->pos < p->len && p->s[p->pos] == ']') { p->pos++; break; }
            json_free(arr);
            return NULL;
        }
        return arr;
    }
    if (c == '"') {
        char* str = _jstring(p);
        if (!str) return NULL;
        JVal* v = _jnew(J_STR);
        if (!v) { free(str); return NULL; }
        v->str = str;
        return v;
    }
    if (c == 't' && p->len - p->pos >= 4 && memcmp(p->s + p->pos, "true", 4) == 0) {
        p->pos += 4;
        JVal* v = _jnew(J_BOOL); if (v) v->num = 1.0;
        return v;
    }
    if (c == 'f' && p->len - p->pos >= 5 && memcmp(p->s + p->pos, "false", 5) == 0) {
        p->pos += 5;
        JVal* v = _jnew(J_BOOL); if (v) v->num = 0.0;
        return v;
    }
    if (c == 'n' && p->len - p->pos >= 4 && memcmp(p->s + p->pos, "null", 4) == 0) {
        p->pos += 4;
        return _jnew(J_NULL);
    }
    // number: strictly validated token shape, value via strtod on a copy
    {
        size_t start = p->pos;
        if (p->pos < p->len && p->s[p->pos] == '-') p->pos++;
        int digits = 0;
        while (p->pos < p->len && p->s[p->pos] >= '0' && p->s[p->pos] <= '9') { p->pos++; digits++; }
        if (p->pos < p->len && p->s[p->pos] == '.') {
            p->pos++;
            while (p->pos < p->len && p->s[p->pos] >= '0' && p->s[p->pos] <= '9') { p->pos++; digits++; }
        }
        if (p->pos < p->len && (p->s[p->pos] == 'e' || p->s[p->pos] == 'E')) {
            p->pos++;
            if (p->pos < p->len && (p->s[p->pos] == '+' || p->s[p->pos] == '-')) p->pos++;
            int ed = 0;
            while (p->pos < p->len && p->s[p->pos] >= '0' && p->s[p->pos] <= '9') { p->pos++; ed++; }
            if (!ed) return NULL;
        }
        if (!digits || p->pos == start) return NULL;
        size_t nlen = p->pos - start;
        char* tmp = (char*)malloc(nlen + 1);
        if (!tmp) return NULL;
        memcpy(tmp, p->s + start, nlen);
        tmp[nlen] = '\0';
        char* endp = NULL;
        double v = strtod(tmp, &endp);
        int ok = (endp && *endp == '\0');
        free(tmp);
        if (!ok) return NULL;
        JVal* jv = _jnew(J_NUM);
        if (jv) jv->num = v;
        return jv;
    }
}

JVal* flint_json_parse_dom(const char* text, size_t len) {
    if (!text) return NULL;
    JParse p;
    p.s = text; p.len = len; p.pos = 0; p.failed = 0;
    JVal* v = _jvalue(&p, 0);
    if (!v) return NULL;
    _jskip(&p);
    if (p.pos != p.len) { json_free(v); return NULL; }
    return v;
}

void json_free(JVal* v) {
    if (!v) return;
    for (int i = 0; i < v->n; i++) {
        json_free(v->items[i]);
        if (v->type == J_OBJ && v->keys) free(v->keys[i]);
    }
    free(v->items);
    free(v->keys);
    free(v->str);
    free(v);
}

const JVal* json_obj_get(const JVal* obj, const char* key) {
    if (!obj || obj->type != J_OBJ || !key) return NULL;
    for (int i = 0; i < obj->n; i++)
        if (obj->keys && obj->keys[i] && strcmp(obj->keys[i], key) == 0) return obj->items[i];
    return NULL;
}

const char* json_as_str(const JVal* v, const char* dflt) {
    return (v && v->type == J_STR && v->str) ? v->str : dflt;
}
double json_as_num(const JVal* v, double dflt) {
    return (v && (v->type == J_NUM || v->type == J_BOOL)) ? v->num : dflt;
}
int json_as_bool(const JVal* v, int dflt) {
    return (v && v->type == J_BOOL) ? (int)v->num : dflt;
}
char* json_strdup_str(const JVal* v) {
    if (!v || v->type != J_STR || !v->str) return NULL;
    size_t n = strlen(v->str) + 1;
    char* r = (char*)malloc(n);
    if (r) memcpy(r, v->str, n);
    return r;
}
