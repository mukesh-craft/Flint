# Chapter 1 — Your first program

> **Start here (diagnostic, 2 minutes).** No wrong answers — this places you:
> 1. Have you ever opened a terminal (the app where you type commands like `ls`/`dir`)? 
> 2. Can you find a file on your computer and open it in a text editor?
> 3. True or false: "a computer does exactly what it's told, nothing more"?
>
> If (1) is no, read the terminal box below slowly. (3) is **true**, and
> it's the most important idea in this book: programs are precise
> instructions. Vague instructions produce vague (wrong) results — the
> computer never guesses what you *meant*.

**Must know**

- A program is a list of instructions the computer follows exactly.
- Flint programs live in `.fl` files and start at `fn main`.
- You build the compiler once, then run programs with `flint run` or `flintc`.
- `print(...)` shows a value on the screen. The number `main` returns is the program's exit code (`0` = success).

**Key terms**

| Term | Meaning |
|---|---|
| Program | Instructions written for a computer to follow |
| Source file | The text file containing your program (Flint: `.fl`) |
| Compile | Translate your program into machine instructions (the compiler does this) |
| Terminal | The app where you type commands to the operating system |
| Exit code | The number your program ends with; `0` means success |

## 1.0 Problem solving: think first, code second

Every program in this book follows the same rhythm, the one professional
problem-solvers use:

1. **Understand the problem in plain English.** Restate it with input →
   process → output. Example: "Given a name and an age, print a greeting
   and the age next year." Input: name, age. Process: add 1. Output:
   two lines.
2. **Work a tiny example by hand** (dry-run): name `Bo`, age `30` →
   output is already obvious before any code exists.
3. **Only then write code**, translating your English step by step.
4. **Test with the hand-worked example.** If output differs, your English
   plan or your code is muddled — fix the plan first.

That order — English, dry-run, code, test — is the spine of this book.
If you cannot explain your algorithm in plain English, you are not ready
to code it yet.

## 1.1 Installing Flint (once)

Flint is built from source (it is a young, experimental compiler — version
0.0.23). You need LLVM 18 or newer, Clang, Python 3, `make`, and `bash`.

```bash
git clone https://github.com/mukesh-craft/Flint.git
cd Flint
```

<details><summary>Dependencies per platform (click to expand)</summary>

Termux (Android):
```bash
pkg update && pkg install clang llvm python make bash
```

Debian / Ubuntu:
```bash
sudo apt-get update && sudo apt-get install -y clang llvm python3 make
```

macOS (Apple silicon):
```bash
brew install llvm python make
export PATH="$(brew --prefix llvm)/bin:$PATH"
```

Windows: use WSL or Git Bash with the Linux dependencies above; native
Windows support is Tier 3 (see `REQUIREMENTS.md` in the repo).

</details>

```bash
bash build.sh
```

This builds `./flintc` (the compiler) and `./flint` (a friendlier driver)
next to the other files. It takes a few minutes the first time.

> **Terminal basics (30 seconds).** `pwd` shows where you are. `cd folder`
> moves into a folder. `ls` lists files. Everything in this book happens
> from the folder you cloned into (`cd Flint`).

## 1.2 Hello, Flint

Create a file called `hello.fl` with exactly this text:

```flint
fn main() -> i64 {
    print("hello, flint!")
    x = 41
    print(x + 1)
    mut y = 10
    y += 5
    print(y)
    0
}
```

Run it:

```bash
./flint run hello.fl
```

```text
hello, flint!
42
15
```

Read it line by line — this pattern (declarations, actions, final value)
is the shape of almost every program in this book:

- `fn main() -> i64 { ... }` — the entry point. `main` is where execution
  starts; `-> i64` means "main returns an integer". The last expression
  (`0`) is that return value: the exit code.
- `print(...)` — show a value on the screen.
- `x = 41` — make a variable named `x` holding `41`. Note: by default a
  variable **cannot be changed again**. `mut y = 10` opts into changeable
  (`mut` = mutable), and `y += 5` adds to it.
- Comments start with `#` or `//` and are ignored by the computer.

**Predict before you run (a habit this book will train):** look at the
program again. What is `x + 1`? If `y` starts at 10 and grows by 5, what
prints last? Write your predictions, *then* run. Every chapter asks this.

## 1.3 Ways to run a program

Flint gives you three run modes (same program, different trade-offs):

```bash
./flint run hello.fl        # driver: build if needed (cached), then run
./flintc hello.fl           # JIT: compile in memory and run, nothing kept
./flintc hello.fl -o hello  # AOT: build a native binary, run it, keep it
./hello                     # run the kept binary directly
```

`flint run` is the beginner path: unchanged modules are cached, so repeat
runs are fast. `flintc` bare (JIT) recompiles every time — best for quick
experiments on Linux/Termux. On macOS the JIT path is limited; use
`flint run` or `-o` there. `./flintc --help` lists every flag.

## 1.4 When things go wrong (your first error)

Everyone writes a wrong program first. Here is this book's first deliberate
mistake — a type that does not exist in Flint:

```flint-error
fn main() -> i32 {
    print(1)
    0
}
```

```text
error[E0129]: unknown type 'i32'
```

Run it and you get a diagnostic like the one above: a stable code
(`E0129`), a message, and the position. Flint types are `i64`, `f64`,
`str`, `bool`, `ptr`, `bytes` (Chapter 2) — there is no `i32`. Reading
diagnostics calmly, one at a time, is a core programming skill; Chapter 21
covers the full catalog.

**Common traps**

- Running from the wrong folder: `./flint` only exists inside the Flint
  directory. `cd` there first (or use the absolute path).
- Expecting the computer to guess: `print("hello")` prints with quotes
  *removed* — the quotes mark text, they aren't printed. Check Chapter 4.

**Practice**

1. Change the greeting to your own name. Predict, then run.
2. Change `x` to 99. What prints? Why?
3. Remove `mut` from `y`'s declaration. What error do you get? (Hint:
   keep the error — Chapter 2 explains it.)
4. Make `main` return `3`. What exit code does the terminal report?
   (Try: `./flint run hello.fl; echo $?` on Linux/macOS.)

**30-second recall**

1. Where does execution start in a Flint program?
2. What does `mut` mean, and what is the default?
3. Name two ways to run a program, and one difference between them.