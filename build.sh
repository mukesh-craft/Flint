#!/usr/bin/env bash
# v0.0.17: portable build — Termux, generic Linux, macOS (Xcode CLT).
# Requires on PATH: clang/clang++, llvm-config, python3 (+headers), make.
set -e

OS="$(uname -s 2>/dev/null || echo unknown)"
ARCH="$(uname -m 2>/dev/null || echo unknown)"
echo "=== Flint build on $OS/$ARCH ==="

# Termux's C++ stdlib needs explicit -lc++_shared; elsewhere the driver
# handles it. Probe once instead of hardcoding the platform.
STDLIB_FLAG=""
if [ -n "${PREFIX:-}" ] && [ -f "$PREFIX/lib/libc++_shared.so" ]; then
    STDLIB_FLAG="-lc++_shared"
fi

CXX=${CXX:-clang++}
CC=${CC:-clang}
# Pick the newest LLVM on PATH: the compiler needs >= 19 headers (Orc
# AbsoluteSymbols), and several distros still default llvm-config to 18.
if [ -z "${LLVM_CONFIG:-}" ]; then
    for _lc in llvm-config-23 llvm-config-22 llvm-config-21 llvm-config-20 llvm-config-19 llvm-config; do
        if command -v "$_lc" >/dev/null 2>&1; then LLVM_CONFIG="$_lc"; break; fi
    done
    # Homebrew LLVM is keg-only and llvm-config is usually not on PATH
    # (stock macOS): probe the opt prefixes before giving up, mirroring
    # tests/test_emit.sh. Without this a bare macOS build fails outright.
    if [ -z "${LLVM_CONFIG:-}" ] && [ "$OS" = "Darwin" ]; then
        for _d in /opt/homebrew/opt/llvm@23/bin /opt/homebrew/opt/llvm@22/bin /opt/homebrew/opt/llvm@21/bin /opt/homebrew/opt/llvm@20/bin /opt/homebrew/opt/llvm@19/bin /opt/homebrew/opt/llvm/bin /usr/local/opt/llvm@23/bin /usr/local/opt/llvm@22/bin /usr/local/opt/llvm@21/bin /usr/local/opt/llvm@20/bin /usr/local/opt/llvm@19/bin /usr/local/opt/llvm/bin; do
            if [ -x "$_d/llvm-config" ]; then LLVM_CONFIG="$_d/llvm-config"; break; fi
        done
    fi
    LLVM_CONFIG="${LLVM_CONFIG:-llvm-config}"
fi
# -O2 for speed (llvm-config does not add an -O flag here, so the compiler was
# previously built unoptimized). Hardening flags add stack-smashing protection,
# fortified libc calls, format-string warnings and PIE at negligible cost.
# (-D_FORTIFY_SOURCE needs -O; -z relro/now/noexecstack are ELF-only, so the
# linker extras apply on Linux and are skipped elsewhere.)
OPT="-O2 -fstack-protector-strong -D_FORTIFY_SOURCE=2 -Wformat -Wformat-security -fPIE"
CXXFLAGS="$($LLVM_CONFIG --cxxflags | sed 's/-Werror//g') $OPT -Werror"
# A1: bake VERSION into the binary so the module cache can salt its keys
# (a rebuilt/upgraded flintc must never reuse stale cached artifacts).
FLINT_VERSION="$(cat VERSION 2>/dev/null || echo dev)"
CXXFLAGS="$CXXFLAGS -DFLINT_VERSION=\"$FLINT_VERSION\""
# Homebrew/MinGW clang treats the link-only -pie flag as unused during
# compilation and -Werror makes that fatal; silence it for clang drivers.
case "$CXX" in
    *clang*) CXXFLAGS="$CXXFLAGS -Wno-unused-command-line-argument" ;;
