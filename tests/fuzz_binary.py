#!/usr/bin/env python3
# Batch 9 binary-parser fuzz replay driver (deterministic).
# For each seed fixture: original bytes, truncations, single-byte
# flips (seeded PRNG), header zero/0xFF overwrite, trailing garbage.
# Each case runs the ASan/UBSan fuzz_harness as its own process with
# a timeout; a case FAILS on sanitizer findings in stderr, nonzero
# exit, or timeout. Failing inputs are saved for minimization.
# Usage: python3 tests/fuzz_binary.py <harness-bin> <fixtures-dir>
import os, random, subprocess, sys

BIN = sys.argv[1]
FIX = sys.argv[2] if len(sys.argv) > 2 else "tests/fixtures"
FAILDIR = os.environ.get("FUZZ_FAILDIR", "/tmp/kx_fuzz_failures")
CASE_TIMEOUT = int(os.environ.get("FUZZ_CASE_TIMEOUT", "15"))
rng = random.Random(20261225)

SEED_FILES = [
    ("csv", "data.csv"), ("jsonl", "data.jsonl"), ("text", "data.txt"),
    ("parquet", "data.parquet"), ("parquet", "data_plain.parquet"),
    ("parquet", "data_types.parquet"), ("parquet", "data_nulls.parquet"),
    ("image", "tiny.ppm"), ("image", "tiny_p3.ppm"), ("image", "tiny.bmp"),
    ("image", "tiny.png"), ("image", "tiny.jpg"),
    ("wav", "tone.wav"), ("wav", "tone_stereo.wav"),
    ("safetensors", "tiny_llama/model.safetensors"),
    ("gguf", "tiny_llama_gguf/model.gguf"),
    ("model", "tiny_vit/model.safetensors"),
    ("model", "tiny_whisper/model.safetensors"),
    ("model", "tiny_unet/model.safetensors"),
    ("onnx", "tiny_gemm.onnx"),
    ("pytorch", "tiny_pt_small.pt"),
    ("pytorch", "tiny_pt_small_deflated.pt"),
    ("pytorch", "tiny_llama_pt/model.pt"),
]

def mutations(data):
    yield "orig", data
    n = len(data)
    if n == 0:
        yield "empty", data
        return
    for name, cut in [("trunc25", n // 4), ("trunc50", n // 2),
                      ("trunc75", (3 * n) // 4), ("truncminus1", n - 1),
                      ("trunc1", 1), ("empty", 0)]:
        yield name, data[:cut]
    for i in range(20):
        b = bytearray(data)
        pos = rng.randrange(n)
        b[pos] ^= 1 << rng.randrange(8)
        yield "flip%d" % i, bytes(b)
    for i in range(4):
        b = bytearray(data)
        pos = rng.randrange(n)
        b[pos] = rng.randrange(256)
        yield "set%d" % i, bytes(b)
    k = min(16, n)
    yield "hdrzero", b"\x00" * k + data[k:]
    yield "hdrff", b"\xff" * k + data[k:]
    yield "trailgarbage", data + bytes(rng.randrange(256) for _ in range(64))
    # repeated chunk (growth-style mutation)
    if n > 8:
        yield "repeat", data[: n // 2] + data[: n // 2] + data[n // 2:]

def run_case(fmt, payload, tag):
    path = "/tmp/kx_fuzz_case.bin"
    with open(path, "wb") as f:
        f.write(payload)
    env = dict(os.environ)
    env["ASAN_OPTIONS"] = "abort_on_error=1:detect_leaks=0"
    env["UBSAN_OPTIONS"] = "print_stacktrace=1:halt_on_error=1"
    try:
        r = subprocess.run([BIN, fmt, path], capture_output=True,
                           timeout=CASE_TIMEOUT, env=env)
    except subprocess.TimeoutExpired:
        return ("timeout", b"")
    err = r.stderr or b""
    if r.returncode != 0 or b"AddressSanitizer" in err or b"runtime error:" in err or b"ThreadSanitizer" in err:
        return ("crash rc=%d" % r.returncode, err)
    return (None, err)

def main():
    os.makedirs(FAILDIR, exist_ok=True)
    total = 0
    fails = 0
    for fmt, rel in SEED_FILES:
        seed_path = os.path.join(FIX, rel)
        if not os.path.exists(seed_path):
            print("skip %s (missing %s)" % (fmt, rel))
            continue
        with open(seed_path, "rb") as f:
            data = f.read()
        for tag, payload in mutations(data):
            total += 1
            why, err = run_case(fmt, payload, tag)
            if why is not None:
                fails += 1
                out = os.path.join(FAILDIR, "%s_%s_%s.bin" % (fmt, os.path.basename(rel), tag))
                with open(out, "wb") as f:
                    f.write(payload)
                print("FAIL %s %s %s (%s) saved %s" % (fmt, rel, tag, why, out))
                if err:
                    print(err.decode(errors="replace")[:2000])
        print("ok %s %s (%d cases so far)" % (fmt, rel, total))
    print("fuzz-binary: %d cases, %d failures" % (total, fails))
    return 1 if fails else 0

if __name__ == "__main__":
    sys.exit(main())
