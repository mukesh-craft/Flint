#!/usr/bin/env bash
# Terminal highlighter gate: ANSI output, plain passthrough, stdin, line
# numbers, error handling, and keyword drift against the compiler lexer.
#
# Usage: bash tests/test_highlight.sh
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
hl() { python3 tools/flint_highlight.py "$@"; }
WORK="${TMPDIR:-$HOME/.tmp}"
mkdir -p "$WORK"
TMP="$WORK/flint-highlight-$$.fl"
trap 'rm -f "$TMP" "$TMP.plain" "$TMP.stdin"' EXIT

cat > "$TMP" <<'EOF'
# comment
fn add(a: i64, b: i64) -> i64 {
    let total: i64 = a + b  // inline
    let n: i64 = 42
    let msg = "hi # not comment"
    return total
}
EOF

pass=0; fail=0
ok()  { pass=$((pass+1)); echo "PASS $1"; }
bad() { fail=$((fail+1)); echo "FAIL $1${2:+ — $2}"; }
esc=$(printf '\033')

hl "$TMP" > "$TMP.ansi" 2>/dev/null
if grep -Fq "${esc}[35;1mfn" "$TMP.ansi"; then ok "keywords are colored"; else bad "keywords are colored"; fi
if grep -Fq "${esc}[32m\"hi # not comment\"" "$TMP.ansi"; then ok "strings are colored"; else bad "strings are colored"; fi
if grep -Fq "${esc}[90m# comment" "$TMP.ansi"; then ok "comments are colored"; else bad "comments are colored"; fi
if grep -Fq "${esc}[36m42" "$TMP.ansi"; then ok "numbers are colored"; else bad "numbers are colored"; fi

hl --no-color "$TMP" > "$TMP.plain" 2>/dev/null
if cmp -s "$TMP" "$TMP.plain"; then ok "--no-color is byte-identical"; else bad "--no-color is byte-identical"; fi

cat "$TMP" | hl --no-color > "$TMP.stdin" 2>/dev/null
if cmp -s "$TMP" "$TMP.stdin"; then ok "stdin works"; else bad "stdin works"; fi

if hl --line-numbers --no-color "$TMP" | grep -q '^ *1 '; then ok "line numbers"; else bad "line numbers"; fi

if ! hl "$WORK/does-not-exist-$$.fl" >/dev/null 2>&1; then ok "missing file fails"; else bad "missing file fails"; fi

[ -f editors/nano/flint.nanorc ] && ok "nano syntax file" || bad "nano syntax file"
[ -f editors/vim/syntax/flint.vim ] && ok "vim syntax file" || bad "vim syntax file"
[ -f editors/vim/ftdetect/flint.vim ] && ok "vim filetype detection" || bad "vim filetype detection"
grep -q "vim.lsp.start" editors/neovim/flint.lua && ok "neovim LSP setup" || bad "neovim LSP setup"
if command -v nano >/dev/null 2>&1; then
    if TERM=xterm nano -f editors/nano/flint.nanorc -z 2>/dev/null | grep -q Flint; then
        ok "nano parses the Flint syntax"
    else
        bad "nano parses the Flint syntax"
    fi
fi

python3 - <<'PY' && ok "keyword tables match the compiler lexer" || bad "keyword tables match the compiler lexer"
import ast, re, sys
src = open('src/main.cpp').read()
block = src.split('Token readIdentifier()', 1)[1].split('};', 1)[0]
lexer = set(re.findall(r's == "([a-z_0-9]+)"\)\s+return makeToken\(TokenType::KW_', block))
vim = open('editors/vim/syntax/flint.vim').read()
vim_block = vim.split('syntax keyword flintKeyword', 1)[1].split('syntax keyword flintBoolean', 1)[0]
vim_type_block = vim.split('syntax keyword flintType', 1)[1].split('syntax keyword flintKeyword', 1)[0]
vim_kw = set(re.findall(r'\b[a-z_0-9]+\b', vim_block + vim_type_block))
hl = open('tools/flint_highlight.py').read()
hl_kw = set()
for node in ast.parse(hl).body:
    if isinstance(node, ast.Assign) and any(getattr(t, 'id', None) == 'KEYWORDS' for t in node.targets):
        hl_kw = set(ast.literal_eval(node.value))
missing_vim = sorted(lexer - vim_kw)
extra_vim = sorted(vim_kw - lexer)
missing_hl = sorted(lexer - hl_kw)
extra_hl = sorted(hl_kw - lexer)
if missing_vim or extra_vim or missing_hl or extra_hl:
    print("drift: vim missing=%s extra=%s; highlighter missing=%s extra=%s" % (
        missing_vim, extra_vim, missing_hl, extra_hl))
    sys.exit(1)
print("  lexer=%d, vim=%d, highlighter=%d" % (len(lexer), len(vim_kw), len(hl_kw)))
PY

echo "highlight: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
