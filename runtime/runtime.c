#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <limits.h>
#include <math.h>
#include <time.h>
#include <sys/stat.h>
// PORT(v0.0.20): POSIX-only headers below (dirent/unistd/sys-wait/regex/pthread).
// Linux + macOS + Android: fine as-is. Windows/MinGW: mostly provided by the
// toolchain; MSVC needs shims (FindFirstFile, threads, bundled regex).
#include <dirent.h>
#include <unistd.h>
#include <errno.h>
#include <ctype.h>
#include <signal.h>
// PORT: sys/wait.h (WEXITSTATUS) is POSIX-only. Windows system() already
// returns the exit code, so the header + macro are skipped there.
#ifndef _WIN32
#include <sys/wait.h>
#endif
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h> // GetSystemInfo (core count); MinGW + MSVC both have it
#include <direct.h> // _mkdir on Windows (mkdir takes no mode arg there)
#endif
// PORT: POSIX regex.h is absent from Windows toolchains (MinGW + MSVC).
// flint_regex_* below degrade to err-flagged stubs there (documented Tier-3
// gap; use string find/replace builtins instead).
#ifndef _WIN32
#include <regex.h>
#else
#define FLINT_NO_POSIX_REGEX 1
#endif
#include "flint_aegis.h"

// CLI argument globals (set by compiler-generated code in main())
int64_t flint_g_argc = 0;
char** flint_g_argv = NULL;

// Forward declarations (used by early array/string helpers before definition).
void flint_set_err(int64_t err);
// B1: panic paths are cold and never return; bounds failures are cold but
// return on the hot (in-bounds) path. Attributes keep optimizers honest
// around checks without removing any check.
void flint_panic(const char* msg) __attribute__((cold, noreturn));
void flint_bounds_check(int64_t index, int64_t length) __attribute__((cold));

void flint_print_i64(int64_t val) {
    printf("%lld", (long long)val);
}

void flint_println_i64(int64_t val) {
    printf("%lld\n", (long long)val);
}

void flint_println_f64(double val) {
    // %g like flint_f64_to_string (was %f: "3.500000" vs "3.5" elsewhere).
    printf("%g\n", val);
}

void flint_print_str(const char* s) {
    // printf("%s", NULL) is undefined behavior; guard it.
    printf("%s", s ? s : "(null)");
}

void flint_println_str(const char* s) {
    printf("%s\n", s ? s : "(null)");
}

// NOTE: `fmt` must be a trusted compile-time literal produced by the code
// generator, never untrusted user input (format-string vulnerability).
// Runtime defense-in-depth: reject %n (arbitrary write) even from trusted code.
void flint_print_fmt(const char* fmt, ...)
    __attribute__((format(printf, 1, 2)));
void flint_print_fmt(const char* fmt, ...) {
    if (!fmt) return;
    for (const char* p = fmt; *p; p++) {
        if (p[0] == '%' && p[1] == 'n') return; // refuse %n write primitive
    }
    va_list args;
    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
}

void __attribute__((cold, noreturn)) flint_panic(const char* msg) {
    // Flush user output first: otherwise prints before the panic are lost
    // (stdio buffers are discarded by abort). All PANIC paths funnel here.
    fflush(stdout);
    fflush(stderr);
    fprintf(stderr, "PANIC: %s\n", msg ? msg : "(null)");
    fflush(stderr);
    abort();
}

void __attribute__((cold)) flint_bounds_check(int64_t index, int64_t length) {
    if (__builtin_expect(index < 0 || index >= length, 0)) {
        char msg[128];
        snprintf(msg, sizeof(msg), "index %lld out of bounds for length %lld",
                 (long long)index, (long long)length);
        flint_panic(msg);
    }
}

// Free a heap string returned by any flint_str_* / flint_i64_to_string /
// flint_file_read function. Callers own the returned memory.
void flint_str_free(char* s) {
    // Check before strlen: a double free would otherwise walk poisoned bytes
    // looking for a NUL terminator.
    if (s) flint_aegis_check_live(s, "str_free");
    // Quarantined rather than freed outright when tracking is on, so a stale
    // pointer read traps instead of returning another allocation's bytes.
    flint_aegis_quarantine_free(s, s ? strlen(s) + 1 : 0);
}

// ---- Self-hosting runtime ----

int64_t flint_arg_count(void) {
    return flint_g_argc;
}

char* flint_get_arg(int64_t i) {
    if (i < 0 || i >= flint_g_argc || !flint_g_argv) return NULL;
    return flint_g_argv[i];
}

// The whole argv as a char**, so a declarative CLI parser can consume it.
// Without this, flint_cli_parse could not be called from Flint at all: the
// program could see one argument at a time but never the array the parser
// needs, which is why every CLI program hand-rolled index arithmetic.
char** flint_get_argv(void) { return flint_g_argv; }

char* flint_str_concat(const char* a, const char* b) {
    flint_aegis_check_live((void*)a, "str_concat");
    flint_aegis_check_live((void*)b, "str_concat");
    if (!a) a = "";
    if (!b) b = "";
    // Fast paths: empty side avoids malloc+memcpy (also cuts the constant
    // factor of concat-in-loop patterns like string building).
    if (*a == '\0') return strdup(b);
    if (*b == '\0') return strdup(a);
    size_t la = strlen(a);
    size_t lb = strlen(b);
    // Overflow guard: la + lb + 1 must not wrap.
    if (la > SIZE_MAX - lb - 1) return NULL;
    char* r = (char*)malloc(la + lb + 1);
    if (!r) flint_panic("out of memory");
    memcpy(r, a, la);
    memcpy(r + la, b, lb);
    r[la + lb] = '\0';
    return r;
}

int64_t flint_str_compare(const char* a, const char* b) {
    if (!a) a = "";
    if (!b) b = "";
    return (int64_t)strcmp(a, b);
}

// strlen memo for long-lived strings. The compiler reads a few large
// strings (notably the S-expr source) char-by-char through
// flint_str_length / flint_str_char_at / flint_str_substring; without this
// every access is O(n) strlen and whole passes degrade to O(n^2).
// Only strings >= 256 bytes are cached: short-string strlen is already
// cheap, and this keeps transient small strings (tokens, map keys) from
// evicting the large working set under interleaved access (a 1-entry
// cache was measured at ~0% hit rate for this reason). Flint strings are
// never length-mutated in place (all writes go to fresh buffers), so
// caching (ptr -> len) is sound. Single-threaded use only.
#define FLINT_LENCACHE_N 8
#define FLINT_LENCACHE_MIN 256
static const char* flint_lc_s[FLINT_LENCACHE_N] = { NULL, NULL, NULL, NULL,
    NULL, NULL, NULL, NULL };
static int64_t flint_lc_n[FLINT_LENCACHE_N] = { 0, 0, 0, 0, 0, 0, 0, 0 };
static unsigned flint_lc_rr = 0;

static int64_t flint_cached_strlen(const char* s) {
    int k;
    int64_t n;
    unsigned slot;
    if (!s) return 0;
    for (k = 0; k < FLINT_LENCACHE_N; k++) {
        if (s == flint_lc_s[k]) return flint_lc_n[k];
    }
    n = (int64_t)strlen(s);
    if (n >= FLINT_LENCACHE_MIN) {
        slot = flint_lc_rr++ % FLINT_LENCACHE_N;
        flint_lc_s[slot] = s;
        flint_lc_n[slot] = n;
    }
    return n;
}

int64_t flint_str_length(const char* s) {
    flint_aegis_check_live((void*)s, "str_length");
    return flint_cached_strlen(s);
}

int64_t flint_str_char_at(const char* s, int64_t i) {
    if (!s) flint_panic("str_char_at: null string");
    flint_aegis_check_live((void*)s, "str_char_at");
    int64_t len = flint_cached_strlen(s);
    flint_bounds_check(i, len);
    return (unsigned char)s[i];
}

char* flint_str_substring(const char* s, int64_t start, int64_t end) {
    if (!s) return NULL;
    flint_aegis_check_live((void*)s, "str_substring");
    int64_t slen = flint_cached_strlen(s);
    // Validate ordering and bounds — reject inverted/out-of-range slices.
    if (start < 0 || end < start || end > slen) {
        flint_panic("str_substring: invalid range");
    }
    int64_t len = end - start;               // guaranteed >= 0
    char* r = (char*)malloc((size_t)len + 1);
    if (!r) flint_panic("out of memory");
    memcpy(r, s + start, (size_t)len);
    r[len] = '\0';
    return r;
}

char* flint_i64_to_string(int64_t n) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%lld", (long long)n);
    char* r = strdup(buf);
    if (!r) flint_panic("out of memory");
    return r;
}

// Bulk scanners for reader hot loops. A single C call replaces N
// per-character Flint<->C round trips (each round trip is a Flint frame
// plus several C calls; the self-hosted reader issues ~100K of them per
// 28KB input). Stop sets mirror the Flint readers exactly:
// skip_ws {space, \n, \t, \r} (e_skip), word_end {space, \n, (, )} (e_word).
// Bounds use the length memo; positions clamp to [0, len].
int64_t flint_str_skip_ws(const char* s, int64_t pos) {
    int64_t len = flint_cached_strlen(s);
    int64_t i = pos < 0 ? 0 : pos;
    while (i < len) {
        char c = s[i];
        if (c == ' ' || c == '\n' || c == '\t' || c == '\r') i++;
        else break;
    }
    return i;
}

int64_t flint_str_word_end(const char* s, int64_t pos) {
    int64_t len = flint_cached_strlen(s);
    int64_t i = pos < 0 ? 0 : pos;
    while (i < len) {
        char c = s[i];
        if (c == ' ' || c == '\n' || c == '(' || c == ')') break;
        i++;
    }
    return i;
}

// Index of the first byte at or after `from` that appears in the
// NUL-terminated byte set `set`, or -1. The CSV reader uses it to jump
// between specials in C time instead of one Flint char_at per byte; the
// caller then slices the field out with one substring allocation.
int64_t flint_str_find_any(const char* s, int64_t from, const char* set) {
    if (!s || !set) return -1;
    int64_t len = flint_cached_strlen(s);
    int64_t i = from < 0 ? 0 : from;
    for (; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        for (const unsigned char* p = (const unsigned char*)set; *p; p++) {
            if (*p == c) return i;
        }
    }
    return -1;
}

// Max file size for flint_file_read / flint_read_file: 64 MiB (DoS cap).
#define FLINT_MAX_FILE_READ (64 * 1024 * 1024)

