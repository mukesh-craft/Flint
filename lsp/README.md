# flint-lsp — the Flint language server

Rust (LSP 3.17+ over stdio). Diagnostics come from the real `flintc`
(compile-only, machine-readable JSON diagnostics); everything else is
served from a cached, per-file-incremental workspace index.

## Build & test

```bash
cargo build --release --manifest-path lsp/Cargo.toml
cargo test  --release --manifest-path lsp/Cargo.toml   # unit tests
bash tests/test_lsp.sh                                  # unit + protocol + drift gates
```

## Configuration

| Knob | Effect |
|---|---|
| `--flintc <path>` argument / `FLINT_LSP_FLINTC` env | Compiler used for diagnostics |
| `flint.run.flintcPath` / `flint.lsp.arguments` (VS Code) | Same, via the editor; applied live through `didChangeConfiguration` (no restart) |
| `flint.enableFormatting` (VS Code) | Toggle `flint-fmt` formatting; applied live |
| `FLINT_FMT` env | Formatter path override (else `flint-fmt` beside `flintc`, symlink-resolved) |
| `FLINT_HOME` (compiler-side) | Install prefix the compiler searches for runtime/stdlib |

<!-- coderabbit-ai-generated:v1 -->

<!-- coderabbit-ai-generated-section:v1:a46a4b9b33424b4983228b7410ed582f3b8bd0b935fdf73af5d15b59e10b2222 -->

Select a compiler path with `--flintc <path>` or `FLINT_LSP_FLINTC`.
A bare `flintc` is resolved beside the server binary, in known installation
directories (including `~/.local/bin`, `~/.local/flint/bin`, Homebrew and
`FLINT_HOME`), then in absolute directories on `PATH`. Other bare command
names use absolute directories on `PATH`.

The server does not search the opened workspace. To use a checkout build,
explicitly configure a path to a compiler you trust. A missing explicit
path does not fall back to another executable.

<!-- /coderabbit-ai-generated:v1 -->

## Operational limits (hardened)

- Frame size cap 64 MiB; malformed frames are reported and skipped, never fatal.
- Diagnostics compile is bounded to 10 s and formatting to 5 s (child is
  killed and reaped on timeout); formatting runs off the request loop.
- Workspace walk is bounded (10,000 files / 20,000 dirs reached, symlink
  cycles detected) — opening a huge tree cannot wedge initialize.
- Handler panics are caught per-request (internal-error reply, session
  continues); the diagnostics worker likewise survives a bad compile.
- After `shutdown`, further requests get `-32600`; `exit` without a prior
  `shutdown` exits with code 1, per spec.
- Cancellation ids are pruned; completed formatting replies for cancelled
  requests are suppressed.

## Features

Diagnostics (real compiler, severities, related spans), completion
(context-filtered, ranked, snippets, postfix, auto-import), hover with
inferred types + generated builtin signatures, signature help, cross-file
definition/type-definition/implementation, workspace references, call &
type hierarchies, semantic tokens, inlay hints (parameters, inferred
types, closing braces), document/workspace symbols, code lens (Run),
rename (workspace top-level, block-scoped locals) with prepareRename and
linked editing, code actions (underscore fix, add-import, generate stub,
organize imports, extract variable), whole-document/range/on-type
formatting, notebook cell sync, inline ghost-text completion, and
`flint.exportLsif` (LSIF 0.6 subset: documents, ranges, hovers, definitions).