# Safety guarantees — what safe Flint code may rely on

This document is the per-guarantee contract for the current compiler. It
is deliberately narrower than "memory safe": each row names the boundary
where the guarantee stops. Evidence commands are reproducible on this
device; absolute timings live in `STATE.md`, not here.

## The matrix

| property | safe code | boundary |
|---|---|---|
| no use-after-free (AEGIS leases) | compile-time rejects for direct, aliased, branch, nested-branch, loop, return/break/continue, struct-field, constant-index, and helper-mediated frees; runtime generation check for the rest | dynamic projections of a lease container are rejected; FFI/`--unsafe` is outside the guarantee |
| no double free (AEGIS leases) | compile-time state lattice + runtime double-free panic | a lease forged by FFI is a runtime panic, not a compile error |
| no use-after-move (AEGIS leases) | compile-time state lattice + runtime generation bump | same FFI boundary |
| no use-after-move (ordinary values) | `BorrowChecker` move tracking with `if`/`while`/`match` joins and a bounded loop fixpoint | path-insensitive, not NLL/Polonius |
| no dangling reference | borrow counts plus CFG-region loan liveness (SAFE-0001): per-node live-in sets (loop fixpoint, break/continue/return edges, alias/reborrow closure) expire a loan exactly when its holder is no longer live; branch arms stay path-sensitive (a loan dead on one arm expires there only, arm-created loans used after the join stay live, rebinding a holder ends its old loan) | name-based may-liveness, not Polonius origin analysis: conditional-origin joins stay conservative; lambda interiors and the single-pass path use textual fallback; a reference returned from a local is not fully modelled |
| aliasing XOR mutability | `&mut` is exclusive; `&mut *r` reborrows only through `&mut`; shared reads while shared-borrowed are allowed; struct-field and constant-index loans are place-level, so disjoint fields/elements coexist | a dynamic index loans the whole container; no view types |
| no data race through mutable globals | worker targets that reach a mutable global, directly or through helpers, are rejected (`E0311`); the thread ABI is a function pointer plus one copied `i64`, so there is no closure-capture path | FFI callbacks and hand-built native threads are outside the checker; channels pass only `i64` |
| capability markers at thread boundaries (SAFE-0003 slices 1-5) | an AEGIS lease (alloc/move/borrow result, lease-returning helper, lease parameter by call-site fixpoint, or alias) is `!Send`: passing one to `flint_thread_spawn`/`flint_thread_create`/`flint_async_spawn` or `flint_chan_send` is rejected (`E0339`), as is a worker reaching a global that holds a lease (`!Sync`); scalars copied by value stay valid. Channels are typed (slice 2): the payload recorded at `flint_chan_new` creation and fixed by the first send must match every later send, `flint_chan_recv` returns the recorded payload type, non-slot payloads (f64/str/ptr) are rejected at the send (`E0340`), and non-variable paths (field/index/call origin, helper-returned channel bindings) record payload by origin (`tests/test_data_races.sh` 59/59). Reductions (slice 3) are the only safe parallel loop: `flint_parallel_reduce(n, &worker, op, threads)` folds a named capture-free `fn(i64) -> i64` worker over `[0, n)` (checked like a thread target: mutable global `E0311`, lease global `!Sync` `E0339`) with an explicit op literal (0=sum, 1=min, 2=max, 3=product, 4=and, 5=or, 6=xor); lambdas/fn values, wrong worker signatures, and non-literal or out-of-range ops reject (`E0341`). Atomics (slice 4) are typed cells: `flint_atomic_new` handles (alias-tracked) are the only legal atomic-op targets for known bindings — a forged scalar handle and non-literal/out-of-range `*_ord` ordering reject (`E0342`); ordering codes are 0=relaxed 1=acquire 2=release 3=acq_rel 4=seq_cst (plain ops are seq_cst), fetch ops return the previous value; a global atomic cell is `Sync` for workers and an atomic handle is a legal channel payload. Async (slice 5) is a bounded executor builtin: `flint_async_spawn(&worker, arg)` (named capture-free `fn(i64) -> i64`, capability-checked like thread spawn; non-named workers `E0343`), `flint_await` blocks for the stored result, `flint_async_done` polls | forged handles are the FFI/unsafe boundary; channel payload state is origin-keyed, so the same heap channel reached through two genuinely different access paths (a variable and a field) is still not unified; f64/str channel payloads still reject (i64/bool slots; bitcast not done); a lease laundered through a container the checker cannot see through (dynamic index of a non-lease container, FFI return) is not tracked |
| initialization / drop order | `VarDecl` initializes before use; move state is tracked | no drop elaboration or partial-move tracking |
| FFI / unsafe boundary | explicit `--unsafe` opt-out; runtime backstops still check generations, bounds, and table shape | a raw pointer outside the runtime is the caller's contract |
| leak freedom | AEGIS leases are reclaimed by `aegis_free`; quarantine is bounded; an escaped closure box registered with `flint_lambox_alloc` is freed (`flint_lambox_free`) when its tracked owning binding is overwritten, exits scope, returns, breaks/continues, or its call result is discarded (SAFE-0002) | an unfreed lease leaks, as in any manual allocator; strict quarantine intentionally retains memory; closure boxes with untracked retention (block/match-expression locals, globals at exit, callee-retained arguments) still leak by design |
| diagnostics | stable codes for the new checks (`E0310`–`E0319`, `E0339`–`E0343`) plus spans; the LSP forwards the compiler code/message (`tests/test_lsp.py`) | AEGIS/borrow diagnostics are one-line summaries with a source span, not rustc-level suggestions |
| performance | checked AEGIS reads measured at ~1.27x unchecked on 20M reads | the global lease rwlock is still a contention ceiling |
| runtime protocol | bounded exhaustive model checks the slot/generation/free/borrow protocol (`tests/aegis_protocol_model.py`) | bounded model checking, not a machine-checked proof |
| release gate | `tests/test_release_gate.sh` blocks seeded UAF, double-free, move, and data-race programs; a valid program must still compile | external audit is still outstanding |

