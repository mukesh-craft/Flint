#!/usr/bin/env bash
# Gate: pure-Flint AEGIS static checker (tools/aegis_check.fl) vs the C++
# oracle (flintc's AegisChecker). Cases are extracted LIVE from
# tests/test_aegis.sh (every reject/accept invocation, $ALLOC expanded),
# so this gate can never drift from the authoritative corpus. For every
# case flintc must agree with the Flint checker on accept/reject, and on
# rejects BOTH outputs must contain the expected substring.
# Usage: bash tests/test_aegis_flint.sh [path/to/flintc]   (default: ./flintc)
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
T="$_TMPBASE/slipstream/aegis-flint"
mkdir -p "$T/cases"
SELF_DIR="$_TMPBASE/slipstream/self"
if [ ! -x "$SELF_DIR/parse.0" ]; then
  echo "building self-hosted parser (tests/test_selfhost.sh A)..."
  bash "$REPO/tests/test_selfhost.sh" A > "$T/selfhost.log" 2>&1 || { echo "FAIL: selfhost build"; tail -5 "$T/selfhost.log"; exit 1; }
fi
if [ ! -x "$T/aegis_check" ] || [ "$REPO/tools/aegis_check.fl" -nt "$T/aegis_check" ]; then
  with_timeout 900 "$FLINTC" "$REPO/tools/aegis_check.fl" --no-run -o "$T/aegis_check" > "$T/build.log" 2>&1 \
    || { echo "FAIL: aegis_check build"; tail -5 "$T/build.log"; exit 1; }
fi
# Extract reject/accept cases from tests/test_aegis.sh.
python3 - "$REPO/tests/test_aegis.sh" "$T" <<'PYEOF' || { echo "FAIL: case extraction"; exit 1; }
import os, re, sys
txt = open(sys.argv[1]).read()
T = sys.argv[2]
def parse_quoted(s, i):
    assert s[i] == '"'
    i += 1
    out = []
    while i < len(s):
        c = s[i]
        if c == '"':
            nxt = s[i + 1] if i + 1 < len(s) else ''
            if nxt in (' ', '\n', '\t', '\\', '') or i + 1 >= len(s):
                return ''.join(out), i + 1
            out.append(c); i += 1; continue
        if c == '\\' and i + 1 < len(s) and s[i + 1] in ('"', '\\', '$', '`'):
            out.append(s[i + 1]); i += 2; continue
        if c == '\\' and i + 1 < len(s) and s[i + 1] == '\n':
            i += 2; continue
        out.append(c); i += 1
    raise Exception('unterminated string')
def skip_sep(s, i):
    while i < len(s):
        if s[i] in ' \t\r':
            i += 1
        elif s[i] == '\\' and i + 1 < len(s) and s[i + 1] == '\n':
            i += 2
        elif s[i] == '\n':
            i += 1
            break
        else:
            break
    return i
cases = []
for m in re.finditer(r'^(reject|accept)\s+(\S+)', txt, re.M):
    kind, name = m.group(1), m.group(2)
    i = skip_sep(txt, m.end())
    if i >= len(txt) or txt[i] != '"':
        continue
    s1, i2 = parse_quoted(txt, i)
    j = skip_sep(txt, i2)
    if j < len(txt) and txt[j] == '"':
        want, src = s1, parse_quoted(txt, j)[0]
    else:
        want, src = '', s1
    src = src.replace('$ALLOC', 'a = flint_aegis_alloc(64)')
    cases.append((kind, name, want, src))
if not cases:
    print("no cases extracted", file=sys.stderr); sys.exit(1)
with open(os.path.join(T, "manifest.tsv"), "w") as mf:
    for kind, name, want, src in cases:
        with open(os.path.join(T, "cases", name + ".fl"), "w") as f:
            f.write(src)
        mf.write("%s\t%s\t%s\n" % (name, kind, want))
print("extracted %d cases" % len(cases))
PYEOF
pass=0; fail=0
while IFS=$'\t' read -r name kind want; do
  src="$T/cases/$name.fl"
  oout="$(with_timeout 300 "$FLINTC" "$src" --emit-llvm -o "$T/$name.ll" 2>&1)"; orc=$?
  if ! "$SELF_DIR/parse.0" "$src" > "$T/$name.sexp" 2>/dev/null; then
    echo "FAIL $name: stage2 parse failed"; fail=$((fail+1)); continue
  fi
  tout="$(with_timeout 120 "$T/aegis_check" "$T/$name.sexp" 2>&1)"; trc=$?
  ok=1
  if [ "$kind" = "accept" ]; then
    if [ $orc -ne 0 ] || [ $trc -ne 0 ]; then ok=0; fi
  else
    if [ $orc -eq 0 ] || [ $trc -eq 0 ]; then ok=0; fi
    printf '%s' "$oout" | grep -qF "$want" || ok=0
    printf '%s' "$tout" | grep -qF "$want" || ok=0
  fi
  if [ $ok -eq 1 ]; then
    pass=$((pass+1))
  else
    echo "FAIL $name (kind=$kind want='$want' oracle_rc=$orc tool_rc=$trc)"
    echo "  oracle: $(printf '%s' "$oout" | grep -m1 aegis || printf '%s' "$oout" | head -n1)"
    echo "  tool:   $(printf '%s' "$tout" | head -n1)"
    fail=$((fail+1))
  fi
done < "$T/manifest.tsv"
echo "aegis-flint: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
