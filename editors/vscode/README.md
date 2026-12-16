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
| Hover with the declaration signature and its doc comment | `flint-lsp` |
| Go to definition, find all references, document outline | `flint-lsp` |
| Signature help with active-parameter tracking | `flint-lsp` |
| Document formatting (via `flint-fmt` next to `flintc`) | `flint-lsp` |
| Workspace symbol search (`Cmd+T`), document highlight, folding ranges | `flint-lsp` |
| Rename for top-level `fn`/`struct`/`enum` (locals refused — see below) | `flint-lsp` |
| Parameter-name inlay hints at call sites | `flint-lsp` |
| Quick fix: `_`-prefix an unused variable (W0001/W0002) | `flint-lsp` |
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

- Semantic tokens (highlighting is syntactic TextMate; the server reports
  no semantic scopes yet).
- Type inlay hints, call hierarchy, and inline-completion ghost text
  (LSP 3.18): not provided — the analyzer is deliberately lightweight;
  parameter-name hints only.
- Rename of locals: refused (a same-named local elsewhere is a different
  binding; whole-word rename would corrupt it). Top-level rename is
  workspace-wide.
- Debugging: no debug adapter yet — Run compiles and executes the file
  (`flintc --debug` DWARF is there for lldb/gdb users).

## License

Apache-2.0, same as Flint itself.