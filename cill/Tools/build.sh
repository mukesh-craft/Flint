#!/usr/bin/env bash
# Build the Cill prototype: Flint backend object + Swift frontend.
# Usage: bash cill/Tools/build.sh   (then: /tmp/cill_app, CILL_SELFTEST=1 /tmp/cill_app)
set -eu
cd "$(dirname "$0")/../.." || exit 1

if [ ! -f runtime.o ]; then
    echo "building runtime.o ..."
    clang -O2 -c runtime/runtime.c -o runtime.o
fi

echo "compiling Flint backend ..."
./flintc cill/Backend/counter.fl -o /tmp/cill_backend.o --no-run

echo "compiling Swift frontend and linking ..."
swiftc -O cill/Frontend/main.swift cill/Frontend/Components.swift cill/Frontend/Declarative.swift cill/Frontend/Services.swift cill/Frontend/WebView.swift cill/Frontend/Production.swift \
  -import-bridging-header cill/Frontend/BridgingHeader.h \
  /tmp/cill_backend.o runtime.o flint_aegis.o flint_util.o flint_std.o flint_net.o -Xlinker -framework -Xlinker IOKit -Xlinker -lsqlite3 -Xlinker -lcurl \
  -o /tmp/cill_app

echo "built /tmp/cill_app"
