# Task 4 — Enums and match
Write a Flint program in `solution.fl` (with `fn main`) that:
- defines `enum Opt { None, Some(i64) }`
- builds `a = Opt.Some(40)`, `b = Opt.None`
- prints the payload of `a` plus 2 (via match), then 99 for `b` (via match)
- defines `enum Color { Red, Green, Blue }`, builds `c = Color.Blue`, and
  prints 10 for Red, 20 for Green, 30 for Blue (via match)

No other output. Exit 0.
Ideas you'll need: `enum`, `match` (every variant must be covered), `print`.
