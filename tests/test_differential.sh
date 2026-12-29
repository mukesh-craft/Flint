#!/usr/bin/env bash
# Differential test: C++ flintc vs self-hosted pipeline must agree.
# See COMPATIBILITY.md. Fails on any UNLISTED divergence.
# Usage: bash tests/test_differential.sh [path/to/flintc]
# Env: SELF_DIR with parse.0/emit.0 (default $TMPDIR/slipstream/self);
# C2 hermetic tmp: $TMPDIR honored; fallback is the historical path (unchanged default).
#      FLINT_JIT=1 falls back to JIT (slow: ~2 min per stage per file).
set -u
# Portable timeout: probe GNU timeout -s support once, else perl alarm
# (stock macOS may lack timeout entirely or ship a variant without -s).
if command -v timeout >/dev/null 2>&1 && timeout -s KILL 0 true >/dev/null 2>&1; then
  USE_GNU_TIMEOUT=1
else
  USE_GNU_TIMEOUT=0
fi
with_timeout() {
  _wt_secs="$1"; shift
  if [ "$USE_GNU_TIMEOUT" = "1" ]; then
    timeout -s KILL "$_wt_secs" "$@"
  else
    perl -e 'my $t = shift @ARGV; alarm $t; exec @ARGV' -- "$_wt_secs" "$@"
  fi
}
FLINTC="${1:-./flintc}"
# Match the LLVM the compiler was built with: bare llvm-as/clang may be an
# older default that cannot parse current IR (e.g. Apple clang 21 vs the
# LLVM 23 attribute groups flintc emits). Mirror build.sh: honor
# $LLVM_CONFIG, else probe newest llvm-config, else versioned PATH names.
LLVM_BIN=""
for _lc in "${LLVM_CONFIG:-}" llvm-config-23 llvm-config-22 llvm-config-21 llvm-config-20 llvm-config-19 llvm-config; do
  [ -n "$_lc" ] || continue
  if command -v "$_lc" >/dev/null 2>&1; then LLVM_BIN="$("$_lc" --bindir 2>/dev/null)"; break; fi
done
if [ -z "$LLVM_BIN" ]; then
  for _d in /opt/homebrew/opt/llvm@23/bin /opt/homebrew/opt/llvm@22/bin /opt/homebrew/opt/llvm@21/bin /opt/homebrew/opt/llvm@20/bin /opt/homebrew/opt/llvm@19/bin /opt/homebrew/opt/llvm/bin /usr/local/opt/llvm/bin; do
    if [ -x "$_d/llvm-as" ]; then LLVM_BIN="$_d"; break; fi
  done
fi
pick_llvm() {
  if [ -n "$LLVM_BIN" ] && [ -x "$LLVM_BIN/$1" ]; then printf '%s' "$LLVM_BIN/$1";
  else command -v "$1-23" || command -v "$1-22" || command -v "$1-21" || command -v "$1-20" || command -v "$1" || printf '%s' "$1"; fi
}
LLVM_AS_BIN="$(pick_llvm llvm-as)"
CLANG_BIN="$(pick_llvm clang)"
_TMPBASE="${TMPDIR:-/tmp}"
if ! mkdir -p "$_TMPBASE/slipstream" 2>/dev/null; then _TMPBASE="$(mktemp -d)"; mkdir -p "$_TMPBASE/slipstream"; fi
SELF_DIR="${SELF_DIR:-$_TMPBASE/slipstream/self}"
# The tmp copy is cleaned by the system from time to time, and then this
# gate fails with "self binaries" for a reason that has nothing to do with
# the code. The STABLE self-host artifacts (built by tests/test_selfhost.sh)
# are used as a fallback.
if [ ! -x "$SELF_DIR/parse.0" ] && [ -x /data/data/com.termux/files/home/flintwork/self/parse.0 ]; then
    # Only use the stable artifacts if they are NEWER than the pipeline
    # sources. Stale artifacts produce FALSE divergences (the pipeline of
    # last month rejects what today's pipeline accepts), which looks like a
    # bug in the compiler and hides real ones.
    STABLE=/data/data/com.termux/files/home/flintwork/self
    stable_ok=1
    for src in stage2/parser.fl stage3/emitter.fl stage1/lexer.fl; do
        if [ "$src" -nt "$STABLE/parse.0" ] 2>/dev/null; then stable_ok=0; fi
    done
    if [ "$stable_ok" = 1 ]; then
        SELF_DIR="$STABLE"
    else
        echo "differential: the stable self-host artifacts are OLDER than the pipeline sources;" >&2
        echo "            build fresh ones with: bash tests/test_selfhost.sh A" >&2
    fi
