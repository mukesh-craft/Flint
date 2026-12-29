#!/bin/sh
# install.sh — install Flint into a prefix so `flint`/`flintc` run from
# ANY working directory, like any other installed toolchain.
#
# Usage: ./install.sh [prefix]        (default: ~/.local/flint)
# Env:   FLINT_PREFIX                 same as the prefix argument
#        FLINT_INSTALL_NO_LINKS=1     install files only; skip ~/.local/bin links
#
# Two source layouts are accepted:
#   1. a build tree  (./flintc, ./flint and ./*.o from `bash build.sh`)
#   2. an extracted release tarball (./bin/flintc, ./lib/flint/runtime.o)
# Both produce the same installed prefix layout:
#   <prefix>/bin/flintc, <prefix>/bin/flint, <prefix>/bin/flint-fmt
#   <prefix>/lib/flint/*.o            (runtime objects flintc links with)
#   <prefix>/lib/flint/std/*.fl       (stdlib modules for `import "std.…"`)
# flintc finds those resources relative to its REAL executable path
# (resolving symlinks), so linking bin/ into a PATH directory is enough:
# the compiler does not care which folder you run it from.
set -eu

SRC=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
PREFIX=${FLINT_PREFIX:-"$HOME/.local/flint"}
NO_LINKS=${FLINT_INSTALL_NO_LINKS:-0}
if [ $# -ge 1 ]; then PREFIX=$1; fi
case $PREFIX in
    /*) ;;
    *) PREFIX=$PWD/$PREFIX ;;
esac

# Keep in sync with the stdLibs[] list in spawnLinker (src/main.cpp):
# a missing object here means installed-compiler AOT links fail with
# undefined symbols for every program using that module.
RUNTIME_OBJECTS="runtime.o pyruntime.o ffi_helper.o flint_tensor.o flint_blas.o flint_metal.o flint_graph.o flint_json.o flint_data.o flint_media.o flint_parquet.o flint_bpe.o flint_sched.o flint_models.o flint_formats.o flint_infer.o flint_ai.o flint_ai_opt.o flint_math.o flint_fmt.o flint_coll.o flint_nn.o flint_util.o flint_value.o flint_toml.o flint_yaml.o flint_time.o flint_serial.o flint_crypto.o flint_net.o flint_aegis.o flint_chan.o flint_std.o flintui_bridge.o kx_metal.o"

if [ -x "$SRC/bin/flintc" ] && [ -f "$SRC/lib/flint/runtime.o" ]; then
    echo "install: release tree in $SRC"
    if [ "$PREFIX" != "$SRC" ]; then
        mkdir -p "$PREFIX"
        rm -rf "$PREFIX/bin" "$PREFIX/lib"
        cp -R "$SRC/bin" "$PREFIX/bin"
        cp -R "$SRC/lib" "$PREFIX/lib"
        mkdir -p "$PREFIX/lib/flint/tools/templates" 2>/dev/null; cp "$SRC/tools/templates/"*.tmpl "$PREFIX/lib/flint/tools/templates/" 2>/dev/null || true
        for f in install.sh LICENSE flint-ui; do
            [ -f "$SRC/$f" ] && cp "$SRC/$f" "$PREFIX/$f" || true
        done
    fi
else
    [ -x "$SRC/flintc" ] || {
        echo "install.sh: $SRC/flintc not found and no staged bin/flintc either." >&2
        echo "install.sh: from a source checkout run 'bash build.sh' first;" >&2
        echo "install.sh: from a release tarball run ./install.sh inside the extracted folder." >&2
        exit 1
    }
    echo "install: build tree in $SRC"
    mkdir -p "$PREFIX/bin" "$PREFIX/lib/flint/std"
    for b in flintc flint flint-fmt flint-doc flint-ui; do
        if [ -f "$SRC/$b" ]; then cp "$SRC/$b" "$PREFIX/bin/$b"; fi
    done
    if [ -f "$SRC/editors/vscode/bin/flint-lsp" ]; then
        cp "$SRC/editors/vscode/bin/flint-lsp" "$PREFIX/bin/flint-lsp"
    fi
    missing=""
    for o in $RUNTIME_OBJECTS; do
        if [ -f "$SRC/$o" ]; then cp "$SRC/$o" "$PREFIX/lib/flint/$o"; else missing="$missing $o"; fi
    done
    [ -f "$PREFIX/lib/flint/runtime.o" ] || {
        echo "install.sh: runtime.o is missing — the compiler cannot link programs without it." >&2
        echo "install.sh: run 'bash build.sh' in $SRC first." >&2
        exit 1
    }
    cp -R "$SRC/std/." "$PREFIX/lib/flint/std/"
    mkdir -p "$PREFIX/lib/flint/tools/templates"; cp "$SRC/tools/templates/"*.tmpl "$PREFIX/lib/flint/tools/templates/" 2>/dev/null || true
    for f in install.sh LICENSE; do
        [ -f "$SRC/$f" ] && cp "$SRC/$f" "$PREFIX/$f" || true
    done
    if [ -n "$missing" ]; then
        echo "install: note: not present (optional runtime pieces):$missing"
    fi
fi

chmod +x "$PREFIX/bin/"* 2>/dev/null || true

if [ "$NO_LINKS" != "1" ]; then
    LINKDIR="$HOME/.local/bin"
    mkdir -p "$LINKDIR"
    for b in flintc flint flint-fmt flint-lsp flint-ui; do
        [ -x "$PREFIX/bin/$b" ] || continue
        target="$LINKDIR/$b"
        if [ -e "$target" ] && [ ! -L "$target" ]; then
            echo "install: skipping $target (existing non-symlink file; remove it to link Flint)"
        else
            ln -sf "$PREFIX/bin/$b" "$target"
            echo "install: linked $target -> $PREFIX/bin/$b"
        fi
    done
fi

echo "install: Flint installed to $PREFIX"
case ":$PATH:" in
    *":$PREFIX/bin:"*|*":$HOME/.local/bin:"*) ;;
    *)
        echo "install: add one of these to PATH in your shell profile, then open a new terminal:"
        echo "  export PATH=\"$PREFIX/bin:\$PATH\""
        ;;
esac
echo "install: try it anywhere:  mkdir -p ~/play && cd ~/play && flint run hello.fl"