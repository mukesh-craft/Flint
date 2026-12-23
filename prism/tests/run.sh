#!/usr/bin/env bash
# Prism MVP smoke gate: fetch/dump plus parse, style, layout, paint, links,
# title, search, width wrapping, and the interactive browse loop.
# Usage: bash prism/tests/run.sh [path/to/prism] [path/to/flintc]
set -u

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
PRISM="${1:-$ROOT/prism/prism}"
FLINTC="${2:-$ROOT/flintc}"

fail=0
ok()   { echo "ok: $1"; }
bad()  { echo "FAIL: $1"; fail=$((fail + 1)); }
expect_eq() { [ "$2" = "$3" ] && ok "$1" || bad "$1 (want [$2] got [$3])"; }
expect_rc() { [ "$2" -eq "$3" ] && ok "$1" || bad "$1 (want rc $2 got $3)"; }
contains() {
    case "$2" in
        *"$1"*) return 0 ;;
        *) return 1 ;;
    esac
}
expect_contains() {
    contains "$2" "$3" && ok "$1" || bad "$1 (missing [$2])"
}
expect_absent() {
    if contains "$2" "$3"; then bad "$1 (found [$2])"; else ok "$1"; fi
}

CURL_LIB="$(clang -print-file-name=libcurl.so 2>/dev/null || true)"
[ -f "$CURL_LIB" ] || CURL_LIB=""
if [ "$(uname -s)" = "Darwin" ] && [ -z "$CURL_LIB" ]; then
    # macOS clang -print-file-name=libcurl.so just echoes the bare name
    # (no such file), which silently dropped the link and left every
    # curl symbol undefined. Link the system libcurl by flag instead.
    CURL_LIB="-lcurl"
fi

if [ ! -x "$PRISM" ] || [ "$ROOT/prism/main.fl" -nt "$PRISM" ] \
    || [ "$ROOT/runtime/flint_net.c" -nt "$PRISM" ] || [ "$FLINTC" -nt "$PRISM" ]; then
    echo "building prism..."
    if [ -n "$CURL_LIB" ]; then
        case "$(uname -s)" in
            Darwin) CURL_LINK="$CURL_LIB" ;;  # macOS ld has no --no-as-needed
            *) CURL_LINK="-Wl,--no-as-needed $CURL_LIB" ;;
        esac
        "$FLINTC" "$ROOT/prism/main.fl" -o "$PRISM" --no-run \
            --link "$CURL_LINK" || exit 1
    else
        "$FLINTC" "$ROOT/prism/main.fl" -o "$PRISM" --no-run || exit 1
    fi
fi

TMP="$(mktemp -d)" || { echo "FAIL: mktemp failed"; exit 1; }
PORT_FILE="$TMP/port"
SERVER_PID=""
cleanup() {
    [ -n "$SERVER_PID" ] && kill "$SERVER_PID" 2>/dev/null
    rm -rf "$TMP"
}
trap cleanup EXIT

python3 "$ROOT/prism/tests/server.py" --port 0 --port-file "$PORT_FILE" &
SERVER_PID=$!
i=0
while [ "$i" -lt 100 ]; do
    [ -s "$PORT_FILE" ] && break
    sleep 0.05
    i=$((i + 1))
done
if [ ! -s "$PORT_FILE" ]; then
    echo "FAIL: fixture server did not start"
    exit 1
fi
PORT="$(cat "$PORT_FILE")"
BASE="http://127.0.0.1:$PORT"
PAGE="$ROOT/prism/tests/fixtures/page.html"
HELLO="$ROOT/prism/tests/fixtures/hello.html"

python3 -m json.tool "$ROOT/prism/tests/conformance.json" >/dev/null 2>&1 \
    && ok "conformance manifest parses" || bad "conformance manifest parses"

out="$("$PRISM" version 2>&1)"
rc=$?
expect_eq "version text" "0.2.0-mvp" "$out"
expect_rc "version exits 0" 0 "$rc"