esac
LDFLAGS="$($LLVM_CONFIG --ldflags) $($LLVM_CONFIG --libs) $STDLIB_FLAG -pie"
case "$OS" in
    Linux*) LDFLAGS="$LDFLAGS -Wl,-z,relro,-z,now,-z,noexecstack -lsqlite3 -lcurl" ;;
    # The JIT resolves runtime-object symbols from the flintc process
    # itself, so sqlite/curl users fail to materialize without these.
    Darwin*) LDFLAGS="$LDFLAGS -lsqlite3 -lcurl" ;;
    *MINGW*|*MSYS*)
        # Link libdl only when dlfcn.h exists; otherwise main.cpp provides
        # LoadLibrary-based dlopen/dlsym itself (older MinGW-w64 headers).
        # Export all symbols so the JIT process-symbol search can resolve
        # the MinGW CRT __main constructor walker for JITed objects.
        if printf '#include <dlfcn.h>\n' | ${CC:-clang} -E -x c - >/dev/null 2>&1; then
            LDFLAGS="$LDFLAGS -ldl"
        fi
        LDFLAGS="$LDFLAGS -Wl,--export-all-symbols"
        ;;
esac

# Runtime C files get the same hardening plus size-trimming sections.
# -ffunction-sections/-fdata-sections put each symbol in its own section so
# the linker's --gc-sections (added in spawnLinker) can discard everything
# the program doesn't reference (AI engine, crypto, net, ...). Object files
# grow slightly; final binaries shrink a lot.
# -mno-outline-atomics: LLVM's AArch64 outline-atomics lowering would emit
# external calls to __aarch64_cas8_acq_rel / __aarch64_ldadd8_acq_rel, which
# exist only as LOCAL symbols inside flintc's static compiler-rt copy — the
# JIT dlsym can't see them (item 17). Inline ldaxr/stlxr needs nothing, and
# these same .o files are what the JIT loads via addObjectFile.
# -mno-outline-atomics is AArch64-only: x86 clang rejects it under -Werror.
OUTLINE_ATOMICS_FLAG=""
case "$ARCH" in
    aarch64*) OUTLINE_ATOMICS_FLAG="-mno-outline-atomics" ;;
esac
CFLAGS_RT="-O2 -fstack-protector-strong -D_FORTIFY_SOURCE=2 -Wformat -Wformat-security -fPIE -ffunction-sections -fdata-sections $OUTLINE_ATOMICS_FLAG -Werror"

# Incremental helper: skip rebuild when $1 (output) is newer than all $2... inputs.
needs_rebuild() {
    out="$1"; shift
    [ ! -f "$out" ] && return 0
    for src in "$@"; do
        [ ! -f "$src" ] && return 0
        [ "$src" -nt "$out" ] && return 0
    done
    return 1
}

# Phase J C3 opt-in perf paths. All empty by default -> byte-identical build.
#   FLINT_THINLTO=1 bash build.sh
#     flintc-only ThinLTO (-flto=thin at compile+link; runtime .o files untouched).
#   FLINT_PGO_GEN=<dir> bash build.sh
#     instrumented flintc (-fprofile-instr-generate). Then train on a real compile:
#       rm -rf ~/.cache/flintc
#       LLVM_PROFILE_FILE=<dir>/flintc.profraw ./flintc benchmarks/sum_array.fl --emit-llvm -o $TMPDIR/x.ll
#       llvm-profdata merge -o <dir>/flintc.profdata <dir>/flintc.profraw
#     then: FLINT_PGO_USE=<dir>/flintc.profdata bash build.sh
#   BOLT: manual recipe only — no llvm-bolt on this device (check: `which llvm-bolt`).
#     On a host with bolt: sample with perf, then
#       llvm-bolt ./flintc -o ./flintc.bolt -data perf.data --lite
#     Never shipped as default; measure before keeping.
# When switching modes, `rm -f flintc` first: needs_rebuild() is mtime-based
# and cannot tell flag changes apart (a PGO/ThinLTO flintc would look "fresh").
FLINT_EXTRA_CXX=""
FLINT_EXTRA_LD=""
if [ "${FLINT_THINLTO:-}" = "1" ]; then
    FLINT_EXTRA_CXX="$FLINT_EXTRA_CXX -flto=thin"
    FLINT_EXTRA_LD="$FLINT_EXTRA_LD -flto=thin"
fi
if [ -n "${FLINT_PGO_GEN:-}" ]; then
    mkdir -p "$FLINT_PGO_GEN"
    FLINT_EXTRA_CXX="$FLINT_EXTRA_CXX -fprofile-instr-generate"
