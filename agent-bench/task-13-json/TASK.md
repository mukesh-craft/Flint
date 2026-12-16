# Task 13 — JSON with the stdlib
Write a Flint program in `solution.fl` (with `fn main`) that:
- imports the pure-Flint JSON module with `import "std.json"`
- builds the JSON text for an object with keys "name" (value "flint") and
  "v" (value 42) as a string literal — remember: in Flint strings `{{` and
  `}}` are the escapes for literal braces
- parses it with `json_parse`, encodes it back with `value_encode(v, 2)`
  (pretty, indent 2), and prints the encoded string
- frees what it owns (`value_free_string` for the encoded string,
  `value_free` for the parsed value — the literal `text` is not freed)

The output must match `expected.txt` exactly. No other output. Exit 0.
Ideas you'll need: `import "std.json"`, `json_parse`, `value_encode`, `{{ }}` escapes.
