#!/usr/bin/env bash
# Gate: flintc --api, the machine-readable manifest for agents/tools.
#
# Contract under test:
#   * --api exits 0 with no input file and prints one JSON document;
#   * schema/compiler/version fields are present and version matches
#     --version;
#   * builtins are sorted, unique, and EXACTLY the add("...")
#     registrations in src/main.cpp (runtime registry vs source scan);
#   * every entry's signature recomputes from name/params/return,
#     arity matches params, and the flint_ prefix rule holds;
#   * unsafe-only builtins are present and marked unsafeOnly;
#   * every long flag in --help appears in the manifest flags, with
#     takesValue flags marked; spot-checks pin --strict-agent/--unsafe.
#
# Usage: bash tests/test_api.sh [path/to/flintc]  (default: ./flintc)
set -u
FLINTC="${1:-./flintc}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
pass=0; fail=0
ok()  { pass=$((pass+1)); echo "PASS $1"; }
bad() { fail=$((fail+1)); echo "FAIL $1${2:+ -- $2}"; }

"$FLINTC" --api > /tmp/flint-api-$$.json 2>/tmp/flint-api-$$.err; rc=$?
[ $rc -eq 0 ] && ok "--api exits 0 with no input" || bad "--api exits 0 with no input" "rc=$rc"

python3 - "$FLINTC" /tmp/flint-api-$$.json <<'PYEOF' && ok "manifest content (schema, drift, signatures, flags)" || bad "manifest content"
import json, re, subprocess, sys
flintc, api_path = sys.argv[1], sys.argv[2]
fails = []
def check(cond, label):
    if not cond: fails.append(label)
try:
    d = json.load(open(api_path))
except Exception as e:
    print('not JSON:', e); sys.exit(1)
check(d.get('schema') == 1, 'schema==1')
check(d.get('compiler') == 'flintc', 'compiler==flintc')
ver = subprocess.run([flintc, '--version'], capture_output=True, text=True).stdout.strip()
check(ver == 'flintc ' + str(d.get('version')), 'version matches --version: %r vs %r' % (ver, d.get('version')))
builtins = d.get('builtins') or []
check(d.get('builtinCount') == len(builtins), 'builtinCount matches')
syms = [b['symbol'] for b in builtins]
check(syms == sorted(syms), 'builtins sorted by symbol')
check(len(set(syms)) == len(syms), 'builtin symbols unique')
check(len(syms) > 500, 'builtin table non-trivial (%d)' % len(syms))
src = open('src/main.cpp').read()
src_syms = set(re.findall(r'add\("([A-Za-z_][A-Za-z0-9_]*)"', src))
check(set(syms) == src_syms, 'manifest symbols == source registrations (missing=%s extra=%s)' % (sorted(src_syms - set(syms))[:5], sorted(set(syms) - src_syms)[:5]))
by_sym = {b['symbol']: b for b in builtins}
for b in builtins:
    ps = list(b['params']) + (['...'] if b['variadic'] else [])
    sig = b['name'] + '(' + ', '.join(ps) + ') -> ' + b['return']
    if sig != b['signature']: fails.append('signature mismatch %s' % b['symbol']); break
    exp = b['symbol'][6:] if b['symbol'].startswith('flint_') else b['symbol']
    if exp != b['name']: fails.append('name mismatch %s' % b['symbol']); break
    if b['arity'] != len(b['params']): fails.append('arity mismatch %s' % b['symbol']); break
c = by_sym.get('flint_crc32') or {}
check(c.get('params') == ['str', 'i64'] and c.get('return') == 'i64' and c.get('signature') == 'crc32(str, i64) -> i64', 'flint_crc32 spot-check')
u = by_sym.get('flint_aegis_read_i64_unchecked') or {}
check(u.get('unsafeOnly') is True, 'unsafe-only builtin marked')
s = by_sym.get('flint_aegis_read_i64') or {}
check(s.get('unsafeOnly') is False, 'ordinary builtin not marked unsafeOnly')
flags = d.get('flags') or []
check(d.get('flagCount') == len(flags), 'flagCount matches')
flagset = {f['flag'] for f in flags}
helpout = subprocess.run([flintc, '--help'], capture_output=True, text=True).stdout
helpflags = set(re.findall(r'--[a-z][a-z-]*', helpout))
check(helpflags <= flagset, 'every --help long flag in manifest (missing=%s)' % sorted(helpflags - flagset))
takes = {f['flag']: f['takesValue'] for f in flags}
check(takes.get('--strict-agent') is False, '--strict-agent takesValue=false')
check(takes.get('--unsafe') is False, '--unsafe takesValue=false')
check(takes.get('--error-format') is True, '--error-format takesValue=true')
check(takes.get('--api') is False, '--api takesValue=false')
for f in fails: print('  FAIL:', f)
sys.exit(1 if fails else 0)
PYEOF
rm -f /tmp/flint-api-$$.json /tmp/flint-api-$$.err

echo "api: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
