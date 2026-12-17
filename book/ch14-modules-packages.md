```{=typst}
#pagebreak()
```

# Chapter 15 — Modules, packages, and project layout


- `import "helper"` loads `helper.fl` beside your file; `import "std.json"` loads the stdlib module.
- A package is a folder with `flint.toml` next to your program; dependencies fetch on first build into `~/.cache/flint_pkgs`, pinned by `flint.lock`.
- `--offline` means cache-only (fail if missing) — it is a flag, not a subcommand.

| Term | Meaning |
|---|---|
| Module | A `.fl` file imported by another file |
| Package | A folder with a `flint.toml` manifest of dependencies |
| Cache | `~/.cache/flint_pkgs` — fetched dependencies live here |

## Local modules

`helper.fl` (in the same folder as your program):

```flint
// file: helper.fl
fn answer() -> i64 {
    42
}
```

`main.fl`:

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

Resolution order for dotted imports (`std.json` → `std/json.fl`): beside
the importing file, then library paths (the compiler's own directory
first — Chapter 22 notes why that matters), then the working directory.
Plain path imports (`import "sub/helper"`) resolve relative to the
importing file.

## Packages with flint.toml

```toml
# flint.toml (next to your program)
[dependencies]
calc = "https://github.com/you/flint-calc"
```

```bash
./flintc main.fl            # first build fetches "calc"
./flintc --offline main.fl  # cache only; fail loudly if missing
```

`flint.lock` (generated) pins the resolved revisions so builds are
reproducible. There are no package subcommands — fetching is a build
step, and `--offline` is a flag.

## Project layout that scales

```
myapp/
  flint.toml          (only if you have dependencies)
  main.fl             (entry point: fn main)
  store.fl            (your modules, imported by main)
  util/
    mathx.fl          (import "util/mathx" or dotted equivalents)
```

Rules of thumb: `main.fl` stays thin (wire-up + call into modules), one
concern per module file, and stdlib imports (`std.json`, `std.dataframe`)
always available. Build/run from the project root with `./flint run main.fl`
(the driver finds the manifest).

**Common traps**

- Importing with the `.fl` extension or a wrong relative path — import names are module names (`"helper"`), resolution adds the rest.
- Assuming `--offline` is a subcommand (`flintc --offline main.fl`, flag before the file works anywhere in the flag list).
- Vendoring a `std/` folder in your project that shadows the real stdlib (source-relative resolution wins — usually not what you want).

## Exercises

1. Split a program you wrote in earlier chapters into `main.fl` + one helper module. Run it.
2. Add a deliberately wrong dependency URL to a scratch `flint.toml`; run with and without `--offline`. Compare errors.
3. Import `std.json` in a scratch program in a *different* folder from the Flint repo (this is the Chapter-22 any-folder test). Does it resolve?
4. Spot the issue: project has `./std/json.fl` of your own next to `main.fl`, and `import "std.json"` — which file wins? (Source-relative first.)

