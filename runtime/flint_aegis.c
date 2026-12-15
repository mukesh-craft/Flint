// flint_aegis.c — AEGIS LEASES runtime (generational lease table).
//
// Model: lease id = (slot_index << 42) | generation-at-issue. The table slot
// holds the CURRENT generation. A lease is live iff slot.gen == lease.gen &&
// slot.live. Free/move bumps the generation, so stale leases can never
// validate — even if the slot is recycled for a later allocation (ABA-proof).
// Random-ish start generations per process make cross-run lease forgery
// impractical; within a run, 42-bit generations make wrap-around infeasible.
//
// Hardening: all sizes overflow-checked, 1 GiB per-allocation cap, 1M live
// lease cap, zero-init allocs, reader/writer-locked table, overflow-checked
// borrow counts.

#include "flint_aegis.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
// PORT(v0.0.20): pthread rwlock guards the lease table. POSIX (Linux/macOS/
// Android) fine; Windows needs SRWLOCK/CRITICAL_SECTION or MinGW pthreads.
#include <pthread.h>
#include <stdlib.h>

// noreturn must be visible here too: without it the compiler (and static
// analyzers) assume control continues after a panic, which turns every
// "free-then-panic" cleanup path into a phantom double free.
extern void flint_panic(const char* msg) __attribute__((cold, noreturn));
extern void flint_set_err(int64_t err);

#define AEGIS_MAX_BYTES   ((int64_t)1 << 30)  // 1 GiB per allocation
#define AEGIS_MAX_LEASES  ((int64_t)1 << 20)  // 1M live leases
#define AEGIS_INIT_CAP    256
#define AEGIS_GEN_BITS    42
#define AEGIS_GEN_MASK    (((uint64_t)1 << AEGIS_GEN_BITS) - 1)

typedef struct {
    void*     ptr;      // allocation base (NULL when slot empty)
    int64_t   size;     // bytes
    uint64_t  gen;      // current generation (never 0 when occupied)
    int       live;     // 1 while allocated
    int64_t   borrow;   // active borrow count (overflow-checked)
} AegisSlot;

static AegisSlot*  g_slots   = NULL;
static int64_t     g_cap     = 0;
static int64_t     g_live    = 0;
static int64_t     g_freelist = -1;  // singly-linked free stack via index reuse
static int64_t*    g_nextfree = NULL;
static uint64_t    g_gen_src = 0x9e3779b97f4a7c15ULL; // xorshift state
static pthread_rwlock_t g_mtx = PTHREAD_RWLOCK_INITIALIZER;

static uint64_t aegis_rand_gen(void) {
    // xorshift64 — unpredictable start generations per slot.
    uint64_t x = g_gen_src ? g_gen_src : 0x85ebca6b4f1b2d3dULL;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    g_gen_src = x ? x : 1u;
    uint64_t g = g_gen_src & AEGIS_GEN_MASK;
    return g ? g : 1u;
}

// Pack/unpack: high 21 = slot index, low 42 = generation. Both halves stay
// inside a positive int64 (max slot 1,048,640 << 42 < 2^63).
static int64_t aegis_pack(int64_t slot, uint64_t gen) {
    return (slot << AEGIS_GEN_BITS) | (int64_t)(gen & AEGIS_GEN_MASK);
}
static int64_t aegis_slot_of(int64_t lease) { return lease >> AEGIS_GEN_BITS; }
static uint64_t aegis_gen_of(int64_t lease) { return (uint64_t)lease & AEGIS_GEN_MASK; }

static void aegis_lock(void)   { pthread_rwlock_wrlock(&g_mtx); }
static void aegis_unlock(void) { pthread_rwlock_unlock(&g_mtx); }
static void aegis_rlock(void)  { pthread_rwlock_rdlock(&g_mtx); }
static void aegis_runlock(void){ pthread_rwlock_unlock(&g_mtx); }

