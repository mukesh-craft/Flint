#!/bin/sh
# Build book/flint-book.pdf from the Markdown sources.
# Requires: pandoc + typst (brew install pandoc typst).
# Two steps: pandoc renders Typst with its default template (A4 via
# variables), then book/typst-preamble.typ is injected as real Typst
# code before the outline (pandoc's --include-in-header would treat
# it as Markdown text), with page breaks around the contents.
set -eu
DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(dirname -- "$DIR")
cd "$ROOT"
TMPD=$(mktemp -d)
trap 'rm -rf "$TMPD"' EXIT
# shellcheck disable=SC2086
pandoc book/README.md book/ch*.md book/appendix-*.md \
  --standalone --toc --toc-depth=2 --number-sections \
  -t typst \
  --variable=papersize=a4 \
  --variable=page-numbering=1 \
  --variable=margin.top=2.2cm --variable=margin.bottom=2.2cm \
  --variable=margin.left=2.1cm --variable=margin.right=2.1cm \
  --metadata title="Programming in Flint" \
  --metadata subtitle="From absolute zero to the full language" \
  --metadata author="Mukesh" \
  --metadata date="December 2026" \
  -o "$TMPD/book.typ"
python3 - "$TMPD/book.typ" "$DIR/typst-preamble.typ" <<'PYEOF'
import pathlib, sys
p = pathlib.Path(sys.argv[1])
pre = pathlib.Path(sys.argv[2]).read_text()
s = p.read_text()
anchor = "#outline("
assert anchor in s, "outline not found in generated typst"
s = s.replace(anchor, pre + "\n#pagebreak()\n" + anchor, 1)
i = s.find(anchor)
j = s.find(");", i)
assert j != -1, "outline terminator not found"
s = s[:j + 2] + "\n#pagebreak()\n" + s[j + 2:]
p.write_text(s)
PYEOF
typst compile "$TMPD/book.typ" "$ROOT/book/flint-book.pdf"
echo "built book/flint-book.pdf"
