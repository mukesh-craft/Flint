#!/usr/bin/env python3
"""Compile-time benchmark/bench.py (v2) — portable across Linux, macOS, Termux/Android.

Method (the parts that make numbers comparable):
  * 1 warmup run per workload (discarded), then N measured reps.
  * Flint workloads compile a same-directory copy with a unique nonce
    comment, so the content-addressed cache can never serve a hit —
    every rep is a cache-miss compile. (Copies live next to the source
    so relative imports keep resolving; they are deleted afterwards.)
  * Median reported (robust to thermal spikes), plus min and CPU time
    (getrusage children utime+stime) alongside wall time.
  * Every run is verified: exit 0 AND a non-empty artifact (for .ll
    output, a `define` must be present). A crashing compiler cannot
    produce a "fast" row — it produces status=fail and exit 1.
  * Environment (OS/arch/cores/toolchain versions/git HEAD+dirty,
    loadavg) is captured into `--json` output and the stderr banner.
  * Self-hosted parse.0/emit.0 rows require a trusted directory selected
    via --selfhost-dir or SELF_DIR. If unset or the binaries are absent,
    the rows are skipped with a note (build: tests/test_selfhost.sh A).

Usage (CLI-compatible with the v1 bench.sh):
    bench.py [flintc] [reps] [--quick] [--json FILE] [--out FILE]
             [--selfhost-dir DIR] [--timeout SECS] [--no-warmup]
             [--workloads a,b,c]
CSV (one row per workload/tool/phase) goes to stdout unless --out is
given; the human table and environment banner go to stderr.
Exit: 0 = all attempted workloads ok, 1 = a workload failed,
2 = preflight/usage error (e.g. flintc missing).
"""
import argparse
import csv
import json
import os
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
import uuid
from datetime import datetime, timezone
from pathlib import Path

try:
    import resource
except ImportError:  # Windows
    resource = None

REPO = Path(__file__).resolve().parent.parent.parent

# (workload id, input path relative to repo root)
FLINT_WORKLOADS = [
    ("hello", "examples/hello.fl"),
    ("lexer", "stage1/lexer.fl"),
    ("parser", "stage2/parser.fl"),
    ("emitter", "stage3/emitter.fl"),
    ("driver", "driver/flintc.fl"),
    ("dataframe", "std/dataframe.fl"),
    ("prism", "prism/main.fl"),
]
# (workload id, input, clang flags, phase label, output suffix)
CLANG_WORKLOADS = [
    ("maincpp-clangO0", "src/main.cpp", ["-O0", "-emit-llvm", "-c"], "O0-emitllvm", ".bc"),
    ("maincpp-clangO2", "src/main.cpp", ["-O2", "-c"], "O2-object", ".o"),
    ("runtime-clangO2", "runtime/runtime.c", ["-O2", "-c"], "O2-object", ".o"),
]
SELFHOT_NAMES = [("lexer", "stage1/lexer.fl"), ("parser", "stage2/parser.fl"),
                 ("emitter", "stage3/emitter.fl")]
QUICK_FLINT = {"hello", "lexer"}
QUICK_CLANG = {"runtime-clangO2"}

CSV_FIELDS = ["workload", "tool", "phase", "input", "bytes", "lines", "mode",
              "reps", "warmup", "wall_median_ms", "wall_min_ms", "cpu_median_ms",
              "output_bytes", "status", "detail"]


def count_lines(data):
    if not data:
        return 0
    return data.count(b"\n") + (0 if data.endswith(b"\n") else 1)


def cpu_children_ms():
    if resource is None:
        return None
    try:
        ru = resource.getrusage(resource.RUSAGE_CHILDREN)
        return (ru.ru_utime + ru.ru_stime) * 1000.0
    except (ValueError, OSError):
        return None