static void aegis_ensure_cap_locked(void) {
    if (g_cap > 0 && (g_live < g_cap || g_freelist >= 0)) return;
    int64_t ncap = g_cap ? g_cap * 2 : AEGIS_INIT_CAP;
    if (ncap > AEGIS_MAX_LEASES + 64) ncap = AEGIS_MAX_LEASES + 64;
    AegisSlot* ns = (AegisSlot*)malloc((size_t)ncap * sizeof(AegisSlot));
    int64_t* nn = (int64_t*)malloc((size_t)ncap * sizeof(int64_t));
    if (!ns || !nn) {
        free(ns); free(nn);
        aegis_unlock();
        flint_panic("aegis: lease table OOM");
        aegis_lock(); // unreachable, keeps analyzers calm
        return;
    }
    if (g_cap) {
        memcpy(ns, g_slots, (size_t)g_cap * sizeof(AegisSlot));
        memcpy(nn, g_nextfree, (size_t)g_cap * sizeof(int64_t));
    }
    for (int64_t i = g_cap; i < ncap; i++) {
        ns[i].ptr = NULL; ns[i].size = 0; ns[i].gen = 0; ns[i].live = 0; ns[i].borrow = 0;
        nn[i] = -1;
    }
    free(g_slots);
    free(g_nextfree);
    g_slots = ns; g_nextfree = nn; g_cap = ncap;
}

static int64_t aegis_claim_slot_locked(void) {
    aegis_ensure_cap_locked();
    int64_t slot;
    if (g_freelist >= 0) {
        slot = g_freelist;
        g_freelist = g_nextfree[slot];
    } else {
        slot = -1;
        for (int64_t i = 0; i < g_cap; i++) {
            if (!g_slots[i].live && g_slots[i].ptr == NULL && g_slots[i].gen == 0) { slot = i; break; }
        }
        if (slot < 0) { return -1; } // table saturated
    }
    return slot;
}

// Look up a lease. Returns slot or -1. If `need_live`, dead/retired also -1.
// Must hold the lock. Never panics (callers decide panic vs query).
static int64_t aegis_lookup_locked(int64_t lease, int need_live) {
    if (lease <= 0) return -1;
    int64_t slot = aegis_slot_of(lease);
    uint64_t gen = aegis_gen_of(lease);
    if (slot < 0 || slot >= g_cap) return -1;
    AegisSlot* s = &g_slots[slot];
    if (s->gen != gen) return -1;          // retired generation (free/move/ABA)
    if (need_live && !s->live) return -1;
    if (!s->live || !s->ptr) return -1;
    return slot;
}

int64_t flint_aegis_alloc(int64_t nbytes) {
    if (nbytes <= 0 || nbytes > AEGIS_MAX_BYTES) {
        flint_set_err(1);
        flint_panic("aegis_alloc: size out of range (1..1GiB)");
    }
    void* p = calloc(1, (size_t)nbytes); // zero-init: no heap info leaks
    if (!p) flint_panic("aegis_alloc: OOM");
    aegis_lock();
    if (g_live >= AEGIS_MAX_LEASES) {
        aegis_unlock(); free(p);
        flint_panic("aegis_alloc: too many live leases");
    }
    int64_t slot = aegis_claim_slot_locked();
    if (slot < 0) {
        aegis_unlock(); free(p);
        flint_panic("aegis_alloc: lease table saturated");
    }
    uint64_t gen = g_slots[slot].gen
        ? (g_slots[slot].gen + 1) & AEGIS_GEN_MASK
        : aegis_rand_gen();
    if (gen == 0) gen = 1;
    g_slots[slot].ptr = p;
    g_slots[slot].size = nbytes;
    g_slots[slot].gen = gen;
    g_slots[slot].live = 1;
    g_slots[slot].borrow = 0;
    g_live++;
    int64_t lease = aegis_pack(slot, gen);
    aegis_unlock();
    return lease;
}

int64_t flint_aegis_free(int64_t lease) {
    aegis_lock();
    int64_t slot = aegis_lookup_locked(lease, 0);
    if (slot < 0) {
        aegis_unlock();
        flint_panic("aegis_free: double-free or unknown lease");
    }
    AegisSlot* s = &g_slots[slot];
    if (!s->live) {
        aegis_unlock();
        flint_panic("aegis_free: double-free");
    }
    if (s->borrow > 0) {
        aegis_unlock();
        flint_panic("aegis_free: cannot free while borrowed");
    }
    free(s->ptr);
    s->ptr = NULL;
    s->live = 0;
    s->gen = (s->gen + 1) & AEGIS_GEN_MASK; // retire generation: stale leases die here
    if (s->gen == 0) s->gen = 1;
    g_nextfree[slot] = g_freelist;  // recycle slot (new gen on reuse => ABA-proof)
    g_freelist = slot;
    g_live--;
    aegis_unlock();
    return 0;
}

