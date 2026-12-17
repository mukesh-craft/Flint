# Chapter 27 — Tooling, Testing, and Debugging

You have a language. Now meet the tools that come with it: how to run
programs in each mode, how to format code, how the editor help works,
how to read errors, and a calm procedure for hunting bugs.

**In this chapter you will learn**

- The run modes, and exactly what each command does
- The formatter, the documentation extractor, and the language server
- How to read a diagnostic, and a five-step debugging procedure
- How to measure speed honestly (same session, medians, full details)

## 27.1 Run modes, stated exactly

| Command | What it does |
|---|---|
| `./flint run app.fl` | Build through the cache into `.flint/bin/app`, then run it |
| `./flint build app.fl` | Build only; the file stays runnable |
| `./flintc app.fl` | JIT: build in memory and run; nothing kept |
| `./flintc app.fl -o prog` | Build a native program, run it, keep it |
| `./flintc app.fl -o prog --no-run` | Build only |
| `./flintc app.fl out.ll` / `out.o` | Emit LLVM IR text / an object file; never run |
| `./flintc app.fl --target <triple> -o out.ll` | Cross-target emit only — cross-target linking/running is not supported |

`./flintc --help` lists every flag and is never wrong. Two beginner
details: words after `--` go to your program (`./flint run app.fl -- a b`),
and `-o` refuses to overwrite the source file itself.

## 27.2 Formatting, documentation, and the editor

```bash
python3 flint-fmt app.fl            # formatted output to stdout
python3 flint-fmt app.fl --check    # exit nonzero if unformatted (CI gate)
python3 flint-doc app.fl            # documentation comments to stdout
```

Call the Python tools through `python3` (running them directly fails on
some systems). The VS Code extension (`editors/vscode/`) adds colour
highlighting and starts the language server, which gives: diagnostics
from the real compiler (compile-only — your program is never executed by
the editor), context-aware completion, hover, go-to-definition and
references within the current file, signature help, formatting,
top-level rename, parameter-name hints, folding, workspace symbol
search, quick fixes, and a Run button. Read its README before assuming
a feature exists (limits are listed there honestly).

## 27.3 Reading diagnostics

Every compiler message has a stable code, a message, and a place
(`file:line:column`), often with a `help:` line. The full catalogues
ship with the source (`docs/errors-cpp.md`: 167 fixed-pattern
diagnostics over 175 stable codes, eight of them building their message
at runtime). Two warnings deserve memory: `W0001` (a box made but never
read) and `W0002` (written but never read). Warnings never fail a build;
prefix the name with `_` or pass `--no-warn-unused` to silence them.
Errors stop the build. Fix the *first* message only, then run again —
later messages are usually knock-on effects.

## 27.4 A debugging procedure

1. **Read the first diagnostic.** Note its code and place. Fix that one thing; run again.
2. **Shrink the program.** Delete half the lines, keeping the failure. Repeat until the failing text is tiny. Most bugs announce themselves at this size.
3. **Print values at the boundary** where behaviour first differs from
   your expectation — a few prints, not everywhere. Remove them after.
4. **Check the usual suspects:** forgot `mut` (Chapter 3), used a spent
   name (Chapter 18), off-by-one index (Chapter 8), whole-number
   division (Chapter 4), `get` without `has` (Chapter 9).
5. **Lock it down with a test.** Turn the small reproduction into a
   `test_` function (Chapter 12) so it stays fixed.

Flags that help: `--type-audit` (type-contract report), `--check-bce`
(which safety checks survive optimisation), `--print-size` (where a
finished program's bytes went), `--parallel N` (faster import scanning).

## 27.5 Measuring speed honestly

Numbers without method are advertising. This project's rules, which the
whole book follows: compare **same-session medians** (never one lucky
run), record device and date, build comparison programs (C, C++, Rust,
Python mirrors) with the same settings, and prefer *ratios* over raw
milliseconds across machines:

```bash
bash tools/bench_compare.sh sum_array primes pi strrev
bash bench/compile_time/bench.sh ./flintc 3 --out bench_result.csv
```

Treat every absolute number in this book — including Chapter 25's tensor
timings — as "measured then, on that device", not as a promise.

**Watch out**

- Debugging ten errors at once. First one only, then rerun.
- Assuming a graphical debugger exists. It does not yet; the procedure
  above is the workflow (the compiler can emit DWARF with `--debug` for
  `lldb`/`gdb` users).
- Quoting someone else's benchmark numbers as your own machine's truth.

**Exercises**

1. Run `./flintc --help`. Find: skipping execution after linking; running
   `test_` functions; choosing optimisation level. Write each flag down.
2. Mis-indent a copy of a program; run `flint-fmt --check` on it. What
   exit code and message do you get?
3. Put three different errors into a scratch program. Fix them one at a
   time, in the order the compiler reports them.
4. Run `bash tools/bench_compare.sh pi`. Record device, date, and all
   five columns in a notebook.