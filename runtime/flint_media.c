// flint_media.c - Batch 8 media loaders. See flint_data.h for the API.
// Images: PPM (P3/P6) and BMP decode natively, streamed row by row.
// PNG/JPEG and video decode in an ffmpeg child process over a pipe
// (posix_spawn argv, no shell; ffprobe supplies dimensions first), so
// untrusted compressed-media parsing never runs in-process.
// Audio: WAV (PCM 8/16/24/32, float32/64, RIFF/RIFX, extensible),
// linear resampling, and a radix-2-FFT log-mel spectrogram.
// Every dimension product is overflow-checked and capped before any
// tensor is allocated (the tensor constructors multiply unchecked),
// every file read is bounded, and every failure frees its partial work.

#include "flint_data.h"
#include "flint_tensor.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

#define MX_MAX_FILE_BYTES ((size_t)256 * 1024 * 1024)
#define MX_MAX_ELEMS      ((int64_t)1 << 26)   // hard cap on any tensor we allocate
#define MX_MAX_DIM        ((int64_t)32768)
#define MX_MAX_SAMPLES    ((int64_t)1 << 26)
#define MX_MAX_RATE       ((int64_t)1 << 20)

static void _mx_err(const char* fmt, ...) {
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof(tmp), fmt ? fmt : "", ap);
    va_end(ap);
    kx_data_set_error("%s", tmp);
}

static int _mx_mul(int64_t a, int64_t b, int64_t* out) {
    return !__builtin_mul_overflow(a, b, out);
}

// Product of three dimensions, 0 if any is non-positive or it overflows.
static int _mx_elems3(int64_t a, int64_t b, int64_t c, int64_t* out) {
    int64_t t = 0;
    if (a <= 0 || b <= 0 || c <= 0) return 0;
    if (!_mx_mul(a, b, &t) || !_mx_mul(t, c, out)) return 0;
    return *out <= MX_MAX_ELEMS;
}

// ---- tensor validation / access ------------------------------------------------

static int _mx_tensor_ok(const FlintTensor* t) {
    if (!t || !t->shape || t->ndim < 1 || t->ndim > 5) return 0;
    if (t->dtype != FLT_F32 && t->dtype != FLT_F64) return 0;
    int64_t p = 1;
    for (int64_t i = 0; i < t->ndim; i++) {
        if (t->shape[i] < 0 || !_mx_mul(p, t->shape[i], &p)) return 0;
    }
    if (p != t->size) return 0;
    if (t->size > 0) {
        if (t->dtype == FLT_F32 && !t->data32) return 0;
        if (t->dtype == FLT_F64 && !t->data) return 0;
    }
    return 1;
}

static double _mx_get(const FlintTensor* t, int64_t i) {
    if (!t || i < 0 || i >= t->size) return 0.0;
    return t->dtype == FLT_F32 ? (double)t->data32[i] : t->data[i];
}

static int _mx_img_dims(const FlintTensor* t, int64_t* h, int64_t* w, int64_t* c) {
    if (!_mx_tensor_ok(t) || t->ndim != 3) return 0;
    *h = t->shape[0]; *w = t->shape[1]; *c = t->shape[2];
    return *h >= 1 && *w >= 1 && *c >= 1;
}

static FlintTensor* _mx_new_like(const FlintTensor* src, int64_t ndim, const int64_t* shape, int64_t elems) {
    (void)elems;
    (void)src;
    return (FlintTensor*)flt_empty(ndim, (int64_t*)shape, src->dtype == FLT_F32);
}

static FlintTensor* _mx_new_f32(int64_t ndim, int64_t* shape) {
    return (FlintTensor*)flt_empty(ndim, shape, 1);
}

// ---- whole-file read (WAV; bounded) ---------------------------------------------

static uint8_t* _mx_read_file(const char* path, size_t* n_out) {
    FILE* f = fopen(path, "rb");
    if (!f) { _mx_err("cannot open file: %s", path); return NULL; }
    if (fseek(f, 0, SEEK_END) != 0) { _mx_err("cannot size file: %s", path); fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz <= 0) { _mx_err("empty file: %s", path); fclose(f); return NULL; }
    if ((size_t)sz > MX_MAX_FILE_BYTES) { _mx_err("file too large (>256 MiB): %s", path); fclose(f); return NULL; }
    rewind(f);
    uint8_t* buf = (uint8_t*)malloc((size_t)sz);
    if (!buf) { _mx_err("out of memory reading: %s", path); fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        _mx_err("short read: %s", path);
        free(buf); fclose(f); return NULL;
    }
    fclose(f);
    if (n_out) *n_out = (size_t)sz;
    return buf;
}

// ---- PPM (streaming) -------------------------------------------------------------

