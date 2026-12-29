// Runtime tests for the AEGIS lease table and UAF quarantine. The source is
// included so the ring/set invariants can be checked directly; every test
// runs in its own child so a panic cannot poison the next case.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <pthread.h>

__attribute__((cold, noreturn)) void flint_panic(const char* msg) {
    fprintf(stderr, "PANIC: %s\n", msg);
    fflush(stderr);
    _exit(42);
}
void flint_set_err(int64_t err) { (void)err; }

#include "flint_aegis.c"

static int failures;

static void run_case(const char* name, void (*fn)(void), int want_panic) {
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); failures++; return; }
    if (pid == 0) {
        fn();
        _exit(0);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) { perror("waitpid"); failures++; return; }
    int ok = want_panic
        ? (WIFEXITED(status) && WEXITSTATUS(status) == 42)
        : (WIFEXITED(status) && WEXITSTATUS(status) == 0);
    if (!ok) {
        printf("FAIL %s (status 0x%x, want %s)\n", name, status,
               want_panic ? "panic" : "success");
        failures++;
    } else {
        printf("PASS %s\n", name);
    }
}

static int ring_invariants(void) {
    if (aegis_quarantine_strict()) return 1; // strict mode uses the list, not the ring
    if (g_qcount > g_qcap) return 0;
    if (g_qcap && g_qhead >= g_qcap) return 0;
    if (g_qbytes > AEGIS_QUARANTINE_BYTES) return 0;
    size_t qset_count = 0;
    for (size_t j = 0; j < g_qset_cap; j++)
        if (g_qset[j]) qset_count++;
    if (qset_count != g_qcount) return 0;
    for (size_t i = 0; i < g_qcount; i++) {
        void* p = g_qblocks[(g_qhead + i) % g_qcap].ptr;
        if (!p || !aegis_qset_has(p)) return 0;
    }
    return 1;
}

static void ring_stress(void) {
    for (int i = 0; i < 200000; i++) {
        void* p = malloc(64);
        if (!p) _exit(1);
        flint_aegis_quarantine_free(p, 64);
    }
    if (!ring_invariants()) _exit(1);
    void* p = malloc(64);
    if (!p) _exit(1);
    flint_aegis_quarantine_free(p, 64);
    if (!aegis_qset_has(p)) _exit(1);
    if (!ring_invariants()) _exit(1);
}

static void quarantine_double_free(void) {
    void* p = malloc(16);
    if (!p) _exit(1);
    flint_aegis_quarantine_free(p, 16);
    flint_aegis_quarantine_free(p, 16);
}

static void quarantine_free_unknown_size(void) {
    void* p = malloc(16);
    if (!p) _exit(1);
    flint_aegis_quarantine_free(p, 16);
    flint_aegis_quarantine_free(p, 0);
}

static void lease_unborrow_underflow(void) {
    int64_t a = flint_aegis_alloc(64);
    flint_aegis_unborrow(a);
}

static void lease_double_free(void) {
    int64_t a = flint_aegis_alloc(64);
    flint_aegis_free(a);
    flint_aegis_free(a);
}

static void unchecked_forged_lease(void) {
    (void)flint_aegis_read_i64_unchecked((int64_t)-1, 0);
}

static void lease_lifecycle(void) {
    int64_t a = flint_aegis_alloc(64);
    flint_aegis_write_i64(a, 0, 42);
    if (flint_aegis_read_i64(a, 0) != 42) _exit(1);
    int64_t b = flint_aegis_borrow(a);
    if (b != a) _exit(1);
    flint_aegis_unborrow(b);
    int64_t c = flint_aegis_move(a);
    if (flint_aegis_check(a) != 0) _exit(1);
    if (flint_aegis_check(c) != 1) _exit(1);
    if (flint_aegis_read_i64(c, 0) != 42) _exit(1);
    flint_aegis_free(c);
    if (flint_aegis_check(c) != 0) _exit(1);
}

static void* quarantine_worker(void* arg) {
    (void)arg;
    for (int i = 0; i < 20000; i++) {
        void* p = malloc(32);
        if (!p) return (void*)1;
        flint_aegis_quarantine_free(p, 32);
    }
    return NULL;
}

