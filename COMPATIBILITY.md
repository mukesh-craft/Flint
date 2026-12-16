# Flint Divergence Log (P0 — correctness before speed)

Two compilers accept Flint source: the C++ reference (`src/main.cpp`,
`flintc`) and the self-hosted pipeline (`stage1-3/*.fl` via
`tests/test_selfhost.sh`). They MUST agree on valid programs. This file
logs every observed divergence: repro, both behaviors, owner, policy.

Rules (Lux/Traverse precedent adapted):
- Every entry needs: minimal repro, C++ behavior, self-hosted behavior,
  verdict (who is right), and disposition (fix-ref vs pin-limitation).
- `tests/test_differential.sh` encodes these entries and fails on any
  UNLISTED divergence. No silent miscompiles, ever.
- Perf work (P1) is gated on this log: no listed P0 open.

## D1 — C++ miscompiles `for` over array (segfault). FIXED 2026-10-15 (hoisted data+len desugar + bounds-checked index; both print 6).

```flint
fn main() -> i64 {
    a = [1, 2, 3]
    mut s: i64 = 0
    for v in a {
        s = s + v
    }
    print(s)
    0
}
```

- C++ (`flintc file.fl --emit-llvm`): emits IR, linked binary segfaults
  (exit 139). Root cause unknown (likely bounds/data-ptr codegen).
- Self-hosted: prints `6`, exit 0. Correct.
- Verdict: self-hosted is right. Disposition: FIX-REF (C++ must not
  miscompile) or at minimum emit a loud error instead of a bad binary.
  Differential status: `cpp_may_differ` (see manifest).

## D2 — C++ rejects bare `len()` calls. FIXED 2026-10-15 (bare len() dispatches array→extractvalue, str→flint_str_length, map→flint_map_len; both print 3).

```flint
fn main() -> i64 {
    a = [1, 2, 3]
    print(len(a))
    0
}
```

- C++: `codegen: undefined function 'len'` (emission failed).
- Self-hosted: prints `3`, exit 0. `len()` over array/str/map is specified
  G3/G6 behavior with ladder coverage (`g3_arrays`, `g3_stridx`, `g6_maps`).
- Verdict: self-hosted is right. Disposition: FIX-REF (add builtin) or
  document `len()` as self-hosted-only. Differential: `cpp_may_differ`.

## D3 — C++ method calls mangle to garbage (`fa_len`). FIXED 2026-10-15 (clean unknown-method rejection converges with self-host G7 error; both reject).

```flint
fn main() -> i64 {
    a = [1, 2, 3]
    print(a.len())
    0
}
```

- C++: `codegen: undefined function 'fa_len'` (name-mangling bug).
- Self-hosted: loud `emit error: method needs G7+` (only map
  has/get/set supported). Both reject; messages differ.
- Verdict: convergent rejection (acceptable), but C++ message is corrupt.
  Disposition: PIN-LIMITATION (methods beyond map has/get/set are G7) +
  FIX-REF message. Differential: `both_may_reject`.

## D4 — C++ crashes on string indexing (`s[1]`). FIXED 2026-10-15 (str index via i8 GEP+zext with bounds check; both print 101).

```flint
fn main() -> i64 {
    s = "hello"
    print(s[1])
    0
}
```

- C++: LLVM assertion `checkGEPType` — compiler crash (no binary).
- Self-hosted: prints `101` (byte value), exit 0, bounds-checked.
- Verdict: self-hosted is right. Disposition: FIX-REF. Differential:
  `cpp_may_differ`.

## D5 — Self-host feature-gap ledger: SAFE-8 target CLOSED (2026-11-16).

The two compilers do not disagree on the programs both can compile: the
differential gate is green (**25/25, 0 known-divergence**). The manifest now
includes the two SAFE-8 targets: `t_agg_eq.fl` (recursive struct equality
and enum equality by tag + matching-variant payload) and
`t_named_fn_value.fl` (a named function as a value, across a parameter and a
return boundary). Both print exactly what the C++ compiler prints.