char* flint_file_read(const char* path) {
    if (!path) return NULL;
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    // Chunked growing buffer: works on pipes/special files (no fseek needed),
    // single pass, exponential growth => O(n) instead of 2-pass stat+read.
    size_t cap = 8192, len = 0;
    char* content = (char*)malloc(cap + 1);
    if (!content) { fclose(f); return NULL; }
    size_t n;
    while ((n = fread(content + len, 1, cap - len, f)) > 0) {
        len += n;
        if (len > FLINT_MAX_FILE_READ) { free(content); fclose(f); return NULL; }
        if (len == cap) {
            size_t ncap = cap * 2;
            if (ncap > FLINT_MAX_FILE_READ + 1) ncap = FLINT_MAX_FILE_READ + 1;
            if (ncap <= cap) { free(content); fclose(f); return NULL; }
            char* nd = (char*)realloc(content, ncap + 1);
            if (!nd) { free(content); fclose(f); return NULL; }
            content = nd; cap = ncap;
        }
        if (feof(f)) break;
    }
    if (ferror(f)) { free(content); fclose(f); return NULL; }
    content[len] = '\0';
    fclose(f);
    return content;
}

#include <time.h>
#include <unistd.h>

// Returns a monotonic timestamp in nanoseconds (for benchmarking).
int64_t flint_time_ns(void) {
#ifdef _WIN32
    // QueryPerformanceCounter is the monotonic high-res Windows clock
    // (clock_gettime is absent from some Windows toolchains entirely).
    static LARGE_INTEGER freq = {{0}};
    LARGE_INTEGER now;
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    // B1 UB audit: QuadPart*1e9 overflows signed after ~15 min at 10 MHz.
    // Divide first (quotient + remainder) so no intermediate overflows.
    {
        int64_t f = freq.QuadPart ? freq.QuadPart : 1;
        int64_t q = now.QuadPart / f, r = now.QuadPart % f;
        return q * 1000000000LL + r * 1000000000LL / f;
    }
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    // B1 UB audit: tv_sec*1e9 overflows only after ~292 years of uptime;
    // unreachable in practice, so the direct multiply is kept.
    return (int64_t)ts.tv_sec * 1000000000 + (int64_t)ts.tv_nsec;
#endif
}

// Return FILE* for standard streams (as void* for Flint's str type)
void* flint_stdin(void) { return stdin; }
void* flint_stdout(void) { return stdout; }
void* flint_stderr(void) { return stderr; }

// ---- Secure line input (flint_input_*) ---------------------------------
//
// A small, bounded replacement for scanf("%s")/fgets: it always consumes one
// whole line, never over-reads, never allocates without a cap, and reports
// what happened through flint_input_status() instead of guessing.
//
// Status codes (reset by every flint_input* call):
//   0  ok
//   1  end of input (EOF before any byte)
//   2  line too long: kept the first FLINT_INPUT_MAX bytes, drained the rest
//   3  read error (ferror)
//   4  out of memory
//   5  not a number (or trailing junk)
//   6  number out of range (ERANGE)
//   7  embedded NUL byte(s) were skipped (Flint strings are NUL-terminated)
#define FLINT_INPUT_MAX (1024 * 1024)
static int64_t g_flint_input_status = 0;

int64_t flint_input_status(void) { return g_flint_input_status; }

// Read exactly one line from stdin into a heap string. The returned buffer is
// always NUL-terminated when non-NULL; the caller owns it (flint_str_free).
static char* flint_input_read_line(int64_t* status) {
    size_t cap = 256, len = 0;
    char* out = (char*)malloc(cap);
    if (!out) { *status = 4; return NULL; }
    int too_long = 0, bad_nul = 0, read_error = 0, saw_any = 0;

    for (;;) {
        int c = fgetc(stdin);
        if (c == EOF) {
            if (ferror(stdin)) read_error = 1;
            break;
        }
        saw_any = 1;
        if (c == '\n') break;
        if (c == '\0') { bad_nul = 1; continue; }
        if (too_long) continue;              // drain the rest of the line
        if (len >= FLINT_INPUT_MAX) { too_long = 1; continue; }
        if (len + 1 >= cap) {
            size_t ncap = cap * 2;
            if (ncap > (size_t)FLINT_INPUT_MAX + 1) ncap = (size_t)FLINT_INPUT_MAX + 1;
            if (ncap <= cap) { too_long = 1; continue; }
            char* grown = (char*)realloc(out, ncap);
            if (!grown) { free(out); *status = 4; return NULL; }
            out = grown;
            cap = ncap;
        }
        out[len++] = (char)c;
    }

    // CRLF input (Windows pipes, telnet) reads as "...\r"; a lone trailing CR
    // is stripped too, because that is what every line-input API means.
    if (len > 0 && out[len - 1] == '\r') len--;
    out[len] = '\0';

    if (read_error) *status = 3;
    else if (too_long) *status = 2;
    else if (bad_nul) *status = 7;
    else if (!saw_any) *status = 1;
    else *status = 0;
    return out;
}

char* flint_input(const char* prompt) {
    if (prompt) {
        fputs(prompt, stdout);
        fflush(stdout);
    }
    int64_t st = 0;
    char* line = flint_input_read_line(&st);
    g_flint_input_status = st;
    if (!line) {
        // Keep the return type total: callers that ignore the status can
        // still print/free the result instead of dereferencing NULL.
        char* empty = (char*)malloc(1);
        if (empty) empty[0] = '\0';
        else g_flint_input_status = 4;
        return empty;
    }
    return line;
}