static void concurrent_quarantine(void) {
    pthread_t t[8];
    for (int i = 0; i < 8; i++)
        if (pthread_create(&t[i], NULL, quarantine_worker, NULL) != 0) _exit(1);
    for (int i = 0; i < 8; i++) {
        void* r = NULL;
        if (pthread_join(t[i], &r) != 0 || r) _exit(1);
    }
    if (!ring_invariants()) _exit(1);
}

static int64_t g_stable;

static void* unchecked_reader(void* arg) {
    (void)arg;
    for (int i = 0; i < 20000; i++) {
        if (flint_aegis_read_i64_unchecked(g_stable, 0) != 42)
            return (void*)1;
    }
    return NULL;
}

static void* table_grower(void* arg) {
    (void)arg;
    int64_t* leases = (int64_t*)calloc(4000, sizeof(int64_t));
    if (!leases) return (void*)1;
    for (int i = 0; i < 4000; i++)
        leases[i] = flint_aegis_alloc(64);
    for (int i = 0; i < 4000; i++)
        flint_aegis_free(leases[i]);
    free(leases);
    return NULL;
}

static void concurrent_unchecked_table_growth(void) {
    g_stable = flint_aegis_alloc(64);
    flint_aegis_write_i64(g_stable, 0, 42);
    pthread_t readers[4];
    pthread_t grower;
    for (int i = 0; i < 4; i++)
        if (pthread_create(&readers[i], NULL, unchecked_reader, NULL) != 0) _exit(1);
    if (pthread_create(&grower, NULL, table_grower, NULL) != 0) _exit(1);
    for (int i = 0; i < 4; i++) {
        void* r = NULL;
        if (pthread_join(readers[i], &r) != 0 || r) _exit(1);
    }
    if (pthread_join(grower, NULL) != 0) _exit(1);
    if (flint_aegis_read_i64(g_stable, 0) != 42) _exit(1);
    flint_aegis_free(g_stable);
}

static void lease_survives_quarantine_eviction(void) {
    // SAFE-0006: lease validation is generation-based (slot table), not
    // quarantine-based -- a stale lease must stay rejected even after the
    // bounded quarantine ring has evicted everything.
    int64_t a = flint_aegis_alloc(64);
    flint_aegis_write_i64(a, 0, 7);
    flint_aegis_free(a);
    if (flint_aegis_check(a) != 0) _exit(1);
    for (size_t total = 0; total < AEGIS_QUARANTINE_BYTES + (1024 * 1024);) {
        void* p = malloc(4096);
        if (!p) _exit(1);
        flint_aegis_quarantine_free(p, 4096);
        total += 4096;
    }
    if (!ring_invariants()) _exit(1);
    if (flint_aegis_check(a) != 0) _exit(1);
    // Slot reuse (ABA): a fresh lease may reuse a's slot with a bumped
    // generation; the stale id must still not validate.
    int64_t b = flint_aegis_alloc(64);
    flint_aegis_write_i64(b, 0, 9);
    if (flint_aegis_check(a) != 0) _exit(1);
    if (flint_aegis_check(b) != 1) _exit(1);
    if (flint_aegis_read_i64(b, 0) != 9) _exit(1);
    flint_aegis_free(b);
}

static void quarantine_eviction_releases_oldest(void) {
    // Pins the documented boundary for raw (non-lease) pointers: the
    // bounded ring releases the oldest block once over budget, after
    // which check_live no longer traps for it. One oversized push evicts
    // deterministically (no intervening malloc can reuse the address).
    if (aegis_quarantine_strict()) return; // strict mode never evicts
    void* first = malloc(4096);
    if (!first) _exit(1);
    flint_aegis_quarantine_free(first, 4096);
    if (!aegis_qset_has(first)) _exit(1);
    void* big = malloc(AEGIS_QUARANTINE_BYTES + 4096);
    if (!big) _exit(1);
    flint_aegis_quarantine_free(big, AEGIS_QUARANTINE_BYTES + 4096);
    if (aegis_qset_has(first)) _exit(1); // evicted and released
    flint_aegis_check_live(first, "evicted"); // must not panic
}