The **inference** part of the old gap is closed for a single file (2E.5):
the C++ compiler's query mode (`flintc --emit-signatures`) prints its
resolved signatures, and the pipeline consumes them as an overlay instead
of re-deriving types. See `docs/PIPELINE-GENERICS.md` §5.1 and
`tests/test_signatures.sh`.

| Feature | C++ compiler | Self-hosted (stage2/stage3) |
|---|---|---|
| `trait` declarations and name+arity method dispatch (M3, `1219665`) | supported | **supported** (2E.3/2E.4) — the trait declares signatures only, and the call site resolves by name + arity; one limitation: the pipeline's function table holds one entry per name, so two implementations of one method name cannot coexist |
| Lambda-as-a-value with the env-box protocol (M4, `a6b89e6`) | supported | **supported** (FF-5, 2026-12-16) — stage3 heap env boxes `{fn, env}` + named-fn env-first thunks; bound/copied/captured/direct-arg/returning/global lambdas all emit on the pipeline (probe matrix 25/25 vs oracle); fixture `t_lambda` green. Scan-time return inference (call-free tails) covers unannotated helpers; variadic fn-as-value rejects E0330 on the pipeline |
| Generic functions with by-parameter inference (M0-M2) | supported | **supported** (2E.2) — the emitter monomorphizes, with the C++ compiler's own mangled instance names (`idc.i64`, `@"idc.s:Inner"`); the differential gate covers a generic program |
| Explicit type arguments `f::<T>(...)` (M2b, `3d3d914`) | supported | **supported** (2E.6) — stage2 emits `(call-t NAME (targs T*) ARGS...)` and stage3 resolves the list with the annotation mapping (no inference); the fixture is `tests/differential/t_explicit_targs.fl`, the failure modes are E0295–E0298 (`tests/test_explicit_targs.sh`). The pipeline is not more permissive than the C++ compiler: a type parameter as an explicit concrete type is refused |
| Enum equality by per-variant payload compare (P0-NEW-2, `d1c58cf`) | supported | **supported** (SAFE-8, 2026-11-16) — stage2 parses `fn(T,...) -> R` into `F@N@T...;R`; stage3 lowers struct equality recursively and enum equality by tag + only the matching variant's payload. Fixture: `tests/differential/t_agg_eq.fl` |
| A named function used as a value (`let h = inc`, `fd8cf09`) | supported | **supported** (SAFE-8, 2026-11-16) — named functions get a signature table entry and the indirect-call path; fixtures cover a local binding, a parameter, a direct argument, a typed binding, and a return boundary (`tests/differential/t_named_fn_value.fl`, `t_fn_return_type`, `t_named_fn_escape`) |
| Short-circuit `&&`/`\|\|` (2026-12-12) | supported | **supported** — stage3 `e_logic_sc` mirrors the C++ lowering (per-operand truthiness, RHS only when undecided); both operands eager was the old divergence (guard panics in the pipeline). Fixture: `tests/differential/t_shortcircuit.fl` |
| `-> void` annotation (2026-12-12) | supported | **supported** — stage2 passes the `void` atom through; stage3 stores EFNRET 0 and emits `ret void` (incl. the trailing-void-expression fallthrough). Value returns from void fns are rejected on both sides (C++ E0291, emitter E0242). Fixtures: `t_voidret.fl`, `t_voidbad.fl` |
| `flint_vecf_*`/`flint_vecp_*` handles (M7, 2026-12-12) | supported | **supported** — stage2 typecodes 10/11 (call inference + idx-set gate + index typing); stage3 typecode→ptr, idx-set/index/for-in emit runtime get/set/len calls. Parse/fixpoint covers `tests/t_containers.fl` vec sections. FF-6 tail (2026-12-16): multi-digit sig typecodes (10/11) across `e_rt_sig`/`e_rt_declare`/`e_rt_call`/`e_infer_init` + vecf/vecp annotation codes — implicit and annotated vecf/vecp now emit on the pipeline; fixture `t_vecf` |
| `[T]` annotated arrays, element-typed storage (M7) | supported (`[f64]`/`[str]`/`[bool]`/`[ptr]` literals, typed index/assign/for-in) | **supported** (FF-2, 2026-12-13) — stage3 typecodes 12/13/14 with element-typed loads/stores, typed literal emission at annotated decls, for-in element typing; fixture `t_typed_arrays` green |
| Short builtin names (`str_length` for `flint_str_length`, FF-0) | supported (alias canonicalization in parser/checker/codegen, user fns win) | **supported** — stage2 `p_alias` canonicalizes (guarded by `PFNNAMES` for already-defined user fns), printer emits short spellings (`pp_unalias`); a forward-referenced user fn spelled like a short builtin is shadowed on the pipeline only |
| Range classify/parse builtins (`flint_str_classify_range` etc.) | supported (inline-IR lowering in `src/main.cpp`) | **supported** (FF-1, 2026-12-13) — stage3 `e_rg_*` lowering in `stage3/emitter.fl` mirrors the C++ cores (trim, word checks, overflow-tracked scan, strtod copy loop); fixtures `t_csv_range` and `t_df_csv` (full DataFrame CSV+filter+groupby+sort+join on the pipeline) are green in the differential gate |
| Byte predicates (`byte_is_digit/alpha/alnum/space/upper/lower/hex`) + unchecked index `s[i]!` | supported (inline icmp-range lowering on both LLVM paths; `!` suppresses the bounds check) | **supported** (FF-7, 2026-12-15) — stage2 `(index-u ...)` + printer, stage3 `e_byte_pred` + `_e_idx_u` suppression + infer, QBE emitter lowers predicates inline too (SSA-verified; no qbe binary on this device — and QBE index never bounds-checks, a pre-existing experimental-backend limitation). Non-integer argument / unknown predicate suffix rejected (E0061) on both sides. Fixtures: `t_bytepred`, `t_bytepred_bad` |
| Compound index-assign `a[i] <op>= v` (all ten ops) | supported: `set(a, i, a[i] <op> v)` | **supported** (FF-6, 2026-12-16) — C++ AST reparse desugar + emit-mode single-eval, stage2 `(idx-compound …)` + printer, stage3 `e_idx_compound` (mirrors `e_index` load + `e_idx_set` store; vecf/bytes/array/str-elem paths). Previously C++ silently discarded the compound (no-op store) and stage2 rejected; both fixed. Fixture: `t_idxcompound` |
| Field assignment `b.x = v` / `b.x <op>= v` | rejected E0329 (structs are values; no field-store lowering) | **rejected both sides** (FF-6, 2026-12-16) — previously a silent no-op store in C++ (all paths) and a stage2 parse error; now stage2 `(field-set …)` parses and stage3 rejects E0329 at emit, C++ rejects E0329 at parse. Fixture: `t_fieldbad` (both reject) |
| Block scoping + redeclaration (`mut x` of a visible name) | E0135 on redeclare of any visible name (for-var and match binds exempt); sibling-block redecls allowed | **supported** (FF-6, 2026-12-16) — stage2 scope stack with undo-logged PDECL/PTYPE + E0135 mirror; stage3 emit-time version counters with per-block frame restore (outer bindings restored at block exit; block-locals undefined after, E0264). Fixtures: `t_scope`, `t_scopebad` (both reject) |
| Standalone `std/json.fl` (`json_parse`) | C serial parser (`flint_json_decode`) is the oracle | **supported** (FF-6, 2026-12-16) — pure-Flint parser with `json:` line:col panics, depth cap 512; gate `tests/test_json_flint.sh` 37 checks (semantic parity with C oracle). Two documented RFC divergences: Flint decodes `\u` escapes (C rejects all) and rejects raw control chars in strings (C accepts). Fixture: `t_json` |

- The SAFE-8 target is closed. The former lambda-as-value parsing gap
  was closed by FF-5 (2026-12-16): every row of this table is now
  supported on both compilers, with the differential gate at 31/31.
- Disposition: the D5 policy remains in force — every feature added to the
  C++ compiler either lands in the self-host pipeline too or is listed in
  this table. The table is the checklist.

## Policy for new divergences

1. Minimize repro, add row above + corpus file under `tests/differential/`.
2. Mark manifest allowance (`same` default; nothing else without a row).
3. Never "fix" by making self-hosted match a C++ miscompile.
