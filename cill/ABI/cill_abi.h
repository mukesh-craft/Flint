// Cill ABI v1 -- the Swift <-> Flint boundary.
//
// Ownership contract:
// - Scalar args/results: passed by value, no ownership transfer.
// - cill_greeting(): borrowed pointer to backend-owned storage.
//   Valid until process exit. The caller must NOT free it.
// - Future buffer APIs must document borrow vs owned per function
//   and provide an explicit release entry point for owned data.
//
// All functions are plain C calls: no serialization, no IPC,
// no runtime context allocation per call.
#ifndef CILL_ABI_H
#define CILL_ABI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ABI contract version implemented by the linked Flint backend.
int32_t cill_abi_version(void);

// Backend arithmetic used by the prototype (and its self-test).
int64_t cill_add(int64_t a, int64_t b);

// Stateful backend counter: increments and returns the new value.
// Flint owns the counter state for the life of the process.
int64_t cill_counter_next(void);

// Borrowed greeting string (UTF-8, NUL-terminated). Do not free.
const char* cill_greeting(void);

// ASCII-uppercase transform. Returned buffer is backend-owned and
// valid until the next cill_upper call. Borrowed; do not free.
const char* cill_upper(const char* text);

// Fixed 4-slot backend string store. Set copies the input (backend
// owns its copy); get returns borrowed storage ("" when unset).
int64_t cill_kv_set(int64_t slot, const char* text);
const char* cill_kv_get(int64_t slot);


// --- Milestone 5 services ---
// Async square task on a Flint worker thread. start returns a task id
// (0..15, -1 when full). poll: 0 running, 1 done, 2 cancelled, -1 invalid.
// result is valid after poll==1. cancel is cooperative. Borrowed results:
// the numeric result is by value; string results below are borrowed
// backend-owned storage (copy immediately in Swift via String(cString:)).
// One-time backend initialization (array registries). Idempotent;
// must be called before task APIs. Returns 1.
int64_t cill_init(void);
int64_t cill_task_start(int64_t arg);
int64_t cill_task_poll(int64_t id);
int64_t cill_task_result(int64_t id);
int64_t cill_task_cancel(int64_t id);

// Filesystem (backend-owned returned buffer; copy in Swift).
const char* cill_file_read(const char* path);
int64_t cill_file_write(const char* path, const char* text);

// HTTP GET (15s timeout). NULL on failure; borrowed body on success.
const char* cill_http_get(const char* url);

// SQLite key-value store. open returns handle >= 1 or -1.
int64_t cill_db_open(const char* path);
int64_t cill_db_set(const char* key, const char* value);
const char* cill_db_get(const char* key);
int64_t cill_db_close(void);

#ifdef __cplusplus
}
#endif

#endif // CILL_ABI_H