out="$("$PRISM" fetch "$BASE/hello" 2>&1)"
rc=$?
expect_contains "fetch returns fixture body" "<h1>Hello, Prism</h1>" "$out"
expect_rc "fetch exits 0" 0 "$rc"

out="$("$PRISM" fetch "$BASE/plain" 2>&1)"
rc=$?
expect_eq "fetch returns text/plain body" "plain text fixture" "$out"
expect_rc "fetch plain exits 0" 0 "$rc"

"$PRISM" fetch "$BASE/large" > "$TMP/large.body" 2>&1
rc=$?
large_bytes=$(wc -c < "$TMP/large.body" | tr -d ' ')
expect_rc "100 KiB fetch exits 0" 0 "$rc"
expect_eq "100 KiB fetch exact byte count" "102400" "$large_bytes"

out="$("$PRISM" dump "$HELLO" 2>&1)"
rc=$?
expect_contains "dump returns local file body" "<h1>Hello, Prism</h1>" "$out"
expect_rc "dump exits 0" 0 "$rc"

out="$("$PRISM" text --width 80 "$HELLO" 2>&1)"
rc=$?
expect_contains "text prints title" "Prism MVP" "$out"
expect_contains "text prints body" "Hello, Prism" "$out"
expect_rc "text exits 0" 0 "$rc"

out="$("$PRISM" title "$PAGE" 2>&1)"
rc=$?
expect_eq "title extracts entity-decoded title" "Prism & Friends" "$out"
expect_rc "title exits 0" 0 "$rc"

out="$("$PRISM" text --width 200 "$PAGE" 2>&1)"
rc=$?
expect_contains "text decodes entities" "& < > A B." "$out"
expect_contains "text renders image alt" "[image: Prism logo]" "$out"
expect_contains "text renders input placeholder" "[input text q]" "$out"
expect_contains "text renders table cells" "Name | Value" "$out"
expect_contains "text preserves preformatted lines" "pre line 1" "$out"
expect_contains "text renders ordered lists" "1. one" "$out"
expect_absent "text hides display:none content" "hidden text must not appear" "$out"
expect_contains "text applies center alignment" "$(printf '%18s' '')centered line" "$out"
expect_contains "text applies right alignment" "$(printf '%40s' '')right line" "$out"
expect_absent "text hides display:none descendants" "hidden child must not appear" "$out"
expect_contains "text inherits bold into nested italic" "both" "$out"
expect_contains "text applies id specificity" "specificity wins" "$out"
expect_contains "text applies source-order tie-break" "source order" "$out"
expect_absent "text skips script content" "script must not render" "$out"
expect_rc "text page exits 0" 0 "$rc"

out="$("$PRISM" links "$PAGE" 2>&1)"
rc=$?
expect_contains "links lists absolute HTTP URL" "https://example.com/next" "$out"
expect_contains "links preserves mailto scheme" "mailto:dev@example.com" "$out"
expect_contains "links lists relative URL" "/about" "$out"
expect_rc "links exits 0" 0 "$rc"

out="$("$PRISM" links "$BASE/page" 2>&1)"
rc=$?
expect_contains "HTTP links resolve against origin" "$BASE/about" "$out"
expect_rc "HTTP links exits 0" 0 "$rc"

ESC=$'\x1b'
out="$("$PRISM" render --width 50 "$BASE/page" 2>&1)"
rc=$?
expect_contains "render emits ANSI" "$ESC[" "$out"
expect_contains "render paints heading" "Prism" "$out"
expect_contains "render paints link markers" "[1]" "$out"
expect_contains "render applies hex foreground" "$ESC[38;2;0;255;0m" "$out"
expect_contains "render applies named foreground" "$ESC[33m" "$out"
expect_contains "render applies hex background" "$ESC[48;2;16;16;16m" "$out"
expect_absent "render hides display:none content" "hidden text must not appear" "$out"
expect_absent "render hides display:none descendants" "hidden child must not appear" "$out"
expect_absent "render skips script content" "script must not render" "$out"
expect_rc "render exits 0" 0 "$rc"