fi
if [ -n "${FLINT_PGO_USE:-}" ]; then
    if [ ! -f "$FLINT_PGO_USE" ]; then echo "FLINT_PGO_USE=$FLINT_PGO_USE not found" >&2; exit 1; fi
    FLINT_EXTRA_CXX="$FLINT_EXTRA_CXX -fprofile-instr-use=$FLINT_PGO_USE"
fi

echo "=== Building Flint compiler (flintc) ==="
if [ -n "$FLINT_EXTRA_CXX" ] || needs_rebuild flintc src/main.cpp src/flint_os.cpp src/flint_os.h; then
    $CXX $CXXFLAGS $FLINT_EXTRA_CXX -std=c++17 src/main.cpp src/flint_os.cpp $LDFLAGS $FLINT_EXTRA_LD -o flintc
else
    echo "  flintc up to date (skipped)"
fi

echo "=== Building Flint command driver (flint) ==="
if needs_rebuild flint src/flint_cli.cpp src/flint_os.cpp src/flint_os.h VERSION; then
    FLINT_CLI_LD="$STDLIB_FLAG"
    case "$OS" in
        # -ldl: flint_os.cpp uses dlopen; glibc before 2.34 needs the separate
        # library (bionic and macOS keep it in libc, where -ldl is harmless or
        # absent respectively).
        Linux*) FLINT_CLI_LD="$FLINT_CLI_LD -Wl,-z,relro,-z,now,-z,noexecstack -ldl" ;;
    esac
    $CXX $CXXFLAGS -std=c++17 src/flint_cli.cpp src/flint_os.cpp $FLINT_CLI_LD -pie -o flint
else
    echo "  flint up to date (skipped)"
fi

echo "=== Building profiled build (FLINTC_PROFILE) ==="
if needs_rebuild flintc_prof src/main.cpp src/flint_os.cpp src/flint_os.h; then
$CXX $CXXFLAGS -std=c++17 -DFLINTC_PROFILE src/main.cpp src/flint_os.cpp $LDFLAGS -o flintc_prof 2>/dev/null && \
  echo "  profiled compiler: ./flintc_prof" || \
  echo "  (skipped)"
else
    echo "  flintc_prof up to date (skipped)"
fi

echo "=== Building Flint runtime library ==="
if needs_rebuild runtime.o runtime/runtime.c; then
$CC -c $CFLAGS_RT runtime/runtime.c -o runtime.o
else echo "  runtime.o up to date (skipped)"; fi
if needs_rebuild runtime.bc runtime/runtime.c; then
$CC -c $CFLAGS_RT -emit-bc runtime/runtime.c -o runtime.bc 2>/dev/null || \
  $CC -c $CFLAGS_RT -emit-llvm runtime/runtime.c -o runtime.bc
else echo "  runtime.bc up to date (skipped)"; fi

echo "=== Building Flint Python runtime ==="
PYINC=$(python3-config --includes 2>/dev/null || true)
# Stock macOS has no python3-config, but the CLT ships Python 3.9 headers.
# (Without the ||true above, set -e killed the whole build here with 127
# on any machine lacking python3-config, optional step or not.)
if [ -z "$PYINC" ] && [ -f /Library/Developer/CommandLineTools/Library/Frameworks/Python3.framework/Versions/3.9/include/python3.9/Python.h ]; then
    PYINC="-I/Library/Developer/CommandLineTools/Library/Frameworks/Python3.framework/Versions/3.9/include/python3.9"
fi
# Dev tooling (tools/rust). Not needed to compile Flint, only to run the gates,
# so a failure here must not stop the build.
if command -v cargo >/dev/null 2>&1; then
  cargo build --release --manifest-path tools/rust/Cargo.toml 2>/dev/null \
    && echo "  flint-tool:  ./tools/rust/target/release/flint-tool" \
    || echo "  flint-tool:  build failed (gates will fall back)"
else
  echo "  flint-tool:  skipped (no cargo)"
fi

if needs_rebuild pyruntime.o runtime/pyruntime.c; then
if $CC -c $CFLAGS_RT $PYINC runtime/pyruntime.c -o pyruntime.o 2>/dev/null; then
    echo "  python runtime: ./pyruntime.o"