static int flint_input_ws(int c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

int64_t flint_input_i64(const char* prompt) {
    char* line = flint_input(prompt);
    if (!line) return 0;
    if (g_flint_input_status != 0) { free(line); return 0; }

    char* p = line;
    while (flint_input_ws((unsigned char)*p)) p++;
    errno = 0;
    char* end = NULL;
    long long value = strtoll(p, &end, 10);
    while (end && flint_input_ws((unsigned char)*end)) end++;
    if (end == p || !end || *end != '\0') g_flint_input_status = 5;
    else if (errno == ERANGE) g_flint_input_status = 6;
    free(line);
    if (g_flint_input_status != 0) return 0;
    return (int64_t)value;
}

double flint_input_f64(const char* prompt) {
    char* line = flint_input(prompt);
    if (!line) return 0.0;
    if (g_flint_input_status != 0) { free(line); return 0.0; }

    char* p = line;
    while (flint_input_ws((unsigned char)*p)) p++;
    errno = 0;
    char* end = NULL;
    double value = strtod(p, &end);
    while (end && flint_input_ws((unsigned char)*end)) end++;
    if (end == p || !end || *end != '\0') g_flint_input_status = 5;
    else if (errno == ERANGE) g_flint_input_status = 6;
    else if (!isfinite(value)) g_flint_input_status = 5;
    free(line);
    if (g_flint_input_status != 0) return 0.0;
    return value;
}


// Safe print using write() with file descriptors (avoids FILE* pointer issues)
void flint_print(const char* s) {
    if (!s) return;
    size_t len = strlen(s);
    // Loop on partial writes; glibc marks write() warn_unused_result, so
    // the return value must be consumed (and short writes handled).
    while (len > 0) {
        ssize_t n = write(STDOUT_FILENO, s, len);
        if (n <= 0) break;
        s += (size_t)n;
        len -= (size_t)n;
    }
}

void flint_println(const char* s) {
    if (!s) return;
    // Was two raw write(2) calls, which bypasses stdio's buffer entirely.
    // Every other print goes through printf, so a program mixing the two got
    // its output reordered -- a test asserting on values could see the labels
    // first and the numbers afterwards, which looked like a compiler bug.
    // One stream, one buffer, one order.
    printf("%s\n", s ? s : "(null)");
    fflush(stdout);
}

void* flint_malloc(int64_t size) {
    if (size <= 0) return NULL;
    return malloc((size_t)size);
}

void flint_free(void* ptr) {
    flint_aegis_quarantine_free(ptr, 0);
}

int64_t flint_ptr_to_int(void* p) {
    return (int64_t)(intptr_t)p;
}

void* flint_int_to_ptr(int64_t i) {
    return (void*)(intptr_t)i;
}



// The array primitives (alloc/len/data_ptr/free/get/set and the unchecked
// read_i64/write_i64 pair) are implemented in Rust: runtime/rust/src/array.rs.
// They are re-implemented there rather than merely wrapped so that the length
// travels with the pointer, which is what makes a bounds check possible at all;
// the C versions indexed a bare void* and could not validate anything.
typedef struct { void* data; int64_t len; } FlintArray;





void flint_null_check(void* ptr, const char* msg) {
    if (!ptr) {
        fprintf(stderr, "NULL POINTER: %s\n", msg ? msg : "null pointer dereference");
        exit(1);
    }
}

FlintArray flint_array_concat(FlintArray a, FlintArray b) {
    FlintArray result;
    int64_t total;
    // Overflow guard on length addition.
    if (__builtin_add_overflow(a.len, b.len, &total) || total < 0 ||
        (uint64_t)total > SIZE_MAX / sizeof(int64_t)) {
        result.data = NULL; result.len = 0; flint_set_err(1); return result;
    }
    result.len = total;
    result.data = total > 0 ? malloc((size_t)total * sizeof(int64_t)) : NULL;
    if (total > 0 && !result.data) { result.len = 0; flint_set_err(1); return result; }
    if (a.len > 0 && a.data) memcpy(result.data, a.data, (size_t)a.len * sizeof(int64_t));
    else if (a.len > 0) memset(result.data, 0, (size_t)a.len * sizeof(int64_t));
    if (b.len > 0 && b.data) memcpy((int64_t*)result.data + a.len, b.data, (size_t)b.len * sizeof(int64_t));
    else if (b.len > 0) memset((int64_t*)result.data + a.len, 0, (size_t)b.len * sizeof(int64_t));
    return result;
}

// ---- Byte buffers ----
//
// A `bytes` value has the same {data, len} slice layout as an array, but one
// byte per element. The compiler lowers b[i] and b[i] = v inline (i8 load /
// trunc store, checked); these functions are the runtime ABI and the safe
// fallback when a call reaches them directly. Zero-filled on purpose, for
// the same reason flint_array_alloc is: a sieve must start at 0, and heap
// reuse must not leak another allocation's bytes.
#define FLINT_MAX_BYTES ((int64_t)(1u << 30)) // 1 GiB

typedef struct { void* data; int64_t len; } FlintBytes;

FlintBytes flint_bytes_alloc(int64_t n) {
    FlintBytes b = { NULL, 0 };
    if (n < 0 || n > FLINT_MAX_BYTES) { flint_set_err(1); return b; }
    if (n == 0) return b;
    void* p = calloc((size_t)n, 1);
    if (!p) { flint_set_err(1); return b; }
    b.data = p;
    b.len = n;
    return b;
}

int64_t flint_bytes_len(FlintBytes b) { return b.len; }

void* flint_bytes_data(FlintBytes b) { return b.data; }

int64_t flint_bytes_get(FlintBytes b, int64_t i) {
    flint_bounds_check(i, b.len);
    return (int64_t)((const unsigned char*)b.data)[i];
}

void flint_bytes_set(FlintBytes b, int64_t i, int64_t v) {
    flint_bounds_check(i, b.len);
    ((unsigned char*)b.data)[i] = (unsigned char)(v & 0xff);
}

void flint_bytes_free(FlintBytes b) {
    if (b.data) free(b.data);
}

// ---- Threading ----
#include <pthread.h>
#include <unistd.h>

#define FLINT_MAX_THREADS 128
static pthread_t flint_thread_pool[FLINT_MAX_THREADS];
static int flint_thread_joined[FLINT_MAX_THREADS];
static int flint_thread_count = 0;
static pthread_mutex_t flint_thread_mtx = PTHREAD_MUTEX_INITIALIZER;

// SAFE-0002: escaped-closure env boxes. A box allocated on the heap at an
// escape site (promotion or an escaping literal) is registered here;
// flint_lambox_free releases it only when registered, so freeing a static
// (capture-less / named-function) or stack box through the same call is a
// no-op instead of freeing a non-heap pointer. Codegen tracks which fn
// bindings OWN a box and calls this at overwrite, scope exit, return, and
// discarded-result sites; unregistered pointers are never touched.
static void** flint_lamboxes = NULL;
static size_t flint_lambox_count = 0;
static size_t flint_lambox_cap = 0;
static pthread_mutex_t flint_lambox_mtx = PTHREAD_MUTEX_INITIALIZER;

void* flint_lambox_alloc(int64_t size) {
    void* p = flint_malloc(size);
    if (!p) return NULL;
    pthread_mutex_lock(&flint_lambox_mtx);
    if (flint_lambox_count == flint_lambox_cap) {
        size_t ncap = flint_lambox_cap ? flint_lambox_cap * 2 : 64;
        void** nb = (void**)realloc(flint_lamboxes, ncap * sizeof(void*));
        if (!nb) { pthread_mutex_unlock(&flint_lambox_mtx); return p; }
        flint_lamboxes = nb;
        flint_lambox_cap = ncap;
    }
    flint_lamboxes[flint_lambox_count++] = p;
    pthread_mutex_unlock(&flint_lambox_mtx);
    return p;
}

void flint_lambox_free(void* ptr) {
    if (!ptr) return;
    pthread_mutex_lock(&flint_lambox_mtx);
    for (size_t i = 0; i < flint_lambox_count; i++) {
        if (flint_lamboxes[i] == ptr) {
            flint_lamboxes[i] = flint_lamboxes[--flint_lambox_count];
            pthread_mutex_unlock(&flint_lambox_mtx);
            flint_free(ptr);
            return;
        }
    }
    pthread_mutex_unlock(&flint_lambox_mtx);
}

int64_t flint_thread_create(void* func, int64_t arg) {
    pthread_mutex_lock(&flint_thread_mtx);
    // Recycle joined slots: without this the pool exhausted after
    // FLINT_MAX_THREADS spawns for the whole process lifetime, which
    // made repeated parallel operations (e.g. per-call thread pools in
    // libraries) fail after a dozen calls.
    int tid = -1;
    for (int i = 0; i < flint_thread_count; i++) {
        if (flint_thread_joined[i]) { tid = i; break; }
    }
    if (tid < 0) {
        if (flint_thread_count >= FLINT_MAX_THREADS) {
            pthread_mutex_unlock(&flint_thread_mtx);
            return -1;
        }
        tid = flint_thread_count++;
    }
    pthread_t thread;
    if (pthread_create(&thread, NULL, (void*(*)(void*))func, (void*)(intptr_t)arg) != 0) {
        pthread_mutex_unlock(&flint_thread_mtx);
        return -1;
    }
    flint_thread_pool[tid] = thread;
    flint_thread_joined[tid] = 0;
    pthread_mutex_unlock(&flint_thread_mtx);
    return (int64_t)tid;
}

int64_t flint_thread_join(int64_t tid) {
    pthread_mutex_lock(&flint_thread_mtx);
    if (tid < 0 || tid >= flint_thread_count || flint_thread_joined[tid]) {
        pthread_mutex_unlock(&flint_thread_mtx);
        return -1;
    }
    flint_thread_joined[tid] = 1;
    pthread_t thread = flint_thread_pool[tid];
    pthread_mutex_unlock(&flint_thread_mtx);
    void* retval;
    if (pthread_join(thread, &retval) != 0)
        return -1;
    return (int64_t)(intptr_t)retval;
}

// ---- Async tasks (SAFE-0003 slice 5): bounded executor pool ----
// flint_async_spawn(fn, arg) enqueues a capture-free named fn(i64) -> i64
// on a lazily started pool of 4 workers and returns an opaque handle;
// flint_await blocks until the task stores its result (repeatable);
// flint_async_done polls completion without blocking. This is the Rust
// executor shape (spawn + poll/await) backed by pthreads instead of a
// poll state machine -- B6's "capture-free builtins, not syntax sugar".
// The compiler capability-checks the worker exactly like a thread target
// (mutable global E0311, lease global !Sync E0339, lease arg !Send E0339,
// non-named worker E0343). Tasks are never freed (a handle may be awaited
// more than once); a task nobody awaits runs to completion, it is not
// cancelled -- dropping a handle is NOT cancellation. A forged handle is
// the FFI boundary, same as every other opaque handle in the runtime.
typedef struct AsyncTask {
    void* func;
    int64_t arg;
    int64_t result;
    int done;
    pthread_mutex_t mtx;
    pthread_cond_t cond;
    struct AsyncTask* next;
} AsyncTask;

static pthread_mutex_t flint_async_pool_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t flint_async_pool_cond = PTHREAD_COND_INITIALIZER;
static AsyncTask* flint_async_qhead = NULL;
static AsyncTask* flint_async_qtail = NULL;
static int flint_async_workers_started = 0;

static void* flint_async_worker(void* unused) {
    (void)unused;
    for (;;) {
        pthread_mutex_lock(&flint_async_pool_mtx);
        while (!flint_async_qhead)
            pthread_cond_wait(&flint_async_pool_cond, &flint_async_pool_mtx);
        AsyncTask* t = flint_async_qhead;
        flint_async_qhead = t->next;
        if (!flint_async_qhead) flint_async_qtail = NULL;
        pthread_mutex_unlock(&flint_async_pool_mtx);
        int64_t (*fn)(int64_t) = (int64_t (*)(int64_t))t->func;
        int64_t r = fn(t->arg);
        pthread_mutex_lock(&t->mtx);
        t->result = r;
        t->done = 1;
        pthread_cond_broadcast(&t->cond);
        pthread_mutex_unlock(&t->mtx);
    }
    return NULL;
}

int64_t flint_async_spawn(void* fn, int64_t arg) {
    if (!fn) flint_panic("async_spawn: null function");
    AsyncTask* t = (AsyncTask*)malloc(sizeof(AsyncTask));
    if (!t) flint_panic("async_spawn: out of memory");
    t->func = fn;
    t->arg = arg;
    t->result = 0;
    t->done = 0;
    t->next = NULL;
    pthread_mutex_init(&t->mtx, NULL);
    pthread_cond_init(&t->cond, NULL);
    pthread_mutex_lock(&flint_async_pool_mtx);
    if (!flint_async_workers_started) {
        flint_async_workers_started = 1;
        for (int i = 0; i < 4; i++) {
            pthread_t th;
            if (pthread_create(&th, NULL, flint_async_worker, NULL) == 0)
                pthread_detach(th);
        }
    }
    if (flint_async_qtail) flint_async_qtail->next = t;
    else flint_async_qhead = t;
    flint_async_qtail = t;
    pthread_cond_signal(&flint_async_pool_cond);
    pthread_mutex_unlock(&flint_async_pool_mtx);
    return (int64_t)(uintptr_t)t;
}

static AsyncTask* flint_async_task(int64_t h, const char* what) {
    AsyncTask* t = (AsyncTask*)(uintptr_t)h;
    if (!t) flint_panic(what);
    return t;
}

int64_t flint_async_done(int64_t h) {
    AsyncTask* t = flint_async_task(h, "async_done: null handle");
    pthread_mutex_lock(&t->mtx);
    int d = t->done;
    pthread_mutex_unlock(&t->mtx);
    return d;
}

int64_t flint_await(int64_t h) {
    AsyncTask* t = flint_async_task(h, "await: null handle");
    pthread_mutex_lock(&t->mtx);
    while (!t->done)
        pthread_cond_wait(&t->cond, &t->mtx);
    int64_t r = t->result;
    pthread_mutex_unlock(&t->mtx);
    return r;
}

// ---- Parallel For (thread pool) ----
typedef struct {
    void* func;          // Flint function pointer (i64(i64))
    int64_t total;       // total iterations N
    int64_t id;          // thread ID (0..num_threads-1)
    int64_t num_threads; // total thread count
} ParallelCtx;

static void* parallel_worker(void* arg) {
    ParallelCtx* pc = (ParallelCtx*)arg;
    int64_t chunk = (pc->total + pc->num_threads - 1) / pc->num_threads;
    int64_t start = pc->id * chunk;
    int64_t end = start + chunk;
    if (end > pc->total) end = pc->total;
    void (*fn)(int64_t) = (void (*)(int64_t))pc->func;
    for (int64_t i = start; i < end; i++)
        fn(i);
    return NULL;
}

// Run a Flint function over range [0, n) in parallel.
// fn must have signature i64(i64) — called as fn(iteration_index).
// SAFE-0003 slice 3: parallel reduction. The worker is a capture-free
// named fn(i64) -> i64 (the compiler rejects lambdas and fn values at this
// boundary, E0341); each thread folds its chunk from the op identity and
// partials combine in thread order, so the result is deterministic.
// Ops are explicit literals at the call site: 0=sum 1=min 2=max
// 3=product 4=and 5=or 6=xor. Sum/product combine with wrapping (unsigned)
// arithmetic so no signed-overflow UB can occur in the runtime fold.
static int64_t flint_reduce_identity(int64_t op) {
    switch (op) {
        case 1: return INT64_MAX;
        case 2: return INT64_MIN;
        case 3: return 1;
        case 4: return -1;
        default: return 0;
    }
}

static int64_t flint_reduce_combine(int64_t op, int64_t a, int64_t b) {
    switch (op) {
        case 0: return (int64_t)((uint64_t)a + (uint64_t)b);
        case 1: return a < b ? a : b;
        case 2: return a > b ? a : b;
        case 3: return (int64_t)((uint64_t)a * (uint64_t)b);
        case 4: return a & b;
        case 5: return a | b;
        default: return a ^ b;
    }
}

typedef struct {
    void* func;
    int64_t start;
    int64_t end;
    int64_t op;
    int64_t partial;
} ReduceCtx;

static void* parallel_reduce_worker(void* arg) {
    ReduceCtx* rc = (ReduceCtx*)arg;
    int64_t (*fn)(int64_t) = (int64_t (*)(int64_t))rc->func;
    int64_t acc = flint_reduce_identity(rc->op);
    for (int64_t i = rc->start; i < rc->end; i++)
        acc = flint_reduce_combine(rc->op, acc, fn(i));
    rc->partial = acc;
    return NULL;
}

int64_t flint_parallel_reduce(int64_t n, void* fn, int64_t op, int64_t num_threads) {
    if (op < 0 || op > 6) return flint_reduce_identity(op);
    if (n <= 0) return flint_reduce_identity(op);
    if (num_threads < 1) {
#ifdef _WIN32
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        long hw = (long)si.dwNumberOfProcessors;
#else
        long hw = sysconf(_SC_NPROCESSORS_ONLN);
#endif
        num_threads = hw > 0 ? hw : 4;
    }
    if (num_threads > FLINT_MAX_THREADS) num_threads = FLINT_MAX_THREADS;
    if (num_threads > n) num_threads = n;

    pthread_t threads[FLINT_MAX_THREADS];
    ReduceCtx ctxs[FLINT_MAX_THREADS];
    int started[FLINT_MAX_THREADS];
    int64_t chunk = (n + num_threads - 1) / num_threads;
    for (int64_t t = 0; t < num_threads; t++) {
        int64_t start = t * chunk;
        int64_t end = start + chunk;
        if (end > n) end = n;
        ctxs[t] = (ReduceCtx){fn, start, end, op, flint_reduce_identity(op)};
        started[t] = pthread_create(&threads[t], NULL, parallel_reduce_worker, &ctxs[t]) == 0;
        if (!started[t])
            parallel_reduce_worker(&ctxs[t]);
    }
    int64_t result = flint_reduce_identity(op);
    for (int64_t t = 0; t < num_threads; t++) {
        if (started[t]) pthread_join(threads[t], NULL);
        result = flint_reduce_combine(op, result, ctxs[t].partial);
    }
    return result;
}

int64_t flint_parallel_for(int64_t n, void* fn, int64_t num_threads) {
    if (num_threads < 1) {
#ifdef _WIN32
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        long hw = (long)si.dwNumberOfProcessors;
#else
        long hw = sysconf(_SC_NPROCESSORS_ONLN);
#endif
        num_threads = hw > 0 ? hw : 4;
    }
    if (num_threads > FLINT_MAX_THREADS) num_threads = FLINT_MAX_THREADS;
    if (num_threads > n) num_threads = n;

    pthread_t threads[FLINT_MAX_THREADS];
    ParallelCtx ctxs[FLINT_MAX_THREADS];
    int started[FLINT_MAX_THREADS];
    for (int t = 0; t < num_threads; t++) {
        ctxs[t] = (ParallelCtx){fn, n, t, num_threads};
        started[t] = pthread_create(&threads[t], NULL, parallel_worker, &ctxs[t]) == 0;
        if (!started[t])
            parallel_worker(&ctxs[t]);
    }
    for (int t = 0; t < num_threads; t++)
        if (started[t]) pthread_join(threads[t], NULL);
    return 0;
}

// Returns 0 on success, -1 on failure.
int flint_file_write(const char* path, const char* content) {
    if (!path) return -1;
    if (!content) content = "";
    FILE* f = fopen(path, "w");
    if (!f) return -1;
    int ok = (fputs(content, f) >= 0);
    if (fclose(f) != 0) ok = 0;   // flush errors surface at close
    return ok ? 0 : -1;
}

// ==================== ERROR STATE ====================

int64_t flint_g_err = 0;
int64_t flint_err_occurred(void) { int64_t e = flint_g_err; flint_g_err = 0; return e; }
void flint_set_err(int64_t err) { flint_g_err = err; }

// ==================== MATHEMATICS ====================

double flint_sqrt(double x) { return sqrt(x); }
double flint_pow(double x, double y) { return pow(x, y); }
double flint_abs_f64(double x) { return fabs(x); }
int64_t flint_abs_i64(int64_t x) {
    // B1 UB audit: -INT64_MIN overflows signed (UB). Saturate at INT64_MAX
    // would change magnitude; return INT64_MIN (wrap value) as defined behavior.
    if (x == INT64_MIN) return INT64_MIN;
    return x < 0 ? -x : x;
}
double flint_min_f64(double a, double b) { return a < b ? a : b; }
int64_t flint_min_i64(int64_t a, int64_t b) { return a < b ? a : b; }
double flint_max_f64(double a, double b) { return a > b ? a : b; }
int64_t flint_max_i64(int64_t a, int64_t b) { return a > b ? a : b; }
double flint_floor(double x) { return floor(x); }
double flint_ceil(double x) { return ceil(x); }
double flint_round(double x) { return round(x); }
double flint_sin(double x) { return sin(x); }
double flint_cos(double x) { return cos(x); }
double flint_tan(double x) { return tan(x); }
double flint_asin(double x) { return asin(x); }
double flint_acos(double x) { return acos(x); }
double flint_atan(double x) { return atan(x); }
double flint_atan2(double y, double x) { return atan2(y, x); }
double flint_log(double x) { return log(x); }
double flint_log10(double x) { return log10(x); }
double flint_exp(double x) { return exp(x); }
double flint_sinh(double x) { return sinh(x); }
double flint_cosh(double x) { return cosh(x); }
double flint_tanh(double x) { return tanh(x); }

// ==================== PRNG ====================

// Nonzero default: xorshift has a fixed point at 0, so a zero initial
// state would make every draw 0 until explicitly seeded.
static uint64_t flint_rng_state = 0x9E3779B97F4A7C15ULL;

void flint_srand(uint64_t seed) { flint_rng_state = seed ? seed : 1; }

static uint64_t flint_rand_u64(void) {
    uint64_t x = flint_rng_state;
    if (x == 0) x = 0x9E3779B97F4A7C15ULL; // never emit from the fixed point
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    flint_rng_state = x;
    return x * 0x2545F4914F6CDD1DULL;
}

double flint_rand_f64(void) {
    return (double)(flint_rand_u64() >> 11) * (1.0 / 9007199254740992.0);
}

int64_t flint_rand_i64_range(int64_t lo, int64_t hi) {
    if (hi <= lo) return lo;
    // B1 UB audit: (hi - lo) overflows signed when lo==INT64_MIN and
    // hi==INT64_MAX. Compute the distance in unsigned instead.
    uint64_t range = (uint64_t)hi - (uint64_t)lo;
    return lo + (int64_t)(flint_rand_u64() % range);
}

// ==================== TYPE CONVERSION ====================

char* flint_f64_to_string(double v) {
    char buf[64];
    snprintf(buf, sizeof(buf), "%g", v);
    char* r = strdup(buf);
    if (!r) flint_panic("out of memory");
    return r;
}

int64_t flint_str_to_i64(const char* s) {
    if (!s) { flint_set_err(1); return 0; }
    char* end;
    errno = 0;
    long long v = strtoll(s, &end, 10);
    if (errno || *end != '\0') { flint_set_err(1); return 0; }
    return (int64_t)v;
}

double flint_str_to_f64(const char* s) {
    if (!s) { flint_set_err(1); return 0.0; }
    char* end;
    errno = 0;
    double v = strtod(s, &end);
    if (errno || *end != '\0') { flint_set_err(1); return 0.0; }
    return v;
}

int64_t flint_str_to_bool(const char* s) {
    if (!s) return 0;
    return (strcmp(s, "true") == 0 || strcmp(s, "1") == 0) ? 1 : 0;
}

double flint_i64_to_f64(int64_t v) { return (double)v; }

int64_t flint_f64_to_i64(double v) {
    // B1 UB audit: float->int outside [INT64_MIN,INT64_MAX] or NaN/inf is UB.
    // Define it: NaN -> 0, +inf/huge -> INT64_MAX, -inf/huge -> INT64_MIN.
    // In-range values convert exactly as before.
    if (!isfinite(v)) return v > 0 ? INT64_MAX : (v < 0 ? INT64_MIN : 0);
    if (v >= 9223372036854775807.0) return INT64_MAX;
    if (v < -9223372036854775808.0) return INT64_MIN;
    return (int64_t)v;
}

// ==================== ADDITIONAL STRING OPERATIONS ====================

char* flint_str_repeat(const char* s, int64_t n) {
    if (!s || n < 0) return NULL;
    int64_t slen = (int64_t)strlen(s);
    if (slen == 0 || n == 0) return strdup("");
    // B1 UB audit: slen*n can overflow signed (UB) before the check.
    int64_t total = 0;
    if (__builtin_mul_overflow(slen, n, &total)) return NULL;
    char* r = (char*)malloc((size_t)total + 1);
    if (!r) flint_panic("out of memory");
    for (int64_t i = 0; i < n; i++)
        memcpy(r + i * slen, s, (size_t)slen);
    r[total] = '\0';
    return r;
}

char* flint_str_to_upper(const char* s) {
    if (!s) return NULL;
    char* r = strdup(s);
    if (!r) flint_panic("out of memory");
    for (char* p = r; *p; p++) *p = (char)toupper((unsigned char)*p);
    return r;
}

char* flint_str_to_lower(const char* s) {
    if (!s) return NULL;
    char* r = strdup(s);
    if (!r) flint_panic("out of memory");
    for (char* p = r; *p; p++) *p = (char)tolower((unsigned char)*p);
    return r;
}

char* flint_str_trim(const char* s) {
    if (!s) return strdup("");
    const char* start = s;
    while (isspace((unsigned char)*start)) start++;
    if (*start == '\0') return strdup("");
    const char* end = start + strlen(start) - 1;
    while (end > start && isspace((unsigned char)*end)) end--;
    int64_t len = end - start + 1;
    char* r = (char*)malloc((size_t)len + 1);
    if (!r) return NULL;
    memcpy(r, start, (size_t)len);
    r[len] = '\0';
    return r;
}

// ASCII case helpers. Like upper/lower, these operate on bytes; a UTF-8
// multi-byte sequence is copied unchanged rather than case-mapped.
char* flint_str_capitalize(const char* s) {
    if (!s) return NULL;
    char* r = strdup(s);
    if (!r) flint_panic("out of memory");
    for (char* p = r; *p; p++) *p = (char)tolower((unsigned char)*p);
    if (r[0]) r[0] = (char)toupper((unsigned char)r[0]);
    return r;
}

char* flint_str_title(const char* s) {
    if (!s) return NULL;
    char* r = strdup(s);
    if (!r) flint_panic("out of memory");
    int wordStart = 1;
    for (char* p = r; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (isspace(c)) {
            wordStart = 1;
        } else if (wordStart) {
            *p = (char)toupper(c);
            wordStart = 0;
        } else {
            *p = (char)tolower(c);
        }
    }
    return r;
}

char* flint_str_lstrip(const char* s) {
    if (!s) return strdup("");
    while (*s && isspace((unsigned char)*s)) s++;
    return strdup(s);
}

char* flint_str_rstrip(const char* s) {
    if (!s) return strdup("");
    const char* end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1])) end--;
    int64_t len = end - s;
    char* r = (char*)malloc((size_t)len + 1);
    if (!r) return NULL;
    memcpy(r, s, (size_t)len);
    r[len] = '\0';
    return r;
}

