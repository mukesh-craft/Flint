#!/usr/bin/env bash
# Safe-code data-race boundaries. A worker may not reach a mutable global,
# directly or through a helper; immutable globals and locals stay valid.
# The argument is copied by value, so a heap handle cannot be passed as one.
# Capability markers (SAFE-0003 slice 1): a lease is !Send at thread spawn/
# create and channel send, and a lease global is !Sync for a worker (E0339).
# Reductions (slice 3): flint_parallel_reduce with an explicit op literal
# and a named capture-free fn(i64) -> i64 worker (E0341 otherwise).
# Usage: bash tests/test_data_races.sh [path/to/flintc]   (default: ./flintc)
set -u
FLINTC="${1:-./flintc}"
_TMPBASE="${TMPDIR:-/tmp}"
TMPD="$_TMPBASE/slipstream/data_races"
mkdir -p "$TMPD"
pass=0; fail=0
ok()  { pass=$((pass+1)); echo "PASS $1"; }
bad() { fail=$((fail+1)); echo "FAIL $1${2:+ — $2}"; }

reject() {
  name="$1"; want="$2"; src="$3"
  printf '%s\n' "$src" > "$TMPD/$name.fl"
  out="$("$FLINTC" "$TMPD/$name.fl" --emit-llvm -o "$TMPD/$name.ll" 2>&1)"
  if printf '%s' "$out" | grep -qF "$want"; then ok "$name"; else bad "$name" "expected '$want', got: $(printf '%s' "$out" | head -n1)"; fi
}

accept_compile() {
  name="$1"; src="$2"
  printf '%s\n' "$src" > "$TMPD/$name.fl"
  if "$FLINTC" "$TMPD/$name.fl" --no-run -o "$TMPD/$name.bin" >"$TMPD/$name.err" 2>&1; then
    ok "$name"
  else
    bad "$name" "valid code rejected: $(head -n1 "$TMPD/$name.err")"
  fi
}

accept_run() {
  name="$1"; want="$2"; src="$3"
  printf '%s\n' "$src" > "$TMPD/$name.fl"
  if "$FLINTC" "$TMPD/$name.fl" --no-run -o "$TMPD/$name.bin" >"$TMPD/$name.err" 2>&1; then
    out="$("$TMPD/$name.bin" 2>&1)"; rc=$?
    if [ "$rc" -eq 0 ] && [ "$out" = "$want" ]; then ok "$name"; else bad "$name" "rc=$rc out='$out'"; fi
  else
    bad "$name" "valid code rejected: $(head -n1 "$TMPD/$name.err")"
  fi
}

reject mutable_global_direct "thread target 'worker' accesses mutable global 'g'" \
'mut g = 0
fn worker(n: i64) -> i64 { g = n }
fn main() -> i64 { t = flint_thread_spawn("worker", 1) flint_thread_join(t) 0 }'

reject mutable_global_transitive "thread target 'worker' accesses mutable global 'g'" \
'mut g = 0
fn bump() -> i64 { g = g + 1 }
fn worker(n: i64) -> i64 { bump() }
fn main() -> i64 { t = flint_thread_spawn("worker", 1) flint_thread_join(t) 0 }'

reject thread_create_global "thread target 'worker' accesses mutable global 'g'" \
'mut g = 0
fn worker(n: i64) -> i64 { g = n }
fn main() -> i64 { t = flint_thread_create(&worker, 1) flint_thread_join(t) 0 }'

reject parallel_for_global "thread target 'worker' accesses mutable global 'g'" \
'mut g = 0
fn worker(n: i64) -> i64 { g = n }
fn main() -> i64 { flint_parallel_for(10, &worker, 2) 0 }'

reject heap_arg "flint_thread_spawn argument must be i64" \
'fn worker(n: i64) -> i64 { n }
fn main() -> i64 {
    s = flint_str_concat("a", "b")
    t = flint_thread_spawn("worker", s)
    flint_thread_join(t)
    0
}'

accept_run local_worker "42" \
'fn worker(n: i64) -> i64 { n + 1 }
fn main() -> i64 {
    t = flint_thread_spawn("worker", 41)
    flint_thread_join(t)
    print(42)
    0
}'

accept_run immutable_global "42" \
'g = 41
fn worker(n: i64) -> i64 { g + n }
fn main() -> i64 {
    t = flint_thread_spawn("worker", 1)
    flint_thread_join(t)
    print(42)
    0
}'

