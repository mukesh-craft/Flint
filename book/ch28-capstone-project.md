# Chapter 28 — Capstone Project

You have every piece. This chapter puts them together into one small,
complete tool — a word counter — written the way Chapter 1 taught:
English first, hand-checked example, code, tests.

**In this chapter you will learn**

- How to plan a small program end to end (input → process → output)
- How the pieces (arguments, files, strings, error checks) fit together
- What Flint deliberately does not do — stated plainly, so you can
  plan around it

## 28.1 The problem, in English

**Problem.** Given a file path and a word, print (a) how many times the
word occurs in the file, ignoring letter case, and (b) the file's size
in bytes. If arguments are missing, print a usage line and end with 1.
If the file cannot be read, print an error and end with 2.

**Hand example.** The sample text has three lines and the word `flint`
twice (once capitalised). Expected output: `2`, then the byte count.
Work that count by hand before running anything.

## 28.2 The program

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

Run it from the repository root (so the sample path resolves):

```bash
./flintc <capstone-file>.fl -o /tmp/wordcount --no-run
/tmp/wordcount book/sample.txt flint
./flint run <capstone-file>.fl -- book/sample.txt flint
```

Every line uses something you already learned: argument guard (Ch. 2),
file read + flag check (Ch. 16), lower-casing and counting (Ch. 7),
freeing owned strings (Ch. 18). Small improvements, each a safe next
step: count lines too (`content.count("\n")` — mind the final newline),
count a second word from `get_arg(3)`, or make matching whole-word only
(scan bytes with `get(i)` and check the neighbours).

## 28.3 What Flint deliberately does not do

A book that only praises its language teaches nothing. These are the
current, stated limits of Flint 0.0.23:

- **No garbage collector, no exceptions, no async runtime, no macros.**
  Errors are values you check; concurrency is threads and channels.
- **No proof of memory safety.** The checks cover the model the compiler
  implements. Escaped closures are allocated but not yet freed. Foreign
  (C) code and `--unsafe` sit outside the checks.
- **The self-written compiler half is not at full parity.** The pipeline
  holds one function per method name (two implementations of one trait
  method cannot coexist there); lambda-as-value parsing is partial there.
- **Cross-target output is emit-only** (`.ll`/`.o` files). Linking and
  running a program for another kind of computer through `flintc` is
  not supported.
- **General container types are deferred** by decision (typed lists like
  `[f64]` exist; the general design is not yet chosen).
- **Editor help has edges.** Go-to-definition and references work within
  the current file; there are no semantic tokens, type hints, call
  hierarchies, or a graphical debugger yet. Windows support is the
  weakest tier.
- **Version 0.0.x means change.** The language and commands may still
  evolve between releases. One maintainer. Check the live status
  document in the repository before betting a roadmap on a missing feature.

## 28.4 Where to go next

Re-read the chapters in order, writing each new program as you go, and
keep this book beside the compiler — every chapter's examples are the
reference. When a claim in this book and the compiler disagree, the
compiler is right — report it as a book bug.

**Exercises**

1. Build the capstone. Verify your hand count of the sample, then run.
2. Feed it a missing file and a missing argument. Confirm end codes 2 and 1.
3. Pick one limit from §28.3 and find where this book first touched it.
   Write one paragraph: what you would design differently, and what it
   would cost.
4. Full self-test: answer every chapter's closing questions from memory,
   in order. Log the gaps — those are your priority reviews.