static void strict_quarantine_survives_budget(void) {
    setenv("FLINT_AEGIS_QUARANTINE_STRICT", "1", 1);
    void* first = malloc(1024);
    if (!first) _exit(1);
    flint_aegis_quarantine_free(first, 1024);
    // More than the bounded ring budget; strict mode must still retain first.
    for (int i = 0; i < 9000; i++) {
        void* p = malloc(1024);
        if (!p) _exit(1);
        flint_aegis_quarantine_free(p, 1024);
    }
    flint_aegis_check_live(first, "strict");
    _exit(0); // must not reach here: first is still quarantined
}


// SAFE-29 dynamic oracle: a deterministic random lifecycle. Every operation
// is chosen from a model that knows the lease's live/borrow state, so a
// mismatch in the runtime (wrong panic, lost borrow, stale generation) shows
// up as a failed read or an unexpected exit.
static uint64_t fuzz_state = 0x9e3779b97f4a7c15ULL;
static uint64_t fuzz_next(void) {
    fuzz_state ^= fuzz_state << 7;
    fuzz_state ^= fuzz_state >> 9;
    return fuzz_state;
}

static void fuzz_lifecycle(void) {
    enum { SLOTS = 48 };
    int64_t lease[SLOTS];
    int live[SLOTS], borrow[SLOTS];
    memset(lease, 0, sizeof(lease));
    memset(live, 0, sizeof(live));
    memset(borrow, 0, sizeof(borrow));
    for (int step = 0; step < 50000; step++) {
        int i = (int)(fuzz_next() % SLOTS);
        uint64_t op = fuzz_next() % 10;
        if (!live[i]) {
            if (op < 3) {
                lease[i] = flint_aegis_alloc(64);
                live[i] = 1; borrow[i] = 0;
                flint_aegis_write_i64(lease[i], 0, (int64_t)i);
            }
            continue;
        }
        if (op == 0 || op == 1) {
            int64_t got = flint_aegis_read_i64(lease[i], 0);
            if (got != (int64_t)i) _exit(1);
        } else if (op == 2) {
            flint_aegis_write_i64(lease[i], 0, (int64_t)i);
        } else if (op == 3) {
            flint_aegis_borrow(lease[i]); borrow[i]++;
        } else if (op == 4) {
            if (borrow[i] > 0) { flint_aegis_unborrow(lease[i]); borrow[i]--; }
        } else if (op == 5) {
            if (borrow[i] == 0) {
                int64_t moved = flint_aegis_move(lease[i]);
                lease[i] = moved;
            }
        } else if (op == 6 || op == 7) {
            if (borrow[i] == 0) {
                flint_aegis_free(lease[i]);
                live[i] = 0; lease[i] = 0;
            }
        } else if (op == 8) {
            // Read a different slot while this one is borrowed: exercises
            // the table lock without touching the borrowed lease.
            int j = (int)(fuzz_next() % SLOTS);
            if (live[j]) (void)flint_aegis_read_i64(lease[j], 0);
        } else {
            // Re-check liveness; the model says live, so the query must say 1.
            if (flint_aegis_check(lease[i]) != 1) _exit(1);
        }
    }
    for (int i = 0; i < SLOTS; i++) {
        while (borrow[i] > 0) { flint_aegis_unborrow(lease[i]); borrow[i]--; }
        if (live[i]) flint_aegis_free(lease[i]);
    }
}

int main(void) {
    run_case("ring-stress", ring_stress, 0);
    run_case("quarantine-double-free", quarantine_double_free, 1);
    run_case("quarantine-free-unknown-size", quarantine_free_unknown_size, 1);
    run_case("lease-unborrow-underflow", lease_unborrow_underflow, 1);
    run_case("lease-double-free", lease_double_free, 1);
    run_case("unchecked-forged-lease", unchecked_forged_lease, 1);
    run_case("lease-lifecycle", lease_lifecycle, 0);
    run_case("concurrent-quarantine", concurrent_quarantine, 0);
    run_case("concurrent-unchecked-table-growth", concurrent_unchecked_table_growth, 0);
    run_case("strict-quarantine-after-budget", strict_quarantine_survives_budget, 1);
    run_case("lease-survives-quarantine-eviction", lease_survives_quarantine_eviction, 0);
    run_case("quarantine-eviction-releases-oldest", quarantine_eviction_releases_oldest, 0);
    run_case("fuzz-lifecycle", fuzz_lifecycle, 0);
    printf("aegis-runtime: %d failed\n", failures);
    return failures ? 1 : 0;
}
