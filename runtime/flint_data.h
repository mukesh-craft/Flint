// flint_data.h - Keryx data pipelines (Batch 8, spec section 9).
//
// Streaming readers (CSV / JSONL / text / Parquet-subset) that never
// hold a whole dataset in memory: records arrive one at a time, batch
// tensors are filled by bounded streaming, and the shuffle wrapper is a
// fixed-size reservoir window. Malformed records are errors with the
// record index in the message (or skipped+counted with skip_bad).
// Image/audio/video helpers decode into f32 FlintTensors with the same
// discipline (checked sizes, weak dlopen for optional libpng/turbojpeg,
// ffmpeg pipe for video with argv exec - no shell).
#ifndef FLINT_DATA_H
#define FLINT_DATA_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KX_READER_HEADER 1 // first record is a header (available via kx_reader_header)

typedef struct KxReader KxReader;
typedef struct {
    char** cols;     // owned strings (never NULL entries; "" for missing)
    int64_t ncols;
} KxRecord;

// Open by extension (.csv/.tsv, .jsonl/.ndjson, .txt/.text, .parquet/.pq)
// or explicit format ("csv","jsonl","text","parquet"; NULL = auto).
// Returns NULL on failure with reason in kx_data_last_error().
KxReader* kx_reader_open(const char* path, const char* format, int64_t flags, int64_t skip_bad);
void kx_reader_close(KxReader* r);
const char* kx_data_last_error(void);
// Shared error setter used by flint_data.c and flint_media.c so every
// Batch 8 entry point reports through kx_data_last_error(). The buffer
// is process-global (not thread-local), matching the existing runtime
// error channels: read it immediately after a NULL/-1 return.
void kx_data_set_error(const char* fmt, ...);
int64_t kx_reader_cols(KxReader* r);              // -1 until first record known
const KxRecord* kx_reader_header(KxReader* r);   // NULL unless KX_READER_HEADER
int64_t kx_reader_bad_skipped(KxReader* r);

// Advance: 1 = record ready (borrowed until next call), 0 = EOF, -1 = error.
int kx_reader_next(KxReader* r);
const KxRecord* kx_reader_record(KxReader* r);
void kx_record_free(KxRecord* rec);
const char* kx_record_get(const KxRecord* rec, int64_t col);
int kx_record_get_f64(const KxRecord* rec, int64_t col, double* out);
int kx_record_get_i64(const KxRecord* rec, int64_t col, int64_t* out);

// Owning wrapper: shuffle owns the base reader (closed with it).
KxReader* kx_reader_shuffle(KxReader* base, int64_t window, uint64_t seed);

// Bounded asynchronous prefetch: a worker thread reads ahead into a
// fixed-capacity queue of deep-copied records while the caller
// consumes. Owns the base reader (closed with it, after the worker
// is joined). After wrapping, the base reader must not be touched
// by any other thread. On creation failure the base is NOT consumed.
KxReader* kx_reader_prefetch(KxReader* base, int64_t capacity);

// ---- Flint-facing wrappers (registered as builtins) -------------------------------

KxReader* kx_open_csv(const char* path, int64_t skip_bad);
KxReader* kx_open_jsonl(const char* path, int64_t skip_bad);
KxReader* kx_open_text(const char* path);
KxReader* kx_open_parquet(const char* path, int64_t skip_bad);
void kx_close_reader(KxReader* r);
int64_t kx_read_next(KxReader* r);                 // 1 row / 0 EOF / -1 error
double kx_record_f64(KxReader* r, int64_t col);    // NaN on parse failure
int64_t kx_record_i64(KxReader* r, int64_t col);   // 0 on parse failure
const char* kx_record_str(KxReader* r, int64_t col); // borrowed until next read
int64_t kx_reader_ncols(KxReader* r);
int64_t kx_reader_header_ncols(KxReader* r);   // 0 when no header/schema
const char* kx_reader_header_str(KxReader* r, int64_t col); // borrowed, "" if none
int64_t kx_reader_bad(KxReader* r);
// Stream up to max_rows numeric rows into an f32 tensor [rows, cols]
// (cols parsed as f64; non-numeric -> NaN). Rows_out via tensor shape.
void* kx_read_batch(KxReader* r, int64_t cols, int64_t max_rows);
KxReader* kx_reader_shuffle_wrap(KxReader* r, int64_t window, int64_t seed);
KxReader* kx_reader_prefetch_wrap(KxReader* r, int64_t capacity);