"$PRISM" text --width 30 "$PAGE" > "$TMP/wrap.txt" 2>&1
python3 - "$TMP/wrap.txt" <<'PY'
import sys
bad = 0
for no, line in enumerate(open(sys.argv[1], encoding="utf-8"), 1):
    line = line.rstrip("\n")
    if len(line) > 30:
        print(f"FAIL: width overflow line {no}: {len(line)} chars")
        bad = 1
if not bad:
    print("ok: text wraps to requested width")
sys.exit(bad)
PY
[ $? -eq 0 ] || fail=$((fail + 1))

out="$("$PRISM" text --width 200 "$PAGE" 2>&1)"
expect_contains "text applies inline style text" "inline styled" "$out"
expect_contains "text applies short hex class text" "short hex" "$out"

out="$("$PRISM" title "$ROOT/prism/tests/fixtures/edge.html" 2>&1)"
expect_eq "title handles uppercase tags and entities" "Edge & Case" "$out"

out="$("$PRISM" text --width 200 "$ROOT/prism/tests/fixtures/edge.html" 2>&1)"
expect_contains "edge decodes numeric and named entities" "Upper & entities" "$out"
expect_contains "edge preserves unknown entities" "&bogus;" "$out"
expect_absent "edge hides class-based hidden content" "hidden edge" "$out"

out="$("$PRISM" links "$ROOT/prism/tests/fixtures/edge.html" 2>&1)"
expect_contains "base tag changes relative link resolution" "http://example.com/base/rel/page?q=1&x=2" "$out"
expect_contains "protocol-relative links inherit scheme" "http://cdn.example.com/a" "$out"

out="$("$PRISM" render --width 50 "$PAGE" 2>&1)"
expect_contains "render applies inline hex foreground" "$ESC[38;2;255;0;255m" "$out"
expect_contains "render applies short hex foreground" "$ESC[38;2;170;187;204m" "$out"
expect_contains "render inherits bold into nested italic" "$ESC[1m$ESC[3m" "$out"
expect_contains "render applies id specificity over class" "$ESC[38;2;0;255;0m" "$out"
expect_contains "render applies source-order tie-break" "$ESC[38;2;0;0;255m" "$out"
expect_contains "render applies bold" "$ESC[1m" "$out"
expect_contains "render applies italic" "$ESC[3m" "$out"
expect_contains "render applies underline" "$ESC[4m" "$out"
expect_contains "render numbers every link" "[4]" "$out"

out="$("$PRISM" render --text --width 40 "$PAGE" 2>&1)"
rc=$?
expect_absent "render --text emits no ANSI" "$ESC" "$out"
expect_rc "render --text exits 0" 0 "$rc"

out="$("$PRISM" text "file://$HELLO" 2>&1)"
rc=$?
expect_contains "text accepts file:// URLs" "Hello, Prism" "$out"
expect_rc "text file:// exits 0" 0 "$rc"

out="$("$PRISM" search Tail "$PAGE" 2>&1)"
rc=$?
expect_contains "search finds three matches" "3 match(es)" "$out"
expect_rc "search exits 0" 0 "$rc"

"$PRISM" search zzz-no-such-text "$PAGE" > "$TMP/search-none.txt" 2>&1
rc=$?
expect_rc "search miss exits 1" 1 "$rc"
expect_contains "search miss reports no matches" "(no matches)" "$(cat "$TMP/search-none.txt")"

out="$("$PRISM" fetch "http://127.0.0.1:1/" 2>&1)"
rc=$?
[ "$rc" -ne 0 ] && ok "connection failure exits nonzero" || bad "connection failure exits nonzero (got $rc)"
expect_contains "connection failure reports network error" "fetch failed" "$out"