## The unsafe boundary

`--unsafe` changes code generation and unchecked lease access. It does not
disable the AEGIS runtime's generation/bounds checks; it removes the
compiler's hoisted checks and permits `_unchecked` accessors. Safe code
must not pass a lease to FFI, cast a pointer to an integer and back, or
reuse a freed handle; those are outside the model.

## Residual risks (not claimed)

- The borrow checker infers loan regions from CFG liveness
  (per-node live-in sets, loop fixpoint, break/continue/return
  edges), but it is not Polonius: liveness is name-based
  may-analysis, so a loan whose holder has conditional origins
  stays live at joins where origin analysis would prove it dead;
  lambda interiors use textual fallback. This conservative
  boundary is the claimed guarantee for SAFE-0001, closed at
  CFG-liveness scope: Polonius origin analysis is explicitly
  descoped (2026-12-29 decision, STATE §6.11) — reopen only with
  MIR places (SAFE-19) plus a real-code false-reject corpus
  (SAFE-28). Pinned in `tests/test_borrowck.sh` (`nll_*`,
  `cfg_*`, `neg`-shaped live-loan rejects).
- AEGIS summaries are unions of parameter effects; loop state uses a bounded (8-pass) fixpoint, not a CFG dataflow fixed point.
- Lease validation is generation-based (slot table) and therefore
  deterministic regardless of quarantine eviction — pinned by
  `lease-survives-quarantine-eviction` in `tests/aegis_runtime_test.c`,
  including slot reuse (ABA). The bounded quarantine itself (default
  8 MiB ring) releases its oldest blocks under pressure, so for raw
  str/map/chan pointers the poison/qset backstop is probabilistic
  after eviction — pinned by `quarantine-eviction-releases-oldest`.
  `FLINT_AEGIS_QUARANTINE_STRICT=1` disables eviction (deterministic,
  unbounded retention) for debug/test runs.