int64_t flint_str_contains(const char* s, const char* sub) {
    if (!s || !sub) return 0;
    return strstr(s, sub) != NULL ? 1 : 0;
}

// Non-overlapping occurrences, like Python's str.count. An empty needle
// counts the gaps around every character (len + 1), as Python does.
int64_t flint_str_count(const char* s, const char* sub) {
    if (!s || !sub) return 0;
    if (!*sub) return (int64_t)strlen(s) + 1;
    int64_t count = 0;
    size_t n = strlen(sub);
    for (const char* p = s; (p = strstr(p, sub)) != NULL; p += n) count++;
    return count;
}

int64_t flint_str_is_empty(const char* s) {
    return (!s || *s == '\0') ? 1 : 0;
}

int64_t flint_str_index_of(const char* s, const char* sub) {
    if (!s || !sub) return -1;
    const char* p = strstr(s, sub);
    return p ? (int64_t)(p - s) : -1;
}

int64_t flint_str_last_index_of(const char* s, const char* sub) {
    if (!s || !sub) return -1;
    int64_t slen = (int64_t)strlen(s);
    int64_t sublen = (int64_t)strlen(sub);
    if (sublen == 0) return slen;
    for (int64_t i = slen - sublen; i >= 0; i--) {
        if (strncmp(s + i, sub, (size_t)sublen) == 0) return i;
    }
    return -1;
}

