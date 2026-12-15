#!/usr/bin/env python3
"""Differential fuzz: pure-Flint TOML/YAML parsers vs the C parsers.

Generates deterministic valid-ish documents plus mutated malformed
ones, parses each with the C oracle (runtime/flint_toml.c +
flint_yaml.c via a tiny driver) and with the Flint stdlib parsers
(std/toml.fl + std/yaml.fl via a Flint driver), and compares:
  * both accept  -> compact value_encode output must be identical
  * both reject  -> C exits 1 with ERR, Flint panics (nonzero exit)
Anything else is a divergence and is printed with the document.

Usage: python3 tests/fuzz_parsers.py [path/to/flintc]
Exit 0 iff no divergences.
"""
import os
import random
import subprocess
import sys
import tempfile

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FLINTC = sys.argv[1] if len(sys.argv) > 1 else os.path.join(REPO, "flintc")
SEED = 20261213
N_PER_KIND = 60


def toml_doc(rng):
    lines = []
    for i in range(rng.randint(1, 6)):
        k = rng.choice(["alpha", "beta", "gamma", "x1", "port", "ratio"])
        kind = rng.randint(0, 6)
        if kind == 0:
            v = str(rng.randint(-1000, 100000))
        elif kind == 1:
            v = f'"{rng.choice(["hi there", "a#b", "x"])}"'
        elif kind == 2:
            v = rng.choice(["true", "false"])
        elif kind == 3:
            v = f"{rng.uniform(-10, 10):.3f}"
        elif kind == 4:
            v = "[" + ", ".join(str(rng.randint(0, 9)) for _ in range(rng.randint(0, 4))) + "]"
        elif kind == 5:
            v = "{ n = %d, s = \"v\" }" % rng.randint(0, 9)
        else:
            v = rng.choice(["0xFF", "0o17", "0b101", "1_000", "inf", "nan", "1e3"])
        lines.append(f"{k}{i} = {v}")
    if rng.random() < 0.5:
        lines.append("[server]")
        lines.append(f"host = \"h{rng.randint(0,9)}\"")
        lines.append(f"port = {rng.randint(1, 9000)}")
    if rng.random() < 0.4:
        lines.append("[[items]]")
        lines.append(f"name = \"n{rng.randint(0,9)}\"")
        lines.append("[[items]]")
        lines.append(f"name = \"m{rng.randint(0,9)}\"")
    if rng.random() < 0.3:
        lines.insert(0, "# top comment")
    return "\n".join(lines) + "\n"


def yaml_doc(rng):
    lines = []
    for i in range(rng.randint(1, 5)):
        k = rng.choice(["alpha", "beta", "gamma", "x1"])
        kind = rng.randint(0, 6)
        if kind == 0:
            v = str(rng.randint(-100, 10000))
        elif kind == 1:
            v = rng.choice(["true", "false", "~", "null"])
        elif kind == 2:
            v = f"{rng.uniform(-5, 5):.2f}"
        elif kind == 3:
            v = rng.choice(["plain", "'sq val'", '"dq # val"', "0x1F"])
        elif kind == 4:
            v = "[" + ", ".join(str(rng.randint(0, 9)) for _ in range(rng.randint(0, 3))) + "]"
        elif kind == 5:
            v = "{ n: %d }" % rng.randint(0, 9)
        else:
            v = rng.choice(["inf", ".inf", ".nan", "yes"])
        lines.append(f"{k}{i}: {v}")
    if rng.random() < 0.5:
        lines.append("server:")
        lines.append("  host: localhost")
        lines.append(f"  port: {rng.randint(1, 9000)}")
    if rng.random() < 0.4:
        lines.append("steps:")
        lines.append("- name: build")
        lines.append("  run: make")
        lines.append("- name: test")
    if rng.random() < 0.3:
        lines.insert(0, "# comment")
    return "\n".join(lines) + "\n"


def mutate(rng, doc):
    ops = ["truncate", "replace", "delete"]
    op = rng.choice(ops)
    if not doc:
        return doc
    if op == "truncate":
        return doc[: rng.randint(0, len(doc))]
    i = rng.randrange(len(doc))
    if op == "replace":
        return doc[:i] + rng.choice('"[{#\t\\=:.') + doc[i + 1:]
    return doc[:i] + doc[i + 1:]


def run(cmd, timeout=60):
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        return p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired:
        return -99, "", "timeout"


def main():
    rng = random.Random(SEED)
    tmp = tempfile.mkdtemp(prefix="parser-fuzz-")
    oracle = os.path.join(tmp, "oracle")
    build = subprocess.run(
        ["clang", "-O2", "-I", os.path.join(REPO, "runtime"),
         os.path.join(REPO, "tests", "fuzz_oracle.c"),
         os.path.join(REPO, "runtime", "flint_toml.c"),
         os.path.join(REPO, "runtime", "flint_yaml.c"),
         os.path.join(REPO, "runtime", "flint_value.c"),
         "-lm", "-o", oracle],
        capture_output=True, text=True)
    if build.returncode != 0:
        print("oracle build failed:\n", build.stderr)
        return 1
    driver = os.path.join(tmp, "driver")
    build = subprocess.run(
        [FLINTC, "--lib-path", REPO,
         os.path.join(REPO, "tests", "fuzz_flint.fl"),
         "-o", driver, "--no-run"],
        capture_output=True, text=True)
    if build.returncode != 0:
        print("flint driver build failed:\n", build.stdout, build.stderr)
        return 1

    cases = []
    for _ in range(N_PER_KIND):
        cases.append(("toml", toml_doc(rng)))
    for _ in range(N_PER_KIND):
        cases.append(("yaml", yaml_doc(rng)))
    mutated = []
    for kind, doc in cases:
        mutated.append((kind, doc))
        mutated.append((kind, mutate(rng, doc)))
        mutated.append((kind, mutate(rng, mutate(rng, doc))))

    divergences = 0
    for idx, (kind, doc) in enumerate(mutated):
        path = os.path.join(tmp, "case.txt")
        with open(path, "w") as fh:
            fh.write(doc)
        crc, cout, _ = run([oracle, kind, path])
        frc, fout, ferr = run([driver, kind, path])
        c_ok = crc == 0
        f_ok = frc == 0
        bad = False
        if c_ok and f_ok:
            if cout != fout:
                bad = True
        elif c_ok != f_ok:
            bad = True
        if bad:
            divergences += 1
            print(f"=== DIVERGENCE case {idx} ({kind}) C_ok={c_ok} F_ok={f_ok}")
            print("--- doc ---")
            print(doc)
            print("--- C ---")
            print(cout[:400], ferr[:200] if False else "")
            print("--- Flint ---")
            print(fout[:400])
            print(ferr[:400])
            if divergences >= 5:
                print("...stopping after 5 divergences")
                break
    total = len(mutated)
    print(f"parser-fuzz: {total - divergences}/{total} agree, {divergences} divergences")
    return 1 if divergences else 0


if __name__ == "__main__":
    sys.exit(main())
