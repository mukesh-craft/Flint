# Task 8 — Lambdas and closures
Write a Flint program in `solution.fl` (with `fn main`) that defines:
- `dbl = |n| n + n`
- `base = 100` and `addb = |n| n + base` (captures `base` by value)

Then prints exactly:
- `dbl(21)`
- `addb(5)`
- `dbl(addb(0))`

No other output. Exit 0.
Ideas you'll need: `|n| expr` lambdas, calling a lambda value like a function.
