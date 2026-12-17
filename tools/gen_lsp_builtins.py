#!/usr/bin/env python3
"""Regenerate lsp/src/builtins.rs from the compiler's own builtin registrations.

The language server completes builtins from a table that must never drift from
what the compiler actually registers. Hand-maintaining that list is how a
server starts lying to users, so it is generated from src/main.cpp and the
`tests/test_lsp.sh` gate fails on drift.

Usage: python3 tools/gen_lsp_builtins.py          # rewrite the file
       python3 tools/gen_lsp_builtins.py --check  # fail if it would change
"""
import re
import sys

SRC = "src/main.cpp"
OUT = "lsp/src/builtins.rs"


def split_top(s):
    parts, cur, depth, in_str, esc = [], "", 0, False, False
    for ch in s:
        if in_str:
            cur += ch
            if esc:
                esc = False
            elif ch == "\\":
                esc = True
            elif ch == '"':
                in_str = False
            continue
        if ch == '"':
            in_str = True
            cur += ch
            continue
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
        if ch == "," and depth == 0:
            parts.append(cur.strip())
            cur = ""
        else:
            cur += ch
    if cur.strip():
        parts.append(cur.strip())
    return parts


def scan_registrations(src):
    """(name, ret_expr, [arg_exprs]) for every add("name", ret, {args}, ...)."""
    out = []
    i = 0
    while True:
        j = src.find('add("', i)
        if j < 0:
            break
        k = j + 5
        endq = src.find('"', k)
        if endq < 0:
            break
        name = src[k:endq]
        p = src.find("(", j)
        if p < 0:
            break
        depth, q = 0, p
        while q < len(src):
            if src[q] == "(":
                depth += 1
            elif src[q] == ")":
                depth -= 1
                if depth == 0:
                    break
            q += 1
        inner = src[p + 1:q]
        parts = split_top(inner)
        ret = parts[1] if len(parts) > 1 else "voidTy"
        args = []
        if len(parts) > 2 and parts[2].startswith("{"):
            body = parts[2].strip()[1:-1].strip()
            if body:
                args = split_top(body)
        out.append((name, ret, args))
        i = q + 1
    return out


def llvm_type(expr):
    e = expr.strip()
    if "DoubleTy" in e or e in ("f64Ty", "doubleTy"):
        return "f64"
    if "FloatTy" in e or e == "f32Ty":
        return "f32"
    if "Int64Ty" in e or e == "i64Ty":
        return "i64"
    if "Int32Ty" in e or e == "i32Ty":
        return "i32"
    if "Int16Ty" in e or e == "i16Ty":
        return "i16"
    if "Int8Ty" in e or e == "i8Ty":
        return "i8"
    if "Int1Ty" in e or e == "i1Ty":
        return "bool"
    if "PointerTy" in e or "PtrTy" in e:
        return "str"
    if "VoidTy" in e or e == "voidTy" or e == "void":
        return "void"
    return "ptr"


def short_name(full):
    return full[len("flint_"):] if full.startswith("flint_") else full


def render(names, sigs):
    # User-facing completions use the short names (flint_ prefix dropped,
    # as canonicalized by the compiler's alias table); the runtime C
    # symbols keep their long names.
    flint = [n[len("flint_"):] for n in names if n.startswith("flint_")]
    raw = [n for n in names if not n.startswith("flint_")]
    lines = [
        "//! The compiler-registered builtin table, GENERATED from src/main.cpp",
        "//! (`add(\"name\", ...)` registrations) by tools/gen_lsp_builtins.py.",
        "//!",
        "//! Generated rather than hand-written because a hand-written list is",
        "//! how a language server starts lying: a builtin that exists but is missing",
        "//! here is invisible to completion forever, and nobody notices until a user",
        "//! reports it. `tests/test_lsp.sh` regenerates this file and fails on drift.",
        "",
        "/// Flint runtime builtins callable from user code (short names;",
        "/// the `flint_` prefix is dropped, matching compiler aliases).",
        "pub const BUILTINS: &[&str] = &[ // %d names, generated" % len(flint),
    ]
    lines += ['    "%s",' % n for n in flint]
    lines += [
        "];",
        "",
        "/// Direct C-ABI entry points registered without the `flint_` prefix.",
        "/// Kept separate because completion should present them differently.",
        "pub const RAW_EXTERNALS: &[&str] = &[ // %d names, generated" % len(raw),
    ]
    lines += ['    "%s",' % n for n in raw]
    lines += [
        "];",
        "",
        "/// Signatures for BUILTINS, derived from the same registrations",
        "/// (parameter names are synthetic: registrations carry types only).",
        "pub const BUILTIN_SIGS: &[(&str, &str)] = &[ // %d signatures, generated" % len(sigs),
    ]
    for short in flint:
        if short in sigs:
            lines.append('    ("%s", "%s"),' % (short, sigs[short].replace('"', '\\"')))
    lines += [
        "];",
        "",
        "/// The generated signature for a builtin short name, if registered.",
        "pub fn builtin_signature(name: &str) -> Option<&'static str> {",
        "    BUILTIN_SIGS",
        "        .binary_search_by(|(n, _)| (*n).cmp(name))",
        "        .ok()",
        "        .map(|i| BUILTIN_SIGS[i].1)",
        "}",
        "",
    ]
    return "\n".join(lines)


def main():
    src = open(SRC).read()
    regs = scan_registrations(src)
    names = sorted(set(n for n, _r, _a in regs))
    if not names:
        print("error: no builtin registrations found in " + SRC)
        return 1
    sigs = {}
    for full, ret, args in regs:
        if not full.startswith("flint_"):
            continue
        short = short_name(full)
        if short in sigs:
            continue
        params = ", ".join("a%d: %s" % (i, llvm_type(a)) for i, a in enumerate(args))
        sigs[short] = "fn %s(%s) -> %s" % (short, params, llvm_type(ret))
    body = render(names, sigs)
    if "--check" in sys.argv:
        try:
            current = open(OUT).read()
        except FileNotFoundError:
            print("error: %s does not exist; run without --check" % OUT)
            return 1
        if current != body:
            print("error: %s is stale (%d registrations in %s); run python3 tools/gen_lsp_builtins.py"
                  % (OUT, len(names), SRC))
            return 1
        print("builtins table in sync: %d names" % len(names))
        return 0
    open(OUT, "w").write(body)
    print("wrote %s: %d builtins, %d signatures" % (OUT, len(names), len(sigs)))
    return 0


if __name__ == "__main__":
    sys.exit(main())