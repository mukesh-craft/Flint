/* ABI runtime check driver: links the REAL Flint backend libraries
 * built by this workflow and exercises the Cill C ABI (cill_abi.h v1)
 * end to end on native Windows. Compiled with clang-cl by CI; not
 * part of the SwiftPM package. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "cill_abi.h"

static int failures = 0;
static void check(const char* name, int ok, const char* detail) {
    printf("%s %s %s\n", ok ? "OK" : "FAIL", name, detail ? detail : "");
    fflush(stdout);
    if (!ok) failures++;
}
static int streq(const char* a, const char* b) { return a && b && strcmp(a, b) == 0; }

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    char detail[128];
    const char* dir = argc > 1 ? argv[1] : "build\abi-check";
    char pathbuf[512];
    /* version + arithmetic */
    snprintf(detail, sizeof detail, "abi_version=%lld", (long long)cill_abi_version());
    check("abi_version", cill_abi_version() == 1, detail);
    check("add", cill_add(20, 22) == 42, "20+22=42");
    int64_t c1 = cill_counter_next();
    int64_t c2 = cill_counter_next();
    snprintf(detail, sizeof detail, "counter=%lld,%lld", (long long)c1, (long long)c2);
    check("counter", c1 == 1 && c2 == 2, detail);
    check("greeting", streq(cill_greeting(), "Hello from Flint"), cill_greeting());
    const char* up = cill_upper("Cill");
    check("upper", streq(up, "CILL"), up ? up : "(null)");
    /* KV slots */
    check("kv_set", cill_kv_set(2, "roundtrip") == 0, "slot2");
    check("kv_get", streq(cill_kv_get(2), "roundtrip"), cill_kv_get(2));
    check("kv_invalid_slot", cill_kv_set(9, "x") == -1, "slot9=-1");
    check("kv_unset_empty", cill_kv_get(1) == NULL || streq(cill_kv_get(1), ""), "slot1 unset (NULL or empty in library mode)");
    /* file roundtrip through the backend */
    snprintf(pathbuf, sizeof pathbuf, "%s/abi-file.txt", dir);
    check("file_write", cill_file_write(pathbuf, "hello-abi") == 0, pathbuf);
    const char* content = cill_file_read(pathbuf);
    check("file_read", content && strstr(content, "hello-abi") != NULL, content ? content : "(null)");
    /* SQLite KV through the Rust flint_std layer */
    snprintf(pathbuf, sizeof pathbuf, "%s/abi-db.sqlite", dir);
    int64_t db = cill_db_open(pathbuf);
    snprintf(detail, sizeof detail, "handle=%lld", (long long)db);
    check("db_open", db >= 1, detail);
    if (db >= 1) {
        check("db_set", cill_db_set("k1", "v1") >= 0, "k1=v1");
        const char* v = cill_db_get("k1");
        check("db_get", streq(v, "v1"), v ? v : "(null)");
        check("db_close", cill_db_close() >= 0, "closed");
    }
    /* Async task on a Flint worker thread. Gated by ABI_CHECK_TASK=1:
     * the Flint task path spawns via winpthreads (MinGW), whose thread
     * startup relies on MinGW CRT TLS/pseudo-reloc processing that
     * MSVC-mode startup does not perform -- the worker crashes after
     * task_start in this mixed link (runs 51312064360+). The workflow
     * runs this probe as a separate non-gating step and documents the
     * limitation (README/INTEGRATION); the production fix is the
     * single-CRT MSVC build of the Flint runtime. */
    if (!(getenv("ABI_CHECK_TASK") && strcmp(getenv("ABI_CHECK_TASK"), "1") == 0)) {
        printf("SKIP task (set ABI_CHECK_TASK=1 to probe; see INTEGRATION.md)\n");
        printf(failures ? "abi-check FAILED (%d)\n" : "abi-check all ok\n", failures);
        return failures ? 1 : 0;
    }
    check("task_init", cill_init() == 1, "cill_init");
    int64_t tid = cill_task_start(7);
    snprintf(detail, sizeof detail, "tid=%lld", (long long)tid);
    check("task_start", tid >= 0, detail);
    if (tid >= 0) {
        int64_t st = 0;
        for (int i = 0; i < 200 && st == 0; i++) { Sleep(10); st = cill_task_poll(tid); }
        snprintf(detail, sizeof detail, "poll=%lld result=%lld", (long long)st, (long long)cill_task_result(tid));
        check("task_square", st == 1 && cill_task_result(tid) == 49, detail);
    }
    printf(failures ? "abi-check FAILED (%d)\n" : "abi-check all ok\n", failures);
    return failures ? 1 : 0;
}