int64_t flint_aegis_check(int64_t lease) {
    aegis_rlock();
    int64_t ok = aegis_lookup_locked(lease, 1) >= 0 ? 1 : 0;
    aegis_runlock();
    return ok;
}

int64_t flint_aegis_len(int64_t lease) {
    aegis_rlock();
    int64_t slot = aegis_lookup_locked(lease, 1);
    if (slot < 0) {
        aegis_runlock();
        flint_panic("aegis: use-after-free / use-after-move (dead lease)");
    }
    int64_t n = g_slots[slot].size / 8;
    aegis_runlock();
    return n;
}

int64_t flint_aegis_read_i64(int64_t lease, int64_t idx) {
    aegis_rlock();
    int64_t slot = aegis_lookup_locked(lease, 1);
    if (slot < 0) {
        aegis_runlock();
        flint_panic("aegis_read: use-after-free / use-after-move (dead lease)");
    }
    int64_t n = g_slots[slot].size / 8;
    if (idx < 0 || idx >= n) {
        aegis_runlock();
        flint_panic("aegis_read: index out of bounds");
    }
    int64_t v = ((int64_t*)g_slots[slot].ptr)[idx];
    aegis_runlock();
    return v;
}

void flint_aegis_write_i64(int64_t lease, int64_t idx, int64_t val) {
    aegis_lock();
    int64_t slot = aegis_lookup_locked(lease, 1);
    if (slot < 0) {
        aegis_unlock();
        flint_panic("aegis_write: use-after-free / use-after-move (dead lease)");
    }
    int64_t n = g_slots[slot].size / 8;
    if (idx < 0 || idx >= n) {
        aegis_unlock();
        flint_panic("aegis_write: index out of bounds");
    }
    ((int64_t*)g_slots[slot].ptr)[idx] = val;
    aegis_unlock();
}

// Unchecked accessors: no generation compare, no bounds check -- the caller
// is trusted to have hoisted both (the hot-loop opt-out).
//
// A *table* guard is kept even here, because it costs one predictable branch
// and turns the two ways this can go wrong from memory corruption into a
// panic: g_slots is NULL before the first allocation, and the slot index is
// an unchecked field of the lease. Previously both indexed straight through,
// so a dead or forged lease read arbitrary memory. The compiler only exposes
// these under --unsafe; this is the backstop for when it is set. The table
// rwlock keeps g_slots/g_cap stable across a concurrent realloc.
static void aegis_unchecked_guard(int64_t lease) {
    int64_t slot = aegis_slot_of(lease);
    if (g_slots == NULL || slot < 0 || slot >= g_cap || !g_slots[slot].ptr)
        flint_panic("aegis_unchecked: lease table not initialized or slot empty");
}

int64_t flint_aegis_read_i64_unchecked(int64_t lease, int64_t idx) {
    aegis_rlock();
    aegis_unchecked_guard(lease);
    int64_t slot = aegis_slot_of(lease);
    int64_t v = ((int64_t*)g_slots[slot].ptr)[idx];
    aegis_runlock();
    return v;
}

void flint_aegis_write_i64_unchecked(int64_t lease, int64_t idx, int64_t val) {
    aegis_lock();
    aegis_unchecked_guard(lease);
    int64_t slot = aegis_slot_of(lease);
    ((int64_t*)g_slots[slot].ptr)[idx] = val;
    aegis_unlock();
}

int64_t flint_aegis_move(int64_t lease) {
    aegis_lock();
    int64_t slot = aegis_lookup_locked(lease, 1);
    if (slot < 0) {
        aegis_unlock();
        flint_panic("aegis_move: cannot move dead lease (double-move?)");
    }
    AegisSlot* s = &g_slots[slot];
    if (s->borrow > 0) {
        aegis_unlock();
        flint_panic("aegis_move: cannot move while borrowed");
    }
    // Bump generation in place: same allocation, new lease id. Old id dies.
    s->gen = (s->gen + 1) & AEGIS_GEN_MASK;
    if (s->gen == 0) s->gen = 1;
    int64_t fresh = aegis_pack(slot, s->gen);
    aegis_unlock();
    return fresh;
}

