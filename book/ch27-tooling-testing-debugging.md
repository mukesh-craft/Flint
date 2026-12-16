# Chapter 27 — Tooling, testing, and debugging

> **Review first (from memory):**
> 1. `flint run` vs bare `flintc` — when is each used?
> 2. `--offline` is a flag or a subcommand?
> 3. An escaped closure's environment: freed or not?

**Must know**

- Run modes: driver (`flint run`/`build`), JIT (bare `flintc`), AOT (`-o`), emit-only (`.ll`/`.o` by extension).
- `flint-fmt` formats; `flint-doc` extracts documentation; `flint-lsp` serves the editor.
- Diagnostics come from fixed catalogs (167 fixed-pattern over 175 stable codes in the C++ compiler); warnings (`W0001`/`W0002`) never fail a build.
- `fn test_*` functions run under `flintc --test`. There is no debug adapter (DAP) yet — debugging is diagnostics, prints, and small reproductions.

## 27.1 Run modes, stated exactly

| Command | Behaviour |
|---|---|
| `./flint run app.fl` | Build through the content cache into `.flint/bin/app`, then execute it |
| `./flint build app.fl` | Build only; the artifact remains runnable |
| `./flintc app.fl` | JIT: compile in memory and run; nothing is kept |
| `./flintc app.fl -o prog` | AOT: compile, link, run, and keep `prog` |
| `./flintc app.fl -o prog --no-run` | AOT build only |
| `./flintc app.fl out.ll` / `out.o` | Emit LLVM IR text / object file; never run |
| `./flintc app.fl --target <triple> -o out.ll` | Cross-target emit only — linking/running cross-target is not supported |

`./flintc --help` is authoritative for flags. Two details beginners miss:
arguments after `--` go to your program (`./flint run app.fl -- a b`), and
`-o` refuses to overwrite the source file itself.

## 27.2 Formatting, documentation, and the editor

```bash
python3 flint-fmt app.fl            # formatted output to stdout
python3 flint-fmt app.fl --check    # exit nonzero if unformatted (CI gate)
python3 flint-doc app.fl            # documentation comments to stdout
```

Always invoke the Python tools through `python3` (direct execution fails
on some platforms due to shebang handling). In VS Code, the bundled
extension (`editors/vscode/`) provides TextMate highlighting and starts
`flint-lsp`, which supplies diagnostics (by running the real compiler, in
compile-only mode), context-aware completion, hover, go-to-definition and
references **within the current file**, signature help, formatting, rename
for top-level declarations, parameter inlay hints, folding, workspace
symbol search, and a Run command. Its limits are stated in
`editors/vscode/README.md` — read them before assuming a feature exists.

## 27.3 Reading diagnostics

A diagnostic carries a stable code, a message, a span
(`file:line:column`), and often a `help:` line. The catalogues are the
reference: `docs/errors-cpp.md` (C++ compiler: 167 fixed-pattern
diagnostics over 175 stable codes; eight codes, `E0137`–`E0144`, build
their message at runtime) and `docs/errors.md` for the self-hosted emitter.
Warnings `W0001` (unused variable) and `W0002` (assigned, never read) share
the catalogue but never fail a build; silence them with `--no-warn-unused`
or by prefixing the name with `_`. The compiler's design rule is one error
per input — a rejected program produces one diagnostic, not a cascade.

## 27.4 A debugging procedure

1. **Read the first diagnostic only.** Note its code and span. Fix that; rerun. Later messages are usually consequences.
2. **Shrink the program.** Delete halves until the failure remains in the smallest possible text (a "minimal reproduction"). Most bugs become obvious at this size.
3. **Print values at the boundary** where behaviour first diverges from expectation — not everywhere. Remove the prints afterwards.
4. **Check the usual suspects:** mutability (Chapter 2), move-after-use (17), off-by-one indexes (7), integer division (3), missing `has` before `get` (9).
5. **Verify with a test.** Turn the reproduction into a `fn test_*` case (Chapter 11 style) so it stays fixed.

Useful flags: `--type-audit` (type-checker contract report; this tree
reports zero violations), `--check-bce` (shows which safety checks survive
optimisation), `--print-size` (attributes a freshly linked artifact's
bytes), `--parallel N` (parallel import scanning).

## 27.5 Measuring compile time honestly

Numbers without method are advertising. The repo's own rules, which this
book follows: same-session medians, device and date recorded, controls
(C/C++/Rust/Python mirrors) built with the same flags, and ratios rather
than absolute milliseconds when comparing across machines. Commands:

```bash
bash tools/bench_compare.sh sum_array primes pi strrev
bash bench/compile_time/bench.sh ./flintc 3 --out bench_result.csv
```

Treat any single-session absolute number — including those quoted in
earlier chapters — as indicative only.

**Common traps**

- Debugging ten errors at once. Fix the first; rerun.
- Assuming a debugger exists. There is no DAP adapter; the procedure above is the workflow.
- Quoting benchmark numbers from another device as your own.

**Practice**

1. Run `./flintc --help` and find: the flag that skips execution after linking; the flag that runs `test_` functions; the flag that changes optimisation level.
2. Format §27.2's examples with `flint-fmt --check` in the repo. What does it report on a deliberately mis-indented copy?
3. Introduce three errors into a scratch program, fix them one at a time in diagnostic order.
4. Run `bash tools/bench_compare.sh pi` and record device, date, and all five columns in your error log (Appendix E).

**30-second recall**

1. `.ll` vs `.o` vs executable — how chosen?
2. `W0001` vs `E0121`: consequence difference?
3. First debugging step, always?