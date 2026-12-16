# Chapter 22 — Networking: HTTP clients

> **Review first (from memory):**
> 1. `sqlite_exec` success = ? Failure query = ?
> 2. Copy a cell before what?
> 3. NULL from SQLite reads as?

**Must know**

- `http_get(url, timeout_ms)` returns the body string; `http_status()` reports the HTTP status code.
- HTTPS verification is always on; response bodies are capped at 8 MiB.
- A status of 200 means success — everything else is a failure you handle, including total network failure (status `0`-style handling via the error flag).

**Key terms**

| Term | Meaning |
|---|---|
| Client | Your program asking a server for something |
| URL | The address it asks, e.g. `https://example.com/` |
| Status code | Server's numeric answer (`200` = OK) |
| HTTPS | HTTP over TLS encryption with certificate verification |

## 22.1 Fetching a page

```flint-compile
// linkflags: -lcurl
fn main() -> i64 {
    body = http_get("https://example.com/", 15000)
    print(if http_status() == 200 { 1 } else { 0 })
    print(if str_length(body) > 0 { 1 } else { 0 })
    str_free(body)
    0
}
```

This block is **compile-verified but not run-verified** in the book's test
harness (network access varies): with internet it prints `1` then `1` —
status 200 and a non-empty body. Run it yourself with `flint run` (add
`--link "-lcurl"` on macOS if the linker asks). The timeout argument is
milliseconds; 15000 = 15 seconds, matching the repo's HTTPS gate
(`tests/t_https.fl`, which also checks that a bogus host fails cleanly
with a status, not a crash).

Design rules that follow from the API shape:

- **Check status before using the body** — a 404 page is still a body.
- **Timeouts are mandatory** — always pass one; networks hang.
- **Prefer HTTPS** — verification is always on in this runtime; plaintext
  `http://` sends data unencrypted (fine for public reads, never for secrets).
- `http_post` exists on the same runtime (see `tests/test_https.sh` for
  the exact patterns) — same status-first discipline applies.

A full networking stack (your own server, sockets programming) is beyond
0.0.23's documented surface — this chapter covers the client side Flint
actually ships, honestly scoped.

**Common traps**

- Using the body without checking `http_status()` (error pages parse as "data").
- No timeout (or absurdly long) — your program appears hung.
- Treating a failed fetch (empty body) as an empty *result set* — check status/flag first.
- Sending secrets over `http://`.

**Practice**

1. Run §22.1 with internet: confirm `1`/`1`. Then try `https://flint-gate.invalid/` — predict both prints, then run.
2. Change the timeout to 1 millisecond. What status/prints result? (Race by design — observe, don't assert.)
3. Fetch a URL you control (a local dev server if you have one) and print the first 40 bytes via `substring`.
4. `http_post` exploration (ungraded): read `tests/test_https.sh`, run its POST case on the gate device pattern, report status only.

**30-second recall**

1. `http_get` returns what two things (and where's the second)?
2. Timeout units and why mandatory?
3. Status check order vs body use?