static int _mx_is_ws(int c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

// Next whitespace/comment-delimited token. 1 ok, 0 EOF/overflow/bad token.
static int _mx_token(FILE* f, char* buf, size_t cap) {
    int c;
    for (;;) {
        c = fgetc(f);
        if (c == EOF) return 0;
        if (_mx_is_ws(c)) continue;
        if (c == '#') {
            while ((c = fgetc(f)) != EOF && c != '\n') { }
            continue;
        }
        break;
    }
    size_t len = 0;
    int bad = 0;
    for (;;) {
        if (len + 1 < cap) buf[len++] = (char)c; else bad = 1;
        c = fgetc(f);
        if (c == EOF || _mx_is_ws(c)) break;
        if (c == '#') { ungetc(c, f); break; }
    }
    buf[len] = '\0';
    return !bad && len > 0;
}

static int _mx_token_i64(FILE* f, int64_t* out) {
    char tok[40];
    if (!_mx_token(f, tok, sizeof(tok))) return 0;
    char* end = NULL;
    errno = 0;
    long long v = strtoll(tok, &end, 10);
    if (errno != 0 || !end || *end != '\0' || end == tok) return 0;
    if (v < 0) return 0;
    *out = (int64_t)v;
    return 1;
}

static int _mx_load_ppm(const char* path, FlintTensor** out) {
    FILE* f = fopen(path, "rb");
    if (!f) { _mx_err("cannot open image: %s", path); return 0; }
    int m0 = fgetc(f), m1 = fgetc(f);
    int ascii;
    if (m0 != 'P' || (m1 != '3' && m1 != '6')) { _mx_err("ppm: bad magic in %s", path); fclose(f); return 0; }
    ascii = (m1 == '3');
    int64_t w = 0, h = 0, maxv = 0;
    if (!_mx_token_i64(f, &w) || !_mx_token_i64(f, &h) || !_mx_token_i64(f, &maxv)) {
        _mx_err("ppm: malformed header"); fclose(f); return 0;
    }
    if (w < 1 || h < 1 || w > MX_MAX_DIM || h > MX_MAX_DIM || maxv < 1 || maxv > 65535) {
        _mx_err("ppm: unsupported dimensions or maxval"); fclose(f); return 0;
    }
    int64_t elems = 0;
    if (!_mx_elems3(h, w, 3, &elems)) { _mx_err("ppm: image exceeds the 2^26 element cap"); fclose(f); return 0; }
    int64_t shape[3] = {h, w, 3};
    FlintTensor* t = _mx_new_f32(3, shape);
    if (!t) { _mx_err("ppm: out of memory"); fclose(f); return 0; }
    double scale = maxv == 255 ? 1.0 : 255.0 / (double)maxv;
    if (ascii) {
        int64_t total = w * h * 3;
        for (int64_t i = 0; i < total; i++) {
            int64_t v = 0;
            if (!_mx_token_i64(f, &v) || v > maxv) {
                _mx_err("ppm: malformed or out-of-range sample");
                flt_destroy(t); fclose(f); return 0;
            }
            t->data32[i] = (float)((double)v * scale);
        }
    } else {
        int bps = maxv > 255 ? 2 : 1;
        size_t rowbytes = (size_t)w * 3 * (size_t)bps;
        uint8_t* row = (uint8_t*)malloc(rowbytes);
        if (!row) { _mx_err("ppm: out of memory"); flt_destroy(t); fclose(f); return 0; }
        for (int64_t y = 0; y < h; y++) {
            if (fread(row, 1, rowbytes, f) != rowbytes) {
                _mx_err("ppm: truncated raster");
                free(row); flt_destroy(t); fclose(f); return 0;
            }
            float* dst = t->data32 + (size_t)(y * w * 3);
            if (bps == 1) {
                for (int64_t i = 0; i < w * 3; i++) dst[i] = (float)((double)row[i] * scale);
            } else {
                for (int64_t i = 0; i < w * 3; i++) {
                    double v = (double)(((unsigned)row[2 * i] << 8) | row[2 * i + 1]);
                    dst[i] = (float)(v * scale);
                }
            }
        }
        free(row);
    }
    fclose(f);
    if (out) *out = t;
    return 1;
}

// ---- BMP (streaming, 24/32-bit BI_RGB) ---------------------------------------------

static uint16_t _mx_u16le(const uint8_t* p) { return (uint16_t)(p[0] | ((unsigned)p[1] << 8)); }
static uint32_t _mx_u32le(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int _mx_load_bmp(const char* path, FlintTensor** out) {
    FILE* f = fopen(path, "rb");
    if (!f) { _mx_err("cannot open image: %s", path); return 0; }
    uint8_t hdr[54];
    if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr) || hdr[0] != 'B' || hdr[1] != 'M') {
        _mx_err("bmp: bad magic in %s", path); fclose(f); return 0;
    }
    uint32_t data_off = _mx_u32le(hdr + 10);
    uint32_t dib = _mx_u32le(hdr + 14);
    int32_t w32 = (int32_t)_mx_u32le(hdr + 18);
    int32_t h32 = (int32_t)_mx_u32le(hdr + 22);
    uint16_t planes = _mx_u16le(hdr + 26);
    uint16_t bpp = _mx_u16le(hdr + 28);
    uint32_t comp = _mx_u32le(hdr + 30);
    if (dib < 40 || planes != 1 || comp != 0 || (bpp != 24 && bpp != 32) ||
        w32 <= 0 || h32 == 0 || h32 == INT32_MIN || data_off < 54) {
        _mx_err("bmp: unsupported header (need uncompressed 24/32-bit BI_RGB)"); fclose(f); return 0;
    }
    int64_t w = w32;
    int64_t h = h32 < 0 ? -(int64_t)h32 : (int64_t)h32;
    int top_down = h32 < 0;
    if (w > MX_MAX_DIM || h > MX_MAX_DIM) { _mx_err("bmp: dimensions too large"); fclose(f); return 0; }
    int64_t elems = 0;
    if (!_mx_elems3(h, w, 3, &elems)) { _mx_err("bmp: image exceeds the 2^26 element cap"); fclose(f); return 0; }
    int64_t shape[3] = {h, w, 3};
    FlintTensor* t = _mx_new_f32(3, shape);
    if (!t) { _mx_err("bmp: out of memory"); fclose(f); return 0; }
    int bytes_pp = bpp / 8;
    size_t stride = ((size_t)w * (size_t)bytes_pp + 3u) & ~(size_t)3u;
    uint8_t* row = (uint8_t*)malloc(stride);
    if (!row) { _mx_err("bmp: out of memory"); flt_destroy(t); fclose(f); return 0; }
    if (fseek(f, (long)data_off, SEEK_SET) != 0) {
        _mx_err("bmp: cannot seek to pixel data"); free(row); flt_destroy(t); fclose(f); return 0;
    }
    for (int64_t disk_row = 0; disk_row < h; disk_row++) {
        if (fread(row, 1, stride, f) != stride) {
            _mx_err("bmp: truncated pixel data"); free(row); flt_destroy(t); fclose(f); return 0;
        }
        int64_t y = top_down ? disk_row : (h - 1 - disk_row);
        float* dst = t->data32 + (size_t)(y * w * 3);
        for (int64_t x = 0; x < w; x++) {
            const uint8_t* px = row + (size_t)x * (size_t)bytes_pp;
            dst[x * 3 + 0] = (float)px[2];
            dst[x * 3 + 1] = (float)px[1];
            dst[x * 3 + 2] = (float)px[0];
        }
    }
    free(row);
    fclose(f);
    if (out) *out = t;
    return 1;
}

// ---- subprocess helpers (ffmpeg/ffprobe, argv only, no shell) ------------------------

static char* _mx_disp_path(const char* path) {
    // A leading '-' would be parsed as an option by the child; make it
    // explicitly relative. Returns malloc'd copy or NULL (use path as-is).
    if (!path || path[0] != '-') return NULL;
    size_t n = strlen(path);
    char* c = (char*)malloc(n + 3);
    if (!c) return NULL;
    c[0] = '.'; c[1] = '/';
    memcpy(c + 2, path, n + 1);
    return c;
}

