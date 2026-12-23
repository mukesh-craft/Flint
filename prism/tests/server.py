#!/usr/bin/env python3
"""Local fixture server for the Prism MVP.

This is a bootstrap oracle, not the final in-Flint test server. It serves
deterministic fixtures so fetch/render and the golden harness can run offline.
"""

import argparse
import http.server
import pathlib
import socketserver
import sys
import urllib.parse

ROOT = pathlib.Path(__file__).resolve().parent
FIXTURES = ROOT / "fixtures"


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    counter = 0

    def log_message(self, fmt, *args):
        pass

    def _send(self, status, body, content_type="text/html; charset=utf-8", headers=None):
        data = body.encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Connection", "close")
        for key, value in headers or []:
            self.send_header(key, value)
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        path = self.path.split("?", 1)[0]
        if path == "/hello":
            self._send(200, (FIXTURES / "hello.html").read_text())
        elif path == "/page":
            self._send(200, (FIXTURES / "page.html").read_text())
        elif path == "/about":
            self._send(200, "<!doctype html><title>About</title><h1>About Prism</h1><p><a href=\"/hello\">Back</a></p>")
        elif path == "/plain":
            self._send(200, "plain text fixture\n", "text/plain; charset=utf-8")
        elif path == "/large":
            self._send(200, "0123456789" * 10240, "text/plain; charset=utf-8")
        elif path == "/redirect":
            self.send_response(302)
            self.send_header("Location", "/hello")
            self.send_header("Content-Length", "0")
            self.send_header("Connection", "close")
            self.end_headers()
        elif path == "/moved":
            self.send_response(302)
            self.send_header("Location", "/dir/page")
            self.send_header("Content-Length", "0")
            self.send_header("Connection", "close")
            self.end_headers()
        elif path == "/dir/page":
            self._send(200, "<!doctype html><title>Moved</title><a href=\"next\">Next</a>")
        elif path == "/rel-redirect":
            self.send_response(302)
            self.send_header("location", "hello")
            self.send_header("Content-Length", "0")
            self.send_header("Connection", "close")
            self.end_headers()
        elif path == "/loop":
            self.send_response(302)
            self.send_header("Location", "/loop")
            self.send_header("Content-Length", "0")
            self.send_header("Connection", "close")
            self.end_headers()
        elif path == "/form":
            self._send(200, (
                "<!doctype html><title>Form</title><h1>Search</h1>"
                "<form action=\"/search\" method=\"get\">"
                "<input type=\"text\" name=\"q\" value=\"prism\">"
                "<input type=\"checkbox\" name=\"ok\" value=\"yes\" checked>"
                "<input type=\"checkbox\" name=\"skip\" value=\"no\">"
                "<input type=\"submit\" value=\"Go\"></form>"
            ))
        elif path == "/post-form":
            self._send(200, (
                "<!doctype html><title>Post Form</title><h1>Post</h1>"
                "<form action=\"/submit\" method=\"post\">"
                "<input type=\"text\" name=\"q\" value=\"prism\">"
                "<input type=\"submit\" value=\"Send\"></form>"
            ))
        elif path == "/search":
            query = urllib.parse.parse_qs(urllib.parse.urlsplit(self.path).query)
            q = query.get("q", [""])[-1]
            ok = query.get("ok", [""])[-1]
            self._send(200, f"<h1>Results</h1><p>q={q}</p><p>ok={ok}</p>")
        elif path == "/set-cookie":
            self._send(200, "<h1>Cookie set</h1><a href=\"/show-cookie\">Show cookie</a>",
                       headers=[("Set-Cookie", "session=abc123; Path=/")])
        elif path == "/cookie-scope/seed":
            tag = urllib.parse.parse_qs(urllib.parse.urlsplit(self.path).query).get("case", [""])[0]
            port = self.server.server_address[1]
            destinations = {
                "path": "/cookie-scope/check",
                "outside": "/cookie-scoped/check",
                "host": f"http://localhost:{port}/cookie-scope/check",
            }
            if tag == "post":
                self._send(200, '<form method="post" action="/cookie-scope/check">'
                           '<input name="q" value="prism"><input type="submit"></form>',
                           headers=[("Set-Cookie", "scoped=present; Path=/cookie-scope")])
            elif tag in destinations:
                self._send(302, "", headers=[
                    ("Location", destinations[tag]),
                    ("Set-Cookie", "scoped=present; Path=/cookie-scope"),
                    ("Set-Cookie", "default_path=present"),
                    ("Set-Cookie", "exact_domain=present; Domain=127.0.0.1"),
                    ("Set-Cookie", "foreign_domain=absent; Domain=localhost"),
                    ("Set-Cookie", "secure=absent; Secure"),
                    ("Set-Cookie", "deleted=old"),
                    ("Set-Cookie", "deleted=absent; Max-Age=0"),
                    ("Set-Cookie", "expired=absent; Expires=Thu, 01 Jan 1970 00:00:00 GMT"),
                ])
            else:
                self._send(400, "unknown cookie test case")
        elif path in ("/cookie-scope/check", "/cookie-scoped/check"):
            self._send(200, "cookie echo: " + self.headers.get("Cookie", "(empty)"))
        elif path == "/show-cookie":
            cookie = self.headers.get("Cookie", "")
            self._send(200, f"<h1>Cookie</h1><p>{cookie}</p>")
        elif path == "/counter":
            type(self).counter += 1
            self._send(200, f"<h1>Count {type(self).counter}</h1><a href=\"/hello\">next</a>")
        elif path == "/404":
            self._send(404, "<h1>not found</h1>")
        else:
            self._send(404, "<h1>not found</h1>")

    def do_POST(self):
        path = self.path.split("?", 1)[0]
        length = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(length).decode("utf-8", "replace")
        if path == "/submit":
            self._send(200, f"<h1>Posted</h1><p>{body}</p>")
        elif path == "/cookie-scope/check":
            self._send(200, "cookie echo: " + self.headers.get("Cookie", "(empty)"))
        else:
            self._send(404, "<h1>not found</h1>")


class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--port", type=int, default=0)
    parser.add_argument("--port-file")
    args = parser.parse_args()
    server = Server(("127.0.0.1", args.port), Handler)
    if args.port_file:
        pathlib.Path(args.port_file).write_text(str(server.server_address[1]))
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    sys.exit(main())
