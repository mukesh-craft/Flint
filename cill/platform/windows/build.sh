#!/usr/bin/env bash
# Cross-compile the Cill Windows adapter on macOS/Linux with MinGW-w64.
# Produces: cill_win_app.exe (WinMain GUI path) and cill_win_selftest.exe
# (console driver over the Swift-consumable API). Verify with Wine:
#   WINEPREFIX=$HOME/.wine-cill-test wine cill_win_selftest.exe
# Requires: x86_64-w64-mingw32-gcc, flintc (for the Windows backend
# object), the Windows Rust flint_std archive built by the Flint
# Windows build, and the sqlite3 amalgamation (single TU, see below).
# libcurl is stubbed ONLY for this MinGW check build (CILL_STUB_CURL);
# production Windows links system libcurl like Flint CI.
set -eu
cd "$(dirname "$0")/../../.."
OUT=${OUT:-/tmp/cillwin}
mkdir -p "$OUT"
./flintc cill/Backend/counter.fl -o "$OUT/backend_win.o" --no-run --target x86_64-pc-windows-gnu
for f in runtime flint_aegis flint_util flint_net; do
  x86_64-w64-mingw32-gcc -O2 -c "runtime/$f.c" -o "$OUT/$f.o"
done
if [ ! -f "$OUT/sqlite3.o" ]; then
  mkdir -p "$OUT/sqlite-src"
  curl -fsSL -o "$OUT/sqlite.zip" https://www.sqlite.org/2024/sqlite-amalgamation-3450300.zip
  python3 -c "import zipfile; zipfile.ZipFile('$OUT/sqlite.zip').extractall('$OUT/sqlite-src')"
  x86_64-w64-mingw32-gcc -O2 -DSQLITE_THREADSAFE=0 -c "$OUT"/sqlite-src/sqlite-amalgamation-3450300/sqlite3.c -o "$OUT/sqlite3.o"
fi
RUST_STD=runtime/rust/target/x86_64-pc-windows-gnu/release/libflint_std.a
COMMON="$OUT/backend_win.o $OUT/runtime.o $OUT/flint_aegis.o $OUT/flint_util.o $OUT/flint_net.o $OUT/sqlite3.o $RUST_STD -lws2_32 -lntdll"
# -Bstatic winpthread: the Rust std archive needs libwinpthread-1.dll;
# link it statically so the exe is standalone (no sibling DLL).
x86_64-w64-mingw32-gcc -O2 -DCILL_STUB_CURL cill/platform/windows/swift/Sources/CillWindowsAdapter/adapter.c $COMMON -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic -static-libgcc -o "$OUT/cill_win_app.exe"
x86_64-w64-mingw32-gcc -O2 -DCILL_ADAPTER_NO_MAIN -DCILL_STUB_CURL cill/platform/windows/swift/Sources/CillWindowsAdapter/adapter.c cill/platform/windows/swift/Sources/CillWindowsAdapter/selftest.c $COMMON -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic -static-libgcc -o "$OUT/cill_win_selftest.exe"
echo "built $OUT/cill_win_app.exe and $OUT/cill_win_selftest.exe"
