#!/usr/bin/env python3
"""Bounded exhaustive model of the AEGIS lease protocol.

The model mirrors runtime/flint_aegis.c: lease = (slot, generation), a slot is
live only while its generation matches, free retires the generation, and a
reused slot gets a new generation. We enumerate every reachable state over a
small table and assert the protocol invariants that the runtime relies on.
This is bounded model checking, not a machine-checked proof.
"""
from collections import deque
import itertools
import sys

SLOTS = 2
MAX_GEN = 4
MAX_STATES = 200000

# slot tuple: (gen, live, borrow, ptr)
def init_state():
    return tuple((0, 0, 0, 0) for _ in range(SLOTS))

def lease(slot, gen):
    return (slot, gen)

def valid(s, lease_id):
    slot, gen = lease_id
    if slot < 0 or slot >= SLOTS:
        return False
    g, live, borrow, ptr = s[slot]
    return bool(live and ptr and g == gen)

def alloc(s, slot):
    g, live, borrow, ptr = s[slot]
    if live:
        return None
    ng = (g + 1) % MAX_GEN
    if ng == 0:
        ng = 1
    ns = list(s)
    ns[slot] = (ng, 1, 0, 1)
    return tuple(ns)

def free(s, lease_id):
    if not valid(s, lease_id):
        return None
    slot, gen = lease_id
    g, live, borrow, ptr = s[slot]
    if borrow > 0:
        return None
    ns = list(s)
    ng = (g + 1) % MAX_GEN
    if ng == 0:
        ng = 1
    ns[slot] = (ng, 0, 0, 0)
    return tuple(ns)

def borrow(s, lease_id):
    if not valid(s, lease_id):
        return None
    slot, _ = lease_id
    g, live, borrow, ptr = s[slot]
    ns = list(s)
    ns[slot] = (g, live, borrow + 1, ptr)
    return tuple(ns)

def unborrow(s, lease_id):
    if not valid(s, lease_id):
        return None
    slot, _ = lease_id
    g, live, borrow, ptr = s[slot]
    if borrow <= 0:
        return None
    ns = list(s)
    ns[slot] = (g, live, borrow - 1, ptr)
    return tuple(ns)

def check(s, lease_id):
    return valid(s, lease_id)

def read(s, lease_id):
    return 1 if valid(s, lease_id) else None

def write(s, lease_id):
    return 1 if valid(s, lease_id) else None

# Leases are (slot, generation) pairs; include generations that never existed
# so forged/stale handles are exercised too.
LEASES = [lease(sl, g) for sl in range(SLOTS) for g in range(MAX_GEN)]

def step(s, op):
    kind = op[0]
    if kind == "alloc":
        return alloc(s, op[1])
    if kind == "free":
        return free(s, op[1])
    if kind == "borrow":
        return borrow(s, op[1])
    if kind == "unborrow":
        return unborrow(s, op[1])
    if kind == "read":
        r = read(s, op[1])
        return s if r else None
    if kind == "write":
        r = write(s, op[1])
        return s if r else None
    if kind == "check":
        return s
    raise AssertionError(kind)

OPS = [("alloc", sl) for sl in range(SLOTS)]
for l in LEASES:
    for k in ("free", "borrow", "unborrow", "read", "write", "check"):
        OPS.append((k, l))

def invariants(s):
    for slot, (g, live, borrow, ptr) in enumerate(s):
        assert borrow >= 0, ("negative borrow", s)
        assert g >= 0 and g < MAX_GEN, ("generation range", s)
        if live:
            assert g != 0 and ptr, ("live slot needs gen/ptr", s)
        else:
            assert borrow == 0, ("dead slot borrowed", s)
    return True

def main():
    start = init_state()
    seen = {start}
    q = deque([(start, 0)])
    depth_limit = 7
    transitions = 0
    while q:
        s, d = q.popleft()
        invariants(s)
        if d == depth_limit:
            continue
        for op in OPS:
            transitions += 1
            ns = step(s, op)
            if ns is None:
                # Rejected operations must not mutate state.
                continue
            invariants(ns)
            if ns not in seen:
                seen.add(ns)
                q.append((ns, d + 1))
                if len(seen) > MAX_STATES:
                    print("aegis-model: state cap reached", file=sys.stderr)
                    return 2
    # Targeted stale-handle check: allocate, free, reuse the same slot, then
    # every old generation must fail validation.
    s = init_state()
    s = alloc(s, 0)
    old = lease(0, s[0][0])
    s = free(s, old)
    s = alloc(s, 0)
    new = lease(0, s[0][0])
    assert new != old
    assert not check(s, old), "stale lease survived slot reuse"
    assert check(s, new)
    s = free(s, new)
    assert not check(s, new), "freed lease still valid"
    print(f"aegis-model: {len(seen)} states, {transitions} transitions, invariants hold")
    return 0

if __name__ == "__main__":
    sys.exit(main())