out="$("$PRISM" fetch "$BASE/redirect" 2>&1)"
rc=$?
expect_contains "fetch follows plain-HTTP redirect" "<h1>Hello, Prism</h1>" "$out"
expect_rc "fetch redirect exits 0" 0 "$rc"

out="$("$PRISM" fetch "$BASE/rel-redirect" 2>&1)"
rc=$?
expect_contains "fetch follows relative Location header" "<h1>Hello, Prism</h1>" "$out"
expect_rc "relative redirect exits 0" 0 "$rc"

out="$("$PRISM" links "$BASE/moved" 2>&1)"
rc=$?
expect_contains "redirected pages resolve links against final URL" "$BASE/dir/next" "$out"
expect_rc "redirected page links exits 0" 0 "$rc"

out="$("$PRISM" text "$BASE/redirect" 2>&1)"
rc=$?
expect_contains "render follows plain-HTTP redirect" "Hello, Prism" "$out"
expect_rc "render redirect exits 0" 0 "$rc"

out="$("$PRISM" fetch "$BASE/loop" 2>&1)"
rc=$?
expect_rc "redirect loop exits nonzero" 1 "$rc"
expect_contains "redirect loop reports too many redirects" "too many redirects" "$out"

out="$("$PRISM" forms "$BASE/form" 2>&1)"
rc=$?
expect_contains "forms lists GET action" "form 1: get $BASE/search" "$out"
expect_contains "forms lists text field" "q=prism (text)" "$out"
expect_contains "forms lists checked checkbox" "ok=yes (checkbox, checked)" "$out"
expect_contains "forms lists unchecked checkbox" "skip=no (checkbox)" "$out"
expect_rc "forms exits 0" 0 "$rc"

out="$("$PRISM" submit 1 "$BASE/form" q=flint 2>&1)"
rc=$?
expect_contains "submit GET overrides field" "q=flint" "$out"
expect_contains "submit GET includes checked checkbox" "ok=yes" "$out"
expect_absent "submit GET excludes unchecked checkbox" "skip=no" "$out"
expect_rc "submit GET exits 0" 0 "$rc"

out="$("$PRISM" submit 1 "$BASE/post-form" q=flint 2>&1)"
rc=$?
expect_contains "submit POST sends body" "q=flint" "$out"
expect_rc "submit POST exits 0" 0 "$rc"

out="$("$PRISM" forms "$BASE/hello" 2>&1)"
expect_contains "forms reports none" "(no forms)" "$out"

out="$(printf '1\nq\n' | "$PRISM" browse "$BASE/set-cookie" 2>&1 | sed $'s/\x1b\\[[0-9;]*m//g')"
expect_contains "browse sends stored cookie" "session=abc123" "$out"

out="$("$PRISM" fetch "$BASE/cookie-scope/seed?case=path" 2>&1)"
expect_eq "redirect sends only eligible cookies including default Path" \
    "cookie echo: scoped=present; default_path=present; exact_domain=present" "$out"
out="$("$PRISM" fetch "$BASE/cookie-scope/seed?case=outside" 2>&1)"
expect_eq "cookie Path requires a directory boundary" "cookie echo: (empty)" "$out"
out="$("$PRISM" fetch "$BASE/cookie-scope/seed?case=host" 2>&1)"
expect_eq "redirect to a different host sends no stored cookies" "cookie echo: (empty)" "$out"
out="$("$PRISM" submit 1 "$BASE/cookie-scope/seed?case=post" 2>&1)"
expect_contains "same-host POST sends eligible cookies" "cookie echo: scoped=present" "$out"

out="$(printf '1\nb\nq\n' | "$PRISM" browse "$BASE/counter" 2>&1 | sed $'s/\x1b\\[[0-9;]*m//g')"
expect_contains "browse back uses cached GET" "Count 1" "$out"
expect_absent "browse back avoids refetch" "Count 2" "$out"