accept_run thread_create_local "42" \
'fn worker(n: i64) -> i64 { n + 1 }
fn main() -> i64 {
    t = flint_thread_create(&worker, 41)
    flint_thread_join(t)
    print(42)
    0
}'

accept_compile parallel_for_local \
'fn worker(n: i64) -> i64 { n + 1 }
fn main() -> i64 {
    flint_parallel_for(10, &worker, 2)
    0
}'

reject lease_spawn_arg "E0339" \
'fn worker(n: i64) -> i64 { n }
fn main() -> i64 { a = flint_aegis_alloc(8) t = flint_thread_spawn("worker", a) flint_thread_join(t) 0 }'

reject lease_spawn_alias "is not Send" \
'fn worker(n: i64) -> i64 { n }
fn main() -> i64 { a = flint_aegis_alloc(8) b = a t = flint_thread_spawn("worker", b) flint_thread_join(t) 0 }'

reject lease_spawn_direct "is not Send" \
'fn worker(n: i64) -> i64 { n }
fn main() -> i64 { t = flint_thread_spawn("worker", flint_aegis_alloc(8)) flint_thread_join(t) 0 }'

reject lease_spawn_helper "is not Send" \
'fn make() -> i64 { flint_aegis_alloc(8) }
fn worker(n: i64) -> i64 { n }
fn main() -> i64 { t = flint_thread_spawn("worker", make()) flint_thread_join(t) 0 }'

reject lease_create_arg "is not Send" \
'fn worker(n: i64) -> i64 { n }
fn main() -> i64 { a = flint_aegis_alloc(8) t = flint_thread_create(&worker, a) flint_thread_join(t) 0 }'

reject lease_chan_send "is not Send" \
'fn main() -> i64 { ch = flint_chan_new(4) a = flint_aegis_alloc(8) flint_chan_send(ch, a) 0 }'

reject lease_global_worker "!Sync" \
'g = flint_aegis_alloc(8)
fn worker(n: i64) -> i64 { g + n }
fn main() -> i64 { t = flint_thread_spawn("worker", 1) flint_thread_join(t) 0 }'

accept_run lease_local_use "42" \
'fn worker(n: i64) -> i64 { n + 1 }
fn main() -> i64 {
    a = flint_aegis_alloc(8)
    flint_aegis_free(a)
    t = flint_thread_spawn("worker", 41)
    flint_thread_join(t)
    print(42)
    0
}'

accept_run lease_rebind_scalar "42" \
'fn worker(n: i64) -> i64 { n + 1 }
fn main() -> i64 {
    mut a = flint_aegis_alloc(8)
    a = 41
    t = flint_thread_spawn("worker", a)
    r = flint_thread_join(t)
    print(r)
    0
}'

accept_run chan_scalar "7" \
'fn main() -> i64 {
    ch = flint_chan_new(4)
    flint_chan_send(ch, 7)
    print(flint_chan_recv(ch))
    0
}'

# Typed channels (SAFE-0003 slice 2): the payload is recorded at channel
# creation (flint_chan_new binding) and fixed by the first send; every later
# send/recv must agree (E0340). The runtime carries i64 slots, so the
# payload is i64 or bool only. Lease rejection above (E0339) is unchanged.

reject typed_chan_bool_then_i64 "E0340" \
'fn main() -> i64 { b: bool = true ch = flint_chan_new(4) flint_chan_send(ch, b) flint_chan_send(ch, 7) print(flint_chan_recv(ch)) 0 }'

reject typed_chan_i64_then_bool "E0340" \
'fn main() -> i64 { b: bool = true ch = flint_chan_new(4) flint_chan_send(ch, 7) flint_chan_send(ch, b) print(flint_chan_recv(ch)) 0 }'

reject typed_chan_f64_payload "E0340" \
'fn main() -> i64 { ch = flint_chan_new(4) flint_chan_send(ch, 1.5) print(flint_chan_recv(ch)) 0 }'

reject typed_chan_str_payload "E0340" \
'fn main() -> i64 { ch = flint_chan_new(4) flint_chan_send(ch, "hi") print(flint_chan_recv(ch)) 0 }'

reject typed_chan_alias_mismatch "E0340" \
'fn main() -> i64 { ch = flint_chan_new(4) flint_chan_send(ch, 7) d = ch b: bool = true flint_chan_send(d, b) print(flint_chan_recv(d)) 0 }'

reject typed_chan_global_mismatch "E0340" \
'ch = flint_chan_new(4)
fn main() -> i64 { b: bool = true flint_chan_send(ch, b) flint_chan_send(ch, 7) print(flint_chan_recv(ch)) 0 }'

