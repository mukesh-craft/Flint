# Plan — Flint finished / remaining

Single status file (consolidates the 2026-12-28 FLINT_* audit reports, removed on consolidation).
Repo: Flint/, branch main, audit base 7cd12db. Host for all evidence below: macOS arm64.
Build: `bash build.sh` RC0 after every fix batch. Nothing committed.

## Finished (fixed, gate-verified)

### Round 1 — audit bugs
- BUG-0001 `fa_linear("tanh")` silently linear → `fa_tanh` implemented + unknown-activation warning (`runtime/flint_ai.c/.h`). Harness 0.761594 PASS.
- RUN-0001 `fcheckpoint_backward` empty stub → recomputes segment forwards newest-first. Harness PASS.
- BUG-0002 E0001 duplicate messages → E0337; masked sibling E0121 → E0338. Catalog 179 codes. diagnostic-codes 16/16, security-audit all suites PASS.
- BUG-0003 agent-bench count 524 → 528 (README + docs_check.sh). docs_check failures=0.
- DOC-0002 stale "enums.fl aborts compiler" removed (verified prints 42/99).
- STD-0001 macOS system info: uptime via kern.boottime, memory_free via HOST_VM_INFO64 (`runtime/rust/src/system.rs`). Flint: 3431 / 6928695296 (was -1/-1).
- RUN-0002 POSIX shell spawn → tokenize + fork/execvp, no `/bin/sh` (`runtime/runtime.c`). Quotes, literal `;`, exit 1/127 verified.
- TEST-0001 emit gate vacuous → stage3 goldens added + .gitignore negations. emit-gate 3 passed, 0 skipped.

### Round 2 — gate sweep (~70 gates run)
- Compiler segfault: DominatorTree over half-built function in `valueDominatesHere` (`src/main.cpp`) → node-removal dominance. bounds-safety 5/5.
- LSP builtin drift → regenerated table (774); Rust generator port completed (short names + BUILTIN_SIGS), byte-identical to Python. test_lsp 6/6, test_tools 5/5.
- Driver shell `>` regression → command_output + write_file (`driver/flintc.fl`). test_driver 6/6.
- Fuzz harness: Termux paths/GNU timeout → TMPDIR + portable timeout (`fuzz/run.sh`).
- Stale expectations fixed: test_target (clang-derived host), test_highlight (TERM=xterm), test_containers (E0330), test_generics ([str] works), test_signatures E0289 fixture (ref), test_dwarf (LLVM row count), test_python (otool deps), rust-ffi nm (`_add`), rust-oracle (token normalize), test_docs (INDEX rows, de-duplicated paragraph), test_no_hang (tiny_llm10m live-progress exemption).
- cargo test: 34 cast errors in test mods + missing PNG fixture + platform assert → 113/113.
- Rust fixtures png/brotli were gitignore-swallowed → generated + negations + `tests/fixtures/gen_rust_fixtures.py`.
- AOT macOS links: sqlite `-lsqlite3` SDK passthrough; python Mach-O `_flint_py_*` strip + CLT libpython rpath. rust-stdlib 21/21, python 4/4.
- C `json_parse` collided with Flint `std/json.fl` → renamed `flint_json_parse_dom` (11 sites). test_json_flint 37/37.

### Round 4 — SAFE-0001 NLL slice 1
- Last-use loan liveness in `BorrowChecker` + codegen `SymbolTable` (`src/main.cpp`): loans expire at holder's last textual use (alias/reborrow-propagated via `Codegen::lastUseOf`); inline loans expire at statement end. Dead shared/mut loans no longer block move/use/assign/reborrow. Live-loan conflicts still reject (incl. reborrow-through-dead-source). `tests/test_borrowck.sh` 44/44 (13 lexical rejects updated to keep loan live past conflict + 7 `nll_*` accepts). Security-audit, aegis 63/63, hir 58/58, release-gate, smoke 60/60, closure-escape/thread/races PASS. Build LLVM 23 (`LLVM_CONFIG=/opt/homebrew/opt/llvm@23/bin/llvm-config bash build.sh`). Not full CFG NLL/Polonius.

