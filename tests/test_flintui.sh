#!/usr/bin/env bash
# Headless bridge-API regression harness for Flint UI.
# Builds the bridge + harness and runs it (no UI shown).
# Usage: bash tests/test_flintui.sh
set -u
cd "$(dirname "$0")/.." || exit 1
clang -c runtime/flintui_bridge.m -o flintui_bridge.o || exit 1
clang tests/flintui_harness.m flintui_bridge.o \
  -framework AppKit -framework WebKit -framework QuartzCore -framework ImageIO \
  -o /tmp/flintui_harness || exit 1
/tmp/flintui_harness
