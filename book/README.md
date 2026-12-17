# Programming in Flint {.unnumbered}

## Preface {.unnumbered}

This book teaches Flint to readers who have never programmed before, and
takes them to the whole language: functions, collections, structs, enums,
error handling, memory safety, concurrency, modules, files, databases,
networking, generics, machine learning, and calling C and Python.

The chapters follow a deliberate progression: problem solving,
fundamentals, types, operators, flow of control, strings, lists,
dictionaries, functions, scope, modules, file handling, exception
handling, data structures, database work, networking, and a closing
project. Flint replaces tuples with structs, and adds chapters other
languages rarely need (memory safety, concurrency, ML).
Each chapter can be read on its own after the earlier ones; later
chapters assume earlier ones, as they should.

Two conventions worth knowing before Chapter 1. Every program in the
book is complete and runnable, with its exact output shown; programs
marked as deliberate errors show the compiler's real diagnostic, so you
can practise reading them. And where Flint 0.0.23 has a limitation, the
text says so where it matters — collected in Chapter 28. A book that
only praises its language teaches nothing.

Type every example yourself. Predicting output before running it is the
single most effective habit this book trains, and it costs nothing.

## Conventions {.unnumbered}

- Programs are shown complete, in files you create (`main.fl`, `app.fl`).
  A `text` block following a program is its exact output.
- Deliberate mistakes are marked *Error* or *Panic* in the text; their
  diagnostics are real output from Flint 0.0.23.
- A first-line comment `// stdin: a|b` in a program means: feed it
  those two input lines when you run it yourself.
- One example (networking, §22.1) is compile-checked only, because it
  needs the internet; the text says so.

## Contents {.unnumbered}

**Part I — Fundamentals**
1. Problem solving and your first program
2. Input and output
3. Values, variables, and types
4. Operators and expressions
5. Flow of control: decisions
6. Flow of control: loops
7. Strings

**Part II — Data and functions**
8. Arrays and lists
9. Maps and dictionaries
10. Structs
11. Enums and pattern matching
12. Functions
13. Scope
14. Closures and lambdas
15. Modules and packages

**Part III — Handling data**
16. File handling
17. Handling errors
18. Memory and safety
19. Data structures: stack, queue, sorting, searching
20. Data formats: JSON, TOML, YAML, DataFrame
21. Database and SQL
22. Networking: HTTP clients

**Part IV — The full language**
23. Generics and traits
24. Concurrency: threads and channels
25. Machine learning
26. Calling C and Python
27. Tooling, testing, and debugging
28. Capstone project

**Appendices** — A: Syntax reference · B: Standard library index ·
C: Glossary · D: Practice answers

Flint is experimental software (0.0.x); treat the compiler's behaviour
as final and this book's job as matching it.
