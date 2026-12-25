#!/usr/bin/env bash
# Build the SwiftUI production frontend -> /tmp/cill_swiftui_app
# (separate binary from the AppKit CillNode app in build.sh; the
# Flint backend object and runtime are identical).
set -eu
cd "$(dirname "$0")/../.." || exit 1
if [ ! -f runtime.o ]; then clang -O2 -c runtime/runtime.c -o runtime.o; fi
echo "compiling Flint backend ..."
./flintc cill/Backend/counter.fl -o /tmp/cill_backend_swiftui.o --no-run
echo "compiling SwiftUI frontend and linking ..."
swiftc -O \
  cill/Frontend/SwiftUIApp.swift \
  cill/Frontend/Production.swift \
  cill/Frontend/Declarative.swift \
  cill/Frontend/Components.swift \
  -import-bridging-header cill/Frontend/BridgingHeader.h \
  /tmp/cill_backend_swiftui.o runtime.o flint_aegis.o flint_util.o flint_std.o flint_net.o \
  -Xlinker -framework -Xlinker IOKit -Xlinker -lsqlite3 -Xlinker -lcurl \
  -o /tmp/cill_swiftui_app
echo "built /tmp/cill_swiftui_app"
