#!/usr/bin/env bash
# Gate: --strict-agent, the agent build mode.
#
# Contract under test:
#   * a clean program compiles and runs unchanged under --strict-agent;
#   * W0001 (unused) and W0002 (written-only) are errors, not warnings,
#     and fail the build; without the flag they stay warnings (rc 0);
#   * --unsafe is rejected with --strict-agent in either flag order, and
#     --no-warn-unused is rejected outright; --unsafe alone still works;
#   * extern "C" blocks are parse errors (E0335) under --strict-agent
#     and compile normally without it;
#   * python blocks are parse errors (E0336) under --strict-agent;
#   * the JSON diagnostic stream carries level=error plus the flat
#     file/line/column/suggestion fields agents consume;
#   * --help documents the mode.
#
# Usage: bash tests/test_strict_agent.sh [path/to/flintc]  (default: ./flintc)
set -u
FLINTC="${1:-./flintc}"
_TMPBASE="${TMPDIR:-/tmp}"
T="$(mktemp -d "$_TMPBASE/flint-strict.XXXXXX" 2>/dev/null || echo "$_TMPBASE/flint-strict.$$")"
trap 'rm -rf "$T"' EXIT
pass=0; fail=0

check_yes() { # $1=description $2=yes/no
    if [ "$2" = "yes" ]; then pass=$((pass+1));
    else fail=$((fail+1)); echo "FAIL: $1"; fi
}

cat > "$T/clean.fl" <<'EOF'
fn main() {
    print(42)
}
EOF
cat > "$T/unused.fl" <<'EOF'
fn main() {
    x = 5
    print(1)
}
EOF
cat > "$T/dead.fl" <<'EOF'
fn main() {
    mut y = 2
    y = 3
    print(1)
}
EOF
cat > "$T/extern.fl" <<'EOF'
extern "C" {
    fn puts(s: ptr) -> i64
}
fn main() {
    print(7)
}
EOF
cat > "$T/python.fl" <<'EOF'
fn main() {
    python { "x = 1" }
    print(9)
}
EOF

# 1. Clean program: strict mode changes nothing.
out="$("$FLINTC" --strict-agent "$T/clean.fl" 2>"$T/clean.err")"; rc=$?
check_yes "clean program runs under --strict-agent" "$([ $rc -eq 0 ] && [ "$out" = "42" ] && echo yes || echo no)"

# 2. W0001/W0002: errors under strict, warnings (rc 0) without it.
"$FLINTC" --strict-agent "$T/unused.fl" >"$T/u.out" 2>"$T/u.err"; rc=$?
check_yes "W0001 fails the strict build" "$([ $rc -ne 0 ] && echo yes || echo no)"
check_yes "W0001 is an error under strict" "$(grep -q "error\[W0001\]: unused variable 'x'" "$T/u.err" && echo yes || echo no)"
"$FLINTC" "$T/unused.fl" >"$T/u2.out" 2>"$T/u2.err"; rc=$?
check_yes "W0001 stays a warning (rc 0) without strict" "$([ $rc -eq 0 ] && grep -q "warning\[W0001\]" "$T/u2.err" && echo yes || echo no)"
"$FLINTC" --strict-agent "$T/dead.fl" >"$T/d.out" 2>"$T/d.err"; rc=$?
check_yes "W0002 fails the strict build as an error" "$([ $rc -ne 0 ] && grep -q "error\[W0002\]: variable 'y' is assigned but never read" "$T/d.err" && echo yes || echo no)"
"$FLINTC" "$T/dead.fl" >"$T/d2.out" 2>"$T/d2.err"; rc=$?
check_yes "W0002 stays a warning (rc 0) without strict" "$([ $rc -eq 0 ] && grep -q "warning\[W0002\]" "$T/d2.err" && echo yes || echo no)"

# 3. Flag conflicts are order-independent; --unsafe alone still works.
"$FLINTC" --strict-agent --unsafe "$T/clean.fl" >"$T/c.out" 2>"$T/c.err"; rc=$?
check_yes "--strict-agent --unsafe rejected" "$([ $rc -ne 0 ] && grep -q -e "--strict-agent rejects --unsafe" "$T/c.err" && echo yes || echo no)"
"$FLINTC" --unsafe --strict-agent "$T/clean.fl" >"$T/c.out" 2>"$T/c.err"; rc=$?
check_yes "--unsafe --strict-agent rejected (order-free)" "$([ $rc -ne 0 ] && grep -q -e "--strict-agent rejects --unsafe" "$T/c.err" && echo yes || echo no)"
"$FLINTC" --strict-agent --no-warn-unused "$T/clean.fl" >"$T/c.out" 2>"$T/c.err"; rc=$?
check_yes "--strict-agent --no-warn-unused rejected" "$([ $rc -ne 0 ] && grep -q -e "--strict-agent rejects --no-warn-unused" "$T/c.err" && echo yes || echo no)"
out="$("$FLINTC" --unsafe "$T/clean.fl" 2>/dev/null)"; rc=$?
check_yes "--unsafe alone still works" "$([ $rc -eq 0 ] && [ "$out" = "42" ] && echo yes || echo no)"

# 4. Escape-hatch syntax: rejected under strict, normal without it.
"$FLINTC" --strict-agent "$T/extern.fl" >"$T/e.out" 2>"$T/e.err"; rc=$?
check_yes "extern block is E0335 under strict" "$([ $rc -ne 0 ] && grep -q "error\[E0335\]" "$T/e.err" && echo yes || echo no)"
out="$("$FLINTC" "$T/extern.fl" 2>/dev/null)"; rc=$?
check_yes "extern block compiles without strict" "$([ $rc -eq 0 ] && [ "$out" = "7" ] && echo yes || echo no)"
"$FLINTC" --strict-agent "$T/python.fl" >"$T/p.out" 2>"$T/p.err"; rc=$?
check_yes "python block is E0336 under strict" "$([ $rc -ne 0 ] && grep -q "error\[E0336\]" "$T/p.err" && echo yes || echo no)"

# 5. JSON stream: strict W0001 is level=error with the flat agent fields.
"$FLINTC" --strict-agent --error-format json "$T/unused.fl" >"$T/j.out" 2>"$T/j.err"; rc=$?
check_yes "JSON strict build fails" "$([ $rc -ne 0 ] && echo yes || echo no)"
check_yes "JSON carries level error + code W0001" "$(grep -q '"level":"error"' "$T/j.err" && grep -q '"code":"W0001"' "$T/j.err" && echo yes || echo no)"
check_yes "JSON carries flat file/line/column" "$(grep -q "\"file\":\"$T/unused.fl\"" "$T/j.err" && grep -q '"line":2' "$T/j.err" && grep -q '"column":6' "$T/j.err" && echo yes || echo no)"
check_yes "JSON carries suggestion" "$(grep -q '"suggestion":"if this is intentional' "$T/j.err" && echo yes || echo no)"

# 6. The mode is documented where agents look first.
check_yes "--help documents --strict-agent" "$("$FLINTC" --help 2>&1 | grep -q -- "--strict-agent" && echo yes || echo no)"

echo "strict-agent: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
