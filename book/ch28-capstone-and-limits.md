# Chapter 28 — Capstone project, and honest limits

> **Review first (from memory):**
> 1. `--emit-llvm` — flag or mistake? What selects emit form?
> 2. `W0001` consequence for the build?
> 3. First debugging step?

## 28.1 Capstone: a word-count tool

**Problem (English first).** Given a file path and a word, print (a) how
many times the word occurs in the file, case-insensitively, and (b) the
file's size in bytes. If arguments are missing, print a usage line and
exit 1. If the file cannot be read, print an error and exit 2.
Inputs: two arguments. Process: read file → lower-case both texts →
count occurrences → print. Output: two numbers.

Create `book/sample.txt` yourself with three lines of prose containing
your chosen word a known number of times — you need a hand-checked
expected count before running anything (Chapter 1's method).

```flint
// argv: book/sample.txt flint
fn main() -> i64 {
    if arg_count() < 3 {
        print("usage: wordcount <file> <word>")
        return 1
    }
    path = get_arg(1)
    needle = get_arg(2)
    content = read_file(path)
    if err_occurred() != 0 {
        print("cannot read file")
        return 2
    }
    lower = content.lower()
    n = needle.lower()
    print(lower.count(n))
    print(len(content))
    str_free(n)
    str_free(lower)
    str_free(content)
    0
}
```

Run from the repository root so the sample path resolves:

```bash
./flintc <capstone-file>.fl -o /tmp/wordcount --no-run
/tmp/wordcount book/sample.txt flint
./flint run <capstone-file>.fl -- book/sample.txt flint
```

Extend it (each is a small, well-defined step): count lines
(`content.count("\n")` — mind the final newline), count a *second* word
from `get_arg(3)`, or make matching whole-word only (scan bytes with
`get(i)` and check neighbours — Chapter 19's patience applies).

## 28.2 What Flint deliberately does not do

A book that only praises its language teaches nothing. The following are
current, stated limits of Flint 0.0.23 — each is also recorded in
`docs/DESIGN-PHILOSOPHY.md`, `COMPATIBILITY.md`, and the top-level README:

- **No tracing garbage collector, no exceptions, no async runtime, no
  macros or compile-time reflection.** Errors are values (`Option`,
  error flags); concurrency is threads + channels.
- **No proven memory safety.** The checkers cover the model the compiler
  implements; escaped closure environments are allocated but not freed
  yet; C FFI and `--unsafe` sit outside the checked model.
- **Self-host pipeline is not at parity with the C++ compiler.** One
  function-table entry per method name (two trait impls of one name cannot
  coexist there); lambda-as-value parsing is partial in the pipeline.
- **Cross-target output is emit-only** (`.ll`/`.o`); linking/running a
  cross-target executable through `flintc` is not supported.
- **Generic `[T]` containers are deferred** by decision (typed literals
  such as `[f64]` exist; the general container design is not yet chosen).
- **Editor support has edges:** LSP definition/references are single-file;
  there are no semantic tokens, type inlay hints, call hierarchies, or a
  debug adapter. Windows/macOS are Tier 2/3 (see `REQUIREMENTS.md`).
- **Experimental versioning:** 0.0.x — language and CLI may still change
  between releases. Single-maintainer project; check `STATE.md` for the
  live queue before relying on a roadmap item.

## 28.3 Where to go next

Work through `tutorial/` (eight lessons), read `examples/` in the order
their names suggest (start with `hello.fl`, `arrays.fl`, `structs.fl`),
and keep the top-level `README.md` beside this book as the reference
behind every chapter. When a claim in this book and the compiler disagree,
the compiler is right — report it as a book bug (Appendix E error log
doubles as a bug list).

**Practice**

1. Build the capstone. Verify your hand count of the sample, then run.
2. Feed it a missing file and a missing argument. Confirm exit codes 2 and 1.
3. Pick one limit from §28.2 and find where this book first touched it. Write one paragraph: what you would design differently, and what it would cost.
4. Re-run the full self-test: every chapter's 30-second recall, from memory, in order. Log the gaps (Appendix E) — those are your Day+1 reviews.

**30-second recall**

1. Capstone inputs, process, outputs?
2. Name three deliberate non-goals.
3. Escaped closures: allocated? freed?