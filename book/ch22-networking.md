# Chapter 22 — Networking: HTTP Clients

Programs often need data from other computers. The web's basic
conversation is simple: your program sends a **request** (an address
called a URL, plus what it wants), and a server sends back a
**response** (a number called the status, plus the content). Flint
speaks this conversation with one function pair.

**In this chapter you will learn**

- How to fetch a web page with `http_get`
- Why the status code matters more than the content
- The two safety rules: always time out, always prefer HTTPS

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

This example is compile-checked in the book's tests but not run there —
it needs the internet, which may or may not be present. With internet
it prints `1` then `1`: status 200, and a non-empty page. Run it
yourself with `./flint run` (add `--link "-lcurl"` on macOS if the
linker asks). The `15000` is a timeout in milliseconds (15 seconds) —
always give one, or a hung network hangs your program forever.

Three rules follow from the shape of this API:

1. **Check the status before using the body.** A `404` "page not found"
   is still a body — if you parse it as data, you will believe nonsense.
2. **Prefer `https://`.** The connection is encrypted and the server's
   certificate is always verified. Plain `http://` sends everything in
   the open — fine for public reads, never for secrets.
3. **Failures are values.** A bogus host gives you a failing status and
   an empty body, not a crash (the repository's HTTPS test checks
   exactly this). Handle the status, then decide.

`http_post` exists on the same runtime for sending data the other way;
response bodies are capped at 8 MiB. Building your own server or speaking
raw sockets is beyond what Flint 0.0.23 documents — this chapter covers
the client side Flint actually ships, no more.

**Watch out**

- Using the body without checking the status first.
- No timeout, or an absurdly long one — your program looks frozen.
- Treating a failed fetch (empty body) as a genuinely empty result.
- Secrets over plain `http://`.

**Exercises**

1. Run §22.1 with internet: confirm `1` and `1` in some order of your
   own checking. Then try `https://flint-gate.invalid/` and predict
   both prints before running.
2. Change the timeout to 1 millisecond. What status and prints result?
   (This one is a race by design — observe, don't memorize.)
3. Fetch a URL you control (a local dev server works) and print the
   first 40 bytes with `substring` after a 200 check.
4. Exploration: find the `http_post` pattern in the repository's HTTPS
   test, run its POST case, and report only the status.