static int _mx_spawn(const char* prog, char* const* av, int want_pipe,
                     int* read_fd_out, pid_t* pid_out) {
    int pfd[2] = {-1, -1};
    posix_spawn_file_actions_t fa;
    if (posix_spawn_file_actions_init(&fa) != 0) { _mx_err("cannot spawn %s", prog); return 0; }
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
        posix_spawn_file_actions_adddup2(&fa, devnull, STDERR_FILENO);
        posix_spawn_file_actions_addclose(&fa, devnull);
    }
    if (want_pipe && pipe(pfd) != 0) {
        posix_spawn_file_actions_destroy(&fa);
        if (devnull >= 0) close(devnull);
        _mx_err("pipe failed for %s", prog);
        return 0;
    }
    if (want_pipe) {
        posix_spawn_file_actions_adddup2(&fa, pfd[1], STDOUT_FILENO);
        posix_spawn_file_actions_addclose(&fa, pfd[0]);
        posix_spawn_file_actions_addclose(&fa, pfd[1]);
    }
    pid_t pid = 0;
    int rc = posix_spawnp(&pid, prog, &fa, NULL, av, environ);
    posix_spawn_file_actions_destroy(&fa);
    if (devnull >= 0) close(devnull);
    if (want_pipe) close(pfd[1]);
    if (rc != 0) {
        if (want_pipe) close(pfd[0]);
        _mx_err("cannot spawn %s (missing?)", prog);
        return 0;
    }
    if (want_pipe) *read_fd_out = pfd[0];
    *pid_out = pid;
    return 1;
}

static int _mx_wait(pid_t pid) {
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) return 0;
    return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

static int _mx_read_exact(int fd, uint8_t* buf, size_t n) {
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, buf + got, n - got);
        if (r < 0) { if (errno == EINTR) continue; return 0; }
        if (r == 0) return 0;
        got += (size_t)r;
    }
    return 1;
}

static int _mx_probe_dims(const char* path, int64_t* w, int64_t* h) {
    char* owned = _mx_disp_path(path);
    const char* disp = owned ? owned : path;
    char* av2[11];
    av2[0] = "ffprobe"; av2[1] = "-v"; av2[2] = "error";
    av2[3] = "-select_streams"; av2[4] = "v:0";
    av2[5] = "-show_entries"; av2[6] = "stream=width,height";
    av2[7] = "-of"; av2[8] = "csv=p=0"; av2[9] = (char*)disp; av2[10] = NULL;
    int rfd = -1;
    pid_t pid = 0;
    if (!_mx_spawn("ffprobe", av2, 1, &rfd, &pid)) { free(owned); return 0; }
    char buf[256];
    size_t len = 0;
    for (;;) {
        if (len >= sizeof(buf) - 1) break;
        ssize_t r = read(rfd, buf + len, sizeof(buf) - 1 - len);
        if (r < 0) { if (errno == EINTR) continue; break; }
        if (r == 0) break;
        len += (size_t)r;
    }
    close(rfd);
    int ok = _mx_wait(pid);
    free(owned);
    if (!ok) { _mx_err("ffprobe failed for %s", path); return 0; }
    buf[len] = '\0';
    char* end = NULL;
    errno = 0;
    long long W = strtoll(buf, &end, 10);
    if (errno != 0 || end == buf || !end || *end != ',') { _mx_err("ffprobe: unparseable dimensions for %s", path); return 0; }
    long long H = strtoll(end + 1, &end, 10);
    if (errno != 0 || W <= 0 || H <= 0 || !end) { _mx_err("ffprobe: unparseable dimensions for %s", path); return 0; }
    while (*end == ' ' || *end == '\r' || *end == '\n' || *end == '\t') end++;
    if (*end != '\0') { _mx_err("ffprobe: unparseable dimensions for %s", path); return 0; }
    *w = (int64_t)W; *h = (int64_t)H;
    return 1;
}

// Decode the first frame of path at its native size via ffmpeg.
static int _mx_load_via_ffmpeg(const char* path, FlintTensor** out) {
    int64_t w = 0, h = 0;
    if (!_mx_probe_dims(path, &w, &h)) return 0;
    if (w > MX_MAX_DIM || h > MX_MAX_DIM) { _mx_err("image: dimensions too large"); return 0; }
    int64_t elems = 0;
    if (!_mx_elems3(h, w, 3, &elems)) { _mx_err("image: exceeds the 2^26 element cap"); return 0; }
    int64_t shape[3] = {h, w, 3};
    FlintTensor* t = _mx_new_f32(3, shape);
    if (!t) { _mx_err("image: out of memory"); return 0; }
    char* owned = _mx_disp_path(path);
    const char* disp = owned ? owned : path;
    char* av[13];
    av[0] = "ffmpeg"; av[1] = "-v"; av[2] = "error"; av[3] = "-i"; av[4] = (char*)disp;
    av[5] = "-frames:v"; av[6] = "1"; av[7] = "-f"; av[8] = "rawvideo";
    av[9] = "-pix_fmt"; av[10] = "rgb24"; av[11] = "pipe:1"; av[12] = NULL;
    int rfd = -1;
    pid_t pid = 0;
    if (!_mx_spawn("ffmpeg", av, 1, &rfd, &pid)) { free(owned); flt_destroy(t); return 0; }
    free(owned);
    size_t rowbytes = (size_t)w * 3;
    uint8_t* row = (uint8_t*)malloc(rowbytes);
    if (!row) { _mx_err("image: out of memory"); close(rfd); (void)_mx_wait(pid); flt_destroy(t); return 0; }
    int good = 1;
    for (int64_t y = 0; y < h && good; y++) {
        if (!_mx_read_exact(rfd, row, rowbytes)) good = 0;
        else {
            float* dst = t->data32 + (size_t)(y * w * 3);
            for (int64_t i = 0; i < w * 3; i++) dst[i] = (float)row[i];
        }
    }
    free(row);
    close(rfd);
    int ok = _mx_wait(pid);
    if (!good) { _mx_err("ffmpeg: short frame for %s", path); flt_destroy(t); return 0; }
    if (!ok) { _mx_err("ffmpeg: decode failed for %s", path); flt_destroy(t); return 0; }
    if (out) *out = t;
    return 1;
}

void* kx_load_image(const char* path) {
    if (!path || !*path) { _mx_err("load_image: empty path"); return NULL; }
    FILE* f = fopen(path, "rb");
    if (!f) { _mx_err("cannot open image: %s", path); return NULL; }
    int m0 = fgetc(f), m1 = fgetc(f);
    fclose(f);
    FlintTensor* t = NULL;
    if (m0 == 'P' && (m1 == '3' || m1 == '6')) {
        if (_mx_load_ppm(path, &t)) return t;
        return NULL;
    }
    if (m0 == 'B' && m1 == 'M') {
        if (_mx_load_bmp(path, &t)) return t;
        return NULL;
    }
    if (_mx_load_via_ffmpeg(path, &t)) return t;
    return NULL;
}