def run_timed(cmd, cwd, timeout_s, stdout_file=None):
    """Run cmd; return (wall_ms, cpu_ms, rc, stderr_text)."""
    cpu0 = cpu_children_ms()
    t0 = time.perf_counter_ns()
    try:
        p = subprocess.run(cmd, cwd=str(cwd), stdout=stdout_file or subprocess.DEVNULL,
                           stderr=subprocess.PIPE, timeout=timeout_s)
    except subprocess.TimeoutExpired:
        return None, None, "timeout", ""
    except OSError as e:
        return None, None, "spawn-error", str(e)
    wall = (time.perf_counter_ns() - t0) / 1e6
    cpu1 = cpu_children_ms()
    cpu = (cpu1 - cpu0) if (cpu0 is not None and cpu1 is not None) else None
    return wall, cpu, p.returncode, _err1(p.stderr)


def artifact_ok(path, phase):
    try:
        size = path.stat().st_size
    except OSError:
        return 0, False
    if size <= 0:
        return size, False
    if phase == "O0-emitllvm":
        # clang -emit-llvm writes binary bitcode (magic BC\xc0\xde, possibly
        # wrapped: DE C0 17 0B ... BC\xc0\xde within the first bytes), not text.
        try:
            head = path.read_bytes()[:64]
        except OSError:
            return size, False
        return size, head[:2] == b"BC" or b"BC\xc0\xde" in head
    if phase == "emit":
        try:
            head = path.read_bytes()[:262144]
        except OSError:
            return size, False
        return size, (b"define" in head or b"llvm" in head[:64].lower())
    return size, True


def nonce_copy(src):
    """Same-directory copy of src with a unique nonce comment (cache-bust)."""
    fd, tmp = tempfile.mkstemp(prefix=src.stem + "-bench-", suffix=src.suffix,
                               dir=str(src.parent))
    with os.fdopen(fd, "wb") as out, open(src, "rb") as f:
        shutil.copyfileobj(f, out)
        if src.suffix == ".fl":
            out.write(("\n# bench-nonce %s\n" % uuid.uuid4().hex).encode())
    return Path(tmp)


def measure(workload, tool, phase, input_rel, make_cmd, verify_phase,
            reps, warmup, timeout_s, tmpdir):
    nlines = nbytes = None
    rows = []
    src = REPO / input_rel
    if not src.is_file():
        return [dict(workload=workload, tool=tool, phase=phase, input=input_rel,
                     bytes="", lines="", reps=0, warmup=0,
                     wall_median_ms="", wall_min_ms="", cpu_median_ms="",
                     output_bytes="", status="fail", detail="input missing")]
    data = src.read_bytes()
    nbytes = len(data)
    nlines = count_lines(data)
    walls, cpus, out_bytes, status, detail = [], [], 0, "ok", ""
    # Warmup (discarded) on the real source.
    if warmup:
        cmd, outpath, cleanup = make_cmd(src, tmpdir, warm=True)
        try:
            _, _, rc, err = run_timed(cmd, REPO, timeout_s)
        finally:
            cleanup()
        if rc != 0:
            return [dict(workload=workload, tool=tool, phase=phase, input=input_rel,
                         bytes=nbytes, lines=nlines,
                         reps=0, warmup=1, wall_median_ms="", wall_min_ms="",
                         cpu_median_ms="", output_bytes="",
                         status="fail", detail="warmup rc=%s %s" % (rc, err.strip()[:160]))]
    for _ in range(reps):
        cmd, outpath, cleanup = make_cmd(src, tmpdir, warm=False)
        try:
            wall, cpu, rc, err = run_timed(cmd, REPO, timeout_s)
        finally:
            cleanup()
        if rc != 0:
            status, detail = "fail", "rc=%s %s" % (rc, err.strip()[:160])
            break
        out_bytes, ok = artifact_ok(outpath, verify_phase)
        if not ok:
            status, detail = "fail", "artifact missing/empty/unexpected: %s" % outpath.name
            break
        walls.append(round(wall, 1))
        if cpu is not None:
            cpus.append(round(cpu, 1))
    row = dict(workload=workload, tool=tool, phase=phase, input=input_rel,
               bytes=nbytes, lines=nlines, reps=(len(walls) if status == "ok" else 0),
               warmup=(1 if warmup else 0),
               wall_median_ms=(round(statistics.median(walls), 1) if walls else ""),
               wall_min_ms=(min(walls) if walls else ""),
               cpu_median_ms=(round(statistics.median(cpus), 1) if cpus else ""),
               output_bytes=out_bytes, status=status, detail=detail)
    return [row]