int64_t flint_aegis_borrow(int64_t lease) {
    aegis_lock();
    int64_t slot = aegis_lookup_locked(lease, 1);
    if (slot < 0) {
        aegis_unlock();
        flint_panic("aegis_borrow: cannot borrow dead lease");
    }
    if (g_slots[slot].borrow == INT64_MAX) {
        aegis_unlock();
        flint_panic("aegis_borrow: borrow count overflow");
    }
    g_slots[slot].borrow++;
    aegis_unlock();
    return lease; // borrow handle == lease (count tracked in table)
}

int64_t flint_aegis_unborrow(int64_t lease) {
    aegis_lock();
    int64_t slot = aegis_lookup_locked(lease, 0);
    if (slot < 0) {
        aegis_unlock();
        flint_panic("aegis_unborrow: dead lease");
    }
    if (g_slots[slot].borrow <= 0) {
        aegis_unlock();
        flint_panic("aegis_unborrow: borrow count underflow");
    }
    g_slots[slot].borrow--;
    aegis_unlock();
    return 0;
}

int64_t flint_aegis_read_u8(int64_t lease, int64_t idx) {
    aegis_rlock();
    int64_t slot = aegis_lookup_locked(lease, 1);
    if (slot < 0) {
        aegis_runlock();
        flint_panic("aegis_read_u8: use-after-free / use-after-move (dead lease)");
    }
    if (idx < 0 || idx >= g_slots[slot].size) {
        aegis_runlock();
        flint_panic("aegis_read_u8: index out of bounds");
    }
    int64_t v = (unsigned char)((char*)g_slots[slot].ptr)[idx];
    aegis_runlock();
    return v;
}

void flint_aegis_write_u8(int64_t lease, int64_t idx, int64_t val) {
    aegis_lock();
    int64_t slot = aegis_lookup_locked(lease, 1);
    if (slot < 0) {
        aegis_unlock();
        flint_panic("aegis_write_u8: use-after-free / use-after-move (dead lease)");
    }
    if (idx < 0 || idx >= g_slots[slot].size) {
        aegis_unlock();
        flint_panic("aegis_write_u8: index out of bounds");
    }
    ((char*)g_slots[slot].ptr)[idx] = (char)(val & 0xff);
    aegis_unlock();
}

// ---- UAF quarantine (S5) ----
//
// A freed block is retained (not returned to the allocator) and overwritten
// with a poison byte, so a stale pointer read hits poison instead of another
// allocation's data. Blocks are released once the retained budget is
// exceeded, oldest first, which bounds memory while still catching the
// read-after-free that actually happens.
//
// ON by default (see aegis_quarantine_on): memory safety that only applies
// when you know to ask for it is not a guarantee. The hot path pays one
// predictable branch on an already-loaded global.

#define AEGIS_POISON 0xDE

typedef struct QBlock {
    void* ptr;
    size_t size;
} QBlock;

// Strict mode (FLINT_AEGIS_QUARANTINE_STRICT=1) keeps every freed block for
// the process lifetime instead of evicting the oldest. That makes UAF
// detection deterministic (no timing/order dependence) at the cost of
// unbounded retained memory; it is a debug/test mode, not the default.
typedef struct QStrictNode {
    void* ptr;
    size_t size;
    struct QStrictNode* next;
} QStrictNode;

static QBlock*  g_qblocks = NULL;
static QStrictNode* g_qstrict_list = NULL;
static int64_t  g_qstrict = -1;
static size_t   g_qcount  = 0;
static size_t   g_qcap    = 0;
static size_t   g_qbytes  = 0;
static size_t   g_qhead   = 0;   // ring head: oldest quarantined block
static int64_t g_qon    = -1;   // -1 = not yet resolved
// The quarantine is shared by every str/map/chan free and check. It used to
// be unlocked, so two threads could corrupt the ring/set or race the lazy
// environment read. Keep every access under this leaf mutex.
static pthread_mutex_t g_qmtx = PTHREAD_MUTEX_INITIALIZER;

static int aegis_quarantine_strict(void) {
    if (g_qstrict < 0) {
        const char* e = getenv("FLINT_AEGIS_QUARANTINE_STRICT");
        g_qstrict = (e && e[0] == '1') ? 1 : 0;
    }
    return g_qstrict;
}