else
    echo "  (skipped - Python headers not available)"
    touch pyruntime.o 2>/dev/null || true
fi
else echo "  pyruntime.o up to date (skipped)"; fi

echo "=== Building Flint FFI helper ==="
if needs_rebuild ffi_helper.o examples/ffi_helper.c; then
$CC -c $CFLAGS_RT examples/ffi_helper.c -o ffi_helper.o
fi
echo "  ffi helper:   ./ffi_helper.o"

echo "=== Building Flint UI bridge (macOS) ==="
if [ "$OS" = "Darwin" ]; then
    if needs_rebuild flintui_bridge.o runtime/flintui_bridge.m; then
        clang -c runtime/flintui_bridge.m -o flintui_bridge.o
    fi
    echo "  flintui bridge: ./flintui_bridge.o"
fi

echo "=== Building Keryx Metal backend (macOS) ==="
if [ "$OS" = "Darwin" ]; then
    # Batch 3: dylib for the JIT path (dlopen), object for AOT linking.
    # flint_metal.c probes kx_* weakly, so a machine where this fails still
    # builds and runs everything on CPU.
    if needs_rebuild kx_metal.o keryx/backends/metal/kx_metal.mm; then
        clang++ -O3 -std=c++17 -c keryx/backends/metal/kx_metal.mm -o kx_metal.o 2>/dev/null \
            && echo "  kx_metal.o:     ./kx_metal.o" || echo "  kx_metal.o:     skipped (Metal backend unavailable)"
    fi
    if needs_rebuild libkx_metal.dylib keryx/backends/metal/kx_metal.mm; then
        clang++ -O3 -std=c++17 -dynamiclib keryx/backends/metal/kx_metal.mm \
            -framework Metal -framework Foundation -o libkx_metal.dylib 2>/dev/null \
            && echo "  libkx_metal:    ./libkx_metal.dylib" || echo "  libkx_metal:    skipped"
    fi
    cmp -s keryx/backends/metal/kernels.metal ./kernels.metal 2>/dev/null || cp keryx/backends/metal/kernels.metal ./kernels.metal 2>/dev/null || true
fi

echo "=== Building Flint tensor runtime (parallel) ==="
# OpenBLAS is optional. flint_blas.c probes cblas_dgemm with a weak symbol, so
# linking -lopenblas turns the accelerated matmul on and omitting it leaves the
# portable loop -- no #define, and a build without OpenBLAS still links.
# Override with FLINT_NO_BLAS=1 to force portable (used by the test gate to
# check both paths agree).
FLINT_BLAS_LDLIB=""
if [ "${FLINT_NO_BLAS:-}" != "1" ]; then
    # Homebrew openblas is keg-only (opt/openblas/lib, .dylib) - probe the
    # same candidate paths src/main.cpp uses, or the log lies "portable".
    for _ob in "$PREFIX/lib/libopenblas.so" "$PREFIX/lib/libopenblas.dylib" \
               /opt/homebrew/opt/openblas/lib/libopenblas.dylib /opt/homebrew/lib/libopenblas.dylib \
               /usr/local/opt/openblas/lib/libopenblas.dylib /usr/local/lib/libopenblas.dylib; do
        if [ -f "$_ob" ]; then FLINT_BLAS_LDLIB="$_ob"; break; fi
    done
