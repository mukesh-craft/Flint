#!/usr/bin/env bash
# Runs INSIDE MSYS2 CLANG64 on a Windows machine (see README.md in
# this directory for prerequisites and the full local build order).
# Builds flintc.exe from this repo, emits the REAL Cill backend
# object (cill/Backend/counter.fl) for the Windows MSVC ABI,
# compiles the Flint runtime C objects + sqlite3 + mingw-shim, and
# packs archives into build/ with llvm-lib so the MSVC linker used
# by SwiftPM on Windows can consume them. The Rust flint_std
# library is built separately (cargo, MSVC target) by
# build-windows.ps1. Verified end-to-end in the standalone
# cill-windows-verify repo (run 51318210844); no CI needed here.
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
FLINT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
BUILD="$SCRIPT_DIR/build"
ROOT="$FLINT"
mkdir -p "$BUILD/msys" "$BUILD/logs" "$BUILD/curlobjs"
msobj() { cygpath -m "$1"; }
cd "$FLINT"
{
  echo "== toolchain =="
  clang --version | head -n 2
  llvm-config --version || true
  python3 --version
} | tee "$BUILD/logs/backend-toolchain.txt"

echo '== building flintc (Flint build.sh, MSYS2/MinGW branch) =='
bash build.sh 2>&1 | tee "$BUILD/logs/flint-build.log"
test -x ./flintc.exe
ls -lh flintc.exe runtime.o flint_aegis.o flint_util.o flint_net.o | tee -a "$BUILD/logs/flint-build.log"

echo '== emitting Cill backend object from cill/Backend/counter.fl =='
# NOTE: flintc.exe is a MinGW binary; MSYS2 does not convert POSIX
# absolute paths in its arguments, so an absolute -o path like
# /d/a/... lands in the wrong directory and the object silently
# never appears (run 51296273859). Use a RELATIVE output path from
# inside the msys dir, and verify the object actually exists.
TARGET="${CILL_BACKEND_TARGET:-x86_64-pc-windows-msvc}"
emit_backend() {
  # flintc decides emit-object mode by output suffix: only names
  # ending in .o are written verbatim (src/main.cpp emitObj check);
  # a .obj name gets ".flint.o" appended instead. Emit .o, rename.
  (cd "$BUILD/msys" && "$FLINT/flintc.exe" "$(cygpath -w "$FLINT/cill/Backend/counter.fl")" -o cill_backend.o --no-run --target "$1" && mv -f cill_backend.o cill_backend.obj)
}
if ! emit_backend "$TARGET" 2>&1 | tee "$BUILD/logs/backend-emit.log"; then
  echo "MSVC target emit failed; retrying with x86_64-pc-windows-gnu" | tee -a "$BUILD/logs/backend-emit.log"
  TARGET="x86_64-pc-windows-gnu"
  emit_backend "$TARGET" 2>&1 | tee -a "$BUILD/logs/backend-emit.log"
fi
if [ ! -s "$BUILD/msys/cill_backend.obj" ]; then
  echo "ERROR: backend object missing after emit (path conversion?)" | tee -a "$BUILD/logs/backend-emit.log"
  find "$BUILD" -name 'cill_backend*' -ls | tee -a "$BUILD/logs/backend-emit.log" || true
  exit 1
fi
ls -lh "$BUILD/msys/cill_backend.obj" | tee -a "$BUILD/logs/backend-emit.log"
echo "backend target used: $TARGET" | tee -a "$BUILD/logs/backend-emit.log"
llvm-nm "$BUILD/msys/cill_backend.obj" 2>/dev/null | grep -E ' T cill_' | tee "$BUILD/logs/backend-symbols.txt" || true

echo '== sqlite3 amalgamation =='
if [ ! -f "$BUILD/msys/sqlite3.obj" ]; then
  curl -fsSL -o "$BUILD/sqlite.zip" https://www.sqlite.org/2024/sqlite-amalgamation-3450300.zip
  python3 -c "import zipfile,sys; zipfile.ZipFile(sys.argv[1]).extractall(sys.argv[2])" "$BUILD/sqlite.zip" "$BUILD/sqlite-src"
  clang -O2 -fno-stack-protector -mno-stack-arg-probe -DSQLITE_THREADSAFE=0 -c "$BUILD/sqlite-src/sqlite-amalgamation-3450300/sqlite3.c" -o "$BUILD/msys/sqlite3.obj"
fi

# also pack sqlite3.lib alone: if cargo/rustc ever wants to link the
# staticlib archive it can find sqlite3 there via RUSTFLAGS -L.
llvm-lib -MACHINE:X64 -OUT:"$(msobj "$BUILD/sqlite3.lib")" "$(msobj "$BUILD/msys/sqlite3.obj")" 2>&1 | tee -a "$BUILD/logs/llvm-lib-backend.log" || true

# Compile the runtime objects ourselves (instead of reusing the
# Flint build.sh objects) WITHOUT -fstack-protector-strong and
# without Mingw stack-arg probes: those emit __stack_chk_guard/
# __stack_chk_fail/___chkstk_ms references that only libmingwex/
# libgcc provide, and CLANG64 ships no libgcc.a. Harness-only flag
# difference (production Flint build keeps its hardening flags);
# everything else matches Flint CFLAGS_RT minus -Werror/-fPIE.
clang -O2 -fno-stack-protector -mno-stack-arg-probe -c "$SCRIPT_DIR/tests/mingw-shim.c" -o "$BUILD/msys/mingw_shim.obj"
for f in runtime flint_aegis flint_util flint_net; do
  clang -O2 -fno-stack-protector -mno-stack-arg-probe -ffunction-sections -fdata-sections -c "$FLINT/runtime/$f.c" -o "$BUILD/msys/$f.obj"
