#!/usr/bin/env bash
# Install Flint's dependency-free syntax highlighting into Termux's nano.
# nano includes $PREFIX/share/nano/*.nanorc by default, so no ~/.nanorc edit
# and no external library are needed.
#
# Usage: bash tools/install_termux_syntax.sh
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PREFIX="${PREFIX:-/data/data/com.termux/files/usr}"
NANO_DIR="$PREFIX/share/nano"

if [ ! -d "$NANO_DIR" ]; then
    echo "nano is not installed; run: pkg install nano" >&2
    exit 1
fi

cp "$ROOT/editors/nano/flint.nanorc" "$NANO_DIR/flint.nanorc"
chmod 644 "$NANO_DIR/flint.nanorc"
echo "installed $NANO_DIR/flint.nanorc"
echo "open a Flint file with: nano file.fl"