out="$(printf 'r\nq\n' | "$PRISM" browse "$BASE/counter" 2>&1 | sed $'s/\x1b\\[[0-9;]*m//g')"
expect_contains "browse reload bypasses cache" "Count 3" "$out"

out="$("$PRISM" fetch "$BASE/404" 2>&1)"
rc=$?
[ "$rc" -ne 0 ] && ok "404 exits nonzero" || bad "404 exits nonzero (got $rc)"
expect_contains "404 reports status" "HTTP status 404" "$out"

for cmd in fetch dump render text links title browse; do
    out="$("$PRISM" "$cmd" 2>&1)"
    rc=$?
    expect_rc "$cmd without arguments exits 2" 2 "$rc"
done
out="$("$PRISM" search only-one-arg 2>&1)"
rc=$?
expect_rc "search without page exits 2" 2 "$rc"

out="$("$PRISM" dump "$TMP/does-not-exist.html" 2>&1)"
rc=$?
[ "$rc" -ne 0 ] && ok "missing dump file exits nonzero" || bad "missing dump file exits nonzero (got $rc)"

out="$("$PRISM" render "$TMP/does-not-exist.html" 2>&1)"
rc=$?
[ "$rc" -ne 0 ] && ok "missing render file exits nonzero" || bad "missing render file exits nonzero (got $rc)"

out="$("$PRISM" render "$BASE/404" 2>&1)"
rc=$?
[ "$rc" -ne 0 ] && ok "render 404 exits nonzero" || bad "render 404 exits nonzero (got $rc)"

out="$("$PRISM" no-such-command 2>&1)"
rc=$?
expect_rc "unknown command exits 2" 2 "$rc"

printf '1\nb\nf\nq\n' | "$PRISM" browse --width 40 "$BASE/page" > "$TMP/browse.txt" 2>&1
rc=$?
expect_rc "browse piped session exits 0" 0 "$rc"
about_hits=$(grep -c "$BASE/about" "$TMP/browse.txt" || true)
[ "$about_hits" -ge 2 ] && ok "browse follows, goes back, and forward" \
    || bad "browse follows, goes back, and forward (about hits=$about_hits)"
expect_contains "browse prints prompt" "prism>" "$(cat "$TMP/browse.txt")"
expect_contains "browse prints link footer" "link(s)]" "$(cat "$TMP/browse.txt")"

printf '4\nq\n' | "$PRISM" browse --width 40 "$BASE/page" > "$TMP/browse-mailto.txt" 2>&1
rc=$?
expect_rc "browse mailto session exits 0" 0 "$rc"
expect_contains "browse refuses mailto links" "cannot open mailto:dev@example.com" "$(cat "$TMP/browse-mailto.txt")"

printf 's\nTail\nq\n' | "$PRISM" browse --width 40 "$BASE/page" > "$TMP/browse-search.txt" 2>&1
rc=$?
expect_rc "browse search session exits 0" 0 "$rc"
expect_contains "browse searches page text" "3 match(es)" "$(cat "$TMP/browse-search.txt")"

printf 'u\n%s/hello\nq\n' "$BASE" | "$PRISM" browse --width 40 "$BASE/page" > "$TMP/browse-url.txt" 2>&1
rc=$?
expect_rc "browse URL session exits 0" 0 "$rc"
expect_contains "browse opens a typed URL" "$BASE/hello" "$(cat "$TMP/browse-url.txt")"

printf '' | "$PRISM" browse --width 40 "$BASE/page" > "$TMP/browse-eof.txt" 2>&1
rc=$?
expect_rc "browse handles EOF" 0 "$rc"

bash "$ROOT/prism/tests/golden.sh" "$PRISM" || fail=$((fail + 1))

echo "prism-mvp: failures=$fail"
[ "$fail" -eq 0 ]