int64_t flint_str_starts_with(const char* s, const char* pre) {
    if (!s || !pre) return 0;
    return strncmp(s, pre, strlen(pre)) == 0 ? 1 : 0;
}

int64_t flint_str_ends_with(const char* s, const char* suf) {
    if (!s || !suf) return 0;
    int64_t slen = (int64_t)strlen(s);
    int64_t suflen = (int64_t)strlen(suf);
    if (suflen > slen) return 0;
    return strncmp(s + slen - suflen, suf, (size_t)suflen) == 0 ? 1 : 0;
}

char* flint_str_replace(const char* s, const char* old, const char* newstr) {
    if (!s || !old || !newstr) return NULL;
    int64_t slen = (int64_t)strlen(s);
    int64_t olen = (int64_t)strlen(old);
    int64_t nlen = (int64_t)strlen(newstr);
    if (olen == 0) return strdup(s);
    int64_t count = 0;
    const char* p = s;
    while ((p = strstr(p, old)) != NULL) { count++; p += olen; }
    // B1 UB audit: count*(nlen-olen) and slen+delta can overflow signed (UB).
    int64_t delta = 0, reslen = 0;
    if (__builtin_mul_overflow(count, nlen - olen, &delta)) return NULL;
    if (__builtin_add_overflow(slen, delta, &reslen)) return NULL;
    if (reslen < 0) return NULL;
    char* result = (char*)malloc((size_t)reslen + 1);
    if (!result) flint_panic("out of memory");
    char* dst = result;
    const char* src = s;
    const char* next;
    while ((next = strstr(src, old)) != NULL) {
        int64_t prelen = next - src;
        memcpy(dst, src, (size_t)prelen);
        dst += prelen;
        memcpy(dst, newstr, (size_t)nlen);
        dst += nlen;
        src = next + olen;
    }
    int64_t rem = slen - (src - s);
    memcpy(dst, src, (size_t)rem);
    dst[rem] = '\0';
    return result;
}

char* flint_str_join(char** parts, int64_t n, const char* sep) {
    if (!parts || n < 0) return NULL;
    if (n == 0) return strdup("");
    if (n > ((int64_t)1 << 24)) return NULL; // absurd count cap (16M parts)
    if (!sep) sep = "";
    int64_t seplen = (int64_t)strlen(sep);
    int64_t total = 0;
    for (int64_t i = 0; i < n; i++) {
        int64_t l = parts[i] ? (int64_t)strlen(parts[i]) : 0;
        if (__builtin_add_overflow(total, l, &total)) return NULL;
    }
    int64_t sepTotal;
    if (__builtin_mul_overflow(seplen, n - 1, &sepTotal) ||
        __builtin_add_overflow(total, sepTotal, &total)) return NULL;
    if ((uint64_t)total > SIZE_MAX - 1) return NULL;
    char* r = (char*)malloc((size_t)total + 1);
    if (!r) flint_panic("out of memory");
    char* dst = r;
    for (int64_t i = 0; i < n; i++) {
        if (i > 0) { memcpy(dst, sep, (size_t)seplen); dst += seplen; }
        const char* src = parts[i] ? parts[i] : "";
        int64_t len = (int64_t)strlen(src);
        memcpy(dst, src, (size_t)len);
        dst += len;
    }
    *dst = '\0';
    return r;
}

char* flint_str_reverse(const char* s) {
    if (!s) return NULL;
    int64_t len = (int64_t)strlen(s);
    char* r = (char*)malloc((size_t)len + 1);
    if (!r) return NULL;
    for (int64_t i = 0; i < len; i++)
        r[i] = s[len - 1 - i];
    r[len] = '\0';
    return r;
}

int64_t flint_str_is_ascii(const char* s) {
    if (!s) return 1;
    for (; *s; s++) { if ((unsigned char)*s >= 128) return 0; }
    return 1;
}

int64_t flint_str_codepoint_at(const char* s, int64_t i) {
    if (!s) return -1;
    int64_t len = (int64_t)strlen(s);
    if (i < 0 || i >= len) return -1;
    unsigned char c = (unsigned char)s[i];
    if (c < 0x80) return c;
    int n;
    uint32_t cp;
    if ((c & 0xE0) == 0xC0) { n = 2; cp = c & 0x1F; }
    else if ((c & 0xF0) == 0xE0) { n = 3; cp = c & 0x0F; }
    else if ((c & 0xF8) == 0xF0) { n = 4; cp = c & 0x07; }
    else return -1;
    if (i + n > len) return -1;
    for (int j = 1; j < n; j++) {
        unsigned char b = (unsigned char)s[i + j];
        if ((b & 0xC0) != 0x80) return -1;
        cp = (cp << 6) | (b & 0x3F);
    }
    return (int64_t)cp;
}

// ==================== COLLECTIONS — StrBuilder ====================

typedef struct { char* data; int64_t len; int64_t cap; } FlintStrBuilder;

FlintStrBuilder* flint_sb_new(void) {
    FlintStrBuilder* sb = (FlintStrBuilder*)malloc(sizeof(FlintStrBuilder));
    if (!sb) return NULL;
    sb->data = NULL; sb->len = 0; sb->cap = 0;
    return sb;
}

void flint_sb_free(FlintStrBuilder* sb) {
    if (!sb) return; free(sb->data); free(sb);
}

void flint_sb_append(FlintStrBuilder* sb, const char* s) {
    if (!sb || !s) return;
    int64_t slen = (int64_t)strlen(s);
    int64_t need;
    // Overflow guard: len + slen must not wrap (perf: single branch, no 2nd scan).
    if (__builtin_add_overflow(sb->len, slen, &need)) { flint_panic("sb_append: length overflow"); return; }
    if (need > sb->cap) {
        int64_t newCap = sb->cap ? sb->cap * 2 : 64;
        // Cap growth at 1 GiB to avoid runaway realloc on hostile input.
        const int64_t MAX_CAP = (int64_t)1 << 30;
        while (newCap < need) {
            if (newCap > MAX_CAP / 2) { newCap = need > MAX_CAP ? MAX_CAP + 1 : need; break; }
            newCap *= 2;
        }
        if (newCap > MAX_CAP || newCap < need) { flint_panic("sb_append: exceeds 1GiB cap"); return; }
        char* nd = (char*)realloc(sb->data, (size_t)newCap);
        if (!nd) { flint_panic("sb_append: OOM"); return; }
        sb->data = nd; sb->cap = newCap;
    }
    memcpy(sb->data + sb->len, s, (size_t)slen);
    sb->len += slen;
}

void flint_sb_append_char(FlintStrBuilder* sb, char c) {
    if (!sb) return;
    // Fast path: direct char append, no temp string / strlen / 2nd scan.
    if (sb->len + 1 > sb->cap) {
        int64_t newCap = sb->cap ? sb->cap * 2 : 64;
        const int64_t MAX_CAP = (int64_t)1 << 30;
        if (newCap > MAX_CAP) { flint_panic("sb_append_char: exceeds 1GiB cap"); return; }
        char* nd = (char*)realloc(sb->data, (size_t)newCap);
        if (!nd) { flint_panic("sb_append_char: OOM"); return; }
        sb->data = nd; sb->cap = newCap;
    }
    sb->data[sb->len++] = c;
}

void flint_sb_append_i64(FlintStrBuilder* sb, int64_t v) {
    if (!sb) return;
    char buf[32]; snprintf(buf, sizeof(buf), "%lld", (long long)v);
    flint_sb_append(sb, buf);
}

void flint_sb_append_f64(FlintStrBuilder* sb, double v) {
    if (!sb) return;
    char buf[64]; snprintf(buf, sizeof(buf), "%g", v);
    flint_sb_append(sb, buf);
}

int64_t flint_sb_len(FlintStrBuilder* sb) { return sb ? sb->len : 0; }

char* flint_sb_build(FlintStrBuilder* sb) {
    if (!sb) return strdup("");
    char* r = (char*)malloc((size_t)sb->len + 1);
    if (!r) return NULL;
    // sb->data is NULL for an empty builder; memcpy with a NULL source is
    // undefined even when the length is zero.
    if (sb->len) memcpy(r, sb->data, (size_t)sb->len);
    r[sb->len] = '\0';
    return r;
}

// ==================== COLLECTIONS — Vec ====================

typedef struct { int64_t* data; int64_t len; int64_t cap; } FlintVec;

FlintVec* flint_vec_new(void) {
    FlintVec* v = (FlintVec*)malloc(sizeof(FlintVec));
    if (!v) return NULL;
    v->data = NULL; v->len = 0; v->cap = 0;
    return v;
}

void flint_vec_free(FlintVec* v) {
    if (!v) return; free(v->data); free(v);
}

int64_t flint_vec_len(FlintVec* v) { return v ? v->len : 0; }

int64_t flint_vec_cap(FlintVec* v) { return v ? v->cap : 0; }

int64_t flint_vec_get(FlintVec* v, int64_t i) {
    if (!v) flint_panic("vec_get: null vector");
    if (i < 0 || i >= v->len) flint_panic("vec_get: index out of bounds");
    return v->data[i];
}

void flint_vec_set(FlintVec* v, int64_t i, int64_t val) {
    if (!v) flint_panic("vec_set: null vector");
    if (i < 0 || i >= v->len) flint_panic("vec_set: index out of bounds");
    v->data[i] = val;
}