### Round 5 — SAFE-0001 NLL slice 2 (path-sensitive branches)
- Conditional borrows (problem case #3 shape): `if` arms in `BorrowChecker` + codegen `SymbolTable` (`src/main.cpp`) now snapshot/restore/merge loans per arm; a pre-branch loan whose holder is used neither in the arm nor after the join expires on that arm only; arm-created loans used after the join survive the join (was: died at block exit — unsound accept). Holder rebind (`r = &mut x` after `r = &x`) ends the old loan before the RHS check. Loans whose holder lives in an outer scope survive block exit (frame ownership transfers). Loops/`match` arms unchanged (textual-max). `tests/test_borrowck.sh` 51/51 (5 accepts: shared/mut conditional, create-in-arm, rebind; 2 rejects: live-after-join, arm-loan used after join). Security-audit PASS, aegis 63/63, hir 58/58, smoke 60/60, type-check 290/290, differential 32/32, closure-escape/thread/races/release-gate PASS. JIT+AOT parity spot-checked. Build RC0 (LLVM 23).

### Round 6 — SAFE-0001 NLL slice 3 (match arms, loop back-edge, self-reborrow)
- Match arms in `BorrowChecker` + codegen `emitMatch` (`src/main.cpp`) now snapshot/restore/merge loans per arm like `if` (slice 2): a pre-match loan dead on an arm expires there only; arm-created loans used after the join survive. Nested `match` in expression position now reaches `BorrowChecker` (`checkExpr` delegates to `checkStmt`; arm bodies go through `checkStmt` so `Block` arms are walked).
- Loops: pre-loop loans whose holder is used in the loop are pinned by (holder, frameId) across the back edge in both checkers — textual expiry no longer kills them after their last textual use in the body (was an unsound accept: `print(*r); x = 5` inside `while`). Fresh body-frame loans from a rebind still expire textually, so rebind-then-mutate in the same iteration still accepts. Frame-keying is what lets a self-reborrow (frame-preserving replacement) stay pinned while a plain rebind does not.
- Self-reborrow-assign `r = &mut *r` / `r = &*r` now accepts in both checkers (mirrors Rust): the old holder loan survives the RHS check/emission, then is replaced by an equal loan on the same referent instead of a loan recorded on `r` itself (which made every later `*r` use look mutably borrowed). Through a shared reference still rejects (`cannot mutably reborrow through shared reference`).
- Research basis: Rust RFC 2094 (NLL region inference on the MIR CFG, back-edge liveness) + rustc-dev-guide region-inference; shapes verified against local rustc 1.100.1 (self-reborrow accept, loop back-edge reject, match-arm accept/reject-after-join).
- `tests/test_borrowck.sh` 60/60 (9 new: self-reborrow mut/shared accept, through-shared reject, loop self-reborrow accept, match mutate-other-arm accept, match live-after-join reject, loop back-edge reject, loop rebind-then-assign accept, loop live-after-only reject). Security-audit PASS, aegis 63/63, hir 58/58, smoke 60/60, type-check 290/290, differential 32/32, release-gate PASS. Build RC0 (LLVM 23), no warnings. Not full CFG region inference / Polonius.

### Round 11 — SAFE-0001 NLL slice 4 (loop segment liveness)
- Loops in `BorrowChecker` + codegen `SymbolTable` (`src/main.cpp`): per-loop segment facts (`LoopSegmentInfo`, shared) — holders read in the condition or before their first top-level body rebind are live-in; a carried loan expires after its last segment read (or anywhere in the segment when never read there), so mutating the old referent before the rebind accepts; a loan created for a live-in holder is pinned across the back edge, so mutating its referent after a bottom-of-body rebind (or when only the condition reads the holder) rejects. Innermost loop governs segment expiry; conditional rebinds never enable it. Fixes the slice-3 false accept (loan created at body bottom, used at body top next iteration, was textually expired) and false reject (old referent mutated between last segment use and rebind). All 5 new shapes verified against rustc (E0506 on rejects). `tests/test_borrowck.sh` 65/65. Security-audit PASS, aegis 63/63, hir 58/58, smoke 60/60, type-check 290/290, differential 32/32, closure-escape 17/17, data-races 19/19, thread-spawn 4/4, release-gate PASS. Build RC0 (LLVM 23). Not full CFG region inference / Polonius (nested-loop pin frames, branch-internal segment reads stay textual-max).

### Round 12 — SAFE-0001 CFG region inference (liveness)
- `Codegen::livenessOf` (`src/main.cpp`): backward liveness over the structured AST — per-node live-in sets, loop fixpoint, break/continue/return edges modelled, alias/reborrow closure (live holder keeps its source holder live), lambda captures count as uses at definition. `BorrowChecker::expireLoansAt` + codegen `SymbolTable::expireAtNode` expire a loan exactly when its holder leaves the live-in set; textual last-use/segment rules remain only as fallback for unmapped nodes (lambda interiors, single-pass path). Fixes found en route: RHS analysis must carry the real continuation (nested match in an assign RHS lost post-join uses), reborrow chains need alias closure in live sets. `tests/test_borrowck.sh` 70/70 (5 new CFG shapes verified against rustc: both-arms rebind, break exit, return edge, conditional origin, continue back-edge reject). Security-audit PASS, aegis 63/63, hir 58/58, smoke 60/60, type-check 290/290, differential 32/32, closure-escape 17/17, data-races 19/19, thread-spawn 4/4, release-gate PASS; JIT+AOT parity spot-checked. Build RC0 (LLVM 23). Remaining Polonius gap: name-based may-liveness — conditional-origin joins keep a loan may-live where origin analysis would prove it dead; returned-reference modelling unchanged.

### Round 13 — SAFE-0001 Polonius remainder: explicit descope decision
- Decision (2026-12-29): SAFE-0001 closed at CFG-liveness scope (Rounds 4–6, 11, 12 landed). Polonius origin analysis descoped, not planned: name-based may-liveness is sound — conditional-origin joins can false-reject, never false-accept. Probed post-join shapes pin both sides (`cfg_cond_origin_*`: both-arms rebind, dead-holder, and arm-use accepts; live conditional origin mutated after the join still rejects). True origin analysis needs loan/origin identity per reference value on MIR places (SAFE-19) in a single checker; `BorrowChecker` + codegen `SymbolTable` are duplicated name-based AST walkers, and lambda-interior CFG liveness plus returned-reference modelling are separate remainders that origin liveness alone would not close — claiming full SAFE-0001 closure from an intraprocedural origin pass would overclaim. Reopen condition: SAFE-19 places land AND SAFE-28 (rustc-oracle corpus) produces a real-code false-reject case. Boundary remains documented in `docs/SAFETY-GUARANTEES.md` (matrix row + residual risks). `tests/test_borrowck.sh` 74/74.

### Round 7 — SAFE-0002 escaped-closure box freeing
- Heap boxes allocate via `flint_lambox_alloc` (registered in `runtime/runtime.c`); `flint_lambox_free` releases only registered pointers, so static/stack boxes free as no-ops. Codegen tracks sole ownership on fn bindings (`ownsHeapBox`/`mayOwnHeapBox` in `src/main.cpp`): granted to call-result bindings and alias transfers, cleared on any non-callee read or call-argument escape (leak-safe). Frees emitted at local/global overwrite, block/loop scope exit (SymbolTable hook), return + fall-off (other locals), break/continue, and discarded fn-returning call results. Block/match-expression locals suppress scope-exit freeing (tail box may flow out) and leak by design, as do globals at exit. `tests/test_closure_escape.sh` 17/17 (5 new loop/overwrite/discard/return/static shapes, IR + behavior). Gates: security-audit PASS, smoke 60/60, borrowck 60/60, hir 58/58, release-gate PASS; AOT `./flint run` loop case prints 1006. Build RC0 (LLVM 23).

### Round 8 — SAFE-0003 capability types slice 1 (leases !Send/!Sync)
- `ThreadSafetyChecker` (`src/main.cpp`) now carries capability markers: an AEGIS lease (alloc/move/borrow result, lease-returning helper via a returns-lease fixpoint, or an alias tracked through locals/assign/destructure) is !Send at `flint_thread_spawn`/`flint_thread_create` arguments and `flint_chan_send`, and a global holding a lease is !Sync for a worker target (transitively through helpers) — all `E0339` (catalog 180 codes; errors-cpp 170/170 sync, diagnostic-codes 16/16). Rebinding a lease local to a scalar clears the marker. Residual by design: a lease arriving as a plain `i64` parameter is indistinguishable from a scalar (same ambiguity `AegisChecker` documents); typed channels are slice 2, reductions slice 3, async stays sequenced after all three.
- `tests/test_data_races.sh` 19/19 (7 new rejects: spawn var/alias/direct/helper, create, chan send, global-lease worker; 3 accepts: local lease use, rebind-to-scalar, scalar chan). Gates: security-audit PASS, aegis 63/63, borrowck 60/60, smoke 60/60, hir 58/58, thread-spawn 4/4, closure-escape 17/17, release-gate PASS. Build RC0 (LLVM 23). `docs/SAFETY-GUARANTEES.md` matrix + residual, STATE §4.5, memory SAFE-4 updated.

### Round 14 — SAFE-0003 typed channels (slice 2)
- `TypeChecker` (`src/main.cpp`) records channel payload state on the binding at `flint_chan_new` creation (`VarInfo` chan fields, copied on alias, reset on rebind, recorded for globals too) and fixes it at the first send: every later `flint_chan_send` must match exactly, `flint_chan_recv` returns the recorded payload type. Runtime slots are i64, so payloads are exactly i64/bool — non-slot sends (f64/str/ptr) now reject early with `E0340` instead of codegen E0008, and i64/bool mixing on one channel (previously accepted, both LLVM-i64) rejects. Catalog 181 codes / 171 fixed-pattern (`test_errors_cpp.sh --fix` regenerated; diagnostic-codes 16/16). Lease !Send rejection unchanged (`E0339` in `ThreadSafetyChecker`, runs first). Boundaries: payload state is per binding (name-based) — the same heap channel via two bindings or a non-variable expression is not unified; f64/str payloads need a send/recv bitcast, not done.
- `tests/test_data_races.sh` 28/28 (9 new: bool<->i64 mismatch both orders, f64/str payload, alias mismatch, global-channel mismatch rejects; bool channel, alias, rebind accepts). Gates: type-check 290/290, type-audit 252/0, errors-cpp 171/171, diagnostic-codes 16/16, aegis 63/63, thread-spawn 4/4, security-audit PASS. Build RC0 (LLVM 23). `docs/SAFETY-GUARANTEES.md`, STATE §4.5, memory SAFE-4 updated. Slice 3 (reductions) unblocked.

### Round 15 — SAFE-0003 reductions (slice 3)
- New capture-free builtin `flint_parallel_reduce(n, &worker, op, threads) -> i64` (runtime fold in `runtime/runtime.c` beside `flint_parallel_for`; registered in `src/main.cpp` + short alias `parallel_reduce`; LSP table regenerated, 777). Worker is a named top-level `fn(i64) -> i64` checked like a thread target in `ThreadSafetyChecker` (mutable global E0311, lease global !Sync E0339); op must be an explicit integer literal 0=sum 1=min 2=max 3=product 4=and 5=or 6=xor; lambdas/fn values, wrong worker signature, non-literal/out-of-range op reject E0341 (catalog 182 codes). Partials combine in thread order (deterministic); sum/product fold wraps in unsigned arithmetic (no signed-overflow UB in runtime fold). Boundaries: worker must reach boundary as `&name` (fn-value/computed-op/FFI paths outside checker), self-hosted pipeline does not know the builtin.
- `tests/test_data_races.sh` 43/43 (15 new: sum/min/max/product/empty/short-name/immutable-global accepts; mutable-global, lease-global, lambda capture, fn value, bad op, non-literal op, wrong arity, wrong return rejects). JIT+AOT parity spot-checked. Build RC0 (LLVM 23). Slice 4 (atomics) next; async stays blocked until slices 3-4 land.

### Round 16 — SAFE-0003 completion: slice 4 atomics, slice 5 async, limitation lifts
- Research basis: Rust typed `AtomicI64` + explicit `Ordering` + fetch-returns-previous (Go seq_cst default); Rust executor spawn/poll + Go scheduler for async -- implemented in Flint's B6 form: capture-free builtins, no syntax sugar, no poll state machine.
- Slice 4 atomics: swap/fetch_or/and/xor/min/max + `*_ord` variants (0=relaxed 1=acquire 2=release 3=acq_rel 4=seq_cst) in `runtime/flint_util.c`; typed alias-tracked cells in `TypeChecker` (forged scalar handle, non-literal/out-of-range ordering = E0342); global cells Sync-exempt for workers in `ThreadSafetyChecker`; atomic handle is a legal chan payload (ptr<->i64 bitcast at `createCallChecked`).
- Slice 5 async: bounded lazy 4-worker pthread pool in `runtime/runtime.c` (`flint_async_spawn`/`flint_await`/`flint_async_done` + short aliases); worker capability-checked like thread spawn (E0311/E0339), non-named worker E0343. Dropping a handle is not cancellation; tasks never freed (repeatable await) -- documented residual.
- Limitation lifts: slice 1 lease-through-i64-parameter now tracked by call-site fixpoint (`computeLeaseParams`, may-analysis); slice 2 non-variable channels unified by origin-keyed payloads (field/index/call) + returns-chan helper summary in `TypeChecker`. Catalog 184 codes / 172 fixed. Stage2 canonical names added for all new builtins (incl. slice 3 parallel_reduce).
- `tests/test_data_races.sh` 59/59 (16 new: atomic forged/ord/swap/stress/mut-global/chan accepts+rejects, lease-param passthrough reject + scalar accept, chan field/helper mismatch rejects, async sum/short-name accepts + lambda/lease/mutable-global rejects). JIT+AOT parity spot-checked.
- Residual by design (loud, not silent): f64/str chan payloads reject E0340 (bitcast not done); same heap channel via two different access paths ununified; FFI-forged handles; async cancellation/queue bounds absent. SAFE-0003 closed at slices 1-5 with these boundaries in `docs/SAFETY-GUARANTEES.md`.

### Round 9 — v1 --full single battery + LLVM tool resolution
- `bash tests/v1_gate_check.sh ./flintc --full` run end-to-end first time: 42 pass / 4 fail (emit-gate, driver, stage3-ladder, sanitizers). Root cause class: scripts invoked bare `llvm-as`/`opt`/`clang`; this host has no LLVM on PATH (Apple clang 21; LLVM 23 only under `/opt/homebrew/opt/llvm@23`). Apple clang 21 also cannot parse LLVM 23 IR attribute groups (`nocreateundeforpoison`), so sanitizer builds failed. Fix: matching-LLVM probe in `test_emit.sh`, `test_driver.sh`, `test_emit_stage3.sh`, `test_sanitizers.sh`, `test_differential.sh`, `test_fuzz_corpus.sh` — honors `$LLVM_CONFIG` bindir, else Homebrew prefix scan (`llvm@23`..`llvm@19`, `llvm`), else versioned PATH names (mirrors build.sh).
- Differential + fuzz-corpus were passing vacuously (both sides failed identically on missing llvm-as, compared equal). Now genuinely exercised: differential 32/32, fuzz-corpus 20/20.
- Sanitizer output expectations fixed: `print("pi = ")` emits a trailing newline, so label+value adjacency grep could never match (output bytes identical sanitized vs not); expectations now key on exact values.
- Final: **v1 --full 46/46 pass, exit 0** (no pipe masking). Gates individually re-verified: emit 3/3, stage3-ladder 21/21 (21 golden-skips), sanitizers 10/10, driver 6/6+1 skip.

### Round 10 — TEST-0002 CI wiring + linker/LSP usability fixes
- CI: all 56 previously unwired suites added to `.github/workflows/flint.yml` build-test (84/84 test scripts wired; metal/flintui/reactive macOS-guarded; timeout 40->75m). Local sweep before wiring: 54/56 rc0 as invoked; the 2 failures were invocation artifacts (`test_flint_cli.sh` takes the `flint` driver as $1, `test_tools.sh` takes the flint-tool path) and pass 78/78 + 5/5 with correct args.
- Linker: `spawnLinker` (`src/main.cpp`) auto-links `flintui_bridge.o` + AppKit/WebKit/QuartzCore/ImageIO when the app object references `fui_*` (same objectNeedsSymbols probe as Metal). All 19 flintui/prism AOT examples now link with plain `./flintc file.fl -o out` (was 0/19, "Undefined symbols _fui_*"). JIT FlintUI still unsupported (ObjC/AppKit symbols unpublished in ORC session; `./flint-ui` AOT path works).
- Build: `build.sh` probes Homebrew `llvm@23..19` opt prefixes (bare macOS `bash build.sh` failed: llvm-config not on PATH); also builds `flint-lsp` and syncs `editors/vscode/bin/flint-lsp`.
- LSP: regenerated `lsp/src/builtins.rs` (776; lambox_alloc/lambox_free were missing) — `tests/test_lsp.sh` 6/6 (was 5/6). Editor/installed LSP binaries refreshed to the new build (md5-verified identical).
- `install.sh`: RUNTIME_OBJECTS synced with spawnLinker stdLibs (13 objects were never installed: data/formats/graph/infer/json/metal/models/parquet/sched/bpe/flintui_bridge/kx_metal); prefix reinstalled.
- `tests/test_metal.sh`: dropped host-specific "Apple M5" expectation (numeric sequence only) so the gate can pass on CI macOS runners.

### Round 3 — disposition + fuzz corpus
- SAFE-0006 dispositioned with evidence: lease gen check deterministic past eviction; raw-pointer eviction boundary pinned. New cases in `tests/aegis_runtime_test.c` PASS; `docs/SAFETY-GUARANTEES.md` updated.
- Fuzz link lines missed `flint_std.o`+aegis → both sides failed link counted clean. Fixed in `fuzz/run.sh` + `tests/test_fuzz_corpus.sh`.
- Corpus seeded: `fuzz/corpus/seed-1..20.fl` → replay 20/20 PASS; fuzz/run 20 seeds clean; differential 32/32.

### Verified green (evidence commands, macOS arm64)
`test_security_audit.sh` PASS · `test_aegis.sh` 63/63 · `test_borrowck.sh` 37/37 · `test_release_gate.sh` PASS ·
`tests/run.sh` 60/60 · differential 32/32 · fixpoint/parse-gate/lexdiff 211 · type-check 270 ·
type-audit 235/0 · hir 44 · cargo test 113 · rust-stdlib 21 · rust-ffi 8 · rust-oracle 2 ·
metal x5 · batch9/10/12 · data/dataframe/flintui/reactive/transformer · prism · tutorial 8 ·
agent-bench --reference 13/13 · cqma 12/12 · parser-fuzz 360/360 · json-flint 37 · toml/yaml-flint 10/10

## Still remaining (open, by design or blocked)

### Safety / language foundations (STATE.md order)
- SAFE-0001 — closed at CFG-liveness scope (Finished Rounds 4–6, 11–13). Polonius origin analysis descoped 2026-12-29 (Round 13); reopen condition recorded there. Not a remaining item.
- COMP-0001 HIR expression emission + MIR dominance + SSA typing — landed (`tests/test_hir.sh` 53/53, `--verify-mir` tree sweep: 260 pass, 3 deliberate undefined-name demos fail name resolution, 27 rejected demos). NLL/CFG liveness closed under SAFE-0001 (Round 13 descope of the Polonius remainder). Follow-up FIXED: float index `a[1.5]` (read/assign/slice/unchecked/dynamic) now clean E0009 at checker + codegen guards (was LLVM ICmp SIGABRT); `tests/test_hir.sh` 58/58.
- SAFE-0003 capability types: slices 1-5 landed (leases+params E0339; typed channels+origins E0340; reductions E0341; atomics E0342; async executor E0343, Round 16). Closed with documented residuals (f64/str payloads, two-path aliasing, FFI-forged handles, async cancellation). SAFE-0004 drop/partial moves.
- SAFE-0005 external audit / machine-checked proof — not commissioned. Not memory-safe by proof.

### Compiler / backends
- COMP-0003 pipeline length-fact/BCE facts missing (perf only).
- COMP-0004 QBE partial (no &&, slices, lambdas, casts, tensors), arm64-hardcoded, no qbe binary here.
- COMP-0005 async/await absent — sequenced after capabilities.
- COMP-0006 associated types, `dyn`, operator overloading, nullable, const generics.
- COMP-0007 source-level `unsafe{}` blocks (only whole-build `--unsafe` exists).
- COMP-0008 `--fast`/`--release` documented no-ops — keep-or-remove decision.
- COMP-0009 cross-target link/run + WASM execution (no sysroot/runner; runtime POSIX port).

### Runtime / stdlib / ecosystem
- RUN-0003 Windows regex stubs; RUN-0004 MSVC thread shim — no Windows toolchain on this host.
- STD-0002 package signing/advisories/provenance/publish (lockfile revs only today).
- STD-0003 dual C/Flint parsers (json/toml/yaml/dataframe) — parity gates green; pick canonical owner (decision).
- TOOL-0001 compiler-backed LSP queries (diagnostics done; scanner features remain).

### Verification gaps
- `tests/v1_gate_check.sh --full` as single battery: DONE Round 9, 46/46 (after LLVM tool-resolution fixes; re-run when toolchain changes).
- Selfhost Phase B / emit.1 not built (driver self-hosted case SKIPs).
- Bench/perf gates advisory; safe reduction still 1.42x C; no per-machine baselines here.
- CI wiring done Round 10 (all 84 scripts wired; see Finished).
- macOS Tier-1 full recorded run absent; Android/Termux claims ledger-only from this host.

### Docs / subprojects
- DOC-0001 README `src/main.cpp` count stale (23,199 vs 24,249). DOC-0003 AGENTS base/path stale.
- DOC-0004 VERSION 0.0.23 vs tag v1.0.0. DOC-0005 ROADMAP historical Planned rows vs tree.
- SUB-0001 Keryx namespace API target-only; ONNX subset; real-checkpoint parity pending.
- SUB-0002 Cill 1.0: API freeze, Windows WebView2 embedding, single-CRT MSVC build.

## Blocked on decision/host (not code bugs)
External audit (SAFE-0005), canonical parser owner (STD-0003), no-op flag fate (COMP-0008),
Windows/WASM/QBE hardware+toolchains, signed release tags (no GPG key noted in STATE.md).

## Next order
1. SAFE-0003 closed (slices 1-5, Rounds 8/14/15/16; SAFE-0001 closed Round 13) → 2. SAFE-0002 safety chain →
3. CI wiring (TEST-0002) + v1 --full single run → 4. STD-0002 signing → 5. Subproject 1.0 items.