done

echo '== packing build/cill_backend.lib via llvm-lib =='
llvm-lib -MACHINE:X64 -OUT:"$(msobj "$BUILD/cill_backend.lib")" $(for o in "$BUILD"/msys/*.obj; do msobj "$o"; done) 2>&1 | tee "$BUILD/logs/llvm-lib-backend.log"

echo '== libcurl (CLANG64 static) -> build/libcurl.lib =='
if [ -f /clang64/lib/libcurl.a ]; then
  if ! llvm-lib -MACHINE:X64 -OUT:"$(msobj "$BUILD/libcurl.lib")" /clang64/lib/libcurl.a 2>&1 | tee "$BUILD/logs/llvm-lib-curl.log"; then
    echo 'direct llvm-lib on libcurl.a failed; extracting objects first' | tee -a "$BUILD/logs/llvm-lib-curl.log"
    (cd "$BUILD/curlobjs" && ar x /clang64/lib/libcurl.a)
    llvm-lib -MACHINE:X64 -OUT:"$(msobj "$BUILD/libcurl.lib")" $(for o in "$BUILD"/curlobjs/*.o; do msobj "$o"; done) 2>&1 | tee -a "$BUILD/logs/llvm-lib-curl.log"
  fi
else
  echo 'ERROR: /clang64/lib/libcurl.a not found (curl package missing?)' | tee "$BUILD/logs/llvm-lib-curl.log"
  exit 1
fi
mkdir -p "$BUILD/objs" && cp "$BUILD"/msys/*.obj "$BUILD/objs/"
{
  echo '== cill_backend.obj symbols (llvm-nm) =='
  llvm-nm "$BUILD/msys/cill_backend.obj" || true
  echo '== cill_backend.lib members (llvm-ar t) =='
  llvm-ar t "$BUILD/cill_backend.lib" || true
  echo '== cill_backend.lib cill_ symbols (llvm-nm) =='
  llvm-nm "$BUILD/cill_backend.lib" 2>&1 | grep -E 'cill_(counter|greeting)' || true
} | tee "$BUILD/logs/backend-lib-diagnostics.txt"
echo '== MinGW support archives -> MSVC libs (pthread/opendir/chkstk) =='
# Flint runtime objects are compiled by MSYS2 clang (MinGW/UCRT) and
# reference winpthreads (pthread_*), libmingwex (opendir/stat64i32/
# stack-chk) and libgcc (___chkstk_ms) symbols. Convert those
# archives with llvm-lib like libcurl so lld-link can pull members.
convert_archive() {
  name="$1"; src="$2"
  outdir="$BUILD/$name-objs"; mkdir -p "$outdir"
  (cd "$outdir" && ar x "$src")
  if [ "$name" = mingwex ]; then
    # CRT_fp10.o defines _fpreset, which collides with the UCRT
    # import (api-ms-win-crt-runtime) at link time (duplicate symbol
    # in run 51302622035). UCRT provides _fpreset; drop the mingwex
    # copy so the import wins.
    rm -f "$outdir"/*CRT_fp10*.o
  fi
  llvm-lib -MACHINE:X64 -OUT:"$(msobj "$BUILD/$name.lib")" $(for o in "$outdir"/*.o; do msobj "$o"; done) 2>&1 | tee "$BUILD/logs/llvm-lib-$name.log"
}
convert_archive winpthread /clang64/lib/libwinpthread.a
convert_archive mingwex /clang64/lib/libmingwex.a
LIBGCC_A="$(find /clang64/lib/gcc /clang64/x86_64-w64-mingw32/lib -name libgcc.a 2>/dev/null | head -n 1 || true)"
if [ -z "$LIBGCC_A" ]; then
  LIBGCC_A="$(find /clang64 -name 'libgcc.a' 2>/dev/null | head -n 1 || true)"
fi
echo "libgcc archive: ${LIBGCC_A:-NOT FOUND}" | tee "$BUILD/logs/llvm-lib-libgcc.log"
if [ -z "$LIBGCC_A" ]; then
  # CLANG64 gcc is driver-only (no libgcc.a). With protector/probe
  # flags off above, no object should reference ___chkstk_ms;
  # create an empty libgcc.lib so Package.swift paths stay valid.
  echo 'WARNING: no libgcc.a under /clang64; objects built without stack probes, shipping empty libgcc.lib' | tee -a "$BUILD/logs/llvm-lib-libgcc.log"
  printf '' > "$BUILD/empty.c"
  clang -c "$BUILD/empty.c" -o "$BUILD/empty.obj"
  llvm-lib -MACHINE:X64 -OUT:"$(msobj "$BUILD/libgcc.lib")" "$(msobj "$BUILD/empty.obj")" 2>&1 | tee -a "$BUILD/logs/llvm-lib-libgcc.log"
else
  convert_archive libgcc "$LIBGCC_A"
fi
ls -lh "$BUILD"/*.lib | tee -a "$BUILD/logs/backend-toolchain.txt"
echo 'build-backend ok'
