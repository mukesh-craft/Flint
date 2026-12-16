# Task 10 — Option, try, and ?
Write a Flint program in `solution.fl` (with `fn main`) that:
- defines `enum Option { None, Some(i64) }`
- builds `x = Option.Some(42)` and prints `try x`
- builds `y = Option.Some(7)`, unwraps it with `?`, and prints the value
- builds `z = Option.Some(42)` and prints 1 if `x == z`, else 0

No other output. Exit 0.
Ideas you'll need: `try`, `?`, enum equality by tag + payload.
