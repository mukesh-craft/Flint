#!/usr/bin/env bash
# Gate: pure-Flint JSON parser (std/json.fl) vs the C serial parser oracle
# (runtime/flint_serial.c flint_json_decode, via tests/json_check.c).
# Success docs must agree semantically (parsed structures compared with
# strict int/float/bool typing); malformed docs must be rejected by both
# (Flint side: nonzero exit + "json:" panic diagnostic). Two documented
# RFC 8259 divergences are pinned as Flint-only expectations: the C parser
# rejects every \u escape (Flint decodes them), and accepts unescaped
# control characters in strings (Flint rejects them).
# Usage: bash tests/test_json_flint.sh [path/to/flintc]   (default: ./flintc)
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
T="$_TMPBASE/slipstream/json-flint"
mkdir -p "$T/cases"
SELF_DIR="$_TMPBASE/slipstream/self"

# C oracle.
if ! clang -O2 -I"$REPO/runtime" "$REPO/tests/json_check.c" \
    "$REPO/runtime/runtime.c" "$REPO/runtime/flint_aegis.c" \
    "$REPO/runtime/flint_serial.c" "$REPO/runtime/flint_value.c" \
    "$REPO/runtime/flint_math.c" "$REPO/runtime/flint_util.c" \
    -lsqlite3 -lcurl -lm -o "$T/json_oracle_c" 2>"$T/cc.log"; then
  echo "FAIL: C json oracle did not build"; cat "$T/cc.log"; exit 1
fi

# Flint fixture (AOT).
if [ ! -x "$T/t_json_flint" ] || [ "$REPO/tests/t_json_flint.fl" -nt "$T/t_json_flint" ] || [ "$REPO/std/json.fl" -nt "$T/t_json_flint" ]; then
  if ! with_timeout 600 "$FLINTC" --lib-path "$REPO" "$REPO/tests/t_json_flint.fl" --no-run -o "$T/t_json_flint" 2>"$T/build.log"; then
    echo "FAIL: Flint JSON fixture did not compile"; cat "$T/build.log"; exit 1
  fi
fi

# Self-hosted pipeline binaries for the pipeline spot-check.
if [ ! -x "$SELF_DIR/parse.0" ] || [ ! -x "$SELF_DIR/emit.0" ]; then
  echo "building self-hosted pipeline (tests/test_selfhost.sh A)..."
  bash "$REPO/tests/test_selfhost.sh" A > "$T/selfhost.log" 2>&1 || { echo "FAIL: selfhost build"; tail -5 "$T/selfhost.log"; exit 1; }
fi
if [ ! -x "$T/merge_sexp" ] || [ "$REPO/tools/merge_sexp.fl" -nt "$T/merge_sexp" ]; then
  with_timeout 600 "$FLINTC" "$REPO/tools/merge_sexp.fl" --no-run -o "$T/merge_sexp" > "$T/merge_build.log" 2>&1 \
    || { echo "FAIL: merge_sexp build"; tail -5 "$T/merge_build.log"; exit 1; }
fi

python3 - "$T" "$REPO" <<'PYEOF'
import json, os, subprocess, sys
T, REPO = sys.argv[1], sys.argv[2]
SELF = "/data/data/com.termux/files/usr/tmp/slipstream/self"
# NOTE: SELF_DIR must match the shell's TMPDIR-derived path.
SELF = os.path.join(os.environ.get("TMPDIR", "/data/data/com.termux/files/usr/tmp"), "slipstream", "self")