- `aegis_check` is a weak snapshot query. The compiler rejects
  check-then-unchecked-use, and the checked accessors are atomic, but code
  that treats the query itself as a lock is misusing it.
- No external audit or machine-checked proof has been performed. The
  protocol model is bounded exhaustive checking, not a proof.
- FFI callbacks and native threads created outside `flint_thread_*` are
  outside the data-race checker.
- Capability checks (SAFE-0003 slice 1) track lease provenance through
  locals, aliases, lease-returning helpers, and lease parameters
  (call-site fixpoint: a parameter any caller passes a lease to is a
  lease parameter everywhere — may-analysis, sound). A lease laundered
  through an arbitrary call's result or an FFI return with no tracked
  provenance is not distinguishable from a scalar and is not rejected.
- Typed-channel payloads (SAFE-0003 slice 2, `E0340`) are recorded per
  binding in `TypeChecker` (`VarInfo` chan state at `flint_chan_new`
  creation, fixed by the first send, copied on alias, reset on rebind),
  unified across helper-returned channel bindings and keyed by access
  path origin for field/index/call targets: the same heap channel reached
  through two genuinely different paths (a variable and a field) still
  carries no unified payload state. The runtime channel buffer is `i64`
  slots (atomic cell handles ride the slot by bitcast at the call guard),
  so payloads are `i64`, `bool`, or atomic handles; widening to f64/str
  payloads needs a codegen bitcast at send/recv, not done here.
- Atomics (SAFE-0003 slice 4, `E0342`) are seq_cst unless an explicit
  `*_ord` ordering literal says otherwise (Rust's model); a cell reached
  through a ptr-typed or unknown binding (FFI, `int_to_ptr`) carries no
  tracked provenance — the checker stays silent there by design.
- Async (SAFE-0003 slice 5, `E0343`) is executor builtins over a bounded
  pthread pool, not `async fn`/await syntax or a poll state machine:
  tasks nobody awaits run to completion (dropping a handle is not
  cancellation), handles are never freed (await is repeatable), and the
  pool has 4 workers with an unbounded queue. Queue bounds, cancellation
  tokens, and cooperative yield points are not provided.
- Parallel reductions (SAFE-0003 slice 3, `E0341`) accept only a named
  top-level `fn(i64) -> i64` worker passed as `&name` and an integer op
  literal in `0..6` at the call site: a worker reached through a fn value,
  a computed op, or FFI is outside the checker (direct uses reject). The
  runtime fold combines sum/product with wrapping arithmetic (no
  signed-overflow UB in the fold itself); a worker that overflows in its
  own body keeps the normal checked-arithmetic behavior.

## Verification

```sh
bash tests/test_security_audit.sh ./flintc
bash tests/test_lsp.sh ./flintc
bash tests/test_release_gate.sh ./flintc
bash tests/test_errors_cpp.sh
bash tests/test_diagnostic_codes.sh ./flintc
bash tests/v1_gate_check.sh ./flintc
```

The corpus covers F1–F15; `tests/test_security_audit.sh` is the single
entry point. The runtime harness also runs under ASan/UBSan where the
environment allows it.

## Reporting and release gate

Security reports should be sent privately to the maintainer before public
disclosure. Triage classifies a report as a soundness bug (safe code can
violate a row above), a runtime protocol bug, or a documentation/claim bug.
A soundness bug blocks the release until it is fixed and a regression is in
the security corpus; a runtime protocol bug blocks the release until the
protocol model and sanitizer evidence are updated. Each advisory names the
affected version, the fixed version, the reproducer, and the row of the
matrix that was violated. `tests/test_release_gate.sh` is the mechanical
gate: it re-checks seeded known-unsound programs and the protocol model.
