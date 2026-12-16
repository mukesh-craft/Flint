#!/usr/bin/env python3
"""Protocol-level LSP client for the gate.

Drives the real server binary over stdio with real JSON-RPC framing: this is
the only test that proves the wire contract end to end (unit tests inside the
crate never touch the process boundary, and a server that mis-frames hangs a
real editor).
"""

import json
import os
import subprocess
import sys
import tempfile
import time

SERVER = sys.argv[1]
FLINTC = sys.argv[2]
URI = "file:///gate/probe.fl"

BROKEN = 'fn main() {\n    nope_undefined()\n}\n'
CLEAN = (
    "# Adds two numbers.\n"
    "fn add(a: i64, b: i64) -> i64 {\n"
    "    return a + b\n"
    "}\n"
    "\n"
    "fn main() {\n"
    "    print(add(1, 2))\n"
    "    print(add(20, 22))\n"
    "}\n"
)

results = []


def check(name, ok, detail=""):
    results.append((name, ok, detail))
    print(("PASS " if ok else "FAIL ") + name + ((" — " + detail) if detail and not ok else ""))


class Client:
    def __init__(self, env_extra=None):
        env = dict(os.environ)
        env["FLINT_LSP_FLINTC"] = FLINTC
        if env_extra:
            env.update(env_extra)
        self.p = subprocess.Popen(
            [SERVER], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.PIPE, env=env)
        self.next_id = 0

    def send(self, payload):
        body = json.dumps(payload).encode()
        self.p.stdin.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
        self.p.stdin.flush()

    def request(self, method, params, timeout=25):
        self.next_id += 1
        rid = self.next_id
        self.send({"jsonrpc": "2.0", "id": rid, "method": method, "params": params})
        deadline = time.time() + timeout
        while time.time() < deadline:
            msg = self.read_message(timeout=max(0.2, deadline - time.time()))
            if msg is None:
                continue
            if msg.get("id") == rid:
                return msg
        return None

    def notify(self, method, params):
        self.send({"jsonrpc": "2.0", "method": method, "params": params})

    def read_message(self, timeout=25):
        deadline = time.time() + timeout
        header = b""
        while b"\r\n\r\n" not in header:
            if time.time() > deadline:
                return None
            ch = self.p.stdout.read(1)
            if not ch:
                return None
            header += ch
        length = None
        for line in header.decode(errors="replace").split("\r\n"):
            if line.lower().startswith("content-length:"):
                length = int(line.split(":", 1)[1].strip())
        if length is None:
            return None
        body = b""
        while len(body) < length:
            chunk = self.p.stdout.read(length - len(body))
            if not chunk:
                return None
            body += chunk
        return json.loads(body.decode())

    def wait_diagnostics(self, uri, timeout=40):
        deadline = time.time() + timeout
        while time.time() < deadline:
            msg = self.read_message(timeout=max(0.2, deadline - time.time()))
            if msg and msg.get("method") == "textDocument/publishDiagnostics":
                if msg["params"]["uri"] == uri:
                    return msg["params"]["diagnostics"]
        return None

    def close(self):
        try:
            self.request("shutdown", None, timeout=5)
            self.notify("exit", None)
        except Exception:
            pass
        try:
            self.p.wait(timeout=5)
        except Exception:
            self.p.kill()


