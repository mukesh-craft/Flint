# Task 11 — Bytes buffer
Write a Flint program in `solution.fl` (with `fn main`) that:
- allocates `b = bytes_alloc(4)`
- stores 300 at `b[0]` and prints `b[0]` (only the low 8 bits are kept)
- prints `len(b)`
- stores 65 at `b[1]` and prints `b[1]`
- frees with `bytes_free(b)`

No other output. Exit 0.
Ideas you'll need: `bytes` type, `bytes_alloc`/`bytes_free`, checked indexing.