// ---- image transforms -------------------------------------------------------------

void* kx_resize_image(void* img_, int64_t new_h, int64_t new_w) {
    FlintTensor* img = (FlintTensor*)img_;
    int64_t h = 0, w = 0, c = 0;
    if (!_mx_img_dims(img, &h, &w, &c)) { _mx_err("resize: not an HWC image tensor"); return NULL; }
    if (new_h < 1 || new_w < 1 || new_h > MX_MAX_DIM || new_w > MX_MAX_DIM) {
        _mx_err("resize: target dimensions out of range"); return NULL;
    }
    int64_t elems = 0;
    if (!_mx_elems3(new_h, new_w, c, &elems)) { _mx_err("resize: exceeds the 2^26 element cap"); return NULL; }
    int64_t shape[3] = {new_h, new_w, c};
    FlintTensor* out = _mx_new_like(img, 3, shape, elems);
    if (!out) { _mx_err("resize: out of memory"); return NULL; }
    for (int64_t y = 0; y < new_h; y++) {
        double sy = new_h == 1 ? 0.0 : (double)y * (double)(h - 1) / (double)(new_h - 1);
        int64_t y0 = (int64_t)sy;
        int64_t y1 = y0 + 1 < h ? y0 + 1 : h - 1;
        double fy = sy - (double)y0;
        for (int64_t x = 0; x < new_w; x++) {
            double sx = new_w == 1 ? 0.0 : (double)x * (double)(w - 1) / (double)(new_w - 1);
            int64_t x0 = (int64_t)sx;
            int64_t x1 = x0 + 1 < w ? x0 + 1 : w - 1;
            double fx = sx - (double)x0;
            int64_t drow = y * new_w + x;
            int64_t s00 = (y0 * w + x0) * c, s01 = (y0 * w + x1) * c;
            int64_t s10 = (y1 * w + x0) * c, s11 = (y1 * w + x1) * c;
            for (int64_t k = 0; k < c; k++) {
                double top = _mx_get(img, s00 + k) * (1.0 - fx) + _mx_get(img, s01 + k) * fx;
                double bot = _mx_get(img, s10 + k) * (1.0 - fx) + _mx_get(img, s11 + k) * fx;
                double v = top * (1.0 - fy) + bot * fy;
                if (out->dtype == FLT_F32) out->data32[(size_t)(drow * c + k)] = (float)v;
                else out->data[(size_t)(drow * c + k)] = v;
            }
        }
    }
    return out;
}

void* kx_crop_image(void* img_, int64_t y0, int64_t x0, int64_t h, int64_t w) {
    FlintTensor* img = (FlintTensor*)img_;
    int64_t H = 0, W = 0, c = 0;
    if (!_mx_img_dims(img, &H, &W, &c)) { _mx_err("crop: not an HWC image tensor"); return NULL; }
    if (y0 < 0 || x0 < 0 || y0 > H || x0 > W || h < 1 || w < 1 || h > H - y0 || w > W - x0) {
        _mx_err("crop: rectangle outside the image");
        return NULL;
    }
    int64_t elems = 0;
    if (!_mx_elems3(h, w, c, &elems)) { _mx_err("crop: exceeds the 2^26 element cap"); return NULL; }
    int64_t shape[3] = {h, w, c};
    FlintTensor* out = _mx_new_like(img, 3, shape, elems);
    if (!out) { _mx_err("crop: out of memory"); return NULL; }
    size_t elemsz = img->dtype == FLT_F32 ? sizeof(float) : sizeof(double);
    size_t row_elems = (size_t)(w * c);
    for (int64_t y = 0; y < h; y++) {
        const void* srcp;
        void* dstp;
        if (img->dtype == FLT_F32) {
            srcp = img->data32 + (size_t)(((y0 + y) * W + x0) * c);
            dstp = out->data32 + (size_t)(y * w * c);
        } else {
            srcp = img->data + (size_t)(((y0 + y) * W + x0) * c);
            dstp = out->data + (size_t)(y * w * c);
        }
        memcpy(dstp, srcp, row_elems * elemsz);
    }
    return out;
}

void* kx_normalize_image(void* img_, double mean, double std) {
    FlintTensor* img = (FlintTensor*)img_;
    int64_t h = 0, w = 0, c = 0;
    if (!_mx_img_dims(img, &h, &w, &c)) { _mx_err("normalize: not an HWC image tensor"); return NULL; }
    if (!isfinite(mean) || !isfinite(std) || std == 0.0) { _mx_err("normalize: bad mean/std"); return NULL; }
    int64_t shape[3] = {h, w, c};
    FlintTensor* out = _mx_new_like(img, 3, shape, img->size);
    if (!out) { _mx_err("normalize: out of memory"); return NULL; }
    for (int64_t i = 0; i < img->size; i++) {
        double v = (_mx_get(img, i) / 255.0 - mean) / std;
        if (out->dtype == FLT_F32) out->data32[i] = (float)v;
        else out->data[i] = v;
    }
    return out;
}

void* kx_flip_image_h(void* img_) {
    FlintTensor* img = (FlintTensor*)img_;
    int64_t h = 0, w = 0, c = 0;
    if (!_mx_img_dims(img, &h, &w, &c)) { _mx_err("flip_h: not an HWC image tensor"); return NULL; }
    int64_t shape[3] = {h, w, c};
    FlintTensor* out = _mx_new_like(img, 3, shape, img->size);
    if (!out) { _mx_err("flip_h: out of memory"); return NULL; }
    for (int64_t y = 0; y < h; y++) {
        for (int64_t x = 0; x < w; x++) {
            int64_t s = (y * w + x) * c;
            int64_t d = (y * w + (w - 1 - x)) * c;
            for (int64_t k = 0; k < c; k++) {
                double v = _mx_get(img, s + k);
                if (out->dtype == FLT_F32) out->data32[(size_t)(d + k)] = (float)v;
                else out->data[(size_t)(d + k)] = v;
            }
        }
    }
    return out;
}

// ---- WAV ------------------------------------------------------------------------

static uint16_t _mx_rd16(const uint8_t* p, int big) {
    if (big) return (uint16_t)(((unsigned)p[0] << 8) | p[1]);
    return (uint16_t)(p[0] | ((unsigned)p[1] << 8));
}
static uint32_t _mx_rd32(const uint8_t* p, int big) {
    if (big) return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
    return _mx_u32le(p);
}
static uint64_t _mx_rd64(const uint8_t* p, int big) {
    uint64_t v = 0;
    if (big) { for (int i = 0; i < 8; i++) v = (v << 8) | p[i]; }
    else { for (int i = 7; i >= 0; i--) v = (v << 8) | p[i]; }
    return v;
}