def main():
    c = Client()
    from urllib.parse import quote as _quote
    _root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    root_uri = "file://" + _quote(_root)
    init = c.request("initialize", {"processId": None, "rootUri": root_uri,
                                    "capabilities": {},
                                    "workspaceFolders": [{"uri": root_uri, "name": "Flint"}]})
    check("initialize responds", init is not None and "result" in (init or {}))
    caps = (init or {}).get("result", {}).get("capabilities", {})
    for cap in ("hoverProvider", "definitionProvider", "referencesProvider", "documentSymbolProvider",
                "documentHighlightProvider", "workspaceSymbolProvider",
                "documentFormattingProvider", "codeActionProvider", "foldingRangeProvider",
                "renameProvider", "inlayHintProvider"):
        check("capability %s advertised" % cap, caps.get(cap) is True, str(caps.get(cap)))
    check("completionProvider advertised", isinstance(caps.get("completionProvider"), dict))
    check("signatureHelpProvider advertised", isinstance(caps.get("signatureHelpProvider"), dict))
    check("codeLensProvider advertised", isinstance(caps.get("codeLensProvider"), dict))
    check("textDocumentSync full sync", (caps.get("textDocumentSync") or {}).get("change") == 1)
    check("serverInfo names the server",
          (init or {}).get("result", {}).get("serverInfo", {}).get("name") == "flint-lsp-rs")

    # Unknown method must produce a JSON-RPC error, not silence.
    unknown = c.request("textDocument/typeDefinition", {
        "textDocument": {"uri": URI}, "position": {"line": 0, "character": 0},
        "newName": "x"})
    check("unknown method -> -32601",
          unknown is not None and unknown.get("error", {}).get("code") == -32601,
          json.dumps(unknown)[:160] if unknown else "no response")

    # Broken document must publish a diagnostic naming the real problem.
    c.notify("textDocument/didOpen", {"textDocument": {"uri": URI, "text": BROKEN, "version": 1}})
    diags = c.wait_diagnostics(URI)
    check("broken document publishes diagnostics", bool(diags), repr(diags))
    if diags:
        joined = " ".join(d["message"] for d in diags)
        check("diagnostic names the undefined function", "nope_undefined" in joined, joined[:160])
        d0 = diags[0]
        check("diagnostic range is 0-based {line,char}",
              isinstance(d0["range"]["start"]["line"], int)
              and d0["range"]["start"]["line"] >= 0, json.dumps(d0)[:160])
        check("diagnostic severity is error", d0.get("severity") == 1)

        # SAFE-30: the LSP must surface the compiler's own code and message,
        # not a re-worded approximation. The server runs the real compiler;
        # this check pins the wire result against the CLI result.
        with tempfile.NamedTemporaryFile("w", suffix=".fl", delete=False) as f:
            f.write(BROKEN)
            broken_path = f.name
        try:
            cli = subprocess.run(
                [FLINTC, "--error-format", "json", broken_path],
                capture_output=True, text=True)
        finally:
            os.unlink(broken_path)
        cli_diags = []
        for line in cli.stderr.splitlines():
            line = line.strip()
            if line.startswith("{"):
                try:
                    cli_diags.append(json.loads(line))
                except json.JSONDecodeError:
                    pass
        if cli_diags:
            first = cli_diags[0]
            code = first.get("code", "")
            msg = first.get("message", "")
            check("LSP diagnostic code matches CLI",
                  code and f"[{code}]" in d0["message"],
                  "cli=%r lsp=%r" % (code, d0["message"][:160]))
            check("LSP diagnostic message matches CLI",
                  bool(msg) and msg in d0["message"],
                  "cli=%r lsp=%r" % (msg, d0["message"][:160]))
        else:
            check("CLI produced a JSON diagnostic", False, cli.stderr[:160])

    # Clean document must publish an empty list (an all-clear is a real answer).
    clean_uri = "file:///gate/clean.fl"
    c.notify("textDocument/didOpen", {"textDocument": {"uri": clean_uri, "text": CLEAN, "version": 1}})
    clean_diags = c.wait_diagnostics(clean_uri)
    check("clean document publishes no diagnostics", clean_diags == [], repr(clean_diags))

    comp = c.request("textDocument/completion", {
        "textDocument": {"uri": clean_uri}, "position": {"line": 9, "character": 0}})
    items = (comp or {}).get("result", {}).get("items", [])
    labels = {i["label"] for i in items}
    check("completion includes keywords", {"fn", "let", "match", "continue", "and"} <= labels,
          str(sorted(labels))[:200])
    check("completion includes user declarations", {"add", "main"} <= labels)
    check("completion includes runtime builtins", any(l.startswith("vec_") for l in labels))
    check("completion includes newly registered builtins",
          {"bytes_alloc", "str_contains", "str_title"} <= labels)
    check("completion kinds are LSP constants",
          all(i.get("kind") in (3, 6, 13, 14, 22) for i in items),
          str(sorted({i.get("kind") for i in items})))
    kinds = {i["label"]: i.get("kind") for i in items}
    check("keyword kind is 14", kinds.get("fn") == 14, str(kinds.get("fn")))
    check("builtin kind is 3 (function)", kinds.get("vec_new") == 3)

    # Hover on `add` at its use site: doc comment + signature.
    hover = c.request("textDocument/hover", {
        "textDocument": {"uri": clean_uri}, "position": {"line": 6, "character": 11}})
    value = ((hover or {}).get("result") or {}).get("contents", {}).get("value", "")
    check("hover includes doc comment", "Adds two numbers" in value, value[:120])
    check("hover includes signature", "fn add(a: i64, b: i64)" in value, value[:120])

    # `return` on line 2 is a real keyword, so hover must explain its role.
    keyword_hover = c.request("textDocument/hover", {
        "textDocument": {"uri": clean_uri}, "position": {"line": 2, "character": 5}})
    kv = ((keyword_hover or {}).get("result") or {}).get("contents", {}).get("value", "")
    check("hover on a keyword explains its role", "return" in kv.lower() and "keyword" not in kv.lower(),
          kv[:120])

    definition = c.request("textDocument/definition", {
        "textDocument": {"uri": clean_uri}, "position": {"line": 6, "character": 11}})
    locs = (definition or {}).get("result") or []
    check("definition jumps to the declaration",
          bool(locs) and locs[0]["range"]["start"]["line"] == 1,
          json.dumps(locs)[:160])

    refs = c.request("textDocument/references", {
        "textDocument": {"uri": clean_uri}, "position": {"line": 6, "character": 11},
        "context": {"includeDeclaration": True}})
    rlocs = (refs or {}).get("result") or []
    check("references finds declaration + both uses", len(rlocs) == 3, json.dumps(rlocs)[:200])

    syms = c.request("textDocument/documentSymbol", {"textDocument": {"uri": clean_uri}})
    sarr = (syms or {}).get("result") or []
    snames = [s["name"] for s in sarr]
    check("documentSymbol lists declarations", snames == ["add", "main"], str(snames))
    check("documentSymbol kinds are LSP constants",
          all(s.get("kind") in (10, 12, 13, 23) for s in sarr), str([s.get("kind") for s in sarr]))

    # Signature help inside add(...) on line 6, past the first comma.
    sig = c.request("textDocument/signatureHelp", {
        "textDocument": {"uri": clean_uri}, "position": {"line": 6, "character": 16}})
    sres = (sig or {}).get("result") or {}
    ssigs = sres.get("signatures") or []
    check("signatureHelp shows fn signature",
          bool(ssigs) and "fn add(a: i64, b: i64)" in ssigs[0].get("label", ""),
          json.dumps(sres)[:200])
    check("signatureHelp active parameter tracks commas",
          sres.get("activeParameter") == 1, json.dumps(sres)[:200])

    hl = c.request("textDocument/documentHighlight", {
        "textDocument": {"uri": clean_uri}, "position": {"line": 6, "character": 11}})
    check("documentHighlight marks decl + uses",
          len((hl or {}).get("result") or []) == 3, json.dumps(hl)[:200])

    folds = c.request("textDocument/foldingRange", {"textDocument": {"uri": clean_uri}})
    franges = (folds or {}).get("result") or []
    check("foldingRange covers fn bodies",
          any(r.get("startLine") == 1 for r in franges), json.dumps(franges)[:200])

    lens = c.request("textDocument/codeLens", {"textDocument": {"uri": clean_uri}})
    larr = (lens or {}).get("result") or []
    check("codeLens offers Run on fn main",
          len(larr) == 1 and larr[0].get("command", {}).get("command") == "flint.runCurrentFile",
          json.dumps(larr)[:200])

    # Formatting via flint-fmt (found next to flintc): indentation fix as one edit.
    fmt_uri = "file:///gate/fmt.fl"
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": fmt_uri, "text": "fn main() -> i64 {\nprint(1)\n0\n}\n", "version": 1}})
    fmt = c.request("textDocument/formatting", {
        "textDocument": {"uri": fmt_uri}, "options": {"tabSize": 4, "insertSpaces": True}})
    edits = (fmt or {}).get("result") or []
    check("formatting returns indent fix",
          bool(edits) and "\n    print(1)\n" in edits[0].get("newText", ""),
          json.dumps(edits)[:200])

    # Code action: unused-variable warning (W0001) -> underscore quick fix.
    unused_uri = "file:///gate/unused.fl"
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": unused_uri,
        "text": "fn main() -> i64 {\n    unused_x = 1\n    0\n}\n", "version": 1}})
    udiags = c.wait_diagnostics(unused_uri)
    wdiags = [d for d in (udiags or []) if str(d.get("code")) == "W0001"]
    check("unused variable publishes W0001", bool(wdiags), repr(udiags)[:200])
    if wdiags:
        act = c.request("textDocument/codeAction", {
            "textDocument": {"uri": unused_uri}, "range": wdiags[0]["range"],
            "context": {"diagnostics": wdiags}})
        aarr = (act or {}).get("result") or []
        new_text = ""
        try:
            new_text = aarr[0]["edit"]["changes"][unused_uri][0]["newText"]
        except Exception:
            pass
        check("codeAction offers _-prefix quick fix", new_text == "_unused_x",
              json.dumps(aarr)[:200])

    # Workspace symbols over the repo tree (rootUri set at initialize).
    ws = c.request("workspace/symbol", {"query": "add"})
    warr = (ws or {}).get("result") or []
    check("workspaceSymbol finds symbols by substring",
          bool(warr) and all("add" in s.get("name", "").lower() for s in warr),
          json.dumps(warr)[:200])
    ws2 = c.request("workspace/symbol", {"query": "zzz_no_such_symbol_zzz"})
    check("workspaceSymbol empty for no match",
          (ws2 or {}).get("result") == [], json.dumps(ws2)[:160])
    # Rename: cursor on a use of add -> edits at decl + both uses in buffer.
    ren = c.request("textDocument/rename", {
        "textDocument": {"uri": clean_uri}, "position": {"line": 6, "character": 11},
        "newName": "addTwo"})
    rchanges = ((ren or {}).get("result") or {}).get("changes", {})
    redits = rchanges.get(clean_uri) or []
    check("rename edits decl + uses in buffer",
          len(redits) == 3 and all(e.get("newText") == "addTwo" for e in redits),
          json.dumps(ren)[:200])

    inh = c.request("textDocument/inlayHint", {
        "textDocument": {"uri": clean_uri},
        "range": {"start": {"line": 0, "character": 0}, "end": {"line": 99, "character": 0}}})
    hints = (inh or {}).get("result") or []
    hlabels = [str(h.get("label", "")) for h in hints]
    check("inlayHints show parameter names",
          any("a:" in x for x in hlabels) and any("b:" in x for x in hlabels),
          json.dumps(hints)[:200])
    # Context-aware completion: type position offers types only (no abs_* junk).
    type_uri = "file:///gate/typepos.fl"
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": type_uri, "text": "fn f() -> i\n", "version": 1}})
    tcomp = c.request("textDocument/completion", {
        "textDocument": {"uri": type_uri}, "position": {"line": 0, "character": 11}})
    tlabels = {i["label"] for i in (tcomp or {}).get("result", {}).get("items", [])}
    check("completion in type position offers types only",
          "i64" in tlabels and "abs_i64" not in tlabels and "fn" not in tlabels,
          str(sorted(tlabels))[:200])

    # Member position (after a partial method word) offers methods only.
    mem_uri = "file:///gate/member.fl"
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": mem_uri, "text": "fn main() {\n    s = \"x\"\n    s.up\n}\n", "version": 1}})
    mcomp = c.request("textDocument/completion", {
        "textDocument": {"uri": mem_uri}, "position": {"line": 2, "character": 8}})
    mlabels = {i["label"] for i in (mcomp or {}).get("result", {}).get("items", [])}
    check("completion after dot offers methods only",
          "upper" in mlabels and "fn" not in mlabels and "print" not in mlabels,
          str(sorted(mlabels))[:200])

    # Import-string position offers std modules.
    imp_uri = "file:///gate/import.fl"
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": imp_uri, "text": "import \"std.j\nfn main() {\n}\n", "version": 1}})
    icomp = c.request("textDocument/completion", {
        "textDocument": {"uri": imp_uri}, "position": {"line": 0, "character": 13}})
    ilabels = {i["label"] for i in (icomp or {}).get("result", {}).get("items", [])}
    check("completion in import string offers std modules",
          "std.json" in ilabels, str(sorted(ilabels))[:200])

    # Comment position offers nothing.
    com_uri = "file:///gate/comment.fl"
    c.notify("textDocument/didOpen", {"textDocument": {
        "uri": com_uri, "text": "fn main() {\n    // pri\n}\n", "version": 1}})
    ccomp = c.request("textDocument/completion", {
        "textDocument": {"uri": com_uri}, "position": {"line": 1, "character": 10}})
    check("completion in comment offers nothing",
          ((ccomp or {}).get("result") or {}).get("items") == [],
          json.dumps(ccomp)[:200])
    # didChange must refresh diagnostics (full sync).
    c.notify("textDocument/didChange", {
        "textDocument": {"uri": clean_uri, "version": 2},
        "contentChanges": [{"text": 'fn main() {\n    also_undefined()\n}\n'}]})
    changed = c.wait_diagnostics(clean_uri)
    check("didChange republishes diagnostics", bool(changed), repr(changed))
    if changed:
        check("didChange reflects the new text",
              "also_undefined" in " ".join(d["message"] for d in changed),
              json.dumps(changed)[:200])

    sd = c.request("shutdown", None, timeout=10)
    check("shutdown responds with null", sd is not None and sd.get("result", "missing") is None,
          json.dumps(sd)[:120] if sd else "no response")
    c.notify("exit", None)
    try:
        code = c.p.wait(timeout=10)
        check("exit terminates the process", code == 0, "exit code %s" % code)
    except Exception as e:
        check("exit terminates the process", False, str(e))

    failed = [r for r in results if not r[1]]
    print("lsp-protocol: %d passed, %d failed" % (len(results) - len(failed), len(failed)))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())