fi
echo "  blas:         ${FLINT_BLAS_LDLIB:-portable (no OpenBLAS)}"
( needs_rebuild flint_tensor.o runtime/flint_tensor.c && $CC -c $CFLAGS_RT runtime/flint_tensor.c -o flint_tensor.o ) &
( needs_rebuild flint_blas.o runtime/flint_blas.c && $CC -c $CFLAGS_RT runtime/flint_blas.c -o flint_blas.o ) &
( needs_rebuild flint_metal.o runtime/flint_metal.c && $CC -c $CFLAGS_RT runtime/flint_metal.c -o flint_metal.o ) &
( needs_rebuild flint_graph.o runtime/flint_graph.c && $CC -c $CFLAGS_RT runtime/flint_graph.c -o flint_graph.o ) &
( needs_rebuild flint_json.o runtime/flint_json.c && $CC -c $CFLAGS_RT runtime/flint_json.c -o flint_json.o ) &
( needs_rebuild flint_data.o runtime/flint_data.c && $CC -c $CFLAGS_RT runtime/flint_data.c -o flint_data.o ) &
( needs_rebuild flint_media.o runtime/flint_media.c && $CC -c $CFLAGS_RT runtime/flint_media.c -o flint_media.o ) &
( needs_rebuild flint_parquet.o runtime/flint_parquet.c && $CC -c $CFLAGS_RT runtime/flint_parquet.c -o flint_parquet.o ) &
( needs_rebuild flint_bpe.o runtime/flint_bpe.c && $CC -c $CFLAGS_RT runtime/flint_bpe.c -o flint_bpe.o ) &
( needs_rebuild flint_sched.o runtime/flint_sched.c && $CC -c $CFLAGS_RT runtime/flint_sched.c -o flint_sched.o ) &
( needs_rebuild flint_models.o runtime/flint_models.c -Iruntime && $CC -c $CFLAGS_RT -Iruntime runtime/flint_models.c -o flint_models.o ) &
( needs_rebuild flint_formats.o runtime/flint_formats.c -I. && $CC -c $CFLAGS_RT -Iruntime runtime/flint_formats.c -o flint_formats.o ) &
( needs_rebuild flint_infer.o runtime/flint_infer.c && $CC -c $CFLAGS_RT -Iruntime runtime/flint_infer.c -o flint_infer.o ) &
( needs_rebuild flint_ai.o runtime/flint_ai.c && $CC -c $CFLAGS_RT runtime/flint_ai.c -o flint_ai.o ) &
( needs_rebuild flint_ai_opt.o runtime/flint_ai_opt.c && $CC -c $CFLAGS_RT runtime/flint_ai_opt.c -o flint_ai_opt.o ) &
wait
echo "  tensor:       ./flint_tensor.o"
echo "  blas:         ./flint_blas.o"
echo "  flint_ai:     ./flint_ai.o"
echo "  flint_ai_opt: ./flint_ai_opt.o"

echo "=== Building Flint math/format/collections (parallel) ==="
( needs_rebuild flint_math.o runtime/flint_math.c && $CC -c $CFLAGS_RT runtime/flint_math.c -o flint_math.o ) &
( needs_rebuild flint_fmt.o runtime/flint_fmt.c && $CC -c $CFLAGS_RT runtime/flint_fmt.c -o flint_fmt.o ) &
( needs_rebuild flint_coll.o runtime/flint_coll.c && $CC -c $CFLAGS_RT runtime/flint_coll.c -o flint_coll.o ) &
( needs_rebuild flint_nn.o runtime/flint_nn.c && $CC -c $CFLAGS_RT runtime/flint_nn.c -o flint_nn.o ) &
( needs_rebuild flint_util.o runtime/flint_util.c && $CC -c $CFLAGS_RT runtime/flint_util.c -o flint_util.o ) &
( needs_rebuild flint_value.o runtime/flint_value.c && $CC -c $CFLAGS_RT runtime/flint_value.c -o flint_value.o ) &
( needs_rebuild flint_toml.o runtime/flint_toml.c && $CC -c $CFLAGS_RT runtime/flint_toml.c -o flint_toml.o ) &
( needs_rebuild flint_yaml.o runtime/flint_yaml.c && $CC -c $CFLAGS_RT runtime/flint_yaml.c -o flint_yaml.o ) &
( needs_rebuild flint_time.o runtime/flint_time.c && $CC -c $CFLAGS_RT runtime/flint_time.c -o flint_time.o ) &
wait
echo "  math:         ./flint_math.o"
echo "  fmt:          ./flint_fmt.o"
echo "  collections:  ./flint_coll.o"
echo "  nn layers:    ./flint_nn.o"
echo "  util:         ./flint_util.o"
echo "  value/toml:   ./flint_value.o ./flint_toml.o ./flint_yaml.o"
echo "  time:         ./flint_time.o"

