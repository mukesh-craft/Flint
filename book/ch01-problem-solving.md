# Chapter 1 — Your first program

This book will teach you to write programs in a language called Flint.
You do not need to know anything before this chapter. We will go step by
step, slowly, and you will run every program yourself.

A **program** is a list of steps. The computer follows the steps exactly
as written. It never guesses what you meant. If a step is wrong, the
computer will show you an error. That is normal. Everyone gets errors
when they learn. You will fix them, one by one.

**In this chapter you will learn**

- What a program is
- How to install Flint on your computer
- How to write your first program and run it
- What to do when something goes wrong

## 1.1 Think first, code second

Before writing any program, say in plain words what it must do. Take
this problem:

> Given a name and an age, print a greeting, and print the age after
> one year.

Say the steps in English first:

1. Ask for a name. Store it.
2. Ask for an age. Store it.
3. Print "hello" and the name.
4. Add 1 to the age and print it.

Now test those steps with one example in your head: name `Bo`, age `30`.
The output must be `hello Bo` and `31`. If your plan gives that, your plan
is good. *Then* you write the code. This book always works in this order:
**English first, then code, then run and check.**

## 1.2 Installing Flint (once)

Flint is built from its source code. You need LLVM 18 or newer, Clang,
Python 3, `make`, and `bash`. Open your terminal (the app where you type
commands) and run:

```bash
git clone https://github.com/mukesh-craft/Flint.git
cd Flint
```

<details><summary>What to install on each kind of computer</summary>

Android phone (Termux):
```bash
pkg update && pkg install clang llvm python make bash
```

Windows with WSL or Git Bash, and Linux (Debian/Ubuntu):
```bash
sudo apt-get update && sudo apt-get install -y clang llvm python3 make
```

Mac (Apple silicon):
```bash
brew install llvm python make
export PATH="$(brew --prefix llvm)/bin:$PATH"
```

</details>

Now build the compiler. Building means turning Flint's own source code
into a ready-to-use program:

```bash
bash build.sh
```

This takes a few minutes the first time. When it finishes, you will see
two new programs in the folder: `flintc` (the compiler) and `flint` (a
friendlier way to run programs).

> **Three terminal words you will use all the time.**
> `pwd` shows where you are. `cd folder` moves into a folder. `ls` lists
> the files here. You are working inside the `Flint` folder for this
> chapter.

## 1.3 Your first program

Make a new file called `hello.fl` and type this in it, exactly:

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

Now read the program line by line:

- `fn main() -> i64 {` … `}` — every program starts here. `main` is the
  first step the computer runs.
- `print("hello, flint!")` — show this text on the screen. The quotes
  mean "these are words to show, not a name". They are not printed.
- `x = 41` — put the number 41 into a box named `x`. Programmers call
  this a *variable*: a named box that holds a value.
- `print(x + 1)` — show 41 + 1, which is 42.
- `mut y = 10` — a box named `y`. The word `mut` means this box is
  allowed to change. A box without `mut` cannot change after it is made.
- `y += 5` — add 5 to `y`. Now `y` is 15.
- `0` at the end — the number `main` ends with. `0` means "finished
  well". Any other ending number means something went wrong.

Lines starting with `#` or `//` are comments. The computer ignores
them. They are for humans (you) to read.

**Stop and predict.** Cover the output above. Look at the program and
write down what you think it prints. Only then run it. This habit —
guess first, then check — is how you will learn fastest in this book.

## 1.4 Three ways to run a program

```bash
./flint run hello.fl        # build if needed (saved for next time), then run
./flintc hello.fl           # build in memory and run now; nothing is saved
./flintc hello.fl -o hello  # build a real program file named hello, run it, keep it
./hello                     # run that saved file directly
```

For learning, `./flint run hello.fl` is the easiest. It remembers what it
already built, so the second run is fast. Try it again and notice.

## 1.5 Your first error

Here is a small deliberate mistake. Type it into a file called `bad.fl`:

```flint-error
fn main() -> i32 {
    print(1)
    0
}
```

```text
error[E0129]: unknown type 'i32'
```

Run `./flint run bad.fl` and you will see a message like this. Do not
panic. The message tells you three things: there is an error, its code
(`E0129`), and where (`unknown type 'i32'`). Flint has no type called
`i32`. Its number types are `i64` (whole numbers) and `f64` (decimal
numbers). Chapter 3 explains them.

Learning to program is mostly this loop: write, run, read the error,
fix one thing, run again.

**Watch out**

- Running commands in the wrong folder. `./flint` only exists inside the
  `Flint` folder. Go there first with `cd Flint`.
- Expecting the computer to guess. It does exactly what you wrote —
  nothing more, nothing less.

## Exercises

1. Change the greeting to your own name. Guess the output, then run.
2. Change `x` to 99. What prints now? Why?
3. Remove the word `mut` before `y`. Run it. What error do you get?
   (Chapter 3 explains why.)
4. Change the last `0` to `3`. Run `./flint run hello.fl`, then type
   `echo $?` — this shows the exit code. What number do you see?