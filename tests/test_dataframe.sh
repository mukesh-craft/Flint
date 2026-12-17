#!/usr/bin/env bash
# Gate: the pure-Flint DataFrame library (std/dataframe.fl).
#
# Contract under test:
#   * tests/t_dataframe.fl exercises builders, CSV/JSON IO, transforms,
#     expressions, group-by, joins, reshapes, statistics and Series; its
#     stdout is compared byte-for-byte in AOT (-o, run twice: the build run
#     and a rerun of the kept artifact) and JIT modes;
#   * file round-trips through df_write_csv/df_read_csv and
#     df_write_json/df_read_json agree;
#   * misuse fails loudly at runtime: unknown column, ragged CSV,
#     unterminated quote, empty CSV, missing file, expression division by
#     zero and unknown expression column all panic with a "df:" message
#     and a non-zero exit (never a silent wrong answer, never a hang).
#
# Usage: bash tests/test_dataframe.sh [path/to/flintc]   (default: ./flintc)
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
T="$(mktemp -d "$_TMPBASE/flint-df.XXXXXX" 2>/dev/null || echo "$_TMPBASE/flint-df.$$")"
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

check_yes() { # $1=description $2=yes/no
    if [ "$2" = "yes" ]; then pass=$((pass+1));
    else fail=$((fail+1)); echo "FAIL: $1"; fi
}

want="$(cat <<'EOF'
2
amy
25
red
name | age | team
-----+-----+-----
amy  |  31 | red 
bob  |  25 | red 
4
i64
bool
1
1
bob
amy
1
amy
dan
2
dan
bob
name,score
name,age,score
name,years,score,active
2
99
3
3
cy
3
2
0
4
2
1
amy
1
cy
2
2
bob
dan
2
3
32
1
i64
bob!
19
3
AMY
31
1
-31
1
4
dan
1
x,y
he said "hi"
2
2
1
2
1
31
bool
1
bob
5.4
2.5
27
2
10
3.20936
2
7
-1.05
1
2
LA
10
3.25
2
17
NYC
1
27
5
2
3
3
100
5
1
6
1
9
10
6
5
4
10
10
qty
10
price
2.5
2
3
a
x
2
10
str
99
NY
8
4
8
count
5
2
10
city,apple,pear
7
5
1
5
3
4.33333
13
3
5
2
3
b
2
qty
27
5
9
1
40000
1980000
49.5
28.8663
60000
29400
5940000
40000
1980000
49.5
28.8663
3
1
5
-2.55
2.6
HI
END
2
3
0
1
1
1
1
0
3
4
5
2
-1
1
1
-8
1
-3
1
5
0.568627
1
3.275
1
1
2
0
1
1
0
0
1
1
2
1
40
1
0
0
1
3
1
-3
Hi
-1.73205
nan
2
7
1
0
4 rows x 4 cols
x: i64, nulls=1
y: f64, nulls=1
z: i64, nulls=0
s: str, nulls=0
1
1
0
4
20
2
2
-3
99
99
1
i64
2.5499999999999998
xx,y,zz,s
dataframe-ok
EOF
)"

FIX="$REPO/tests/t_dataframe.fl"

# 1. One-command AOT: builds, runs once, keeps the executable.
if ! out="$(with_timeout 600 "$FLINTC" --lib-path "$REPO" "$FIX" -o "$T/df.bin" 2>"$T/build.log")"; then
    echo "FAIL: dataframe fixture did not compile (AOT)"; cat "$T/build.log"; exit 1
fi
check "AOT dataframe output (-o runs it)" "$want" "$out"
check "AOT dataframe executable remains" "yes" \
    "$(test -x "$T/df.bin" && echo yes || echo no)"
out="$("$T/df.bin" 2>"$T/run.err")"
check "AOT dataframe output (rerun)" "$want" "$out"

# 2. The JIT path produces the same answer.
out="$(with_timeout 300 "$FLINTC" --lib-path "$REPO" "$FIX" 2>"$T/jit.err")"
check "JIT dataframe output" "$want" "$out"

# 3. File round-trips through CSV and JSON on disk.
cat > "$T/files.fl" <<EOF
import "std.dataframe"

fn main() -> i64 {
    df = df_from_csv_text("name,age\namy,31\nbob,25\n")
    print(df_write_csv(df, "$T/out.csv"))
    print(df_write_json(df, "$T/out.json"))
    a = df_read_csv("$T/out.csv")
    print(df_nrows(a))
    print(df_get_str(a, 1, "name"))
    print(df_get_i64(a, 0, "age"))
    df_free(a)
    b = df_read_json("$T/out.json")
    print(df_nrows(b))
    print(df_get_str(b, 0, "name"))
    print(df_dtype_str(b, "age"))
    df_free(b)
    df_free(df)
    print("files-ok")
    0
}
EOF
want_files="0
0
2
bob
31
2
amy
i64
files-ok"
out="$(with_timeout 300 "$FLINTC" --lib-path "$REPO" "$T/files.fl" 2>"$T/files.err")"
check "file round-trip output (JIT)" "$want_files" "$out"
if ! out="$(with_timeout 600 "$FLINTC" --lib-path "$REPO" "$T/files.fl" -o "$T/files.bin" 2>"$T/files-build.log")"; then
    echo "FAIL: file round-trip fixture did not compile (AOT)"; cat "$T/files-build.log"; exit 1
fi
check "file round-trip output (AOT)" "$want_files" "$out"

# 4. Misuse panics loudly: compile succeeds, run fails with a df: message.
err_case() { # $1=label $2=body $3=expected-substring
    cat > "$T/err.fl" <<EOF
import "std.dataframe"

fn main() -> i64 {
$2
    print("should-not-reach")
    0
}
EOF
    with_timeout 120 "$FLINTC" --lib-path "$REPO" "$T/err.fl" >"$T/err.out" 2>"$T/err.err"
    rc=$?
    if [ "$rc" -eq 0 ]; then
        fail=$((fail+1)); echo "FAIL: $1 (exit 0, expected panic)"; return
    fi
    if grep -q "should-not-reach" "$T/err.out"; then
        fail=$((fail+1)); echo "FAIL: $1 (ran past the loud failure)"; return
    fi
    check_yes "$1 reports: $3" "$(grep -qF -- "$3" "$T/err.err" && echo yes || echo no)"
}

err_case "unknown column" \
'    df = df_from_csv_text("a\n1\n")
    print(df_get_i64(df, 0, "nope"))' \
"no column named 'nope'"

err_case "ragged csv" \
'    df = df_from_csv_text("a,b\n1\n")' \
"row 2 has 1 fields"

err_case "unterminated quote" \
'    df = df_from_csv_text("a\n\"x\n")' \
"unterminated quoted field"

err_case "empty csv" \
'    df = df_from_csv_text("")' \
"empty input"

err_case "missing file" \
"    df = df_read_csv(\"$T/definitely-missing.csv\")" \
"cannot open"

err_case "expression division by zero" \
'    df = df_from_csv_text("qty\n4\n")
    f = df_filter_expr(df, "qty / 0 > 1")' \
"division by zero"

err_case "expression unknown column" \
'    df = df_from_csv_text("qty\n4\n")
    f = df_filter_expr(df, "nope > 1")' \
"no column named 'nope'"

echo "dataframe: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
