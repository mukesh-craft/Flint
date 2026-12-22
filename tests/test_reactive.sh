#!/usr/bin/env bash
# Headless reactive-state regression test for Flint UI.
# Usage: bash tests/test_reactive.sh
set -u
cd "$(dirname "$0")/.." || exit 1
clang -c runtime/flintui_bridge.m -o flintui_bridge.o || exit 1
./flintc --lib-path . tests/flintui_reactive_test.fl --link "-framework AppKit -framework WebKit -framework QuartzCore -framework ImageIO flintui_bridge.o" -o /tmp/flintui_reactive_test --no-run || exit 1
timeout 60 /tmp/flintui_reactive_test
