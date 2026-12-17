#!/usr/bin/env bash
# Gate: pure-Flint YAML parser (std/yaml.fl) vs the C parser oracle.
#
# tests/yaml_check.c is the C checker's assertion list;
# tests/t_yaml_flint.fl ports every assertion to Flint against
# std/yaml.fl. Every PASS line the C checker prints for documents it
# accepts must appear in the Flint output, and the five malformed
# documents (tag, tab indent, unterminated flow seq/map/string) must
# panic loudly with a "yaml:" diagnostic, never parse silently.
#
# Usage: bash tests/test_yaml_flint.sh [path/to/flintc]   (default: ./flintc)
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
REPO="$(cd "$(dirname "$0")/.." && pwd)"
_TMPBASE="${TMPDIR:-/tmp}"
T="$(mktemp -d "$_TMPBASE/flint-yaml.XXXXXX" 2>/dev/null || echo "$_TMPBASE/flint-yaml.$$")"
trap 'rm -rf "$T"' EXIT
pass=0; fail=0

check() { # $1=description $2=expected $3=actual
    if [ "$2" = "$3" ]; then
        pass=$((pass+1))
    else
        fail=$((fail+1))
        echo "FAIL: $1"
        echo "  expected: $(printf '%s' "$2" | tr '\n' '|')"
        echo "  actual:   $(printf '%s' "$3" | tr '\n' '|')"
    fi
}

# C oracle.
if ! clang -O2 -I"$REPO/runtime" "$REPO/tests/yaml_check.c" "$REPO/runtime/flint_yaml.c" "$REPO/runtime/flint_value.c" -lm -o "$T/yaml_check_c" 2>"$T/cc.log"; then
    echo "FAIL: C yaml checker did not build"; cat "$T/cc.log"; exit 1
fi
"$T/yaml_check_c" > "$T/c.out" 2>&1
check "C oracle passes" "0" "$?"

# Flint fixture (AOT binary, run like the C checker).
if ! with_timeout 600 "$FLINTC" --lib-path "$REPO" "$REPO/tests/t_yaml_flint.fl" -o "$T/yaml_flint" --no-run 2>"$T/build.log"; then
    echo "FAIL: Flint YAML fixture did not compile"; cat "$T/build.log"; exit 1
fi
"$T/yaml_flint" > "$T/fl.out" 2>&1
check "Flint fixture exits 0" "0" "$?"
check "Flint fixture has no FAIL lines" "0" "$(grep -c '^FAIL' "$T/fl.out" || true)"
check "Flint fixture final line" "yaml-check: all passed" "$(tail -1 "$T/fl.out")"

# Every C-oracle PASS line (in any order) must appear in Flint output.
missing=0
while IFS= read -r line; do
    case "$line" in
        "PASS tab indentation is rejected"|"PASS unterminated flow sequence"|"PASS unterminated flow mapping"|"PASS unterminated string")
            continue ;;
        PASS*) ;;
        *) continue ;;
    esac
    if ! grep -Fxq "$line" "$T/fl.out"; then
        echo "FAIL: C-oracle line missing in Flint output: $line"
        missing=1
    fi
done < "$T/c.out"
check "Flint output covers every C-oracle line" "0" "$missing"

# Malformed documents must panic loudly (nonzero + yaml: diagnostic).
for i in 1 2 3 4 5; do
    out="$("$T/yaml_flint" "$i" 2>&1)"
    rc=$?
    ok="no"
    if [ "$rc" -ne 0 ] && printf '%s' "$out" | grep -q "PANIC: yaml:"; then
        ok="yes"
    fi
    check "bad doc $i panics with yaml diagnostic" "yes" "$ok"
done

echo "yaml-flint: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