static double _mx_decode_sample(const uint8_t* p, int fmtcode, int bits, int big) {
    if (fmtcode == 3) {
        if (bits == 32) {
            uint32_t u = _mx_rd32(p, big);
            float f;
            memcpy(&f, &u, sizeof(f));
            return (double)f;
        }
        uint64_t u = _mx_rd64(p, big);
        double d;
        memcpy(&d, &u, sizeof(d));
        return d;
    }
    if (bits == 8) return ((double)p[0] - 128.0) / 128.0;
    if (bits == 16) {
        unsigned u = _mx_rd16(p, big);
        double v = u >= 32768u ? (double)u - 65536.0 : (double)u;
        return v / 32768.0;
    }
    if (bits == 24) {
        uint32_t u = big ? (((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2])
                         : ((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16));
        double v = (u & 0x800000u) ? (double)u - 16777216.0 : (double)u;
        return v / 8388608.0;
    }
    uint32_t u = _mx_rd32(p, big);
    double v = u >= 0x80000000u ? (double)u - 4294967296.0 : (double)u;
    return v / 2147483648.0;
}

float* kx_load_wav(const char* path, int64_t* n_out, int64_t* rate_out) {
    if (!path || !*path) { _mx_err("load_wav: empty path"); return NULL; }
    size_t n = 0;
    uint8_t* b = _mx_read_file(path, &n);
    if (!b) return NULL;
    if (n < 12 || memcmp(b + 8, "WAVE", 4) != 0) {
        _mx_err("wav: not a WAVE file");
        free(b);
        return NULL;
    }
    int big = memcmp(b, "RIFX", 4) == 0;
    if (!big && memcmp(b, "RIFF", 4) != 0) {
        _mx_err("wav: bad RIFF magic");
        free(b);
        return NULL;
    }
    int have_fmt = 0, have_data = 0;
    int fmtcode = 0, bits = 0;
    int64_t channels = 0, rate = 0;
    const uint8_t* data_ptr = NULL;
    size_t data_len = 0;
    size_t off = 12;
    static const uint8_t guid_tail[14] = {0, 0, 0, 0, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
    while (off + 8 <= n) {
        const uint8_t* id = b + off;
        uint32_t csize = _mx_rd32(b + off + 4, big);
        size_t avail = n - (off + 8);
        if ((size_t)csize > avail) {
            _mx_err("wav: chunk extends past end of file");
            free(b);
            return NULL;
        }
        const uint8_t* chunk = b + off + 8;
        if (memcmp(id, "fmt ", 4) == 0 && !have_fmt) {
            if (csize < 16) { _mx_err("wav: short fmt chunk"); free(b); return NULL; }
            fmtcode = _mx_rd16(chunk, big);
            channels = _mx_rd16(chunk + 2, big);
            rate = (int64_t)_mx_rd32(chunk + 4, big);
            bits = _mx_rd16(chunk + 14, big);
            if (fmtcode == 0xFFFE) {
                if (csize < 40 || memcmp(chunk + 26, guid_tail, 14) != 0) {
                    _mx_err("wav: unsupported extensible subformat");
                    free(b);
                    return NULL;
                }
                fmtcode = _mx_rd16(chunk + 24, big);
            }
            have_fmt = 1;
        } else if (memcmp(id, "data", 4) == 0 && !have_data) {
            data_ptr = chunk;
            data_len = csize;
            have_data = 1;
        }
        size_t adv = 8 + (size_t)csize + (csize & 1u);
        if (adv > n - off) break;
        off += adv;
    }
    if (!have_fmt || !have_data) {
        _mx_err("wav: missing fmt or data chunk");
        free(b);
        return NULL;
    }
    if (channels < 1 || channels > 8 || rate < 1 || rate > MX_MAX_RATE) {
        _mx_err("wav: unsupported channel count or sample rate");
        free(b);
        return NULL;
    }
    int bps = 0;
    if (fmtcode == 1) {
        if (bits != 8 && bits != 16 && bits != 24 && bits != 32) {
            _mx_err("wav: unsupported PCM bit depth %d", bits);
            free(b);
            return NULL;
        }
        bps = bits / 8;
    } else if (fmtcode == 3) {
        if (bits != 32 && bits != 64) {
            _mx_err("wav: unsupported float bit depth %d", bits);
            free(b);
            return NULL;
        }
        bps = bits / 8;
    } else {
        _mx_err("wav: unsupported format code %d", fmtcode);
        free(b);
        return NULL;
    }
    size_t block = (size_t)channels * (size_t)bps;
    int64_t frames = (int64_t)(data_len / block);
    if (frames < 1) { _mx_err("wav: no audio frames"); free(b); return NULL; }
    if (frames > MX_MAX_SAMPLES) { _mx_err("wav: too many samples (>2^26)"); free(b); return NULL; }
    float* out = (float*)malloc((size_t)frames * sizeof(float));
    if (!out) { _mx_err("wav: out of memory"); free(b); return NULL; }
    for (int64_t i = 0; i < frames; i++) {
        const uint8_t* fp = data_ptr + (size_t)i * block;
        double sum = 0.0;
        for (int64_t chn = 0; chn < channels; chn++)
            sum += _mx_decode_sample(fp + (size_t)chn * (size_t)bps, fmtcode, bits, big);
        out[i] = (float)(sum / (double)channels);
    }
    free(b);
    if (n_out) *n_out = frames;
    if (rate_out) *rate_out = rate;
    return out;
}

void* kx_load_wav_tensor(const char* path) {
    int64_t n = 0, rate = 0;
    float* raw = kx_load_wav(path, &n, &rate);
    if (!raw) return NULL;
    FlintTensor* t = (FlintTensor*)flt_create_f32_1d(n);
    if (!t) { _mx_err("load_wav_tensor: out of memory"); free(raw); return NULL; }
    memcpy(t->data32, raw, (size_t)n * sizeof(float));
    free(raw);
    return t;
}

// ---- resample + mel -------------------------------------------------------------

static int _mx_audio(const FlintTensor* t, int64_t* n) {
    if (!_mx_tensor_ok(t) || t->ndim != 1 || t->size < 1) return 0;
    *n = t->size;
    return 1;
}

void* kx_resample_audio(void* wav_, int64_t in_rate, int64_t out_rate) {
    FlintTensor* wav = (FlintTensor*)wav_;
    int64_t n = 0;
    if (!_mx_audio(wav, &n)) { _mx_err("resample: not a 1-D audio tensor"); return NULL; }
    if (in_rate < 1 || in_rate > MX_MAX_RATE || out_rate < 1 || out_rate > MX_MAX_RATE) {
        _mx_err("resample: rates must be in [1, 2^20]");
        return NULL;
    }
    int64_t out_n = 1;
    if (n > 1) {
        int64_t prod = 0;
        if (!_mx_mul(n - 1, out_rate, &prod)) { _mx_err("resample: length overflow"); return NULL; }
        out_n = prod / in_rate + 1;
    }
    if (out_n < 1 || out_n > MX_MAX_ELEMS) { _mx_err("resample: output exceeds the 2^26 element cap"); return NULL; }
    FlintTensor* out = (FlintTensor*)flt_create_f32_1d(out_n);
    if (!out) { _mx_err("resample: out of memory"); return NULL; }
    double step = (double)in_rate / (double)out_rate;
    for (int64_t i = 0; i < out_n; i++) {
        double pos = (double)i * step;
        int64_t j = (int64_t)pos;
        if (j >= n - 1) {
            out->data32[i] = (float)_mx_get(wav, n - 1);
        } else {
            double frac = pos - (double)j;
            double a = _mx_get(wav, j), b = _mx_get(wav, j + 1);
            out->data32[i] = (float)(a * (1.0 - frac) + b * frac);
        }
    }
    return out;
}

static double _mx_hz_to_mel(double hz) { return 2595.0 * log10(1.0 + hz / 700.0); }
static double _mx_mel_to_hz(double mel) { return 700.0 * (pow(10.0, mel / 2595.0) - 1.0); }

static void _mx_fft(double* re, double* im, int64_t n) {
    for (int64_t i = 1, j = 0; i < n; i++) {
        int64_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            double tr = re[i]; re[i] = re[j]; re[j] = tr;
            double ti = im[i]; im[i] = im[j]; im[j] = ti;
        }
    }
    const double pi = 3.14159265358979323846;
    for (int64_t len = 2; len <= n; len <<= 1) {
        double ang = -2.0 * pi / (double)len;
        double wr = cos(ang), wi = sin(ang);
        int64_t half = len >> 1;
        for (int64_t base = 0; base < n; base += len) {
            double cr = 1.0, ci = 0.0;
            for (int64_t k = 0; k < half; k++) {
                int64_t u = base + k, v = base + k + half;
                double ur = re[u], ui = im[u];
                double vr = re[v] * cr - im[v] * ci;
                double vi = re[v] * ci + im[v] * cr;
                re[u] = ur + vr; im[u] = ui + vi;
                re[v] = ur - vr; im[v] = ui - vi;
                double ncr = cr * wr - ci * wi;
                ci = cr * wi + ci * wr;
                cr = ncr;
            }
        }
    }
}

void* kx_mel_spectrogram(void* wav_, int64_t rate, int64_t n_fft, int64_t hop, int64_t n_mels) {
    FlintTensor* wav = (FlintTensor*)wav_;
    int64_t nsamp = 0;
    if (!_mx_audio(wav, &nsamp)) { _mx_err("mel: not a 1-D audio tensor"); return NULL; }
    if (rate < 1 || rate > MX_MAX_RATE) { _mx_err("mel: sample rate out of range"); return NULL; }
    if (n_fft < 16 || n_fft > 8192 || (n_fft & (n_fft - 1)) != 0) {
        _mx_err("mel: n_fft must be a power of two in [16, 8192]");
        return NULL;
    }
    if (hop < 1 || hop > 8192) { _mx_err("mel: hop must be in [1, 8192]"); return NULL; }
    if (n_mels < 1 || n_mels > 256) { _mx_err("mel: n_mels must be in [1, 256]"); return NULL; }
    int64_t frames = nsamp >= n_fft ? 1 + (nsamp - n_fft) / hop : 1;
    int64_t elems = 0;
    if (!_mx_mul(frames, n_mels, &elems) || elems > MX_MAX_ELEMS) {
        _mx_err("mel: output exceeds the 2^26 element cap");
        return NULL;
    }
    FlintTensor* out = (FlintTensor*)flt_create_f32_2d(frames, n_mels);
    if (!out) { _mx_err("mel: out of memory"); return NULL; }
    int64_t nbins = n_fft / 2 + 1;
    double* window = (double*)malloc((size_t)n_fft * sizeof(double));
    double* re = (double*)malloc((size_t)n_fft * sizeof(double));
    double* im = (double*)malloc((size_t)n_fft * sizeof(double));
    double* power = (double*)malloc((size_t)nbins * sizeof(double));
    double* hzpts = (double*)malloc((size_t)(n_mels + 2) * sizeof(double));
    int64_t* flo = (int64_t*)malloc((size_t)n_mels * sizeof(int64_t));
    int64_t* fce = (int64_t*)malloc((size_t)n_mels * sizeof(int64_t));
    int64_t* fhi = (int64_t*)malloc((size_t)n_mels * sizeof(int64_t));
    if (!window || !re || !im || !power || !hzpts || !flo || !fce || !fhi) {
        _mx_err("mel: out of memory");
        free(window); free(re); free(im); free(power);
        free(hzpts); free(flo); free(fce); free(fhi);
        flt_destroy(out);
        return NULL;
    }
    const double pi = 3.14159265358979323846;
    for (int64_t i = 0; i < n_fft; i++)
        window[i] = 0.5 * (1.0 - cos(2.0 * pi * (double)i / (double)n_fft));
    double mel_lo = _mx_hz_to_mel(0.0), mel_hi = _mx_hz_to_mel((double)rate / 2.0);
    for (int64_t c = 0; c < n_mels + 2; c++) {
        double m = mel_lo + (mel_hi - mel_lo) * (double)c / (double)(n_mels + 1);
        hzpts[c] = _mx_mel_to_hz(m);
    }
    for (int64_t c = 0; c < n_mels; c++) {
        int64_t lo = (int64_t)floor(hzpts[c] * (double)n_fft / (double)rate);
        int64_t ce = (int64_t)floor(hzpts[c + 1] * (double)n_fft / (double)rate);
        int64_t hi = (int64_t)floor(hzpts[c + 2] * (double)n_fft / (double)rate);
        if (lo < 0) lo = 0;
        if (ce < lo) ce = lo;
        if (ce > nbins - 1) ce = nbins - 1;
        if (hi < ce) hi = ce;
        if (hi > nbins - 1) hi = nbins - 1;
        flo[c] = lo; fce[c] = ce; fhi[c] = hi;
    }
    for (int64_t fr = 0; fr < frames; fr++) {
        int64_t start = fr * hop;
        for (int64_t i = 0; i < n_fft; i++) {
            int64_t idx = start + i;
            double s = idx < nsamp ? _mx_get(wav, idx) : 0.0;
            re[i] = s * window[i];
            im[i] = 0.0;
        }
        _mx_fft(re, im, n_fft);
        for (int64_t k = 0; k < nbins; k++) power[k] = re[k] * re[k] + im[k] * im[k];
        for (int64_t c = 0; c < n_mels; c++) {
            double energy = 0.0;
            double hl = hzpts[c], hc = hzpts[c + 1], hr = hzpts[c + 2];
            for (int64_t k = flo[c]; k <= fhi[c]; k++) {
                double hz = (double)k * (double)rate / (double)n_fft;
                double wgt = 0.0;
                if (hz > hl && hz < hr) {
                    if (hz <= hc) { double den = hc - hl; wgt = den > 0.0 ? (hz - hl) / den : 1.0; }
                    else { double den = hr - hc; wgt = den > 0.0 ? (hr - hz) / den : 1.0; }
                } else if (k == fce[c]) {
                    wgt = 1.0;
                }
                energy += wgt * power[k];
            }
            out->data32[(size_t)(fr * n_mels + c)] = (float)log(energy + 1e-10);
        }
    }
    free(window); free(re); free(im); free(power);
    free(hzpts); free(flo); free(fce); free(fhi);
    return out;
}

// ---- video -----------------------------------------------------------------------

void* kx_load_video_frames(const char* path, int64_t fps, int64_t max_frames,
                           int64_t width, int64_t height) {
    if (!path || !*path) { _mx_err("load_video_frames: empty path"); return NULL; }
    if (fps < 1 || fps > 240 || max_frames < 1 || max_frames > 100000 ||
        width < 1 || width > MX_MAX_DIM || height < 1 || height > MX_MAX_DIM) {
        _mx_err("load_video_frames: fps/frames/size out of range");
        return NULL;
    }
    int64_t elems = 0, tmp = 0;
    if (!_mx_mul(max_frames, height, &tmp) || !_mx_mul(tmp, width, &tmp) ||
        !_mx_mul(tmp, 3, &elems) || elems > MX_MAX_ELEMS) {
        _mx_err("load_video_frames: exceeds the 2^26 element cap");
        return NULL;
    }
    int64_t shape[4] = {max_frames, height, width, 3};
    FlintTensor* t = _mx_new_f32(4, shape);
    if (!t) { _mx_err("load_video_frames: out of memory"); return NULL; }
    char vf[96];
    snprintf(vf, sizeof(vf), "fps=%lld,scale=%lld:%lld",
             (long long)fps, (long long)width, (long long)height);
    char fbuf[32];
    snprintf(fbuf, sizeof(fbuf), "%lld", (long long)max_frames);
    char* owned = _mx_disp_path(path);
    const char* disp = owned ? owned : path;
    char* av[16];
    av[0] = "ffmpeg"; av[1] = "-v"; av[2] = "error"; av[3] = "-i"; av[4] = (char*)disp;
    av[5] = "-vf"; av[6] = vf; av[7] = "-frames:v"; av[8] = fbuf;
    av[9] = "-f"; av[10] = "rawvideo"; av[11] = "-pix_fmt"; av[12] = "rgb24"; av[13] = "pipe:1"; av[14] = NULL;
    int rfd = -1;
    pid_t pid = 0;
    if (!_mx_spawn("ffmpeg", av, 1, &rfd, &pid)) { free(owned); flt_destroy(t); return NULL; }
    free(owned);
    size_t rowbytes = (size_t)width * 3;
    uint8_t* row = (uint8_t*)malloc(rowbytes);
    if (!row) {
        _mx_err("load_video_frames: out of memory");
        close(rfd); (void)_mx_wait(pid); flt_destroy(t); return NULL;
    }
    int64_t frames = 0;
    for (int64_t f = 0; f < max_frames; f++) {
        int ok = 1;
        for (int64_t y = 0; y < height && ok; y++) {
            if (!_mx_read_exact(rfd, row, rowbytes)) ok = 0;
            else {
                float* dst = t->data32 + (size_t)(((f * height + y) * width) * 3);
                for (int64_t i = 0; i < width * 3; i++) dst[i] = (float)row[i];
            }
        }
        if (!ok) break;
        frames++;
    }
    free(row);
    close(rfd);
    int ok = _mx_wait(pid);
    if (!ok) { _mx_err("ffmpeg: video decode failed for %s", path); flt_destroy(t); return NULL; }
    if (frames < 1) { _mx_err("ffmpeg: no frames decoded from %s", path); flt_destroy(t); return NULL; }
    t->shape[0] = frames;
    int64_t sz = 0;
    (void)_mx_mul(frames, height, &sz);
    (void)_mx_mul(sz, width, &sz);
    (void)_mx_mul(sz, 3, &sz);
    t->size = sz;
    return t;
}

// ---- augmentation (deterministic, seeded where random) --------------------------

static uint64_t _mx_rng_next(uint64_t* st) {
    uint64_t x = *st;
    if (x == 0) x = 0x9E3779B97F4A7C15ULL;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    *st = x;
    return x * 0x2545F4914F6CDD1DULL;
}

void* kx_flip_image_v(void* img_) {
    FlintTensor* img = (FlintTensor*)img_;
    int64_t h = 0, w = 0, c = 0;
    if (!_mx_img_dims(img, &h, &w, &c)) { _mx_err("flip_v: not an HWC image tensor"); return NULL; }
    int64_t shape[3] = {h, w, c};
    FlintTensor* out = _mx_new_like(img, 3, shape, img->size);
    if (!out) { _mx_err("flip_v: out of memory"); return NULL; }
    size_t elemsz = img->dtype == FLT_F32 ? sizeof(float) : sizeof(double);
    size_t rowbytes = (size_t)(w * c) * elemsz;
    for (int64_t y = 0; y < h; y++) {
        const void* srcp = img->dtype == FLT_F32 ? (const void*)(img->data32 + (size_t)(y * w * c))
                                                 : (const void*)(img->data + (size_t)(y * w * c));
        void* dstp = out->dtype == FLT_F32 ? (void*)(out->data32 + (size_t)((h - 1 - y) * w * c))
                                           : (void*)(out->data + (size_t)((h - 1 - y) * w * c));
        memcpy(dstp, srcp, rowbytes);
    }
    return out;
}

void* kx_rotate_image_90(void* img_, int64_t k) {
    FlintTensor* img = (FlintTensor*)img_;
    int64_t h = 0, w = 0, c = 0;
    if (!_mx_img_dims(img, &h, &w, &c)) { _mx_err("rotate90: not an HWC image tensor"); return NULL; }
    int64_t kk = ((k % 4) + 4) % 4;
    int64_t nh = (kk == 1 || kk == 3) ? w : h;
    int64_t nw = (kk == 1 || kk == 3) ? h : w;
    int64_t elems = 0;
    if (!_mx_elems3(nh, nw, c, &elems)) { _mx_err("rotate90: exceeds the 2^26 element cap"); return NULL; }
    int64_t shape[3] = {nh, nw, c};
    FlintTensor* out = _mx_new_like(img, 3, shape, elems);
    if (!out) { _mx_err("rotate90: out of memory"); return NULL; }
    for (int64_t y = 0; y < nh; y++) {
        for (int64_t x = 0; x < nw; x++) {
            int64_t sy, sx;
            if (kk == 0) { sy = y; sx = x; }
            else if (kk == 1) { sy = h - 1 - x; sx = y; }
            else if (kk == 2) { sy = h - 1 - y; sx = w - 1 - x; }
            else { sy = x; sx = w - 1 - y; }
            int64_t s = (sy * w + sx) * c;
            int64_t d = (y * nw + x) * c;
            for (int64_t ch = 0; ch < c; ch++) {
                double v = _mx_get(img, s + ch);
                if (out->dtype == FLT_F32) out->data32[(size_t)(d + ch)] = (float)v;
                else out->data[(size_t)(d + ch)] = v;
            }
        }
    }
    return out;
}

void* kx_brightness_image(void* img_, double delta) {
    FlintTensor* img = (FlintTensor*)img_;
    int64_t h = 0, w = 0, c = 0;
    if (!_mx_img_dims(img, &h, &w, &c)) { _mx_err("brightness: not an HWC image tensor"); return NULL; }
    if (!isfinite(delta)) { _mx_err("brightness: delta must be finite"); return NULL; }
    int64_t shape[3] = {h, w, c};
    FlintTensor* out = _mx_new_like(img, 3, shape, img->size);
    if (!out) { _mx_err("brightness: out of memory"); return NULL; }
    for (int64_t i = 0; i < img->size; i++) {
        double v = _mx_get(img, i) + delta;
        if (out->dtype == FLT_F32) out->data32[i] = (float)v;
        else out->data[i] = v;
    }
    return out;
}

void* kx_contrast_image(void* img_, double factor) {
    FlintTensor* img = (FlintTensor*)img_;
    int64_t h = 0, w = 0, c = 0;
    if (!_mx_img_dims(img, &h, &w, &c)) { _mx_err("contrast: not an HWC image tensor"); return NULL; }
    if (!isfinite(factor) || factor < 0.0) { _mx_err("contrast: factor must be finite and >= 0"); return NULL; }
    int64_t shape[3] = {h, w, c};
    FlintTensor* out = _mx_new_like(img, 3, shape, img->size);
    if (!out) { _mx_err("contrast: out of memory"); return NULL; }
    for (int64_t i = 0; i < img->size; i++) {
        double v = (_mx_get(img, i) - 127.5) * factor + 127.5;
        if (out->dtype == FLT_F32) out->data32[i] = (float)v;
        else out->data[i] = v;
    }
    return out;
}

void* kx_random_crop_image(void* img_, int64_t seed, int64_t out_h, int64_t out_w) {
    FlintTensor* img = (FlintTensor*)img_;
    int64_t h = 0, w = 0, c = 0;
    if (!_mx_img_dims(img, &h, &w, &c)) { _mx_err("random_crop: not an HWC image tensor"); return NULL; }
    if (out_h < 1 || out_w < 1 || out_h > h || out_w > w) {
        _mx_err("random_crop: crop size outside the image");
        return NULL;
    }
    uint64_t st = (uint64_t)seed;
    int64_t y0 = (h == out_h) ? 0 : (int64_t)(_mx_rng_next(&st) % (uint64_t)(h - out_h + 1));
    int64_t x0 = (w == out_w) ? 0 : (int64_t)(_mx_rng_next(&st) % (uint64_t)(w - out_w + 1));
    return kx_crop_image(img, y0, x0, out_h, out_w);
}

void* kx_random_flip_image_h(void* img_, int64_t seed, double prob) {
    FlintTensor* img = (FlintTensor*)img_;
    int64_t h = 0, w = 0, c = 0;
    if (!_mx_img_dims(img, &h, &w, &c)) { _mx_err("random_flip_h: not an HWC image tensor"); return NULL; }
    if (!isfinite(prob) || prob < 0.0 || prob > 1.0) { _mx_err("random_flip_h: prob must be in [0,1]"); return NULL; }
    uint64_t st = (uint64_t)seed;
    double u = (double)(_mx_rng_next(&st) >> 11) * (1.0 / 9007199254740992.0);
    if (u < prob) return kx_flip_image_h(img);
    int64_t shape[3] = {h, w, c};
    FlintTensor* out = _mx_new_like(img, 3, shape, img->size);
    if (!out) { _mx_err("random_flip_h: out of memory"); return NULL; }
    if (img->size > 0) {
        size_t bytes = (size_t)img->size * (img->dtype == FLT_F32 ? sizeof(float) : sizeof(double));
        if (img->dtype == FLT_F32) memcpy(out->data32, img->data32, bytes);
        else memcpy(out->data, img->data, bytes);
    }
    return out;
}

void* kx_gain_audio(void* wav_, double gain_db) {
    FlintTensor* wav = (FlintTensor*)wav_;
    int64_t n = 0;
    if (!_mx_audio(wav, &n)) { _mx_err("gain: not a 1-D audio tensor"); return NULL; }
    if (!isfinite(gain_db) || gain_db < -60.0 || gain_db > 60.0) {
        _mx_err("gain: gain_db must be finite and in [-60, 60]");
        return NULL;
    }
    double g = pow(10.0, gain_db / 20.0);
    FlintTensor* out = (FlintTensor*)flt_create_f32_1d(n);
    if (!out) { _mx_err("gain: out of memory"); return NULL; }
    for (int64_t i = 0; i < n; i++) out->data32[i] = (float)(_mx_get(wav, i) * g);
    return out;
}

