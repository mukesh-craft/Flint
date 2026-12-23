# Flint Prism — terminal browser MVP

Prism is a terminal-first browser written in Flint. It fetches HTTP(S) or
reads local files, parses a practical HTML/CSS subset, lays the document out
for a terminal width, paints ANSI styles, extracts links, searches text, and
provides an interactive browse loop. Current version: `0.2.0-mvp`.

## Status

- `PRISM-1` (P0 scaffold) is complete. The P1-P3 work is a deliberately
  bounded MVP, not a claim that those phases are complete.
- The local gate passes 126 checks plus 3 exact-byte goldens (129 `ok:` lines):
  `prism-mvp: failures=0`, `prism-golden: checked=3 failures=0`.
- Clean `bash build.sh` completed on Termux (compiler, driver, runtime, and
  `flint_std.o` built).
- ASan (leak detection disabled) is clean on `text`, `render`, `links`, the
  CSS fixtures, forms, cookies, cache, and a scripted `browse` session.
- Live HTTPS fetch and text rendering of `https://example.com/` passed on
  2026-11-02 (200, 577-byte body), including the `http://` → `https://`
  redirect. This is network-dependent and is not part of the offline gate.
- No external HTML5, URL, or CSS conformance suite has been run. The
  manifest records that honestly.

## Build

```sh
CURL_LIB="$(clang -print-file-name=libcurl.so 2>/dev/null || true)"
if [ -f "$CURL_LIB" ]; then
    ./flintc prism/main.fl -o prism/prism --no-run \
        --link "-Wl,--no-as-needed $CURL_LIB"
else
    ./flintc prism/main.fl -o prism/prism --no-run
fi
```

The libcurl link is what makes HTTPS work in an AOT binary; without it,
HTTPS reports a network/TLS error. The test harness adds the link
automatically when it finds `libcurl.so`, and rebuilds Prism when `main.fl`,
`runtime/flint_net.c`, or `flintc` is newer than the binary.

## Commands

| Command | Purpose |
|---|---|
| `prism fetch <url>` | Write the HTTP(S) response body to stdout. 15s timeout, follows up to five redirects, HTTPS certificate verification, 8 MiB cap. |
| `prism dump <path>` | Write a local file to stdout. |
| `prism text <target>` | Render plain text, stripping ANSI. |
| `prism render <target>` | Render with ANSI styles. `--text` is equivalent to `text`. |
| `prism links <target>` | List links with page line numbers and resolved URLs. |
| `prism title <target>` | Print the document title. |
| `prism search <term> <target>` | Search rendered text case-insensitively; exit 1 on no match. |
| `prism forms <target>` | List collected forms, methods, actions, fields, and checked state. |
| `prism submit <n> <target> [name=value ...]` | Submit form `n` as GET or urlencoded POST, with optional field overrides. |
| `prism browse <target>` | Interactive terminal browser with history, search, cookies, and cache. |
| `prism version` / `prism help` | Version and usage. |

`<target>` is an `http://`, `https://`, `file://`, or local path. Width comes
from `--width N`, then `COLUMNS`, then 80. A typical run is:

```sh
./prism/prism render --width 100 https://example.com/
./prism/prism browse prism/tests/fixtures/page.html
```

`browse` commands: a link number, `l` (list links), `b` (back), `f`
(forward), `r` (reload, bypassing cache), `s` (search), `t` (title), `x`
(forms), `u` (open URL), `q` (quit), `h` (help). Cookies persist in memory
for the browse session; GET responses are cached in memory.

## Test

```sh
bash prism/tests/run.sh ./prism/prism ./flintc
bash prism/tests/golden.sh ./prism/prism
```

`run.sh` starts the Python fixture server on an ephemeral port and covers
fetch, dump, text, render, title, links, search, wrapping, forms, GET/POST
submission, cookies, cache, browse navigation/search/URL/EOF, error paths,
`file://`, and the golden harness. The server also exposes `/plain`, `/large`
(100 KiB), `/redirect` (302), `/rel-redirect` (relative Location), `/moved`
(final-URL link resolution), `/loop` (redirect loop), `/form`, `/post-form`,
`/search`, `/set-cookie`, `/show-cookie`, `/counter`, and `/404`.

## Benchmark

```sh
bash prism/bench/run.sh ./prism/prism > prism/bench/baseline.jsonl
```

The default is 5 iterations. Each JSONL row records timestamp, command,
fixture, iteration, wall time, and exact body bytes. The current baseline
is 5 local fetches of the 108-byte fixture (roughly 23-32 ms on this
device). This measures the fetch seam, not parse/layout/paint.

## Layout

```text
prism/
  flint.toml              # package metadata; dependencies stay empty
  main.fl                 # engine and CLI in one file
  tests/
    server.py             # bootstrap fixture server (Python)
    fixtures/             # hello.html, page.html, edge.html
    golden/               # exact-byte dumps for every fixture
    golden.sh             # golden harness; new fixtures need a .dump
    conformance.json      # suites and their honest status
    run.sh                # 126-check MVP gate (+3 goldens)
  bench/
    run.sh                # JSONL baseline generator (default 5)
    baseline.jsonl        # current 5-row baseline
  docs/
    ARCHITECTURE.md       # current pipeline, seams, and limits
```

## Limits

- No JavaScript engine, DOM arena, or full HTML5 tree construction. The parser is a
  streaming, tree-lite tokenizer: tags emit immediately and a style stack
  tracks open elements. Malformed and unclosed markup is tolerated but not
  reconstructed like a browser DOM.
- CSS is a subset: tag/class/id selectors, inline styles, named/hex/short-hex
  colors, background, bold, italic, underline, `display:none`,
  `visibility:hidden`, and `white-space:pre`. Rules are applied in
  specificity order with source-order tie-breaks, and text styles inherit
  through nested elements. There is no `!important`, media-query, flex/grid,
  margin/padding, or box-model engine. `text-align: left/center/right` is
  applied per rendered line.
- Tables, lists, blockquotes, headings, `<pre>`, image alt text, and input
  placeholders are intentionally simple. No images are decoded.
<!-- coderabbit-ai-generated:v1 -->

<!-- coderabbit-ai-generated-section:v1:fae3868f6327e28dc65a4cb5a4ba3fea76db5386cfb5911e8c33f99bc62a00e5 -->

- Forms support text/hidden/checkbox/radio inputs, GET and urlencoded POST,
  and `name=value` overrides. There is no `<select>`, `<textarea>`, file
  upload, multipart, or submit-button routing. The bounded, in-memory cookie
  jar keeps cookies on the issuing host and checks Path, Secure, and expiry
  on every request. Domain cannot extend a cookie to other hosts. Absolute
  expiry needs libcurl; builds without it discard cookies with Expires unless
  Max-Age supplies their lifetime. There is no SameSite policy.
  The GET cache has no revalidation, ETag, or persistence. There are no tabs
  or SQLite persistence; history, cookies, and cache live for one process.
- Redirects are followed up to five on both plain HTTP and HTTPS. Each hop
  selects cookies for its own destination.

<!-- /coderabbit-ai-generated:v1 -->
- HTTPS requires libcurl at link time; the offline gate does not require
  network access.
- The fixture server is Python bootstrap glue; the L4 server is future work.
- Run scripts with `bash`; `/usr/bin/env` shebangs are not guaranteed on
  Termux.
