# Chapter 2 — Input and output

A program becomes much more fun when it can talk back and forth with
you. It asks a question. You type an answer. The program uses your
answer. That is **input** (the program reads from you) and **output**
(the program shows things to you). This chapter teaches both, right at
the start, because even tiny programs feel alive once they can ask
questions.

**In this chapter you will learn**

- How to ask the user a question and read the answer
- How to read whole numbers safely, and what to do when the typing is bad
- How to get words the user typed after the program name (arguments)

## 2.1 Asking a question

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

Read it step by step:

- `input("Name: ")` shows `Name: ` and waits. You type, then press Enter.
  The line you typed comes back as a value. The computer stores it in boxes.
- `input_status()` tells you if the reading worked. `0` means ok.
  If it is not `0`, we print a sorry message and stop with a nonzero end
  number (`return 1` / `return 2`).
- `print("hello {name}")` — the `{name}` inside the text is replaced by
  the value in the box `name`. This is called *interpolation*: words and
  values mixed into one line of output.
- `str_free(name)` — the string that `input` gave you is kept in a box
  the computer manages. When you are done with it, free it so the memory
  is not wasted. (You will see this pattern often.)

`input_i64` is the same idea for whole numbers. It reads one line and
turns it into a number for you. If the line is not a whole number —
say the user typed `12abc` — the status is not `0` and no number is
made. You decide the sorry message, as above.

The status codes worth remembering: `0` ok · `1` nothing was typed
(the line ended) · `2` line too long (over a million letters) ·
`5` not a number · `6` number too big. One safe rule covers all of
them: **always check the status right after reading.**

## 2.2 Words given on the command line

When you run a program you can give it extra words after `--`:

```bash
./flint run app.fl -- one two
```

Inside the program, `arg_count()` tells how many words there are in
total (the program's own name counts as the first one), and
`get_arg(1)`, `get_arg(2)` fetch them. Always check the count before
fetching, like this:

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

Run it with no word after `--` and it prints the usage line and ends
with `1`. That is polite behaviour every command-line tool should have.

## 2.3 A small ready-made argument parser

Checking flags by hand gets old fast. The runtime offers small helper
functions (`cli_*`) that understand `--name=value`, `--name value`,
short flags like `-v`, and a final `--`:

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

Run it with `--output result.txt -v` after `--`. An unknown option is
an **error**, not silently ignored — a mistyped flag must never turn
into a wrong default.

**Watch out**

- Reading a number with plain `input` and turning it into a number
  yourself. Use `input_i64` and check the status.
- Fetching `get_arg(1)` without checking `arg_count()` first.
- Forgetting `str_free(name)` — one small leak per question, forever.
- Forgetting that the prompt (`Name: `) is part of the output. When you
  test programs, the expected output includes it, as you saw above.

**Exercises**

1. Guess, then run §2.1 with the two input lines `Cy` and `7`. What prints?
2. Feed only `Cy` (no second line). What message and end number do you get?
3. Feed an empty second line. Which status code, and which message?
4. §2.2: run with zero, one, and three words after `--`. Write down each output before running the next.