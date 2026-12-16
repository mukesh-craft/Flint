# Programming in Flint {.unnumbered}

*From absolute zero to the full language, in the order of S. L. Arora's
Class XI–XII Python textbooks: problem solving, fundamentals, types,
operators, flow of control, strings, lists, dictionaries, functions,
scope, modules, files, exceptions, data structures, database, networks,
and a closing project. Flint replaces Python's tuples with structs and
its dictionaries with maps; chapters with no Python analogue (memory
safety, concurrency, generics) are marked as Flint-specific additions.*

Every code example in this book was compiled and run against Flint
0.0.23 before printing. Examples that are deliberately wrong are marked
`flint-error` or `flint-panic`, and the compiler's actual diagnostic is
shown. Where 0.0.23 has a limitation, the text says so at the point of
teaching (collected in Chapter 28).

## How to use this book {.unnumbered}

Work in blocks of 25–45 minutes. Per chapter:

1. **Review first** — answer the opening questions from memory (out loud
   if possible). Weak spots go to your error log (Appendix E), not to
   re-reading.
2. **Predict, then run.** Before running any example, write down what
   you expect. Type the code yourself; do not paste.
3. **Explain before coding.** State the algorithm in plain English (one
   or two sentences) before writing it. Muddled English means muddled code.
4. **Practice before answers.** Appendix D holds the answers. Attempt
   first; a corrected wrong attempt teaches more than a read solution.
5. **Close with recall.** The chapter's 30-second recall, answered
   without looking, is the exit ticket.

**Spaced reviews.** Re-test each part from memory (recall questions +
practice, no re-reading) at **Day +1, +3, +7, +14, +30** after first
learning it. Fail a review and that part returns to Day +1. Appendix E
is a printable tracker for exactly this.

## Conventions {.unnumbered}

- ```flint — a complete runnable program. A following ```text block is
  its exact expected output.
- ```flint-error — compiles **nowhere**: the shown diagnostic is real.
- ```flint-panic — compiles, then panics at runtime (nonzero exit).
- ```flint-compile — compile-checked only (needs a network or a native
  library; the text says why).
- First-line comments steer the book's test harness:
  `// stdin: a|b` feeds input lines; `// argv: x y` passes arguments;
  `// link: path.c` / `// linkflags: -lsqlite3` add native link inputs.

## Contents {.unnumbered}

**Part I — Fundamentals (Class XI, Units I–II)**
1. Problem solving and your first program
2. Values, variables, and types
3. Operators and expressions
4. Flow of control: decisions
5. Flow of control: loops
6. Strings

**Part II — Data and functions (Class XI, Units III–V)**
7. Arrays, lists, vec, and the string builder
8. Structs — the tuple's Flint answer
9. Maps, dictionaries, and bytes
10. Enums and pattern matching
11. Functions
12. Closures and lambdas
13. Scope: where names live
14. Modules and packages

**Part III — Handling data (Class XI–XII)**
15. File handling
16. Exception handling: errors, Option, panics
17. Memory and safety *(Flint-specific)*
18. Input and command-line programs
19. Data structures: stack, queue, sorting, searching
20. Data formats: JSON, TOML, YAML, DataFrame
21. Database & SQL with SQLite
22. Networking: HTTP clients

**Part IV — The full language (Class XII, advanced)**
23. Generics and traits
24. Concurrency: threads and channels
25. Machine learning: tensors, autograd, layers
26. Calling C and Python (FFI both ways)
27. Tooling, testing, and debugging
28. Capstone project, and honest limits

**Appendices** — A: Syntax reference · B: Standard library index ·
C: Glossary · D: Practice answers · E: Study log and error log

Companions in this repository: `tutorial/` (eight guided lessons),
`examples/` (43 programs), and the top-level `README.md` (reference
detail behind every chapter). Flint is experimental software (0.0.x);
treat the compiler's behaviour as final and this book's job as matching it.

PDF: build with pandoc + typst (see `docs/RELEASE.md` for the toolchain
notes; the exact command is recorded there and in the commit history).