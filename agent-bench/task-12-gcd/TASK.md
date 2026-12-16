# Task 12 — GCD (Euclid)
Write a Flint program in `solution.fl` with a `fn gcd(x: i64, y: i64) -> i64`
(Euclid's algorithm, `while` loop with `%`) and a `fn main` that prints exactly:
- `gcd(48, 36)`
- `gcd(17, 5)`
- the least common multiple of 48 and 36, computed as `48 / gcd(48, 36) * 36`

No other output. Exit 0.
Ideas you'll need: helper `fn`, `mut` locals, `while b != 0`, remainder.