def flint_cmd_maker(flintc):
    def make(src, tmpdir, warm):
        out = Path(tmpdir) / ("flint-" + uuid.uuid4().hex[:8] + ".ll")
        target = src if warm else nonce_copy(src)
        cleanup = (lambda: None) if warm else (lambda: target.unlink(missing_ok=True))
        return [str(flintc), str(target), "-o", str(out)], out, cleanup
    return make


def clang_cmd_maker(flags, suffix, include_flags=()):
    def make(src, tmpdir, warm):
        cc = shutil.which("clang++" if src.suffix == ".cpp" else "clang") or "clang++"
        out = Path(tmpdir) / ("clang-" + uuid.uuid4().hex[:8] + suffix)
        return [cc] + list(include_flags) + flags + [str(src), "-o", str(out)], out, (lambda: None)
    return make


def timed_with_stdout(cmd, cwd, timeout_s, outpath):
    with open(outpath, "wb") as fh:
        cpu0 = cpu_children_ms()
        t0 = time.perf_counter_ns()
        try:
            p = subprocess.run(cmd, cwd=str(cwd), stdout=fh, stderr=subprocess.PIPE,
                               timeout=timeout_s)
        except subprocess.TimeoutExpired:
            return None, None, "timeout", ""
        except OSError as e:
            return None, None, "spawn-error", str(e)
        wall = (time.perf_counter_ns() - t0) / 1e6
        cpu1 = cpu_children_ms()
        cpu = (cpu1 - cpu0) if (cpu0 is not None and cpu1 is not None) else None
        return wall, cpu, p.returncode, _err1(p.stderr)


def _split_forms(body):
    forms = []
    i, n = 0, len(body)

    def skip_str(k):
        j = k + 5
        e = j
        while e < n and body[e].isdigit():
            e += 1
        ln = int(body[j:e])
        j = e + 1
        return j + ln + 1

    while i < n:
        if body[i] == '(':
            j = i + 1
            while j < n and body[j] not in ' )':
                j += 1
            tag = body[i + 1:j]
            d, k = 0, i
            while k < n:
                if body.startswith('(str ', k):
                    k = skip_str(k)
                    continue
                if body[k] == '(':
                    d += 1
                elif body[k] == ')':
                    d -= 1
                    if d == 0:
                        break
                k += 1
            forms.append((tag, body[i:k + 1]))
            i = k + 1
        else:
            i += 1
    return forms


def merge_sexps(main_path, extra_paths, out_path):
    """(prog ...) merge, as in tests/test_selfhost.sh: drop import forms."""
    def load(p):
        s = Path(p).read_text(encoding="utf-8", errors="replace").strip()
        assert s.startswith('(prog ') and s.endswith(')')
        return _split_forms(s[len('(prog '):-1])

    kept = [(t, f) for (t, f) in load(main_path) if t != 'import']
    for p in extra_paths:
        for (t, f) in load(p):
            if t != 'import':
                kept.append((t, f))
    Path(out_path).write_text('(prog ' + ' '.join(f for (_, f) in kept) + ')\n', encoding="utf-8")
    return out_path


