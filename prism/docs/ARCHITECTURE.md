# Prism architecture — MVP

The target pipeline is defined in `../../memory.md`:

```text
URL -> fetch -> HTML bytes -> tokenize -> DOM arena
                                  |
                                  +--> CSS parse -> cascade -> styled tree
                                                                 |
                                                                 v
                                                        box tree -> layout
                                                                 |
                                                                 v
                                                    display list -> paint
                                                                 |
                                                                 v
                                                    ANSI cell buffer -> frame
```

The current MVP implements a streaming version of that pipeline without a DOM
arena or box tree:

```text
argv -> CLI -> load_target (file:// or HTTP(S))
             -> render_html (tree-lite tokenizer + style stack)
             -> CSS subset + inline styles
             -> flow/pre layout for terminal width
             -> ANSI paint / plain text
             -> links, title, search, history, browse
```

## Components in `main.fl`

<!-- coderabbit-ai-generated:v1 -->

<!-- coderabbit-ai-generated-section:v1:559e98a339e69f52ff8eef138b144716ce2625530bbb7bb1ecc8ed6027f7096c -->

| Area | What exists |
|---|---|
| CLI | `fetch`, `dump`, `text`, `render`, `links`, `title`, `search`, `forms`, `submit`, `browse`, `version`, `help` |
| Loading | Local paths, `file://`, HTTP(S) through `flint_http_get`/`flint_http_post`; 15s timeout, up to five redirects, 8 MiB runtime cap, in-memory GET cache |
| Tokenizer | Comments, doctype, start/end tags, attributes, raw script/style/svg skipping, entity decoding, `<base>` |
| Style | Tag/class/id matching, inline style overrides, named/hex/short-hex colors, bold/italic/underline, background, `display:none`, `visibility:hidden`, `white-space:pre` |
| Layout | Block flow, word wrap by terminal cell width, left/center/right text alignment, headings, lists, blockquote, `<pre>`, simple tables, image alt text, input placeholders |
| Paint | ANSI truecolor/named colors, reset handling, plain-text mode, title/header/rule/footer |
| Navigation | Link collection with resolved URLs and page line numbers, in-memory back/forward history, `browse` loop |
| Search | Case-insensitive rendered-text search with context snippets |
| Forms/cookies | Form/field collection, GET and urlencoded POST submission, `name=value` overrides, cookies scoped to the issuing host |

<!-- /coderabbit-ai-generated:v1 -->

## Why streaming

The parser emits text as tags are seen and keeps a style stack for open
elements. This is enough for the supported subset and keeps memory bounded,
but it is not a full HTML tree builder. It cannot reconstruct misnested
markup, run the full CSS cascade (`!important`, media queries), or support
layout that needs sibling/parent geometry. Those are explicit future work,
not hidden claims.

## Seams

- **CLI contract.** The command names and exit codes are the harness surface.
- **Fetch boundary.** `flint_http_get(url, timeout_ms)` owns the network
  buffer; Prism copies and frees it. HTTPS goes through libcurl with
  certificate verification; plain HTTP uses the runtime socket path. The AOT
  build must link libcurl (the harness adds it when present). Redirects are
  resolved up to five hops and the final URL becomes the document base.
- **Fixture oracle.** `tests/server.py` is bootstrap glue, not the engine.
- **Golden oracle.** `tests/golden.sh` requires one exact-byte `.dump` per
  `.html` fixture. New fixtures fail the gate until their dump is added.
- **Measurement seam.** `bench/run.sh` emits JSONL. It currently measures the
  fetch path only; parse/layout/paint/frame metrics are future work.
- **Friction ledger.** Flint workarounds are recorded as `PRISM-PAIN-###` in
  `../../memory.md`.

## Phase gates

| phase | state | gate |
|---|---|---|
| P0 / PRISM-1 | complete | `tests/run.sh` + `tests/golden.sh`; baseline JSONL; docs |
| P1 / PRISM-2 | partial | streaming tokenizer, entities, text extraction; no DOM arena or external html5lib/WPT subset |
| P2 / PRISM-3 | partial | CSS subset with specificity/source-order/inheritance, terminal layout, ANSI paint, 3 goldens; no `!important`/media queries, flex/grid, or 20-page corpus |
| P3 / PRISM-4 | partial | HTTP/TLS, redirects, links, in-memory history, simple tables, basic forms, cookies, GET cache; no images, multipart, SQLite |
| P4 / PRISM-5 | not started | fuzzing, sanitizer matrix, isolation, cross-platform |
| P5 / PRISM-6 | not started | extensions, reader mode, LSP/formatter, packages |
| P6 / PRISM-7/10 | not started | tuning, comparisons, ecosystem run, final report |

## Current limits

- No JavaScript engine, full HTML5 tree construction, or external conformance pass.
- `text-align: left/center/right` is applied per line; tables/lists are simple. No `!important` or media-query cascade.
<!-- coderabbit-ai-generated:v1 -->

<!-- coderabbit-ai-generated-section:v1:c13713e1ddd13e41788f606609b4e3ebd4206a8180359cca35863ce552256b12 -->

- Redirects are followed up to five, with cookie selection for each destination.
- The bounded cookie jar is in memory and scoped to the issuing host. The runtime checks
  Path, Secure, and expiry; Domain cannot extend scope to another host.
- History and the GET cache are per-process and in memory. Forms are text/checkbox/radio only; no multipart/select/textarea.

<!-- /coderabbit-ai-generated:v1 -->
- The fixture server is Python bootstrap code.
- ASan was run with leak detection disabled on the main render paths; this is
  not a leak-clean or fuzz-clean claim.
