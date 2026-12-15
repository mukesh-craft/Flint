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
| no dangling reference | lexical borrow counts reject the common escape patterns | no region inference; a reference returned from a local is not fully modelled |
| aliasing XOR mutability | `&mut` is exclusive; `&mut *r` reborrows only through `&mut`; shared reads while shared-borrowed are allowed; struct-field and constant-index loans are place-level, so disjoint fields/elements coexist | a dynamic index loans the whole container; no view types |
| no data race through mutable globals | worker targets that reach a mutable global, directly or through helpers, are rejected (`E0311`); the thread ABI is a function pointer plus one copied `i64`, so there is no closure-capture path | FFI callbacks and hand-built native threads are outside the checker; channels pass only `i64` |
| initialization / drop order | `VarDecl` initializes before use; move state is tracked | no drop elaboration or partial-move tracking |
| FFI / unsafe boundary | explicit `--unsafe` opt-out; runtime backstops still check generations, bounds, and table shape | a raw pointer outside the runtime is the caller's contract |
| leak freedom | AEGIS leases are reclaimed by `aegis_free`; quarantine is bounded | an unfreed lease leaks, as in any manual allocator; strict quarantine intentionally retains memory |
| diagnostics | stable codes for the new checks (`E0310`–`E0319`) plus spans; the LSP forwards the compiler code/message (`tests/test_lsp.py`) | AEGIS/borrow diagnostics are one-line summaries with a source span, not rustc-level suggestions |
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

- The borrow checker is lexical and path-insensitive; it is not NLL or
  Polonius and does not infer regions.
- AEGIS summaries are unions of parameter effects; loop state uses a bounded (8-pass) fixpoint, not a CFG dataflow fixed point.
- The quarantine default is bounded and therefore probabilistic after
  eviction; `FLINT_AEGIS_QUARANTINE_STRICT=1` is the deterministic
  debug/test mode.
- `aegis_check` is a weak snapshot query. The compiler rejects
  check-then-unchecked-use, and the checked accessors are atomic, but code
  that treats the query itself as a lock is misusing it.
- No external audit or machine-checked proof has been performed. The
  protocol model is bounded exhaustive checking, not a proof.
- FFI callbacks and native threads created outside `flint_thread_*` are
  outside the data-race checker.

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
