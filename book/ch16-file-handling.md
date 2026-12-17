# Chapter 16 — File Handling

Programs usually need files: reading marks from a text file, saving
results for later. Flint reads and writes whole files as text, and
reports problems through a flag you must check — never by crashing.

**In this chapter you will learn**

- How to write text to a file and read it back
- How to check whether the file work succeeded (`err_occurred()`)
- How to ask about files (`exists`, `is_file`, `file_size`)
- Why `temp_dir()` is the right place for scratch files

## 16.1 Write, check, read back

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

Step by step: build a path in the temp folder, write two lines, **check
the flag**, then ask questions (`exists` → 1, `is_file` → 1, size → 12
bytes: six per line), read the whole file back as one string, check
again, print it, and free the string (`read_file` hands you an owned
string — Chapter 14's freeing rule applies).

## 16.2 Working with real files

Real programs take the path from the command line (Chapter 2):
`path = get_arg(1)`, guarded by `arg_count()`. Check `exists(path)`
before reading, print a clear message and end nonzero when something is
wrong. Directories are made with your shell (`mkdir -p`) in scripts;
Flint's file helpers answer questions (`is_dir`, `file_size`) and move
whole files in and out as text.

**Watch out**

- Hardcoding `/tmp/...` paths. Many systems (Android included) have no
  `/tmp`. `temp_dir()` always works.
- Using the read result before checking `err_occurred()`. A missing file
  gives back an empty string — Chapter 17's flag pattern.
- Forgetting `str_free(content)` — one leak per file read.

**Exercises**

1. Guess, then run §16.1. Why is the size exactly 12?
2. Read a path that does not exist. Print `err_occurred()` and the
   length of what came back.
3. Append-style program: read the file if it exists (else start empty),
   add a line, write it back. Run it twice; predict the file afterwards.
4. Take a path from `get_arg(1)`; if `exists(path)` is 0, print
   `no such file` and end with 1 — before any reading.