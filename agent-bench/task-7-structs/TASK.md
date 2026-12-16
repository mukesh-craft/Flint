# Task 7 — Structs
Write a Flint program in `solution.fl` (with `fn main`) that:
- defines `struct Pt { x: i64, y: i64 }`
- builds `p = Pt { x: 3, y: 4 }` and prints `p.x + p.y`, then `p.x * p.x + p.y * p.y`
- builds `q = Pt { x: p.y, y: p.x }` (swapped) and prints `q.x`, then `q.y`

No other output. Exit 0.
Ideas you'll need: `struct`, literals `Pt { ... }`, field access `p.x`.
