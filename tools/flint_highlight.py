#!/usr/bin/env python3
"""Dependency-free ANSI syntax highlighter for Flint.

Termux-friendly: no Pygments, no tree-sitter, no editor required. It follows
the same token classes as editors/vscode/syntaxes/flint.tmLanguage.json.

Usage:
    python3 tools/flint_highlight.py file.fl
    cat file.fl | python3 tools/flint_highlight.py
    python3 tools/flint_highlight.py --no-color --line-numbers file.fl
"""

import argparse
import re
import sys

RESET = "\x1b[0m"
COLORS = {
    "comment": "\x1b[90m",
    "string": "\x1b[32m",
    "escape": "\x1b[36m",
    "number": "\x1b[36m",
    "keyword": "\x1b[35;1m",
    "type": "\x1b[33m",
    "builtin": "\x1b[34m",
    "function": "\x1b[33;1m",
    "operator": "\x1b[37m",
    "punctuation": "\x1b[90m",
    "lineno": "\x1b[90m",
}

KEYWORDS = {
    "and", "bool", "break", "continue", "def", "elif", "else", "enum",
    "extern", "f64", "fn", "for", "i64", "if", "import", "in", "let",
    "match", "mut", "not", "or", "parallel", "ptr", "python", "return",
    "str", "struct", "try", "var", "while",
}
TYPE_WORDS = {"bool", "f64", "i64", "ptr", "str"}
CONSTANTS = {"true", "false", "self", "this"}

TOKEN_RE = re.compile(
    r"""
    (?P<block>/\*.*?\*/)
  | (?P<line>\#[^\n]*|//[^\n]*)
  | (?P<string>"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*')
  | (?P<number>\b(?:0[xX][0-9a-fA-F_]+|0[bB][01_]+|\d[\d_]*(?:\.\d[\d_]*)?(?:[eE][+-]?\d[\d_]*)?)\b)
  | (?P<call>[A-Za-z_][A-Za-z0-9_]*)(?=\s*\()
  | (?P<ident>[A-Za-z_][A-Za-z0-9_]*)
  | (?P<op>:=|\|>|->|\.\.|==|!=|<=|>=|<<=|>>=|&&|\|\||&=|\|=|\^=|<<|>>|[-+*/%!<>=&|?~^])
  | (?P<punct>[{}()\[\]:,;.])
  | (?P<other>.)
    """,
    re.S | re.X,
)


def classify(name):
    if name in TYPE_WORDS:
        return "type"
    if name in KEYWORDS:
        return "keyword"
    if name in CONSTANTS:
        return "keyword"
    if name.startswith("flint_") or name.startswith("ag_") or name.startswith("adam_"):
        return "builtin"
    if name[:1].isupper():
        return "type"
    return None


def tokenize(text):
    pos = 0
    for match in TOKEN_RE.finditer(text):
        if match.start() > pos:
            yield "plain", text[pos:match.start()]
        kind = match.lastgroup
        value = match.group()
        if kind == "call":
            yield classify(value) or "function", value
        elif kind == "ident":
            yield classify(value) or "plain", value
        elif kind in ("block", "line"):
            yield "comment", value
        elif kind == "string":
            for part in re.split(r"(\\.)", value):
                if not part:
                    continue
                yield ("escape" if part.startswith("\\") and len(part) == 2 else "string"), part
        elif kind == "number":
            yield "number", value
        elif kind == "op":
            yield "operator", value
        elif kind == "punct":
            yield "punctuation", value
        else:
            yield "plain", value
        pos = match.end()
    if pos < len(text):
        yield "plain", text[pos:]


def highlight(text, color=True, line_numbers=False):
    out = []
    line_no = 1
    at_line_start = True

    def prefix():
        nonlocal at_line_start
        if line_numbers and at_line_start:
            if color:
                out.append(f"{COLORS['lineno']}{line_no:>4} {RESET}")
            else:
                out.append(f"{line_no:>4} ")
        at_line_start = False

    for kind, value in tokenize(text):
        if not value:
            continue
        if kind == "plain" or not color:
            parts = value.split("\n")
            for i, part in enumerate(parts):
                if part:
                    prefix()
                    out.append(part)
                if i != len(parts) - 1:
                    out.append("\n")
                    line_no += 1
                    at_line_start = True
            continue

        parts = value.split("\n")
        for i, part in enumerate(parts):
            if part:
                prefix()
                out.append(COLORS.get(kind, "") + part + RESET)
            if i != len(parts) - 1:
                out.append("\n")
                line_no += 1
                at_line_start = True
    return "".join(out)


def main(argv=None):
    parser = argparse.ArgumentParser(description="ANSI syntax highlighter for Flint")
    parser.add_argument("path", nargs="?", help="file to highlight (default: stdin)")
    parser.add_argument("--no-color", action="store_true", help="emit plain text")
    parser.add_argument("--line-numbers", action="store_true", help="prefix line numbers")
    args = parser.parse_args(argv)

    if args.path:
        try:
            with open(args.path, "r", encoding="utf-8") as handle:
                text = handle.read()
        except OSError as exc:
            print(f"flint-highlight: {exc}", file=sys.stderr)
            return 1
    else:
        text = sys.stdin.read()

    sys.stdout.write(highlight(text, color=not args.no_color,
                               line_numbers=args.line_numbers))
    return 0


if __name__ == "__main__":
    sys.exit(main())