AGREE = [
    ("basic", '{"a": [1, 2.5, true, null, "xA"], "b": {"c": -7}}'),
    ("escapes", '"tab\\t nl\\n quote\\" backslash\\\\ slash\\/ unié"'),
    ("numbers", '[0, -0, 123, -9223372036854775808, 9223372036854775807, 3.14, 1e3, 1.5e-3, 0.1, 9223372036854775808]'),
    ("empty_containers", '{"empty_obj": {}, "empty_arr": [], "empty_str": ""}'),
    ("nested", '[[[[1]]], {"x": [{"y": [true, false]}]}]'),
    ("dup_keys", '{"k": 1, "k": 2}'),
    ("ws", '[ 1 ,\n\t2\r\n, 3 ]'),
    ("scalar_int", '42'),
    ("scalar_str", '"hi"'),
    ("scalar_true", 'true'),
    ("scalar_null", 'null'),
    ("scalar_float", '2.5'),
    ("key_order", '{"z": 1, "a": 2, "m": 3}'),
]
# C serial parser rejects every \u escape; Flint decodes per RFC 8259.
FLINT_ONLY_OK = [
    ("unicode_escape", '"x\\u0041y"', "xAy"),
    ("surrogate_pair", '"\\ud83d\\ude00"', "\U0001F600"),
    ("lone_surrogate", '"\\ud83d lone"', "\ufffd lone"),
    ("mixed_unicode_doc", '{"a": [1, "é"], "b": "\\u0042"}', {"a": [1, "é"], "b": "B"}),
]
BOTH_BAD = [
    ("trailing", '{"a":1} x'),
    ("unterminated_str", '"abc'),
    ("bad_escape", '"\\q"'),
    ("bad_literal", 'tru'),
    ("leading_zero", '01'),
    ("plus", '+1'),
    ("dot5", '.5'),
    ("trailing_comma", '[1,]'),
    ("single_quotes", "{'a':1}"),
    ("empty", ''),
    ("nan_lit", 'NaN'),
    ("inf_lit", 'Infinity'),
    ("missing_colon", '{"a" 1}'),
    ("missing_comma", '[1 2]'),
    ("exp_no_digits", '1e'),
    ("hex_escape_bad", '"\\u00zz"'),
]
# C accepts unescaped control chars in strings; Flint rejects (RFC 8259).
FLINT_ONLY_BAD = [("control_char", '"a\nb"')]

passed = failed = 0
def deep_eq(a, b):
    if isinstance(a, bool) or isinstance(b, bool):
        return isinstance(a, bool) and isinstance(b, bool) and a == b
    if type(a) != type(b):
        return False
    if isinstance(a, dict):
        return a.keys() == b.keys() and all(deep_eq(a[k], b[k]) for k in a)
    if isinstance(a, list):
        return len(a) == len(b) and all(deep_eq(x, y) for x, y in zip(a, b))
    return a == b

def run(cmd, timeout=120):
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout, cwd=REPO)
        return r.returncode, r.stdout + r.stderr
    except subprocess.TimeoutExpired:
        return -99, "TIMEOUT"

def check(name, ok, detail=""):
    global passed, failed
    if ok:
        passed += 1
    else:
        failed += 1
        print(f"FAIL {name} {detail}")

for name, doc in AGREE:
    p = os.path.join(T, "cases", name + ".json")
    open(p, "w").write(doc)
    crc, cout = run([os.path.join(T, "json_oracle_c"), p])
    frc, fout = run([os.path.join(T, "t_json_flint"), p])
    ok = crc == 0 and frc == 0
    if ok:
        try:
            ok = deep_eq(json.loads(cout), json.loads(fout))
        except Exception as e:
            ok = False
            detail = f"(output parse: {e})"
    check(name, ok, f"C_rc={crc} F_rc={frc} C={cout[:120]!r} F={fout[:120]!r}" if not ok else "")

for name, doc, expected in FLINT_ONLY_OK:
    p = os.path.join(T, "cases", name + ".json")
    open(p, "w").write(doc)
    frc, fout = run([os.path.join(T, "t_json_flint"), p])
    ok = frc == 0
    if ok:
        try:
            ok = deep_eq(json.loads(fout), expected)
        except Exception:
            ok = False
    check(name + " (Flint-only \\u)", ok, f"F_rc={frc} F={fout[:150]!r}" if not ok else "")