void flint_vec_push(FlintVec* v, int64_t val) {
    if (!v) return;
    if (v->len >= v->cap) {
        int64_t newCap = v->cap ? v->cap * 2 : 8;
        // Guard: newCap * 8 must not overflow size_t; cap at ~128M elems.
        const int64_t MAX_CAP = (int64_t)1 << 27;
        if (newCap > MAX_CAP) { flint_panic("vec_push: exceeds element cap"); return; }
        if ((uint64_t)newCap > SIZE_MAX / sizeof(int64_t)) { flint_panic("vec_push: size overflow"); return; }
        int64_t* nd = (int64_t*)realloc(v->data, (size_t)(newCap * sizeof(int64_t)));
        if (!nd) { flint_panic("vec_push: OOM"); return; }
        v->data = nd; v->cap = newCap;
    }
    v->data[v->len++] = val;
}

int64_t flint_vec_pop(FlintVec* v) {
    if (!v) flint_panic("vec_pop: null vector");
    if (v->len <= 0) flint_panic("vec_pop: empty vector");
    return v->data[--v->len];
}

void flint_vec_clear(FlintVec* v) {
    if (v) v->len = 0;
}

// ==================== COLLECTIONS — Vec<f64> / Vec<ptr> ====================
// Element-typed siblings of FlintVec (M7 dynamic containers). Same growth
// and panic discipline; the element is double / void* instead of int64_t.
// A void* element stores any Flint pointer value (str, handles) by bits --
// ownership stays with the caller, exactly like pushing an i64 handle id.

typedef struct { double* data; int64_t len; int64_t cap; } FlintVecF;

FlintVecF* flint_vecf_new(void) {
    FlintVecF* v = (FlintVecF*)malloc(sizeof(FlintVecF));
    if (!v) return NULL;
    v->data = NULL; v->len = 0; v->cap = 0;
    return v;
}

void flint_vecf_free(FlintVecF* v) {
    if (!v) return; free(v->data); free(v);
}

int64_t flint_vecf_len(FlintVecF* v) { return v ? v->len : 0; }
int64_t flint_vecf_cap(FlintVecF* v) { return v ? v->cap : 0; }

double flint_vecf_get(FlintVecF* v, int64_t i) {
    if (!v) flint_panic("vecf_get: null vector");
    if (i < 0 || i >= v->len) flint_panic("vecf_get: index out of bounds");
    return v->data[i];
}

void flint_vecf_set(FlintVecF* v, int64_t i, double val) {
    if (!v) flint_panic("vecf_set: null vector");
    if (i < 0 || i >= v->len) flint_panic("vecf_set: index out of bounds");
    v->data[i] = val;
}

void flint_vecf_push(FlintVecF* v, double val) {
    if (!v) return;
    if (v->len >= v->cap) {
        int64_t newCap = v->cap ? v->cap * 2 : 8;
        const int64_t MAX_CAP = (int64_t)1 << 27;
        if (newCap > MAX_CAP) { flint_panic("vecf_push: exceeds element cap"); return; }
        if ((uint64_t)newCap > SIZE_MAX / sizeof(double)) { flint_panic("vecf_push: size overflow"); return; }
        double* nd = (double*)realloc(v->data, (size_t)(newCap * sizeof(double)));
        if (!nd) { flint_panic("vecf_push: OOM"); return; }
        v->data = nd; v->cap = newCap;
    }
    v->data[v->len++] = val;
}

double flint_vecf_pop(FlintVecF* v) {
    if (!v) flint_panic("vecf_pop: null vector");
    if (v->len <= 0) flint_panic("vecf_pop: empty vector");
    return v->data[--v->len];
}

void flint_vecf_clear(FlintVecF* v) {
    if (v) v->len = 0;
}

// Raw element buffer (double* as void*). Callers index it only through
// the checked inline paths the compiler emits (bounds-checked by len).
void* flint_vecf_data(FlintVecF* v) { return v ? (void*)v->data : NULL; }

typedef struct { void** data; int64_t len; int64_t cap; } FlintVecP;

FlintVecP* flint_vecp_new(void) {
    FlintVecP* v = (FlintVecP*)malloc(sizeof(FlintVecP));
    if (!v) return NULL;
    v->data = NULL; v->len = 0; v->cap = 0;
    return v;
}

void flint_vecp_free(FlintVecP* v) {
    if (!v) return; free(v->data); free(v);
}

int64_t flint_vecp_len(FlintVecP* v) { return v ? v->len : 0; }
int64_t flint_vecp_cap(FlintVecP* v) { return v ? v->cap : 0; }

void* flint_vecp_get(FlintVecP* v, int64_t i) {
    if (!v) flint_panic("vecp_get: null vector");
    if (i < 0 || i >= v->len) flint_panic("vecp_get: index out of bounds");
    return v->data[i];
}

void flint_vecp_set(FlintVecP* v, int64_t i, void* val) {
    if (!v) flint_panic("vecp_set: null vector");
    if (i < 0 || i >= v->len) flint_panic("vecp_set: index out of bounds");
    v->data[i] = val;
}

void flint_vecp_push(FlintVecP* v, void* val) {
    if (!v) return;
    if (v->len >= v->cap) {
        int64_t newCap = v->cap ? v->cap * 2 : 8;
        const int64_t MAX_CAP = (int64_t)1 << 27;
        if (newCap > MAX_CAP) { flint_panic("vecp_push: exceeds element cap"); return; }
        if ((uint64_t)newCap > SIZE_MAX / sizeof(void*)) { flint_panic("vecp_push: size overflow"); return; }
        void** nd = (void**)realloc(v->data, (size_t)(newCap * sizeof(void*)));
        if (!nd) { flint_panic("vecp_push: OOM"); return; }
        v->data = nd; v->cap = newCap;
    }
    v->data[v->len++] = val;
}

void* flint_vecp_pop(FlintVecP* v) {
    if (!v) flint_panic("vecp_pop: null vector");
    if (v->len <= 0) flint_panic("vecp_pop: empty vector");
    return v->data[--v->len];
}

void flint_vecp_clear(FlintVecP* v) {
    if (v) v->len = 0;
}

void* flint_vecp_data(FlintVecP* v) { return v ? (void*)v->data : NULL; }

// ==================== COLLECTIONS — Map ====================

// Per-process random seed (hash-flooding defense): string keys from
// untrusted input must not be able to precompute collisions against a
// fixed FNV basis. Initialized once from /dev/urandom (time^pid fallback).
static uint64_t flint_map_seed_v = 0;
static pthread_once_t flint_map_seed_once = PTHREAD_ONCE_INIT;
static void flint_map_seed_init(void) {
    uint64_t s = 0x9E3779B97F4A7C15ULL;
    FILE* f = fopen("/dev/urandom", "rb");
    if (f) {
        if (fread(&s, 1, sizeof(s), f) != sizeof(s)) {
            s = 0x9E3779B97F4A7C15ULL ^ (uint64_t)time(NULL) ^ ((uint64_t)getpid() << 32);
        }
        fclose(f);
    } else {
        s ^= (uint64_t)time(NULL) ^ ((uint64_t)getpid() << 32);
    }
    if (s == 0) s = 0x9E3779B97F4A7C15ULL;
    flint_map_seed_v = s;
}

static uint64_t fnv1a(const char* s) {
    pthread_once(&flint_map_seed_once, flint_map_seed_init);
    uint64_t h = 14695981039346656037ULL ^ flint_map_seed_v;
    for (; *s; s++) { h ^= (unsigned char)*s; h *= 1099511628211ULL; }
    // splitmix64 finalizer: avalanche into the low bits (cap is a power
    // of two, so weak low bits would cluster even with a secret basis).
    h ^= h >> 30; h *= 0xBF58476D1CE4E5B9ULL;
    h ^= h >> 27; h *= 0x94D049BB133111EBULL;
    h ^= h >> 31;
    return h;
}

typedef struct { char** keys; int64_t* values; int64_t cap; int64_t len; } FlintMap;

FlintMap* flint_map_new(void) {
    FlintMap* m = (FlintMap*)malloc(sizeof(FlintMap));
    if (!m) return NULL;
    m->cap = 16;
    m->len = 0;
    m->keys = (char**)calloc((size_t)m->cap, sizeof(char*));
    m->values = (int64_t*)calloc((size_t)m->cap, sizeof(int64_t));
    if (!m->keys || !m->values) { free(m->keys); free(m->values); free(m); return NULL; }
    return m;
}

void flint_map_free(FlintMap* m) {
    if (!m) return;
    flint_aegis_check_live(m, "map_free");
    for (int64_t i = 0; i < m->cap; i++) {
        if (m->keys[i]) { flint_aegis_quarantine_free(m->keys[i], strlen(m->keys[i]) + 1); m->keys[i] = NULL; }
    }
    flint_aegis_quarantine_free(m->keys, (size_t)m->cap * sizeof(char*));
    flint_aegis_quarantine_free(m->values, (size_t)m->cap * sizeof(int64_t));
    flint_aegis_quarantine_free(m, sizeof(FlintMap));
}

static int64_t map_probe(FlintMap* m, const char* key, int64_t* slot) {
    uint64_t h = fnv1a(key);
    int64_t idx = (int64_t)(h % (uint64_t)m->cap);
    while (m->keys[idx] != NULL) {
        if (strcmp(m->keys[idx], key) == 0) {
            *slot = idx;
            return 1;
        }
        idx = (idx + 1) % m->cap;
    }
    *slot = idx;
    return 0;
}

int64_t flint_map_has(FlintMap* m, const char* key) {
    if (!m || !key) return 0;
    int64_t slot;
    return map_probe(m, key, &slot);
}

int64_t flint_map_get(FlintMap* m, const char* key) {
    flint_aegis_check_live(m, "map_get");
    if (!m || !key) { flint_set_err(1); return 0; }
    int64_t slot;
    if (map_probe(m, key, &slot)) return m->values[slot];
    flint_set_err(1);
    return 0;
}

static void map_grow(FlintMap* m) {
    int64_t oldCap = m->cap;
    char** oldKeys = m->keys;
    int64_t* oldVals = m->values;
    m->cap = oldCap * 2;
    m->keys = (char**)calloc((size_t)m->cap, sizeof(char*));
    m->values = (int64_t*)calloc((size_t)m->cap, sizeof(int64_t));
    if (!m->keys || !m->values) { flint_panic("map_grow: OOM"); return; }
    m->len = 0;
    for (int64_t i = 0; i < oldCap; i++) {
        if (oldKeys[i]) {
            int64_t slot;
            map_probe(m, oldKeys[i], &slot);
            m->keys[slot] = oldKeys[i];
            m->values[slot] = oldVals[i];
            m->len++;
        }
    }
    free(oldKeys); free(oldVals);
}

