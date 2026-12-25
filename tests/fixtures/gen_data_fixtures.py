#!/usr/bin/env python3
"""Batch 8 data fixtures. Deterministic, dependency-tolerant:
pyarrow/PIL/ffmpeg pieces are skipped (reported) when unavailable."""
import os, struct, subprocess, sys, wave

out = sys.argv[1] if len(sys.argv) > 1 else "tests/fixtures"
os.makedirs(out, exist_ok=True)

def w(name, data, mode="wb"):
    with open(os.path.join(out, name), mode) as f:
        f.write(data)
    print("gen", name)

_csv_bytes = b"id,name,score\n1,alice,1.5\n2,bob,2.5\n3,carol,3.5\n"
w("data.csv", _csv_bytes)
import hashlib
w("expected_sha256.txt", (hashlib.sha256(_csv_bytes).hexdigest() + "\n").encode())
w("data.tsv", b"id\tname\n1\talice\n2\tbob\n")
w("data.jsonl", b'{"id": 1, "name": "alice", "score": 1.5}\n{"id": 2, "name": "bob", "score": 2.5}\n{"id": 3, "name": "carol", "score": 3.5}\n')
w("data.txt", b"hello\nworld\n")
w("bpe_corpus.txt", b"hello world hello world hello world\nhello world hello world hello world\nthe cat sat on the mat the cat sat\nhello world the cat\n")
w("bpe_empty.txt", b"")
w("data_bad.csv", b'id,name\n"unterminated,2\n3,x\n')
w("tiny_trunc.ppm", b"P6\n2 2\n255\n\x01\x02")

# 2x2 PPM P6: red, green / blue, (10,20,30)
w("tiny.ppm", b"P6\n2 2\n255\n" + bytes([255, 0, 0, 0, 255, 0, 0, 0, 255, 10, 20, 30]))
w("tiny_p3.ppm", b"P3\n2 2\n255\n255 0 0 0 255 0 0 0 255 10 20 30\n")

# 2x2 BMP 24-bit bottom-up: top row red,green; bottom row blue,(10,20,30) in RGB
def bmp_2x2():
    # stored bottom-up, BGR per pixel, rows padded to 4 bytes (6 -> 8)
    bottom = bytes([255, 0, 0, 30, 20, 10]) + b"\x00\x00"   # blue, (10,20,30) as BGR
    top = bytes([0, 0, 255, 0, 255, 0]) + b"\x00\x00"          # red, green as BGR
    pixels = bottom + top
    hdr = b"BM" + struct.pack("<IHHI", 54 + len(pixels), 0, 0, 54)
    dib = struct.pack("<IiiHHIIiiII", 40, 2, 2, 1, 24, 0, len(pixels), 2835, 2835, 0, 0)
    return hdr + dib + pixels
w("tiny.bmp", bmp_2x2())

# WAV fixtures
vals = [0, 16384, -16384, 32767, -32768, 8192, -8192, 0]
with wave.open(os.path.join(out, "tone.wav"), "wb") as wf:
    wf.setnchannels(1); wf.setsampwidth(2); wf.setframerate(8000)
    wf.writeframes(struct.pack("<8h", *vals))
print("gen tone.wav")
with open(os.path.join(out, "tone.wav"), "rb") as f:
    w("tone_trunc.wav", f.read(20))
with wave.open(os.path.join(out, "tone_stereo.wav"), "wb") as wf:
    wf.setnchannels(2); wf.setsampwidth(2); wf.setframerate(8000)
    wf.writeframes(struct.pack("<4h", 16384, -16384, 32767, 0))
print("gen tone_stereo.wav")

try:
    import pyarrow as pa
    import pyarrow.parquet as pq
    t = pa.table({
        "id": pa.array([1, 2, 3], type=pa.int64()),
        "name": pa.array(["alice", "bob", "carol"]),
        "score": pa.array([1.5, 2.5, 3.5], type=pa.float64()),
    })
    pq.write_table(t, os.path.join(out, "data.parquet"))
    print("gen data.parquet")
    pq.write_table(t, os.path.join(out, "data_plain.parquet"), use_dictionary=False, compression=None)
    print("gen data_plain.parquet")
    pq.write_table(t, os.path.join(out, "data_snappy.parquet"), use_dictionary=False, compression="snappy")
    print("gen data_snappy.parquet")
    pq.write_table(t, os.path.join(out, "data_gzip.parquet"), compression="gzip")
    print("gen data_gzip.parquet")
    types = pa.table({
        "flag": pa.array([True, False, True]),
        "i32": pa.array([10, -20, 30], type=pa.int32()),
        "i64": pa.array([10000000000, -2, 3], type=pa.int64()),
        "f64": pa.array([2.5, -0.25, 1e10], type=pa.float64()),
        "name": pa.array(["x", "yy", "zzz"]),
    })
    pq.write_table(types, os.path.join(out, "data_types.parquet"))
    print("gen data_types.parquet")
    nulls = pa.table({
        "id": pa.array([1, 2, 3], type=pa.int64()),
        "score": pa.array([1.5, None, 3.5], type=pa.float64()),
    })
    pq.write_table(nulls, os.path.join(out, "data_nulls.parquet"))
    print("gen data_nulls.parquet")
    with open(os.path.join(out, "data.parquet"), "rb") as f:
        w("data_trunc.parquet", f.read(32))
except Exception as e:
    print("skip data.parquet:", e)

try:
    from PIL import Image
    img = Image.new("RGB", (2, 2))
    img.putdata([(255, 0, 0), (0, 255, 0), (0, 0, 255), (10, 20, 30)])
    img.save(os.path.join(out, "tiny.png"))
    print("gen tiny.png")
    img.save(os.path.join(out, "tiny.jpg"), quality=95)
    print("gen tiny.jpg")
except Exception as e:
    print("skip png/jpg:", e)

ff = subprocess.run(["ffmpeg", "-version"], capture_output=True)
if ff.returncode == 0:
    r = subprocess.run(
        ["ffmpeg", "-y", "-v", "error", "-f", "lavfi",
         "-i", "testsrc=size=8x6:rate=2", "-frames:v", "3",
         os.path.join(out, "clip.mp4")],
        capture_output=True)
    print("gen clip.mp4" if r.returncode == 0 else "skip clip.mp4: " + r.stderr.decode()[:120])
else:
    print("skip clip.mp4: ffmpeg missing")
