/* Harness-only MinGW CRT shim (see INTEGRATION.md).
 *
 * Flint runtime objects are compiled by MSYS2 CLANG64 clang and
 * reference MinGW-flavoured CRT names (__mingw_vfprintf, plain
 * fprintf, stat64i32, ...). Linking them with MSVC-mode lld-link
 * against MSVC UCRT import libs leaves those names undefined.
 *
 * Two lld-link MSVC-mode rules shape this file
 * (llvm-project#128706): (1) data imports through .refptr
 * auto-import sections do not pull archive members -- only
 * __declspec(dllimport) *function* references (__imp_* calls) do;
 * (2) the Swift stub ucrt.lib (and, empirically, the SDK ucrt.lib
 * as searched here) lacks a __imp_vfprintf import member
 * (run 51308764557: sole remaining undefined symbol), while
 * __imp_vsnprintf *is* provided. So the vfprintf family is
 * implemented in-shim: format with vsnprintf into a heap buffer,
 * then fwrite the buffer to the stream. Caveat: embedded NULs in
 * formatted output would truncate (return value is strlen-based);
 * Flint's print/panic paths never emit embedded NULs.
 *
 * Pure CRT name forwarding for the verification build; no Flint logic.
 */
#include <stdarg.h>
#include <stddef.h>
#include <string.h>

typedef struct _iobuf FILE;

/* Direct dllimport function references via asm labels (compiler
 * emits __imp_<asmname> calls, which lld-link resolves). */
__declspec(dllimport) int shim_vsnprintf(char*, size_t, const char*, va_list) asm("vsnprintf");
__declspec(dllimport) int shim_setjmp(void*) asm("_setjmp");
__declspec(dllimport) int shim_stat64i32(void*) asm("_stat64i32");
__declspec(dllimport) void* shim_malloc(size_t) asm("malloc");
__declspec(dllimport) void shim_free(void*) asm("free");
__declspec(dllimport) size_t shim_fwrite(const void*, size_t, size_t, FILE*) asm("fwrite");
__declspec(dllimport) FILE* shim_acrt_iob_func(unsigned) asm("__acrt_iob_func");

static int impl_vfprintf(FILE* f, const char* fmt, va_list ap) {
    va_list ap2;
    va_copy(ap2, ap);
    int need = shim_vsnprintf(NULL, 0, fmt, ap2);
    va_end(ap2);
    if (need < 0) return need;
    char* buf = (char*)shim_malloc((size_t)need + 1);
    if (!buf) return -1;
    shim_vsnprintf(buf, (size_t)need + 1, fmt, ap);
    size_t written = shim_fwrite(buf, 1, (size_t)need, f);
    shim_free(buf);
    return (int)written;
}

int __mingw_vfprintf(FILE* f, const char* fmt, va_list ap) {
    return impl_vfprintf(f, fmt, ap);
}
int __mingw_fprintf(FILE* f, const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    int r = impl_vfprintf(f, fmt, ap);
    va_end(ap);
    return r;
}
int __mingw_vprintf(const char* fmt, va_list ap) {
    return impl_vfprintf(shim_acrt_iob_func(1), fmt, ap);
}
int __mingw_printf(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    int r = impl_vfprintf(shim_acrt_iob_func(1), fmt, ap);
    va_end(ap);
    return r;
}
int fprintf(FILE* f, const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    int r = impl_vfprintf(f, fmt, ap);
    va_end(ap);
    return r;
}
int vprintf(const char* fmt, va_list ap) {
    return impl_vfprintf(shim_acrt_iob_func(1), fmt, ap);
}
/* Plain vsnprintf/_vsnprintf defined here so msvcrt.lib's vsnprintf
 * thunk object (which references __imp_vsnprintf/__imp__vsnprintf
 * that the Swift stub ucrt.lib lacks) is never pulled. _vsnprintf
 * forwards to C99 vsnprintf (truncation return differs: -1 vs
 * would-be length; harness paths do not depend on it). */
int vsnprintf(char* buf, size_t n, const char* fmt, va_list ap) {
    return shim_vsnprintf(buf, n, fmt, ap);
}
int _vsnprintf(char* buf, size_t n, const char* fmt, va_list ap) {
    return shim_vsnprintf(buf, n, fmt, ap);
}
int __mingw_snprintf(char* buf, size_t n, const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    int r = shim_vsnprintf(buf, n, fmt, ap);
    va_end(ap);
    return r;
}
int __mingw_vsnprintf(char* buf, size_t n, const char* fmt, va_list ap) {
    return shim_vsnprintf(buf, n, fmt, ap);
}
int stat64i32(void* p) { return shim_stat64i32(p); }
int _setjmp(void* b) { return shim_setjmp(b); }

/* Default floating-point environment storage referenced by
 * mingwex's fesetenv.o via .refptr (data import). Layout mirrors
 * mingw-w64 __mingw_fenv_t { _fe_cw, _fe_sw, _fe_xc }; default
 * control word 0x027f (exceptions masked, double precision). */
struct __mingw_fenv_t_shim { unsigned short _fe_cw; unsigned short _fe_sw; unsigned short _fe_xc; };
struct __mingw_fenv_t_shim __mingw_fe_dfl_env = { 0x027f, 0, 0 };
