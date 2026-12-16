# Chapter 15 — File handling

> **Review first (from memory):**
> 1. Block-declared `y` used after the block — error or value?
> 2. Outer `mut` assigned inside a block — seen outside?
> 3. Loop variable after its loop?

**Must know**

- `write_file(path, text)` / `read_file(path)` move whole files as strings; failures set the error flag — check `err_occurred()`.
- `temp_dir()` gives a portable scratch location (no hardcoded `/tmp` — Android lacks it).
- `exists` / `is_file` / `is_dir` / `file_size` answer questions before you act.

**Key terms**

| Term | Meaning |
|---|---|
| Path | Where a file lives, e.g. `temp_dir() + "/note.txt"` |
| Error flag | Set by file calls on failure; read with `err_occurred()` |
| Round-trip | Write a file, read it back, compare |

## 15.1 Write, check, read back

```flint
fn main() -> i64 {
    path = temp_dir() + "/flint_book_note.txt"
    write_file(path, "line1\nline2\n")
    if err_occurred() != 0 {
        print("write failed")
        return 1
    }
    print(exists(path))
    print(is_file(path))
    print(file_size(path))
    content = read_file(path)
    if err_occurred() != 0 {
        print("read failed")
        return 2
    }
    print(content)
    str_free(content)
    0
}
```

```text
1
1
12
line1
line2

```

`read_file` returns a heap string — free it. A missing file sets the flag
and returns `""` (Chapter 10): never use the result before checking.

## 15.2 Working with real files

Programs take paths from arguments (Chapter 18): `path = get_arg(1)`,
guard with `arg_count()`, check `exists(path)` before reading, and report
failure with a nonzero exit — the pattern every serious CLI uses.
Directories: create them with your shell (`mkdir -p`) in scripts; Flint's
runtime answers `is_dir`/`is_file` questions but file *creation* here is
whole-file write (build larger tools on the patterns in Chapter 19's
DataFrame CSV round-trips).

**Common traps**

- Hardcoded `/tmp/...` paths — breaks on Android/Termux. Use `temp_dir()`.
- Using `read_file` result without the `err_occurred()` check.
- Forgetting `str_free(content)` in loops (one leak per file read).

**Practice**

1. Predict then run §15.1. Why is `file_size` exactly 12?
2. Read a missing temp path; print `err_occurred()` and `str_length` of the result.
3. Append-style: read existing content (if any), concat a new line, write back. Guard the first run (missing file) correctly.
4. Take a path from `get_arg(1)`; if `exists` is 0 print `no such file` and return 1.

**30-second recall**

1. After any file call, which check comes first?
2. Portable scratch dir comes from which call?
3. `read_file` result ownership: free with?