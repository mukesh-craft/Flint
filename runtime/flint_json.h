// flint_json.h - minimal hardened JSON DOM parser (Batch 7 infrastructure).
//
// Used for safetensors headers, model configs and tokenizer.json - all
// untrusted inputs (spec section 10). Every parse is bounds-checked with
// a nesting-depth cap; strings handle escapes including \uXXXX surrogate
// pairs (encoded to UTF-8). Allocation failure is a parse failure, never
// a crash. DOM is freed with json_free; accessors below borrow.
#ifndef FLINT_JSON_H
#define FLINT_JSON_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { J_NULL = 0, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ } JType;

typedef struct JVal {
    JType type;
    double num;              // J_NUM / J_BOOL (0/1)
    char* str;               // J_STR (owned, NUL-terminated, UTF-8)
    struct JVal** items;     // J_ARR / J_OBJ (owned children)
    char** keys;             // J_OBJ only (owned keys, parallel to items)
    int n;
    int cap;
} JVal;

// Parse [text, text+len). Returns NULL on any malformed input.
JVal* flint_json_parse_dom(const char* text, size_t len);
void json_free(JVal* v);

// Object lookup (NULL if absent or not an object). Borrowed result.
const JVal* json_obj_get(const JVal* obj, const char* key);
// Typed accessors with defaults (wrong type -> default).
const char* json_as_str(const JVal* v, const char* dflt);
double json_as_num(const JVal* v, double dflt);
int json_as_bool(const JVal* v, int dflt);
// Duplicate a string value (owned by caller, free with free()).
char* json_strdup_str(const JVal* v);

#ifdef __cplusplus
}
#endif
#endif // FLINT_JSON_H