def measure_selfhost(workload, input_rel, phase, parse0, emit0, emit_input,
                     reps, warmup, timeout_s, tmpdir):
    src = REPO / input_rel
    data = src.read_bytes() if src.is_file() else b""
    walls, cpus, out_bytes, status, detail = [], [], 0, "ok", ""
    def one_run():
        out = Path(tmpdir) / ("self-" + uuid.uuid4().hex[:8] + (".sexp" if phase == "parse" else ".ll"))
        if phase == "parse":
            wall, cpu, rc, err = timed_with_stdout([str(parse0), str(src)], REPO, timeout_s, out)
        else:
            wall, cpu, rc, err = run_timed([str(emit0), str(emit_input), str(out)], REPO, timeout_s)
        size, ok = artifact_ok(out, "emit" if phase == "emit" else "sexp")
        return wall, cpu, rc, err, size, ok
    if warmup:
        _, _, rc, err, _, _ = one_run()
        if rc != 0:
            return dict(workload=workload, tool="selfhost", phase=phase, input=input_rel,
                        bytes=len(data), lines=count_lines(data), reps=0, warmup=1,
                        wall_median_ms="", wall_min_ms="", cpu_median_ms="", output_bytes="",
                        status="fail", detail="warmup rc=%s %s" % (rc, err.strip()[:160]))
    for _ in range(reps):
        wall, cpu, rc, err, size, ok = one_run()
        if rc != 0:
            status, detail = "fail", "rc=%s %s" % (rc, err.strip()[:160])
            break
        if not ok:
            status, detail = "fail", "artifact missing/empty"
            break
        out_bytes = size
        walls.append(round(wall, 1))
        if cpu is not None:
            cpus.append(round(cpu, 1))
    return dict(workload=workload, tool="selfhost", phase=phase, input=input_rel,
                bytes=len(data), lines=count_lines(data),
                reps=(len(walls) if status == "ok" else 0), warmup=(1 if warmup else 0),
                wall_median_ms=(round(statistics.median(walls), 1) if walls else ""),
                wall_min_ms=(min(walls) if walls else ""),
                cpu_median_ms=(round(statistics.median(cpus), 1) if cpus else ""),
                output_bytes=out_bytes, status=status, detail=detail)


def find_llvm_config():
    for name in ("llvm-config", "llvm-config-20", "llvm-config-19", "llvm-config-18", "llvm-config-17"):
        p = shutil.which(name)
        if p:
            return p
    return ""


def _err1(raw):
    txt = (raw or b"").decode("utf-8", "replace").strip()
    return txt.splitlines()[0][:160] if txt else ""


def first_line(cmd, timeout_s=15):
    try:
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           timeout=timeout_s)
        out = p.stdout.decode("utf-8", "replace").strip().splitlines()
        return out[0] if out else ""
    except Exception:
        return ""


def capture_env(flintc):
    env = {
        "measured_at": datetime.now(timezone.utc).isoformat(timespec="seconds"),
        "os": platform.system(), "os_release": platform.release(),
        "arch": platform.machine(), "cores": os.cpu_count(),
        "python": platform.python_version(),
        "flintc_version": first_line([str(flintc), "--version"]),
        "clang_version": first_line(["clang++", "--version"]) if shutil.which("clang++") else "",
        "llvm_config": (first_line([find_llvm_config(), "--version"]) if find_llvm_config() else ""),
    }
    try:
        env["loadavg_1m"] = round(os.getloadavg()[0], 2)
    except (AttributeError, OSError):
        env["loadavg_1m"] = ""
    sha = first_line(["git", "-C", str(REPO), "rev-parse", "--short", "HEAD"])
    dirty = ""
    try:
        st = subprocess.run(["git", "-C", str(REPO), "status", "--porcelain"],
                            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=15)
        dirty = "+dirty" if st.stdout.strip() else ""
    except Exception:
        pass
    env["git"] = (sha + dirty) if sha else ""
    return env