for name, doc in BOTH_BAD:
    p = os.path.join(T, "cases", name + ".json")
    open(p, "w").write(doc)
    crc, _ = run([os.path.join(T, "json_oracle_c"), p])
    frc, fout = run([os.path.join(T, "t_json_flint"), p])
    ok = crc != 0 and frc != 0 and "PANIC: json:" in fout
    check(name, ok, f"C_rc={crc} F_rc={frc} F={fout[:150]!r}" if not ok else "")

for name, doc in FLINT_ONLY_BAD:
    p = os.path.join(T, "cases", name + ".json")
    open(p, "w").write(doc)
    frc, fout = run([os.path.join(T, "t_json_flint"), p])
    ok = frc != 0 and "PANIC: json:" in fout
    check(name + " (Flint-only reject)", ok, f"F_rc={frc} F={fout[:150]!r}" if not ok else "")

# Pipeline spot-check: the merged fixture+std/json.fl sexp through the
# self-hosted parser/emitter must produce identical output.
def pipeline_run(doc_path, tag):
    fx = os.path.join(T, "pipe_fx.sexp"); lb = os.path.join(T, "pipe_lib.sexp")
    mg = os.path.join(T, "pipe_merged.sexp"); ll = os.path.join(T, "pipe.ll"); binp = os.path.join(T, "pipe.bin")
    rc, _ = run([os.path.join(SELF, "parse.0"), os.path.join(REPO, "tests/t_json_flint.fl")], timeout=300)
    if rc != 0: return -1, "parse fixture failed"
    rc, out = run([os.path.join(SELF, "parse.0"), os.path.join(REPO, "tests/t_json_flint.fl")], timeout=300)
    open(fx, "w").write(out)
    rc, out = run([os.path.join(SELF, "parse.0"), os.path.join(REPO, "std/json.fl")], timeout=300)
    if rc != 0: return -1, "parse lib failed"
    open(lb, "w").write(out)
    rc, _ = run([os.path.join(T, "merge_sexp"), fx, mg, lb], timeout=120)
    if rc != 0: return -1, "merge failed"
    rc, out = run([os.path.join(SELF, "emit.0"), mg, ll], timeout=600)
    if rc != 0: return -1, f"emit failed: {out[:200]!r}"
    link_cmd = ["clang", "-O2", ll, "runtime/runtime.c", "runtime/flint_aegis.c",
                "flint_value.o", "flint_math.o", "flint_tensor.o", "flint_blas.o", "flint_nn.o", "flint_std.o",
                "-lsqlite3", "-lcurl", "-lm", "-o", binp]
    if sys.platform == "darwin":
        # flint_blas.o probes cblas via Accelerate and flint_tensor.o
        # references the Metal backend entry points; the Linux shapes
        # (-lopenblas / weak symbols resolved by the C++ link logic) do
        # not exist here, so name the objects and frameworks directly.
        link_cmd[5:5] = ["flint_metal.o", "kx_metal.o"]
        # kx_metal.o is Objective-C++: resolve its std:: symbols from
        # libc++ without switching the driver (clang++ would recompile
        # the .c runtime files as C++).
        link_cmd += ["-framework", "Accelerate", "-framework", "Metal",
                     "-framework", "Foundation", "-lc++"]
    rc, out = run(link_cmd, timeout=300)
    if rc != 0: return -1, f"link failed: {out[:200]!r}"
    return run([binp, doc_path], timeout=60)

for name, doc in AGREE[:2] + [FLINT_ONLY_OK[3][:2]]:
    p = os.path.join(T, "cases", name + ".json")
    open(p, "w").write(doc)
    frc, fout = run([os.path.join(T, "t_json_flint"), p])
    prc, pout = pipeline_run(p, name)
    ok = prc == 0 and frc == 0 and pout == fout
    check(name + " (pipeline)", ok, f"P_rc={prc} F_rc={frc} P={pout[:150]!r} F={fout[:150]!r}" if not ok else "")

print(f"json-flint: {passed} passed, {failed} failed")
sys.exit(1 if failed else 0)
PYEOF
