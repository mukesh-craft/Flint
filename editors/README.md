# Flint editor support

Flint ships editor support in three forms. They share one token vocabulary, so
a keyword or builtin does not light up in one place and stay plain in another.

| Directory | What it provides | Needs |
|---|---|---|
| `vscode/` | VS Code extension: TextMate grammar, language configuration, stdio LSP client | VS Code, `flint-lsp` |
| `nano/` | GNU nano syntax file for Termux, installed into nano's own syntax directory | nano (already in Termux) |
| `vim/` | Vim/Neovim syntax file and `*.fl` filetype detection | Vim or Neovim |
| `neovim/` | Neovim built-in LSP setup for `flint-lsp` | Neovim 0.8+, `flint-lsp` |
| `../tools/flint_highlight.py` | Dependency-free ANSI highlighter for the Termux terminal | Python 3 |

## Termux nano (native, no plugin)

nano reads `$PREFIX/share/nano/*.nanorc` by default. Install the Flint syntax
once; after that `nano file.fl` highlights comments, strings, numbers,
keywords, types, builtins, calls, and operators with no external library:

```bash
bash tools/install_termux_syntax.sh
nano examples/hello.fl
```

The repository copy lives at `editors/nano/flint.nanorc`. If you do not want
to copy it into `$PREFIX`, point nano at it for one session:

```bash
nano -f editors/nano/flint.nanorc examples/hello.fl
```

## Termux terminal highlighter

No Pygments, no tree-sitter, no editor required:

```bash
python3 tools/flint_highlight.py examples/hello.fl
python3 tools/flint_highlight.py --line-numbers examples/hello.fl
cat examples/hello.fl | python3 tools/flint_highlight.py
python3 tools/flint_highlight.py --no-color examples/hello.fl > plain.fl
```

Make it a command:

```bash
alias flint-cat='python3 "$HOME/flint/tools/flint_highlight.py"'
flint-cat examples/hello.fl | less -R
```

The highlighter covers `#`, `//`, and `/* */` comments, strings with escapes,
integers/floats/scientific notation, keywords, types, `flint_*` builtins,
`ag_*`/`adam_*` tensor functions, calls, operators, and punctuation. Its keyword
table is checked against the compiler lexer by `tests/test_highlight.sh`, so it
cannot silently fall behind the language.

## Vim / Neovim syntax highlighting

Copy the two files into your Vim or Neovim runtime:

```bash
mkdir -p ~/.local/share/nvim/site/syntax ~/.local/share/nvim/site/ftdetect
cp editors/vim/syntax/flint.vim ~/.local/share/nvim/site/syntax/
cp editors/vim/ftdetect/flint.vim ~/.local/share/nvim/site/ftdetect/
```

For classic Vim, use `~/.vim/syntax/` and `~/.vim/ftdetect/` instead. Open a
`.fl` file and `:set syntax?` should report `syntax=flint`.

## Neovim LSP

Build the server once (Rust is available in Termux):

```bash
pkg install rust
cd lsp && cargo build --release
install -m 755 target/release/flint-lsp "$PREFIX/bin/flint-lsp"
```

Install the setup module:

```bash
mkdir -p ~/.config/nvim/lua
cp editors/neovim/flint.lua ~/.config/nvim/lua/flint.lua
```

Add this to `~/.config/nvim/init.lua`:

```lua
require("flint").setup()
```

The module starts `flint-lsp` for every `flint` buffer, using `flint.toml` or
`.git` as the project root. Override the binaries when needed:

```lua
require("flint").setup({
  cmd = { "/path/to/flint-lsp", "--flintc", "/path/to/flintc" },
})
```

or set `FLINT_LSP` and `FLINT_FLINTC` in the environment. Check it with
`:checkhealth vim.lsp` and try `:lua vim.lsp.buf.hover()` on a symbol.

The server provides diagnostics from the real compiler, completion, hover,
go-to-definition, references, and document outline. It deliberately does not
provide semantic tokens, formatting, or rename.

## VS Code

See `vscode/README.md`. The extension bundles the same TextMate vocabulary,
starts `flint-lsp` over stdio (diagnostics, completion, hover, signature
help, formatting, rename, workspace symbols, inlay hints), and adds a Run
button/command that executes the current file in the integrated terminal.
