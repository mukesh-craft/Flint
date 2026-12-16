# Chapter 16 — Input, arguments, and command-line programs

> **Review first (from memory):**
> 1. `import "std.json"` — resolved relative to what, in what order?
> 2. Flint's types: does `i32` exist?
> 3. A moved string's old name: usable or spent?

**Must know**

- `input`/`input_i64`/`input_f64` read exactly one bounded line (1 MiB cap); `input_status()` reports what happened.
- Program arguments: `arg_count()`, `get_arg(n)`, `get_argv()`.
- The `cli_*` runtime parses flags/options with loud errors on unknown options.

**Key terms**

| Term | Meaning |
|---|---|
| Prompt | The text printed before reading (`"Name: "`) |
| Status code | `input_status()` result: 0 ok, 1 EOF, 2 too-long, 5 not-a-number, … |
| argv | The argument vector your program was launched with |

## 16.1 Bounded line input

```flint
// stdin: Bo|30
fn main() -> i64 {
    name = input("Name: ")
    if input_status() != 0 {
        print("could not read a line")
        return 1
    }
    print("hello {name}")
    str_free(name)
    n = input_i64("Age: ")
    if input_status() != 0 {
        print("that was not a whole number")
        return 2
    }
    print(n + 1)
    0
}
```

```text
Name: hello Bo
Age: 31
```

Each call consumes exactly one line, strips CRLF, drains over-long lines
instead of desynchronising the next read, and reports EOF / too-long /
invalid / out-of-range via `input_status()` (0 ok · 1 EOF before any byte ·
2 over 1 MiB · 3 read error · 4 out of memory · 5 not a number · 6 out of
range · 7 embedded NULs skipped). Numeric helpers require the *whole* line
to parse — `"12abc"` is an error, never a partial `12`. The caller owns
the string from `input()` (`str_free` it).

## 16.2 Arguments

Forward arguments after `--`: `./flint run app.fl -- one two`, or
`./flintc app.fl -- one two` in JIT mode. Guard before indexing:

```flint
// argv: World
fn main() -> i64 {
    if arg_count() < 2 {
        print("usage: prog <name>")
        return 1
    }
    who = get_arg(1)
    print("hi {who}")
    0
}
```

```text
hi World
```

(`get_arg(0)` is the program path; `get_argv()` hands the raw vector to
the `cli_*` parser below.)

## 16.3 The cli parser

```flint
fn main() -> i64 {
    cli: ptr = cli_new("prog")
    cli_flag(cli, "verbose", 118, 0)
    cli_opt(cli, "output", 111, 0)
    cli_parse(cli, arg_count(), get_argv())
    print(cli_get_str(cli, "output"))
    print(cli_has(cli, "verbose"))
    0
}
```

Supports `--name=v` and `--name v`, bundled short flags, and `--`.
An **unknown option is an error**, not a silent default — typos must not
become defaults. (Run it with `--output result.txt -v` after `--`.)

**Common traps**

- Reading numbers with `input()` + manual parsing when `input_i64` exists — use the bounded helpers and check status.
- Indexing `get_arg(1)` without the `arg_count()` guard — decide your usage error first.
- Forgetting `str_free(name)` in loops — one leak per prompt.
- Treating prompts as output to compare in tests: prompts go to stdout, so expected transcripts include them (`Name: hello Bo`).

**Practice**

1. Predict then run §16.1 with stdin `Cy|7`. Then feed `Cy` only (EOF) — what prints, what exit code?
2. Feed `[]` (empty line) as the age. Status? Message?
3. Extend §16.2: print `arg_count()` first. Run with zero, one, and three arguments after `--`.
4. With §16.3, run with `--bogus`. What error surfaces? (Unknown options are errors by design.)

**30-second recall**

1. `input_status()` — name three non-zero codes and their meanings.
2. `get_arg(0)` is what?
3. Why is "12abc" an error under `input_i64`, not 12?