echo "=== Building Flint Standard Library (parallel) ==="
( needs_rebuild flint_serial.o runtime/flint_serial.c && $CC -c $CFLAGS_RT runtime/flint_serial.c -o flint_serial.o ) &
( needs_rebuild flint_crypto.o runtime/flint_crypto.c && $CC -c $CFLAGS_RT runtime/flint_crypto.c -o flint_crypto.o ) &
( needs_rebuild flint_net.o runtime/flint_net.c && $CC -c $CFLAGS_RT runtime/flint_net.c -o flint_net.o ) &
( needs_rebuild flint_aegis.o runtime/flint_aegis.c && $CC -c $CFLAGS_RT runtime/flint_aegis.c -o flint_aegis.o ) &
( needs_rebuild flint_chan.o runtime/flint_chan.c && $CC -c $CFLAGS_RT runtime/flint_chan.c -o flint_chan.o ) &
wait
echo "  flint_serial: ./flint_serial.o"
echo "  flint_crypto: ./flint_crypto.o"
echo "  flint_net:    ./flint_net.o"
echo "  flint_aegis:  ./flint_aegis.o"
echo "  flint_chan:   ./flint_chan.o"
[ -f flint_std.o ] && echo "  flint_std:    ./flint_std.o"

echo "=== Building Rust standard-library modules ==="
# Rust stdlib modules build to a static library, which is then flattened into a
# single relocatable object with `ld -r`. The flattened object is what the JIT
# loads and what the AOT link line names, so both execution paths share one
# artifact. (No --whole-archive: pulling every archive member drags in
# compiler_builtins the JIT cannot resolve.)
#
# Skipped with a warning rather than failing the build when cargo is absent:
# a C-only checkout still produces a working compiler without the Rust modules,
# and the module gate reports them as skipped instead of silently missing.
if command -v cargo >/dev/null 2>&1; then
    # Seed the exported symbols with -u so `ld` pulls only the archive members
    # the module actually needs. --whole-archive would drag in every
    # compiler_builtins member (hundreds of float/atomic intrinsics the JIT
    # cannot resolve), which is the difference between a 12 KB object and a
    # 2 MB one that fails to load.
    # EVERY exported Rust symbol must appear here: `-u` is what makes `ld`
    # pull the archive member that defines it, so a missing name means the
    # builtin exists in the source and is missing from the binary.
    FLINT_RUST_Syms="-u flint_csv_parse -u flint_csv_rows -u flint_csv_cols -u flint_csv_get -u flint_csv_free -u flint_csv_error -u flint_csv_arena_bytes"
    FLINT_RUST_Syms="$FLINT_RUST_Syms -u flint_sha256_hex -u flint_hmac_sha256_hex -u flint_aes256_ctr_crypt_hex -u flint_aes256_gcm_encrypt_hex -u flint_aes256_gcm_decrypt_hex -u flint_crypto_error -u flint_crypto_out_bytes -u flint_crypto_last"
    FLINT_RUST_Syms="$FLINT_RUST_Syms -u flint_sqlite_open -u flint_sqlite_close -u flint_sqlite_exec -u flint_sqlite_query -u flint_sqlite_rows -u flint_sqlite_cols -u flint_sqlite_get -u flint_sqlite_error -u flint_sqlite_version"
    FLINT_RUST_Syms="$FLINT_RUST_Syms -u flint_crc32c -u flint_crc32c_hex -u flint_base32_encode -u flint_base58_encode -u flint_url_encode -u flint_url_decode -u flint_uuid_v4 -u flint_uuid_v7 -u flint_enc_last -u flint_enc_error -u flint_argon2_hash -u flint_argon2_hash_params -u flint_argon2_verify -u flint_argon2_last -u flint_argon2_error -u flint_argon2_default_memory_kib -u flint_zstd_decompress -u flint_zstd_last -u flint_zstd_len -u flint_zstd_capacity -u flint_zstd_error -u flint_system_platform -u flint_system_supported -u flint_system_cpu_count -u flint_system_memory_total -u flint_system_memory_free -u flint_system_uptime -u flint_system_os_version -u flint_system_temp_dir -u flint_system_last -u flint_system_error -u next_random_public -u flint_png_decode -u flint_png_encode -u flint_png_width -u flint_png_height -u flint_png_channels -u flint_png_pixel -u flint_png_mean_luma -u flint_png_error -u flint_png_encoded -u flint_brotli_decompress -u flint_brotli_last -u flint_brotli_len -u flint_brotli_error"
    FLINT_RUST_Syms="$FLINT_RUST_Syms -u flint_array_read_i64 -u flint_array_write_i64 -u flint_array_read_f64 -u flint_array_read_ptr -u flint_array_alloc -u flint_array_free -u flint_array_get -u flint_array_set -u flint_array_len -u flint_array_len_ptr -u flint_array_data_ptr"
    _flint_cargo_log="$(mktemp)"
    if cargo build --release --manifest-path runtime/rust/Cargo.toml >"$_flint_cargo_log" 2>&1; then
        if [ "$OS" = "Darwin" ]; then
            # ld64 -r does not pull archive members for -u seeds the way GNU
            # ld does, so link the crate's own codegen-unit objects directly.
            _flint_rust_tmp=$(mktemp -d)
            _flint_ar_path="$(pwd)/runtime/rust/target/release/libflint_std.a"
            (cd "$_flint_rust_tmp" && ar x "$_flint_ar_path") \
              && ld -r -arch "$(uname -m)" -platform_version macos 13.0 13.0 "$_flint_rust_tmp"/flint_std-*.o -o flint_std.o
            _flint_rust_rc=$?
            rm -rf "$_flint_rust_tmp"
            if [ $_flint_rust_rc -eq 0 ]; then
                if command -v objcopy >/dev/null 2>&1; then objcopy --remove-section=.llvmbc flint_std.o 2>/dev/null || true; fi
            echo "  flint_std:    ./flint_std.o (Rust stdlib, both paths)"
            else
                echo "  WARNING: Rust stdlib build failed; Rust modules unavailable" >&2
                rm -f flint_std.o
            fi
        elif ld -r $FLINT_RUST_Syms runtime/rust/target/release/libflint_std.a -o flint_std.o; then
            if command -v objcopy >/dev/null 2>&1; then objcopy --remove-section=.llvmbc flint_std.o 2>/dev/null || true; fi
            echo "  flint_std:    ./flint_std.o (Rust stdlib, both paths)"
        else
            echo "  WARNING: Rust stdlib build failed; Rust modules unavailable" >&2
            rm -f flint_std.o
        fi
    else
        echo "  WARNING: Rust stdlib build failed; Rust modules unavailable" >&2
        echo "  --- cargo output (tail) ---" >&2
        tail -n 25 "$_flint_cargo_log" >&2 2>/dev/null || true
        rm -f flint_std.o
    fi
    rm -f "$_flint_cargo_log"
