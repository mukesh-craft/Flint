# Task 9 — Reading input
The checker feeds this task the two lines in `input.txt` on stdin.
Write a Flint program in `solution.fl` (with `fn main`) that:
- reads a name with `input("Name: ")`, checks `input_status()`, and prints
  `hello {name}` (then frees the string)
- reads a whole number with `input_i64("Age: ")`, checks `input_status()`,
  and prints the number doubled
- returns nonzero if either read reports an error

No other output. Exit 0.
Ideas you'll need: `input`, `input_i64`, `input_status`, interpolation, `str_free`.