accept_run typed_chan_bool "1" \
'fn main() -> i64 { b: bool = true ch = flint_chan_new(4) flint_chan_send(ch, b) print(flint_chan_recv(ch)) 0 }'

accept_run typed_chan_alias "7" \
'fn main() -> i64 { ch = flint_chan_new(4) d = ch flint_chan_send(d, 7) print(flint_chan_recv(d)) 0 }'

accept_run typed_chan_rebind "7" \
'fn main() -> i64 { b: bool = true mut ch = flint_chan_new(4) flint_chan_send(ch, b) ch = flint_chan_new(4) flint_chan_send(ch, 7) print(flint_chan_recv(ch)) 0 }'

# Reductions (SAFE-0003 slice 3): flint_parallel_reduce folds a named
# capture-free fn(i64) -> i64 over [0, n) with an explicit op literal
# (0=sum 1=min 2=max 3=product 4=and 5=or 6=xor). The worker is checked
# like a thread target (mutable global E0311, lease global !Sync E0339);
# lambdas/fn values, wrong worker signatures, and non-literal or
# out-of-range ops are E0341.

accept_run reduce_sum "45" \
'fn term(i: i64) -> i64 { i }
fn main() -> i64 { print(flint_parallel_reduce(10, &term, 0, 2)) 0 }'

accept_run reduce_min "1" \
'fn term(i: i64) -> i64 { i + 1 }
fn main() -> i64 { print(flint_parallel_reduce(5, &term, 1, 2)) 0 }'

accept_run reduce_max "5" \
'fn term(i: i64) -> i64 { i + 1 }
fn main() -> i64 { print(flint_parallel_reduce(5, &term, 2, 2)) 0 }'

accept_run reduce_product "24" \
'fn term(i: i64) -> i64 { i + 1 }
fn main() -> i64 { print(flint_parallel_reduce(4, &term, 3, 2)) 0 }'

accept_run reduce_empty "0" \
'fn term(i: i64) -> i64 { i }
fn main() -> i64 { print(flint_parallel_reduce(0, &term, 0, 2)) 0 }'

accept_run reduce_short_name "45" \
'fn term(i: i64) -> i64 { i }
fn main() -> i64 { print(parallel_reduce(10, &term, 0, 2)) 0 }'

accept_run reduce_immutable_global "83" \
'g = 41
fn term(i: i64) -> i64 { g + i }
fn main() -> i64 { print(flint_parallel_reduce(2, &term, 0, 2)) 0 }'

reject reduce_mutable_global "mutable global" \
'mut g = 0
fn term(i: i64) -> i64 { g = i }
fn main() -> i64 { print(flint_parallel_reduce(10, &term, 0, 2)) 0 }'

reject reduce_lease_global "!Sync" \
'g = flint_aegis_alloc(8)
fn term(i: i64) -> i64 { g + i }
fn main() -> i64 { print(flint_parallel_reduce(10, &term, 0, 2)) 0 }'

reject reduce_lambda_capture "E0341" \
'fn main() -> i64 { x = 3 print(flint_parallel_reduce(10, |i| i + x, 0, 2)) 0 }'

reject reduce_fn_value "E0341" \
'fn term(i: i64) -> i64 { i }
fn main() -> i64 { w = &term print(flint_parallel_reduce(10, w, 0, 2)) 0 }'

reject reduce_bad_op "E0341" \
'fn term(i: i64) -> i64 { i }
fn main() -> i64 { print(flint_parallel_reduce(10, &term, 99, 2)) 0 }'

reject reduce_nonliteral_op "E0341" \
'fn term(i: i64) -> i64 { i }
fn main() -> i64 { op = 0 print(flint_parallel_reduce(10, &term, op, 2)) 0 }'

reject reduce_wrong_arity "E0341" \
'fn term(i: i64, j: i64) -> i64 { i + j }
fn main() -> i64 { print(flint_parallel_reduce(10, &term, 0, 2)) 0 }'

reject reduce_wrong_return "E0341" \
'fn term(i: i64) -> f64 { 1.5 }
fn main() -> i64 { print(flint_parallel_reduce(10, &term, 0, 2)) 0 }'

# Atomics (SAFE-0003 slice 4): typed cells (E0342 forged/non-literal
# ordering), explicit *_ord literals, Sync global cells, chan-carried cell.

