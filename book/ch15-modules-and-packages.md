# Chapter 15 — Modules and Packages

Big programs are split into smaller files called **modules**. A module
is just a `.fl` file whose functions other files can use. This chapter
shows how to split your program, and how to borrow ready-made packages
written by others.

**In this chapter you will learn**

- How to split a program into files with `import`
- How to use a package: a folder with a `flint.toml` file
- What `--offline` means

## 15.1 Your own modules

Make a file `helper.fl` next to your main file:

```flint
// file: helper.fl
fn answer() -> i64 {
    42
}
```

Then in `main.fl`:

```flint
import "helper"

fn main() -> i64 {
    print(answer())
    0
}
```

```text
42
```

`import "helper"` loads `helper.fl` from the same folder. The `.fl`
ending is added for you — write only the module name.

Modules built into Flint itself work the same way with dots:
`import "std.json"` loads the standard JSON module (Chapter 20). The
search order for a dotted name like `std.json` (which becomes
`std/json.fl`) is: beside your file first, then library folders
(including the folder the compiler itself lives in — so built-in modules
work from **any** folder you run from), then the current folder.

## 15.2 Packages: borrowing other people's code

A **package** is a folder with a `flint.toml` file next to it listing
what it needs:

```toml
# flint.toml (next to your program)
[dependencies]
calc = "https://github.com/you/flint-calc"
```

The first time you build, the package is downloaded into a cache folder
(`~/.cache/flint_pkgs`). A generated `flint.lock` file records the exact
version fetched, so your build stays the same tomorrow. There are no
package *commands* — fetching happens as part of building, and
`--offline` is a flag (not a command) meaning "use only the cache; fail
if something is missing":

```bash
./flintc main.fl            # first build fetches "calc"
./flintc --offline main.fl  # cache only; fail loudly if missing
```

## 15.3 A layout that grows well

```
myapp/
  flint.toml          (only if you have dependencies)
  main.fl             (the entry point: fn main)
  store.fl            (your own modules)
  util/
    mathx.fl
```

Keep `main.fl` thin: it wires things together and calls your modules.
One job per module file.

**Watch out**

- Writing the `.fl` ending or a wrong path in `import`. Write the module
  name (`"helper"`, `"std.json"`); resolution does the rest.
- Putting your own `std/` folder beside your program. A same-named
  folder next to your file wins over the built-in one — confusing on
  purpose? Only if you meant it.
- Assuming `--offline` is a command you type instead of the file. It is
  a flag: `./flintc --offline main.fl`.

**Exercises**

1. Split a program from an earlier chapter into `main.fl` plus one helper
   module. Run it.
2. In a scratch folder, add a wrong package address to `flint.toml`.
   Build with and without `--offline`. Compare the errors.
3. From a folder that is *not* the Flint folder, run a program that does
   `import "std.json"`. Does it resolve? (It should — Chapter 22 note.)
4. Your project has its own `./std/json.fl`. Which file does
   `import "std.json"` load? Why?