# Flint for VS Code

Syntax highlighting plus the Rust language server for Flint: diagnostics,
completion, hover, signature help, go-to-definition, find-references,
rename, formatting, workspace symbols, inlay hints, and a Run button.

## What you get

| Feature | Provided by |
|---|---|
| Syntax highlighting (26 TextMate patterns, keywords generated from the compiler lexer) | `syntaxes/flint.tmLanguage.json` |
| Bracket matching, auto-closing pairs, `#`/`//` comment continuations, region folding | `language-configuration.json` |
| Red squiggles with real compiler messages | `flint-lsp` (runs `flintc`) |
| Context-aware completion: types in type positions, methods after `.`, modules in imports, full set in expressions | `flint-lsp` |
| Hover with declaration signatures, doc comments, inferred local types, and generated builtin signatures | `flint-lsp` |
| Go to definition, find all references, document outline | `flint-lsp` |
| Signature help with active-parameter tracking | `flint-lsp` |
| Document formatting (via `flint-fmt` next to `flintc`) | `flint-lsp` |
| Workspace symbol search (`Cmd+T`), document highlight, folding ranges | `flint-lsp` |
| Semantic highlighting (types, structs, enums, functions, parameters, properties) layered over the TextMate grammar | `flint-lsp` |
| Cross-file go-to-definition / type-definition / go-to-implementation over a cached workspace index; call hierarchy and type hierarchy | `flint-lsp` |
| Range formatting and on-type formatting (runs off the request loop — never blocks other requests) | `flint-lsp` |
| Rename: top-level symbols workspace-wide, locals/parameters scoped to their function; prepareRename validation and linked editing while typing | `flint-lsp` |
| Parameter-name hints at call sites, inferred-type hints on locals, closing-brace labels | `flint-lsp` |
| Quick fixes: `_`-prefix unused variables, add missing import, generate a function stub; Organize imports sorts the import block | `flint-lsp` |
| Postfix completions (`expr.if`, `.while`, `.for`, `.return`, `.print`, `.match`) and an Extract Variable refactoring | `flint-lsp` |
| Ghost-text inline completions (LSP 3.18) on blank lines inside functions | `flint-lsp` |
| Flint notebooks (`.flnb`) with a `flintc` kernel; cells get full LSP features | Extension + `flint-lsp` |
| **Export LSIF Index** command — LSIF 0.6 subset (documents, ranges, hovers, definitions) for code-navigation consumers | Extension command → `flint-lsp` |
| **Run current file** — editor play button, Code Lens on `fn main`, or Command Palette | Extension command → `flint run` (workspace driver builds+runs) |

The language server is Rust, not Python: one static binary, no interpreter on
the target device, and no `/tmp` assumption (the previous server wrote scratch
files to a path that does not exist on Android).

## Install in VS Code

Opening the Flint folder is not enough — VS Code only loads extensions that
are installed (or launched via F5, below). Package and install this one:

From the repository root:

```bash
bash build.sh                                      # -> ./flintc (diagnostics)
cd lsp && cargo build --release && cd ..           # -> lsp/target/release/flint-lsp
mkdir -p editors/vscode/bin
cp lsp/target/release/flint-lsp editors/vscode/bin/flint-lsp
cd editors/vscode && npm install && npx --yes @vscode/vsce package --out /tmp/flint.vsix && cd ../..
code --install-extension /tmp/flint.vsix           # macOS: use the app bundle's bin/code if `code` is not on PATH
```

Then reload the VS Code window (Command Palette → "Developer: Reload
Window") and open any `.fl` file. Syntax highlighting comes from the
bundled TextMate grammar; diagnostics, completion, and hover from the
bundled `flint-lsp`, which the client finds in the extension's `bin/`
folder automatically — no settings needed.

This repository ships `.vscode/settings.json` pointing
`flint.lsp.serverPath` at `editors/vscode/bin/flint-lsp` and `--flintc`
at the workspace `./flintc`, so opening the Flint folder itself works
with zero configuration once those binaries are built. Outside this
repo, set `flint.lsp.serverPath` / `flint.lsp.arguments` only if your
binaries live elsewhere. If the server still reports "compiler
unavailable", note it does not trust `PATH` alone (GUI-launched servers
inherit a minimal one): it also searches the workspace root and its
subfolders, `~/.local/bin`, and Homebrew prefixes for `flintc`.
Diagnostics come from the real compiler
(compile-only mode — your program is never executed by the editor).

## Configuration

| Setting | Default | Meaning |
|---|---|---|
| `flint.lsp.serverPath` | `flint-lsp` | Path to the server binary |
| `flint.lsp.arguments` | `["--flintc", "flintc"]` | Arguments passed to the server |
| `flint.lsp.trace` | `off` | JSON-RPC tracing (`messages`, `verbose`) |

## Server binary

`bin/flint-lsp` is gitignored (a build artifact, per-platform) — rebuild
it with the install steps above whenever the server changes, then
repackage and reinstall the extension. `cargo build --release` is
configured for a phone-friendly profile: `opt-level = "z"`, LTO, stripped.

## Debug the extension host

1. Open `editors/vscode` in VS Code.
2. `npm install` (pulls `vscode-languageclient`).
3. Press `F5` to launch an Extension Development Host.
4. Open a `.fl` file; errors appear in the "Flint Language Server" output
   channel. Set `flint.lsp.trace` to `verbose` to see the JSON-RPC frames.

## What is intentionally absent

- Debugging: no debug adapter yet — Run compiles and executes the file
  (`flintc --debug` DWARF is there for lldb/gdb users).

## License

Apache-2.0, same as Flint itself.