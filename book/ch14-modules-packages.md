# Chapter 15 — Modules, packages, and project layout

> **Review first (from memory):**
> 1. Captured variables: snapshot or live view?
> 2. `fn(i64) -> i64` is a what?
> 3. Escaped closures leak what, currently?

**Must know**

- `import "helper"` loads `helper.fl` beside your file; `import "std.json"` loads the stdlib module.
- A package is a folder with `flint.toml` next to your program; dependencies fetch on first build into `~/.cache/flint_pkgs`, pinned by `flint.lock`.
- `--offline` means cache-only (fail if missing) — it is a flag, not a subcommand.

**Key terms**

| Term | Meaning |
|---|---|
| Module | A `.fl` file imported by another file |
| Package | A folder with a `flint.toml` manifest of dependencies |
| Cache | `~/.cache/flint_pkgs` — fetched dependencies live here |

## 15.1 Local modules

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

## 15.2 Packages with flint.toml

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
step, and `--offline` is a flag. The registry gate (`tests/test_registry.sh`)
exercises fetch/pin/offline against local fixtures.

## 15.3 Project layout that scales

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

**Practice**

1. Split a program you wrote in earlier chapters into `main.fl` + one helper module. Run it.
2. Add a deliberately wrong dependency URL to a scratch `flint.toml`; run with and without `--offline`. Compare errors.
3. Import `std.json` in a scratch program in a *different* folder from the Flint repo (this is the Chapter-22 any-folder test). Does it resolve?
4. Spot the issue: project has `./std/json.fl` of your own next to `main.fl`, and `import "std.json"` — which file wins? (Source-relative first.)

**30-second recall**

1. `import "std.json"` resolves to which file?
2. Where do fetched packages live, and what pins them?
3. `--offline`: subcommand or flag?