fi
TMPD="$_TMPBASE/slipstream/diff"
mkdir -p "$TMPD"
pass=0; fail=0; known=0

merge_sexp() {
  # merge_sexp <main.sexp> <out.sexp> [extra.sexp...]: drop (import ...) forms,
  # concatenate top-level forms (main file first, so its main wins).
  # String-aware split (mirrors tools/merge_sexp.fl).
  python3 - "$1" "$2" "${@:3}" <<'PYEOF'
import sys
def split_forms(body):
    forms = []
    i = 0
    n = len(body)
    def skip_str(k):
        j = k + 5
        e = j
        while e < n and body[e].isdigit():
            e += 1
        ln = int(body[j:e])
        j = e + 1
        return j + ln + 1
    while i < n:
        if body[i] == '(':
            j = i + 1
            while j < n and body[j] not in ' )':
                j += 1
            tag = body[i+1:j]
            d = 0
            k = i
            while k < n:
                if body.startswith('(str ', k):
                    k = skip_str(k)
                    continue
                if body[k] == '(':
                    d += 1
                elif body[k] == ')':
                    d -= 1
                    if d == 0:
                        break
                k += 1
            forms.append((tag, body[i:k+1]))
            i = k + 1
        else:
            i += 1
    return forms
def load(p):
    s = open(p).read().strip()
    assert s.startswith('(prog ') and s.endswith(')')
    return split_forms(s[len('(prog '):-1])
main_forms = load(sys.argv[1])
extra = []
for p in sys.argv[3:]:
    extra += load(p)
kept = [(t, f) for (t, f) in main_forms if t != 'import']
for (t, f) in extra:
    if t == 'import':
        continue
    kept.append((t, f))
with open(sys.argv[2], 'w') as fh:
    fh.write('(prog ' + ' '.join(f for (_, f) in kept) + ')\n')
print('merged %d forms -> %s' % (len(kept), sys.argv[2]))
PYEOF
}

run_cpp() { # $1=src $2=outbase ; echoes "emit_ok run_exit"
  base="$2"
  # Link flint_std.o as well: the array primitives live in
  # runtime/rust/src/array.rs now, so an emit that calls flint_array_* cannot
  # link against runtime.c alone. This is the same object build.sh links, so
  # the gate tests the artifact that actually ships rather than a subset.
  if with_timeout 300 "$FLINTC" "$1" --emit-llvm -o "$TMPD/$base.cpp.ll" > /dev/null 2>&1 \
     && "$LLVM_AS_BIN" "$TMPD/$base.cpp.ll" -o "$TMPD/$base.cpp.bc" > /dev/null 2>&1 \
     && "$CLANG_BIN" -O2 "$TMPD/$base.cpp.ll" runtime/runtime.c runtime/flint_aegis.c flint_value.o flint_math.o flint_tensor.o flint_blas.o flint_std.o -lsqlite3 -lcurl -lm -o "$TMPD/$base.cpp" > /dev/null 2>&1; then
    "$TMPD/$base.cpp" > "$TMPD/$base.cpp.out" 2>&1
    echo "1 $?"
  else
    echo "0 -1"
  fi
}