void flint_map_set(FlintMap* m, const char* key, int64_t val) {
    if (!m || !key) return;
    if ((double)(m->len + 1) > (double)m->cap * 0.7) map_grow(m);
    int64_t slot;
    if (map_probe(m, key, &slot)) {
        m->values[slot] = val;
    } else {
        char* dup = strdup(key);
        if (!dup) { flint_panic("map_set: OOM"); return; }
        m->keys[slot] = dup;
        m->values[slot] = val;
        m->len++;
    }
}

int64_t flint_map_len(FlintMap* m) {
    flint_aegis_check_live(m, "map_len");
    return m ? m->len : 0;
}

char* flint_map_keys(FlintMap* m) {
    if (!m) return strdup("");
    FlintStrBuilder* sb = flint_sb_new();
    if (!sb) return NULL;
    for (int64_t i = 0; i < m->cap; i++) {
        if (m->keys[i]) {
            if (sb->len > 0) flint_sb_append_char(sb, '\n');
            flint_sb_append(sb, m->keys[i]);
        }
    }
    char* result = flint_sb_build(sb);
    flint_sb_free(sb);
    return result;
}

// ==================== SYSTEM & OS ====================

char* flint_getenv(const char* name) {
    if (!name) return NULL;
    char* val = getenv(name);
    return val ? strdup(val) : NULL;
}

void flint_exit(int64_t code) {
    exit((int)code);
}

void flint_sleep_ms(int64_t ms) {
    if (ms <= 0) return;
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

int64_t flint_mkdir(const char* path) {
    if (!path) return -1;
#ifdef _WIN32
    return _mkdir(path) == 0 ? 0 : -1; // MSVCRT takes no mode arg
#else
    return mkdir(path, 0755) == 0 ? 0 : -1;
#endif
}

int64_t flint_rmdir(const char* path) {
    if (!path) return -1;
    return rmdir(path) == 0 ? 0 : -1;
}

int64_t flint_remove(const char* path) {
    if (!path) return -1;
    return unlink(path) == 0 ? 0 : -1;
}

int64_t flint_exists(const char* path) {
    if (!path) return 0;
    struct stat st;
    return stat(path, &st) == 0 ? 1 : 0;
}

int64_t flint_is_dir(const char* path) {
    if (!path) return 0;
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    return S_ISDIR(st.st_mode) ? 1 : 0;
}

int64_t flint_is_file(const char* path) {
    if (!path) return 0;
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    return S_ISREG(st.st_mode) ? 1 : 0;
}

int64_t flint_file_size(const char* path) {
    if (!path) return -1;
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    return (int64_t)st.st_size;
}

char* flint_listdir(const char* path) {
    if (!path) return NULL;
    DIR* dir = opendir(path);
    if (!dir) return NULL;
    FlintStrBuilder* sb = flint_sb_new();
    if (!sb) { closedir(dir); return NULL; }
    struct dirent* entry;
    while ((entry = readdir(dir)) != NULL) {
        if (sb->len > 0) flint_sb_append_char(sb, '\n');
        flint_sb_append(sb, entry->d_name);
    }
    closedir(dir);
    char* result = flint_sb_build(sb);
    flint_sb_free(sb);
    return result;
}

char* flint_cwd(void) {
    char* buf = getcwd(NULL, 0);
    return buf;
}

int64_t flint_chdir(const char* path) {
    if (!path) return -1;
    return chdir(path) == 0 ? 0 : -1;
}

// ==================== FILE I/O ====================

char* flint_read_file(const char* path) {
    if (!path) { flint_set_err(1); return NULL; }
    // Delegate to capped chunked reader; translate NULL to error state.
    char* r = flint_file_read(path);
    if (!r) flint_set_err(1);
    return r;
}

int64_t flint_write_file(const char* path, const char* data) {
    if (!path || !data) { flint_set_err(1); return -1; }
    FILE* f = fopen(path, "wb");
    if (!f) { flint_set_err(1); return -1; }
    size_t len = strlen(data);
    if (fwrite(data, 1, len, f) != len) { fclose(f); flint_set_err(1); return -1; }
    fclose(f);
    return 0;
}

int64_t flint_append_file(const char* path, const char* data) {
    if (!path || !data) { flint_set_err(1); return -1; }
    FILE* f = fopen(path, "ab");
    if (!f) { flint_set_err(1); return -1; }
    size_t len = strlen(data);
    if (fwrite(data, 1, len, f) != len) { fclose(f); flint_set_err(1); return -1; }
    fclose(f);
    return 0;
}

int64_t flint_file_copy(const char* src, const char* dst) {
    if (!src || !dst) { flint_set_err(1); return -1; }
    // Streaming copy: O(64KB) memory, binary-safe (no strlen/NUL issues).
    FILE* in = fopen(src, "rb");
    if (!in) { flint_set_err(1); return -1; }
    FILE* out = fopen(dst, "wb");
    if (!out) { fclose(in); flint_set_err(1); return -1; }
    char buf[65536];
    size_t n;
    int64_t total = 0;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) { fclose(in); fclose(out); flint_set_err(1); return -1; }
        total += (int64_t)n;
        if (total > FLINT_MAX_FILE_READ) { fclose(in); fclose(out); flint_set_err(1); return -1; }
    }
    if (ferror(in)) { fclose(in); fclose(out); flint_set_err(1); return -1; }
    if (fclose(out) != 0) { fclose(in); flint_set_err(1); return -1; }
    fclose(in);
    return 0;
}

char* flint_temp_dir(void) {
    const char* tmp = getenv("TMPDIR");
    if (!tmp) tmp = getenv("TEMP");
    if (!tmp) tmp = "/tmp";
    char* result = strdup(tmp);
    return result;
}

// ==================== PROCESS SPAWNING ====================
// SECURITY: on POSIX the command string is tokenized and execvp'd
// directly -- no shell ever sees it, so metacharacters ($, ;, |, >, ...)
// are literal argument bytes, never syntax. Tokenization understands
// single/double quotes and backslash escapes; anything else (pipes,
// redirects, expansions) is passed through as plain arguments. On
// Windows there is no fork/exec equivalent used here, so the legacy
// system()/popen() path remains and callers must sanitize input there.
// Defense-in-depth caps applied on both paths.
#define FLINT_MAX_CMD_LEN 32768
#define FLINT_MAX_CMD_OUT (4 * 1024 * 1024)

#ifndef _WIN32
#define FLINT_MAX_CMD_ARGS 256

static void flint_free_argv(char** argv, int n) {
    for (int i = 0; i < n; i++) free(argv[i]);
    free(argv);
}

// Split cmd into a NULL-terminated argv (malloc'd; caller frees with
// flint_free_argv). Returns argc, or -1 on parse error / no tokens.
static int flint_parse_cmdline(const char* cmd, char*** out) {
    *out = NULL;
    char** argv = (char**)calloc(FLINT_MAX_CMD_ARGS + 1, sizeof(char*));
    if (!argv) return -1;
    int n = 0;
    const char* p = cmd;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
        if (!*p) break;
        if (n >= FLINT_MAX_CMD_ARGS) { flint_free_argv(argv, n); return -1; }
        size_t cap = 32, len = 0;
        char* tok = (char*)malloc(cap);
        if (!tok) { flint_free_argv(argv, n); return -1; }
        int quote = 0, bad = 0;
        while (*p) {
            char c = *p;
            if (quote == 0 && (c == ' ' || c == '\t' || c == '\n' || c == '\r')) break;
            if (quote == 0 && (c == '\'' || c == '"')) { quote = c; p++; continue; }
            if (quote && c == quote) { quote = 0; p++; continue; }
            if (c == '\\' && quote != '\'') {
                p++;
                if (!*p) { bad = 1; break; }
                c = *p;
            }
            if (len + 1 >= cap) {
                cap *= 2;
                char* nt = (char*)realloc(tok, cap);
                if (!nt) { free(tok); flint_free_argv(argv, n); return -1; }
                tok = nt;
            }
            tok[len++] = c;
            p++;
        }
        if (quote || bad) { free(tok); flint_free_argv(argv, n); return -1; }
        tok[len] = '\0';
        argv[n++] = tok;
    }
    if (n == 0) { free(argv); return -1; }
    argv[n] = NULL;
    *out = argv;
    return n;
}

