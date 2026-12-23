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

#ifdef __cplusplus
}
#endif

#endif // CILL_ABI_H
