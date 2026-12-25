// flint_parquet.h - native Parquet reader (Batch 8 follow-up).
// Replaces the python3/pyarrow materialization with an in-process
// decoder for a documented subset: flat schemas, DATA_PAGE_V1,
// PLAIN / PLAIN_DICTIONARY / RLE_DICTIONARY encodings, UNCOMPRESSED
// and SNAPPY (raw block) codecs. Nested/repeated schemas,
// DATA_PAGE_V2 and other codecs/encodings fail with a clear error
// via kx_data_last_error(). Internal to the runtime (used by
// flint_data.c); declarations are additive and stable.
#ifndef FLINT_PARQUET_H
#define FLINT_PARQUET_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct KxParquetReader KxParquetReader;

// Open and parse the footer. Returns NULL on failure (reason in
// kx_data_last_error()); every partial allocation is freed.
KxParquetReader* kx_parquet_reader_open(const char* path);
void kx_parquet_reader_close(KxParquetReader* r);
int64_t kx_parquet_reader_ncols(KxParquetReader* r);

// Advance: 1 = record ready, 0 = EOF (all row groups emitted),
// -1 = error. On 1, *cols_out is a malloc'd array of *ncols_out
// malloc'd strings (column names for the first, header, record;
// "" entries for NULL values). Caller frees each string and the
// array. Records are produced one row group at a time; the dataset
// is never fully resident.
int kx_parquet_reader_next(KxParquetReader* r, char*** cols_out, int64_t* ncols_out);

#ifdef __cplusplus
}
#endif
#endif // FLINT_PARQUET_H