// Hash-pinned file verification (Batch 9): streaming SHA-256.
// kx_sha256_file_hex returns a malloc'd 64-char lowercase hex
// string (release with free()) or NULL on error. verify returns
// 1 only on an exact (case-insensitive) pin match; IO/format/
// mismatch failures return 0 with kx_data_last_error() set.
char* kx_sha256_file_hex(const char* path);
int64_t kx_verify_sha256_file(const char* path, const char* expected_hex);

// ---- tensor preprocessing helpers --------------------------------------------------

// Pad/truncate an id tensor (f64 ids) to len with pad_id; mask 1=real.
void* kx_pad_ids(void* ids, int64_t len, int64_t pad_id);
void* kx_attention_mask(void* ids, int64_t len);
// Copy rows [start,end) of a 2D tensor into a new tensor.
void* kx_tensor_rows(void* t, int64_t start, int64_t end);

// ---- images (HWC f32, values 0..255 unless normalized) ---------------------------
// PPM (P3/P6, maxval 1..65535 scaled to 0..255) and BMP (24/32-bit
// BI_RGB, bottom-up or top-down) decode natively in-process. Every
// other format (PNG/JPEG/...) decodes in an ffmpeg child process over
// a pipe (argv exec, no shell; dimensions probed with ffprobe first),
// so untrusted compressed-image parsing never runs in-process and no
// image-library ABI is linked. Missing ffmpeg/ffprobe is a clear
// error. Transforms preserve dtype and channel count, validate the
// tensor shape/product before touching storage, and cap every
// allocation (see flint_media.c): NULL input/dims, zero/negative or
// >32768 dimensions, products over 2^26 elements, out-of-range crops
// and non-finite normalize parameters all return NULL, never clamp
// silently and never wrap. Returned tensors are owned by the caller
// (release with flt_destroy).
void* kx_load_image(const char* path);
void* kx_resize_image(void* img, int64_t new_h, int64_t new_w); // bilinear
void* kx_crop_image(void* img, int64_t y0, int64_t x0, int64_t h, int64_t w);
void* kx_normalize_image(void* img, double mean, double std);   // (v/255-mean)/std
void* kx_flip_image_h(void* img);
void* kx_flip_image_v(void* img);
// Quarter turns clockwise; k normalized mod 4 (odd k swaps H/W).
void* kx_rotate_image_90(void* img, int64_t k);
void* kx_brightness_image(void* img, double delta); // v + delta (finite)
void* kx_contrast_image(void* img, double factor);  // (v-127.5)*factor+127.5, factor>=0 finite
// Deterministic seeded augmentation (splitmix64): same seed selects
// the same crop/flip on every run and machine. prob must be in [0,1].
void* kx_random_crop_image(void* img, int64_t seed, int64_t out_h, int64_t out_w);
void* kx_random_flip_image_h(void* img, int64_t seed, double prob);

// ---- audio --------------------------------------------------------------------------------
// WAV (PCM 8/16/24/32, float32/64, WAVE_FORMAT_EXTENSIBLE included;
// RIFF or RIFX; channels 1..8 mixed to mono) -> f32 mono samples in
// [-1,1). Owned by the caller: release with free(). n_out/rate_out
// may be NULL and are written only on success. File size is capped
// (256 MiB) and every chunk offset is bounds-checked against the
// actual file length before any sample is decoded.
float* kx_load_wav(const char* path, int64_t* n_out, int64_t* rate_out);
// Tensor form of kx_load_wav (1-D f32): the Flint-callable entry point.
void* kx_load_wav_tensor(const char* path);
// Linear resampling of a 1-D audio tensor (f32 or f64 input);
// returns a new 1-D f32 tensor. in/out rates must be in [1, 2^20].
void* kx_resample_audio(void* wav, int64_t in_rate, int64_t out_rate);
// Multiply a 1-D audio tensor by 10^(gain_db/20); gain_db in [-60,60].
void* kx_gain_audio(void* wav, double gain_db);
// Log-mel spectrogram [frames, n_mels] f32 from a 1-D mono tensor:
// Hann window, radix-2 FFT power spectrum, HTK mel triangular
// filterbank, natural log of (energy + 1e-10). Short signals are
// zero-padded to one frame. n_fft must be a power of two in [16,8192].
void* kx_mel_spectrogram(void* wav, int64_t rate, int64_t n_fft, int64_t hop, int64_t n_mels);

// ---- video (ffmpeg pipe: spawn argv, no shell) -------------------------------------------
// Returns f32 [frames,H,W,3] rawvideo frames scaled to width x height.
// fps must be in [1,240], width/height in [1,32768], and
// frames*H*W*3 is capped at 2^26 elements (checked before allocating).
void* kx_load_video_frames(const char* path, int64_t fps, int64_t max_frames,
                           int64_t width, int64_t height);

#ifdef __cplusplus
}
#endif
#endif // FLINT_DATA_H