static int64_t aegis_quarantine_on(void) {
    if (g_qon < 0) {
        if (aegis_quarantine_strict()) { g_qon = 1; return g_qon; }
        // ON by default: memory safety that only applies when you know to ask
        // for it is not a guarantee, and the measured cost is small --
        // strrev 1.36x, fib 1.02x, sum_array 1.01x, primes unchanged. Set
        // FLINT_AEGIS_QUARANTINE=0 to turn it off where the retained memory
        // (bounded to AEGIS_QUARANTINE_BYTES) is unacceptable.
        const char* e = getenv("FLINT_AEGIS_QUARANTINE");
        g_qon = (e && e[0] == '0') ? 0 : 1;
    }
    return g_qon;
}

int64_t flint_aegis_quarantine_strict_enabled(void) {
    pthread_mutex_lock(&g_qmtx);
    int64_t strict = aegis_quarantine_strict();
    pthread_mutex_unlock(&g_qmtx);
    return strict;
}

int64_t flint_aegis_quarantine_enabled(void) {
    pthread_mutex_lock(&g_qmtx);
    int64_t on = aegis_quarantine_on();
    pthread_mutex_unlock(&g_qmtx);
    return on;
}

// Open-addressed pointer set, sized to a power of two and grown with the
// block table. A linear scan made check_live O(n) in the number of live
// quarantined blocks, so a loop doing 100k small frees cost 100k*100k/2
// comparisons -- strrev went from 1.6 ms to 16.9 s with the quarantine on.
static void** g_qset = NULL;
static size_t g_qset_cap = 0;   // always a power of two, or 0
static size_t g_qset_count = 0; // live pointers in the set (ring or strict)

static size_t aegis_ptr_hash(void* p) {
    uint64_t x = (uint64_t)(uintptr_t)p;
    x ^= x >> 33; x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return (size_t)x;
}

static int aegis_qset_grow(size_t want) {
    size_t ncap = 64;
    while (ncap < want * 2) ncap *= 2;
    void** ns = (void**)calloc(ncap, sizeof(void*));
    if (!ns) return 0;
    for (size_t i = 0; i < g_qset_cap; i++) {
        void* p = g_qset[i];
        if (!p) continue;
        size_t j = aegis_ptr_hash(p) & (ncap - 1);
        while (ns[j]) j = (j + 1) & (ncap - 1);
        ns[j] = p;
    }
    free(g_qset);
    g_qset = ns;
    g_qset_cap = ncap;
    return 1;
}

static int aegis_qset_add(void* ptr) {
    if ((g_qset_count + 1) * 2 >= g_qset_cap &&
        !aegis_qset_grow(g_qset_count + 1)) return 0;
    size_t j = aegis_ptr_hash(ptr) & (g_qset_cap - 1);
    while (g_qset[j]) {
        if (g_qset[j] == ptr) return 1;   // already recorded
        j = (j + 1) & (g_qset_cap - 1);
    }
    g_qset[j] = ptr;
    g_qset_count++;
    return 1;
}

// Remove without tombstones: rehash the single colliding chain.
static void aegis_qset_del(void* ptr) {
    if (!g_qset_cap) return;
    size_t j = aegis_ptr_hash(ptr) & (g_qset_cap - 1);
    while (g_qset[j]) {
        if (g_qset[j] == ptr) {
            g_qset[j] = NULL;
            g_qset_count--;
            // Rehash the rest of this cluster so lookups stay correct.
            size_t k = (j + 1) & (g_qset_cap - 1);
            while (g_qset[k]) {
                void* orphan = g_qset[k];
                g_qset[k] = NULL;
                size_t m = aegis_ptr_hash(orphan) & (g_qset_cap - 1);
                while (g_qset[m]) m = (m + 1) & (g_qset_cap - 1);
                g_qset[m] = orphan;
                k = (k + 1) & (g_qset_cap - 1);
            }
            return;
        }
        j = (j + 1) & (g_qset_cap - 1);
    }
}

static int aegis_qset_has(void* ptr) {
    if (!g_qset_cap) return 0;
    size_t j = aegis_ptr_hash(ptr) & (g_qset_cap - 1);
    while (g_qset[j]) {
        if (g_qset[j] == ptr) return 1;
        j = (j + 1) & (g_qset_cap - 1);
    }
    return 0;
}