reject atomic_forged_handle "E0342" \
'fn main() -> i64 { x = 41 print(flint_atomic_get(x)) 0 }'

reject atomic_nonliteral_ord "E0342" \
'fn main() -> i64 { c: ptr = flint_atomic_new(0) o = 1 print(flint_atomic_get_ord(c, o)) 0 }'

accept_run atomic_swap_fetch "7
3
3" \
'fn main() -> i64 { c: ptr = flint_atomic_new(7) print(flint_atomic_swap(c, 3)) print(flint_atomic_fetch_min(c, 9)) print(flint_atomic_get(c)) 0 }'

accept_run atomic_ord "50000
50005" \
'fn main() -> i64 { c: ptr = flint_atomic_new(50000) print(flint_atomic_add_ord(c, 5, 3)) print(flint_atomic_get_ord(c, 1)) 0 }'

accept_run atomic_stress "50000" \
'fn bump(n: i64) -> i64 { mut i = 0 while i < n { flint_atomic_add(cell, 1) i = i + 1 } 0 }
cell: ptr = flint_atomic_new(0)
fn main() -> i64 {
    t1 = flint_thread_spawn("bump", 25000)
    t2 = flint_thread_spawn("bump", 25000)
    flint_thread_join(t1)
    flint_thread_join(t2)
    print(flint_atomic_get(cell))
    0
}'

accept_run atomic_mut_global_worker "41" \
'mut cell: ptr = flint_atomic_new(0)
fn bump(n: i64) -> i64 { flint_atomic_add(cell, n) }
fn main() -> i64 { t = flint_thread_spawn("bump", 41) flint_thread_join(t) print(flint_atomic_get(cell)) 0 }'

accept_run atomic_via_chan "3" \
'fn main() -> i64 { c: ptr = flint_atomic_new(3) ch = flint_chan_new(4) flint_chan_send(ch, c) print(flint_atomic_get(flint_chan_recv(ch))) 0 }'

# Slice 1 limitation lift: a lease passed through an i64 parameter is
# still !Send at the inner boundary (call-site fixpoint).

reject lease_param_passthrough "E0339" \
'fn w(n: i64) -> i64 { n }
fn pass(a: i64) -> i64 { t = flint_thread_spawn("w", a) flint_thread_join(t) }
fn main() -> i64 { a = flint_aegis_alloc(8) pass(a) 0 }'

accept_run scalar_param_passthrough "42" \
'fn w(n: i64) -> i64 { n }
fn pass(a: i64) -> i64 { t = flint_thread_spawn("w", a) flint_thread_join(t) }
fn main() -> i64 { pass(41) print(42) 0 }'

# Slice 2 limitation lift: non-variable channel paths (field, helper
# result binding) record payload state by origin.

reject typed_chan_field_mismatch "E0340" \
'struct H { ch: ptr }
fn main() -> i64 { h = H{ch: flint_chan_new(4)} flint_chan_send(h.ch, 7) b: bool = true flint_chan_send(h.ch, b) 0 }'

reject typed_chan_helper_mismatch "E0340" \
'fn make() -> ptr { flint_chan_new(4) }
fn main() -> i64 { ch = make() flint_chan_send(ch, 7) b: bool = true flint_chan_send(ch, b) 0 }'

# Async (SAFE-0003 slice 5): bounded-pool spawn/await, capability-checked
# like thread spawn; non-named workers are E0343.

accept_run async_sum "45
1" \
'fn work(n: i64) -> i64 { mut s = 0 mut i = 0 while i < n { s = s + i i = i + 1 } s }
fn main() -> i64 { h = flint_async_spawn(&work, 10) print(flint_await(h)) print(flint_async_done(h)) 0 }'

accept_run async_short_names "10" \
'fn work(n: i64) -> i64 { n * 2 }
fn main() -> i64 { h = async_spawn(&work, 5) print(async_await(h)) 0 }'

reject async_lambda_worker "E0343" \
'fn main() -> i64 { x = 3 h = flint_async_spawn(|i| i + x, 1) print(flint_await(h)) 0 }'

reject async_lease_arg "is not Send" \
'fn work(n: i64) -> i64 { n }
fn main() -> i64 { a = flint_aegis_alloc(8) h = flint_async_spawn(&work, a) print(flint_await(h)) 0 }'

reject async_mutable_global "mutable global" \
'mut g = 0
fn work(n: i64) -> i64 { g = n }
fn main() -> i64 { h = flint_async_spawn(&work, 1) print(flint_await(h)) 0 }'

echo "data-races: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