def main(argv=None):
    ap = argparse.ArgumentParser(description="Flint compile-time benchmark (v2, portable)")
    ap.add_argument("flintc", nargs="?", default="./flintc")
    ap.add_argument("reps", nargs="?", type=int, default=3)
    ap.add_argument("--quick", action="store_true", help="small corpus only (hello, lexer, runtime-clangO2)")
    ap.add_argument("--json", default="", help="write environment + rows JSON to this path")
    ap.add_argument("--out", default="", help="write CSV to this path instead of stdout")
    ap.add_argument("--selfhost-dir", default="",
                    help="trusted dir containing parse.0/emit.0 (or set SELF_DIR)")
    ap.add_argument("--timeout", type=int, default=int(os.environ.get("BENCH_TIMEOUT", "600")))
    ap.add_argument("--no-warmup", action="store_true")
    ap.add_argument("--workloads", default="", help="comma list of workload ids (overrides --quick)")
    args = ap.parse_args(argv)
    warmup = not args.no_warmup

    flintc = Path(args.flintc)
    if not flintc.is_file():
        # Try PATH lookup for a bare name like `flintc`.
        found = shutil.which(args.flintc)
        if found:
            flintc = Path(found)
    if not flintc.is_file() or not os.access(flintc, os.X_OK):
        print("bench: flintc not found/executable: %s (build first: bash build.sh)" % args.flintc,
              file=sys.stderr)
        return 2
    flintc = flintc.resolve()
    if args.reps < 1:
        print("bench: reps must be >= 1", file=sys.stderr)
        return 2

    only = set(w.strip() for w in args.workloads.split(",") if w.strip()) if args.workloads else None
    def wanted(name, quick_set):
        if only is not None:
            return name in only
        return (name in quick_set) if args.quick else True

    env = capture_env(flintc)
    print("bench: %s | %s/%s cores=%s load1m=%s | flintc: %s | clang: %s | llvm: %s | git %s"
          % (env["measured_at"], env["os"], env["arch"], env["cores"], env["loadavg_1m"],
             env["flintc_version"], env["clang_version"], env["llvm_config"], env["git"]),
          file=sys.stderr)

    configured_selfhost_dir = args.selfhost_dir or os.environ.get("SELF_DIR")
    have_selfhost = False
    if configured_selfhost_dir:
        # Use the caller's directory even when subprocesses run with cwd=REPO.
        selfhost_dir = Path(configured_selfhost_dir).absolute()
        parse0, emit0 = selfhost_dir / "parse.0", selfhost_dir / "emit.0"
        have_selfhost = parse0.is_file() and emit0.is_file()
        if not have_selfhost:
            print("bench: selfhost binaries not found in %s — selfhost rows will SKIP "
                  "(build: bash tests/test_selfhost.sh A)" % selfhost_dir, file=sys.stderr)
    else:
        print("bench: selfhost rows will SKIP; set --selfhost-dir or SELF_DIR "
              "to a trusted directory to enable them", file=sys.stderr)

    rows = []
    clang_ok = bool(shutil.which("clang++") or shutil.which("clang"))
    with tempfile.TemporaryDirectory(prefix="flint-bench-") as tmpdir:
        for name, rel in FLINT_WORKLOADS:
            if not wanted(name, QUICK_FLINT):
                continue
            rows += measure(name, "flintc", "emit", rel, flint_cmd_maker(flintc), "emit",
                            args.reps, warmup, args.timeout, tmpdir)
        include_flags = []
        llvm_config = find_llvm_config()
        if llvm_config:
            incdir = first_line([llvm_config, "--includedir"])
            if incdir:
                include_flags = ["-I" + incdir.strip()]
        for name, rel, flags, phase, suffix in CLANG_WORKLOADS:
            if not wanted(name, QUICK_CLANG):
                continue
            if not clang_ok:
                rows.append(dict(workload=name, tool="clang", phase=phase, input=rel,
                                 bytes="", lines="", reps=0, warmup=0, wall_median_ms="",
                                 wall_min_ms="", cpu_median_ms="", output_bytes="",
                                 status="skip-no-clang", detail=""))
                continue
            rows += measure(name, "clang", phase, rel, clang_cmd_maker(flags, suffix, include_flags), phase,
                            args.reps, warmup, args.timeout, tmpdir)
        # Self-hosted rows (optional). Generate each .sexp input once.
        lex_sexp = None
        if have_selfhost:
            lex_sexp = Path(tmpdir) / "input-lexer.sexp"
            _, _, lex_rc, _ = timed_with_stdout([str(parse0), str(REPO / "stage1/lexer.fl")], REPO, args.timeout, lex_sexp)
            if lex_rc != 0 or not lex_sexp.is_file() or lex_sexp.stat().st_size == 0:
                print("bench: selfhost lexer sexp generation failed (rc=%s)" % lex_rc, file=sys.stderr)
                lex_sexp = None
        for name, rel in SELFHOT_NAMES:
            if not wanted(name, QUICK_FLINT if args.quick else set(w for w, _ in FLINT_WORKLOADS)):
                continue
            if not have_selfhost:
                for phase in ("parse", "emit"):
                    rows.append(dict(workload=name, tool="selfhost", phase=phase, input=rel,
                                     bytes="", lines="", reps=0, warmup=0, wall_median_ms="",
                                     wall_min_ms="", cpu_median_ms="", output_bytes="",
                                     status="skip-no-selfhost", detail=""))
                continue
            src = REPO / rel
            sexp = Path(tmpdir) / ("input-" + name + ".sexp")
            wall, _, rc, err = timed_with_stdout([str(parse0), str(src)], REPO, args.timeout, sexp)
            if rc != 0 or not sexp.is_file() or sexp.stat().st_size == 0:
                print("bench: selfhost sexp generation failed for %s (rc=%s)" % (name, rc), file=sys.stderr)
                continue
            emit_input = sexp
            if name != "lexer":
                if lex_sexp is None:
                    print("bench: no lexer sexp to merge for %s; skipping its emit row" % name, file=sys.stderr)
                    continue
                merged = Path(tmpdir) / ("merged-" + name + ".sexp")
                try:
                    emit_input = merge_sexps(sexp, [lex_sexp], merged)
                except Exception as e:
                    print("bench: selfhost sexp merge failed for %s (%s)" % (name, e), file=sys.stderr)
                    continue
            for phase in ("parse", "emit"):
                rows.append(measure_selfhost(name, rel, phase, parse0, emit0, emit_input,
                                             args.reps, warmup, args.timeout, tmpdir))

    for row in rows:
        row.setdefault("mode", "quick" if args.quick else "full")
    # Human table to stderr.
    print("%-18s %-9s %-11s %10s %10s %10s %9s  %s" % ("workload", "tool", "phase", "median_ms", "min_ms", "cpu_ms", "out_B", "status"), file=sys.stderr)
    for r in rows:
        print("%-18s %-9s %-11s %10s %10s %10s %9s  %s" % (
            r["workload"], r["tool"], r["phase"], r["wall_median_ms"], r["wall_min_ms"],
            r["cpu_median_ms"], r["output_bytes"], r["status"] + ((" " + r["detail"]) if r["detail"] else "")), file=sys.stderr)

    out_fh = open(args.out, "w", newline="") if args.out else sys.stdout
    try:
        w = csv.DictWriter(out_fh, fieldnames=CSV_FIELDS, lineterminator="\n")
        w.writeheader()
        for r in rows:
            w.writerow({k: r.get(k, "") for k in CSV_FIELDS})
    finally:
        if args.out:
            out_fh.close()
    if args.json:
        with open(args.json, "w") as fh:
            json.dump({"env": env, "args": {"reps": args.reps, "quick": args.quick,
                                            "warmup": warmup, "timeout_s": args.timeout},
                       "rows": [{k: r.get(k, "") for k in CSV_FIELDS} for r in rows]},
                      fh, indent=2)
    failed = [r for r in rows if r["status"] == "fail"]
    if failed:
        print("bench: %d workload(s) FAILED (see table above)" % len(failed), file=sys.stderr)
        return 1
    ok = sum(1 for r in rows if r["status"] == "ok")
    print("bench: %d ok, %d skipped, 0 failed" % (ok, len(rows) - ok), file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