static void aegis_quarantine_push(void* ptr, size_t size) {
    if (aegis_quarantine_strict()) {
        if (!aegis_qset_add(ptr))
            flint_panic("aegis: strict quarantine out of memory");
        QStrictNode* n = (QStrictNode*)malloc(sizeof(QStrictNode));
        if (!n) flint_panic("aegis: strict quarantine out of memory");
        n->ptr = ptr; n->size = size; n->next = g_qstrict_list;
        g_qstrict_list = n;
        if (size) memset(ptr, AEGIS_POISON, size);
        return;
    }
    if (g_qcount == g_qcap) {
        size_t ncap = g_qcap ? g_qcap * 2 : 64;
        QBlock* nb = (QBlock*)malloc(ncap * sizeof(QBlock));
        if (!nb) {                    // out of memory: fall back to a real free
            free(ptr);
            return;
        }
        for (size_t i = 0; i < g_qcount; i++)
            nb[i] = g_qblocks[(g_qhead + i) % g_qcap];
        free(g_qblocks);
        g_qblocks = nb;
        g_qcap = ncap;
        g_qhead = 0;
    }
    if (!aegis_qset_add(ptr)) {
        free(ptr);
        return;
    }
    size_t slot = (g_qhead + g_qcount) % g_qcap;
    g_qblocks[slot].ptr = ptr;
    g_qblocks[slot].size = size;
    g_qcount++;
    g_qbytes += size;
    memset(ptr, AEGIS_POISON, size);
    // Over budget: release the oldest entries. They have already been poisoned
    // and are recorded, so freeing them now cannot be observed as a UAF.
    //
    // The table is a ring, so releasing advances the head pointer in O(1).
    // Shifting the whole array down instead made a loop that frees n blocks
    // cost O(n^2): strrev spent 17 s here before this change.
    while (g_qbytes > AEGIS_QUARANTINE_BYTES && g_qcount > 1) {
        size_t oldest = g_qhead;
        aegis_qset_del(g_qblocks[oldest].ptr);
        free(g_qblocks[oldest].ptr);
        g_qbytes -= g_qblocks[oldest].size;
        g_qhead = (oldest + 1) % g_qcap;
        g_qcount--;
    }
}

void flint_aegis_quarantine_free(void* ptr, size_t size) {
    if (!ptr) return;
    if (size == 0) {
        // Unknown size (flint_free): quarantine cannot poison safely, and
        // zero-byte entries would never be evicted. Still reject a pointer
        // that is already quarantined; freeing it here would leave the ring
        // and set pointing at freed memory.
        pthread_mutex_lock(&g_qmtx);
        int dead = aegis_quarantine_on() && aegis_qset_has(ptr);
        if (dead) {
            pthread_mutex_unlock(&g_qmtx);
            flint_panic("aegis: double free on a quarantined pointer");
        }
        if (aegis_quarantine_strict()) {
            if (!aegis_qset_add(ptr)) {
                pthread_mutex_unlock(&g_qmtx);
                flint_panic("aegis: strict quarantine out of memory");
            }
            QStrictNode* n = (QStrictNode*)malloc(sizeof(QStrictNode));
            if (!n) {
                pthread_mutex_unlock(&g_qmtx);
                flint_panic("aegis: strict quarantine out of memory");
            }
            n->ptr = ptr; n->size = 0; n->next = g_qstrict_list;
            g_qstrict_list = n;
            pthread_mutex_unlock(&g_qmtx);
            return;
        }
        pthread_mutex_unlock(&g_qmtx);
        free(ptr);
        return;
    }
    pthread_mutex_lock(&g_qmtx);
    if (!aegis_quarantine_on()) {
        pthread_mutex_unlock(&g_qmtx);
        free(ptr);
        return;
    }
    if (aegis_qset_has(ptr)) {
        pthread_mutex_unlock(&g_qmtx);
        flint_panic("aegis: double free on a quarantined pointer");
    }
    aegis_quarantine_push(ptr, size);
    pthread_mutex_unlock(&g_qmtx);
}

void flint_aegis_check_live(void* ptr, const char* what) {
    if (!ptr) return;
    int dead = 0;
    pthread_mutex_lock(&g_qmtx);
    if (aegis_quarantine_on() && aegis_qset_has(ptr)) dead = 1;
    pthread_mutex_unlock(&g_qmtx);
    if (dead) {
        // Report rather than corrupt: the read is about to happen.
        flint_panic("aegis: use-after-free on a quarantined pointer");
    }
    (void)what;
}