run_self() { # $1=src $2=outbase ; echoes "emit_ok run_exit"
  base="$2"
  if [ "${FLINT_JIT:-0}" = 1 ]; then
    PARSE=(with_timeout 600 "$FLINTC" stage2/parser.fl --)
    EMIT=(with_timeout 600 "$FLINTC" stage3/emitter.fl --)
  else
    [ -x "$SELF_DIR/parse.0" ] && [ -x "$SELF_DIR/emit.0" ] \
      || { echo "MISSING self binaries (build via tests/test_selfhost.sh A or FLINT_JIT=1)"; echo "0 -1"; return; }
    PARSE=("$SELF_DIR/parse.0")
    EMIT=("$SELF_DIR/emit.0")
  fi
  if ! "${PARSE[@]}" "$1" > "$TMPD/$base.sexp" 2>/dev/null; then
    echo "0 -1"; return
  fi
  srcsexp="$TMPD/$base.sexp"
  if grep -q '^import ' "$1"; then
    libsexps=""
    for imp in $(grep '^import ' "$1" | sed -E 's/import "([^"]+)".*/\1/'); do
      libfile="std/$(printf '%s' "$imp" | sed 's/^std\.//; s/\./\//g').fl"
      libsexp="$TMPD/$base.lib$$.sexp"
      if ! "${PARSE[@]}" "$libfile" > "$libsexp" 2>/dev/null; then
        echo "0 -1"; return
      fi
      libsexps="$libsexp $libsexps"
    done
    if ! merge_sexp "$TMPD/$base.sexp" "$TMPD/$base.merged.sexp" $libsexps > /dev/null 2>&1; then
      echo "0 -1"; return
    fi
    srcsexp="$TMPD/$base.merged.sexp"
  fi
  if "${EMIT[@]}" "$srcsexp" "$TMPD/$base.self.ll" > /dev/null 2>&1 \
     && "$LLVM_AS_BIN" "$TMPD/$base.self.ll" -o "$TMPD/$base.self.bc" > /dev/null 2>&1 \
     && "$CLANG_BIN" -O2 "$TMPD/$base.self.ll" runtime/runtime.c runtime/flint_aegis.c flint_value.o flint_math.o flint_tensor.o flint_blas.o flint_std.o -lsqlite3 -lcurl -lm -o "$TMPD/$base.self" > /dev/null 2>&1; then
    "$TMPD/$base.self" > "$TMPD/$base.self.out" 2>&1
    echo "1 $?"
  else
    echo "0 -1"
  fi
}

while read -r name exit want allow; do
  case "$name" in \#*|"") continue ;; esac
  base="${name%.fl}"
  read -r cpp_ok cpp_exit < <(run_cpp "tests/differential/$name" "$base")
  read -r self_ok self_exit < <(run_self "tests/differential/$name" "$base")
  if [ "$cpp_ok" = 0 ] && [ "$self_ok" = 0 ]; then
    echo "PASS $name (both reject; allow=$allow)"; pass=$((pass+1)); continue
  fi
  if [ "$cpp_ok" = 0 ] || [ "$self_ok" = 0 ]; then
    if [ "$allow" != same ]; then
      echo "PASS $name (cpp_ok=$cpp_ok self_ok=$self_ok, allow=$allow)"; pass=$((pass+1)); known=$((known+1)); continue
    fi
    echo "FAIL $name (one-side reject: cpp_ok=$cpp_ok self_ok=$self_ok)"; fail=$((fail+1)); continue
  fi
  agree=1
  [ "$cpp_exit" = "$self_exit" ] || agree=0
  cmp -s "$TMPD/$base.cpp.out" "$TMPD/$base.self.out" || agree=0
  [ "$self_exit" = "$exit" ] || agree=0
  if [ "$want" != "-" ]; then
    cmp -s "$TMPD/$base.self.out" "tests/differential/$want" || agree=0
  fi
  if [ "$agree" = 1 ]; then
    echo "PASS $name"; pass=$((pass+1)); continue
  fi
  if [ "$allow" = cpp_may_differ ] && [ "$self_exit" = "$exit" ] \
     && { [ "$want" = "-" ] || cmp -s "$TMPD/$base.self.out" "tests/differential/$want"; }; then
    echo "PASS $name (known C++ divergence, self correct)"; pass=$((pass+1)); known=$((known+1)); continue
  fi
  echo "FAIL $name (cpp_exit=$cpp_exit self_exit=$self_exit)"; fail=$((fail+1))
done < tests/differential/manifest.txt
echo "differential: $pass passed, $fail failed ($known known-divergence)"
[ "$fail" -eq 0 ]