else
    echo "  WARNING: cargo not found; skipping Rust stdlib modules (pkg install rust)" >&2
fi

echo "=== Building Flint language server (optional, needs cargo) ==="
if command -v cargo >/dev/null 2>&1; then
    _flint_lsp_log="$(mktemp)"
    if (cd lsp && cargo build --release) >"$_flint_lsp_log" 2>&1 && [ -x lsp/target/release/flint-lsp ]; then
        # The VS Code extension and install.sh launch editors/vscode/bin/
        # flint-lsp; keep that copy in sync with the just-built server or
        # the editor silently runs a stale binary forever (it did).
        cp lsp/target/release/flint-lsp editors/vscode/bin/flint-lsp
        echo "  language server: ./editors/vscode/bin/flint-lsp"
    else
        echo "  WARNING: language server build failed; keeping previous editors/vscode/bin/flint-lsp" >&2
        tail -n 25 "$_flint_lsp_log" >&2 2>/dev/null || true
    fi
    rm -f "$_flint_lsp_log"
else
    echo "  language server: skipped (cargo not found)"
fi

echo "=== Build complete ==="
echo "  compiler:     ./flintc"
echo "  driver:       ./flint"
echo "  profiled:     ./flintc_prof"
echo "  runtime:      ./runtime.o"
echo "  tensor:       ./flint_tensor.o"
echo "  flint_ai:     ./flint_ai.o"
echo "  flint_ai_opt: ./flint_ai_opt.o"
echo "  flint_serial: ./flint_serial.o"
echo "  flint_crypto: ./flint_crypto.o"
echo "  flint_net:    ./flint_net.o"
echo "  flint_aegis:  ./flint_aegis.o"
echo "  flint_chan:   ./flint_chan.o"