static int flint_wait_status(pid_t pid) {
    int st = 0;
    while (waitpid(pid, &st, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    if (WIFEXITED(st)) return WEXITSTATUS(st);
    if (WIFSIGNALED(st)) return 128 + WTERMSIG(st);
    return -1;
}
#endif

#ifndef _WIN32
int64_t flint_command(const char* cmd) {
    if (!cmd) { flint_set_err(1); return -1; }
    if (cmd[0] == '\0' || strlen(cmd) > FLINT_MAX_CMD_LEN) { flint_set_err(1); return -1; }
    char** argv = NULL;
    int argc = flint_parse_cmdline(cmd, &argv);
    if (argc < 0) { flint_set_err(1); return -1; }
    pid_t pid = fork();
    if (pid < 0) { flint_free_argv(argv, argc); flint_set_err(1); return -1; }
    if (pid == 0) {
        execvp(argv[0], argv);
        _exit(127);
    }
    int rc = flint_wait_status(pid);
    flint_free_argv(argv, argc);
    if (rc < 0) { flint_set_err(1); return -1; }
    return rc;
}
#else
int64_t flint_command(const char* cmd) {
    if (!cmd) { flint_set_err(1); return -1; }
    if (cmd[0] == '\0' || strlen(cmd) > FLINT_MAX_CMD_LEN) { flint_set_err(1); return -1; }
    int ret = system(cmd);
    if (ret == -1) { flint_set_err(1); return -1; }
#ifdef _WIN32
    return (int64_t)ret; // MSVCRT system() already returns the exit code
#else
    return (int64_t)WEXITSTATUS(ret);
#endif
}
#endif

#ifndef _WIN32
char* flint_command_output(const char* cmd) {
    if (!cmd) { flint_set_err(1); return NULL; }
    if (cmd[0] == '\0' || strlen(cmd) > FLINT_MAX_CMD_LEN) { flint_set_err(1); return NULL; }
    char** argv = NULL;
    int argc = flint_parse_cmdline(cmd, &argv);
    if (argc < 0) { flint_set_err(1); return NULL; }
    int fds[2];
    if (pipe(fds) != 0) { flint_free_argv(argv, argc); flint_set_err(1); return NULL; }
    pid_t pid = fork();
    if (pid < 0) { close(fds[0]); close(fds[1]); flint_free_argv(argv, argc); flint_set_err(1); return NULL; }
    if (pid == 0) {
        dup2(fds[1], STDOUT_FILENO);
        close(fds[0]); close(fds[1]);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(fds[1]);
    FILE* pipe = fdopen(fds[0], "r");
    if (!pipe) { close(fds[0]); kill(pid, SIGKILL); flint_wait_status(pid); flint_free_argv(argv, argc); flint_set_err(1); return NULL; }
    FlintStrBuilder* sb = flint_sb_new();
    if (!sb) { fclose(pipe); kill(pid, SIGKILL); flint_wait_status(pid); flint_free_argv(argv, argc); flint_set_err(1); return NULL; }
    char buf[4096];
    size_t total = 0;
    int too_big = 0;
    while (fgets(buf, sizeof(buf), pipe)) {
        total += strlen(buf);
        if (total > FLINT_MAX_CMD_OUT) { too_big = 1; break; }
        flint_sb_append(sb, buf);
    }
    fclose(pipe);
    int rc = flint_wait_status(pid);
    flint_free_argv(argv, argc);
    if (too_big || rc < 0) { flint_sb_free(sb); flint_set_err(1); return NULL; }
    char* result = flint_sb_build(sb);
    flint_sb_free(sb);
    if (result) {
        size_t len = strlen(result);
        while (len > 0 && result[len - 1] == '\n') result[--len] = '\0';
    }
    return result;
}
#else
char* flint_command_output(const char* cmd) {
    if (!cmd) { flint_set_err(1); return NULL; }
    if (cmd[0] == '\0' || strlen(cmd) > FLINT_MAX_CMD_LEN) { flint_set_err(1); return NULL; }
    FILE* pipe = popen(cmd, "r");
    if (!pipe) { flint_set_err(1); return NULL; }
    FlintStrBuilder* sb = flint_sb_new();
    if (!sb) { pclose(pipe); flint_set_err(1); return NULL; }
    char buf[4096];
    size_t total = 0;
    while (fgets(buf, sizeof(buf), pipe)) {
        total += strlen(buf);
        if (total > FLINT_MAX_CMD_OUT) { pclose(pipe); flint_sb_free(sb); flint_set_err(1); return NULL; }
        flint_sb_append(sb, buf);
    }
    int rc = pclose(pipe);
    if (rc == -1) { flint_sb_free(sb); flint_set_err(1); return NULL; }
    // Trim trailing newline
    char* result = flint_sb_build(sb);
    flint_sb_free(sb);
    if (result) {
        size_t len = strlen(result);
        while (len > 0 && result[len - 1] == '\n') result[--len] = '\0';
    }
    return result;
}
#endif // _WIN32 command_output fallback

// ==================== REGEX ====================

#ifdef FLINT_NO_POSIX_REGEX
// Windows has no POSIX regex engine: fail loudly via the err flag so
// programs detect it (use str find/replace builtins instead).
int64_t flint_regex_match(const char* pattern, const char* str) {
    (void)pattern; (void)str;
    flint_set_err(1);
    return 0;
}

char* flint_regex_replace(const char* pattern, const char* repl, const char* str) {
    (void)pattern; (void)repl; (void)str;
    flint_set_err(1);
    return NULL;
}
#else

int64_t flint_regex_match(const char* pattern, const char* str) {
    if (!pattern || !str) { flint_set_err(1); return 0; }
    regex_t re;
    int rc = regcomp(&re, pattern, REG_EXTENDED);
    if (rc != 0) { flint_set_err(1); return 0; }
    rc = regexec(&re, str, 0, NULL, 0);
    regfree(&re);
    return rc == 0 ? 1 : 0;
}

char* flint_regex_replace(const char* pattern, const char* repl, const char* str) {
    if (!pattern || !repl || !str) { flint_set_err(1); return NULL; }
    regex_t re;
    int rc = regcomp(&re, pattern, REG_EXTENDED);
    if (rc != 0) { flint_set_err(1); return NULL; }
    regmatch_t pm;
    const char* p = str;
    FlintStrBuilder* sb = flint_sb_new();
    if (!sb) { regfree(&re); return NULL; }
    while (regexec(&re, p, 1, &pm, 0) == 0) {
        // Guard: empty match (rm_eo==0) would loop forever — advance 1 byte.
        if (pm.rm_eo == pm.rm_so) {
            flint_sb_append_char(sb, *p ? *p : '\0');
            if (*p) p++;
            else break;
            // Avoid infinite loop on trailing empty match.
            if (*p == '\0') break;
            continue;
        }
        if (pm.rm_so > 0) {
            char* seg = strndup(p, (size_t)pm.rm_so);
            if (seg) { flint_sb_append(sb, seg); free(seg); }
        }
        flint_sb_append(sb, repl);
        p += pm.rm_eo;
        if (*p == '\0') break;
    }
    flint_sb_append(sb, p);
    regfree(&re);
    char* result = flint_sb_build(sb);
    flint_sb_free(sb);
    return result;
}

#endif // FLINT_NO_POSIX_REGEX

// ==================== CSV ====================

char* flint_csv_parse_line(const char* line, int64_t col) {
    if (!line || col < 0) { flint_set_err(1); return NULL; }
    if (col > 100000) { flint_set_err(1); return NULL; } // absurd column cap
    int64_t c = 0;
    const char* p = line;
    int in_quotes = 0;
    const char* field_start = line; // fast path: track run, append in one go
    // We buffer the current field via start pointer + quotes stripped on flush.
    // Simpler efficient approach: accumulate with sb but append chars directly.
    FlintStrBuilder* sb = flint_sb_new();
    if (!sb) return NULL;
    (void)field_start;
    while (*p) {
        if (*p == '"') { in_quotes = !in_quotes; p++; continue; }
        if (*p == ',' && !in_quotes) {
            if (c == col) { char* r = flint_sb_build(sb); flint_sb_free(sb); return r; }
            c++; if (c > col + 1 && col < c - 1) { /* past target, can early-out */ }
            // Reset builder without free/malloc churn.
            sb->len = 0;
            p++; continue;
        }
        flint_sb_append_char(sb, *p);
        p++;
    }
    char* result = (c == col) ? flint_sb_build(sb) : NULL;
    flint_sb_free(sb);
    if (c != col) { flint_set_err(1); return NULL; }
    return result;
}

// ==================== JSON BUILDER ====================

char* flint_json_build_object(const char* key1, const char* val1, int64_t has_val2, const char* key2, const char* val2) {
    FlintStrBuilder* sb = flint_sb_new();
    if (!sb) return NULL;
    flint_sb_append(sb, "{");
    if (key1) {
        flint_sb_append(sb, "\""); flint_sb_append(sb, key1);
        flint_sb_append(sb, "\":\""); flint_sb_append(sb, val1 ? val1 : ""); flint_sb_append(sb, "\"");
    }
    if (has_val2 && key2) {
        flint_sb_append(sb, ",\"");
        flint_sb_append(sb, key2); flint_sb_append(sb, "\":\"");
        flint_sb_append(sb, val2 ? val2 : ""); flint_sb_append(sb, "\"");
    }
    flint_sb_append(sb, "}");
    char* r = flint_sb_build(sb);
    flint_sb_free(sb);
    return r;
}

char* flint_json_build_array(const char* items) {
    FlintStrBuilder* sb = flint_sb_new();
    if (!sb) return NULL;
    flint_sb_append(sb, "[");
    flint_sb_append(sb, items ? items : "");
    flint_sb_append(sb, "]");
    char* r = flint_sb_build(sb);
    flint_sb_free(sb);
    return r;
}

// ==================== READ LINES ====================

char* flint_read_lines(const char* path) {
    char* content = flint_read_file(path);
    if (!content) return NULL;
    return content; // lines are separated by \n, same as file content
}

// ==================== FILE MOVE ====================

int64_t flint_file_move(const char* src, const char* dst) {
    if (!src || !dst) { flint_set_err(1); return -1; }
    if (rename(src, dst) != 0) { flint_set_err(1); return -1; }
    return 0;
}

// ==================== ARRAY SLICE ====================

FlintVec* flint_array_slice(int64_t* data, int64_t len, int64_t start, int64_t end) {
    if (!data) { flint_set_err(1); return NULL; }
    if (start < 0) start = 0;
    if (end > len) end = len;
    if (start >= end) return flint_vec_new();
    FlintVec* v = flint_vec_new();
    if (!v) return NULL;
    for (int64_t i = start; i < end; i++) {
        flint_vec_push(v, data[i]);
    }
    return v;
}

// ==================== DATE & TIME ====================

int64_t flint_time_now(void) {
    return (int64_t)time(NULL);
}

int64_t flint_time_ns_monotonic(void) {
    // Same clock as flint_time_ns (single source of monotonic time).
    return flint_time_ns();
}

// (Retired 1-arg flint_time_format: the civil-time 3-arg version in
// flint_time.c owns the name now; strftime-now had no callers.)

// ==================== TESTING ====================

void flint_assert(int64_t cond, const char* msg) {
    if (!cond) {
        fprintf(stderr, "ASSERTION FAILED: %s\n", msg ? msg : "");
        abort();
    }
}

void flint_assert_eq_i64(int64_t a, int64_t b, const char* msg) {
    if (a != b) {
        fprintf(stderr, "ASSERTION FAILED: %s — expected %lld, got %lld\n",
                msg ? msg : "", (long long)a, (long long)b);
        abort();
    }
}

void flint_assert_eq_f64(double a, double b, double eps, const char* msg) {
    if (fabs(a - b) > eps) {
        fprintf(stderr, "ASSERTION FAILED: %s — expected %g, got %g (eps %g)\n",
                msg ? msg : "", a, b, eps);
        abort();
    }
}

void flint_assert_eq_str(const char* a, const char* b, const char* msg) {
    if (strcmp(a ? a : "", b ? b : "") != 0) {
        fprintf(stderr, "ASSERTION FAILED: %s — expected \"%s\", got \"%s\"\n",
                msg ? msg : "", a ? a : "", b ? b : "");
        abort();
    }
}

int64_t flint_test_run(const char* name, int64_t (*fn)(void)) {
    printf("TEST %s...", name ? name : "");
    fflush(stdout);
    int64_t result = fn();
    if (result == 0) {
        printf("OK\n");
        return 0;
    } else {
        printf("FAIL\n");
        return 1;
    }
}

// Unwrap: returns value if tag != 0, panics otherwise
// Usage: flint_unwrap(tag, value) — for i64 payloads
int64_t flint_unwrap(int64_t tag, int64_t value) {
    if (tag == 0) {
        fprintf(stderr, "panic: unwrap of None/Err\n");
        exit(1);
    }
    return value;
}

// Unwrap string: returns string ptr if tag != 0, panics otherwise
const char* flint_unwrap_str(int64_t tag, const char* value) {
    if (tag == 0) {
        fprintf(stderr, "panic: unwrap of None/Err\n");
        exit(1);
    }
    return value;
}

// Expect: panics with custom message if tag == 0
int64_t flint_expect(int64_t tag, int64_t value, const char* msg) {
    if (tag == 0) {
        fprintf(stderr, "panic: %s\n", msg ? msg : "expect failed");
        exit(1);
    }
    return value;
}
