#!/usr/bin/env python3
"""Regenerate the Rust-stdlib binary fixtures (png_ref, png_pixels,
brotli_ref, brotli_junk) consumed by tests/t_png.fl and tests/t_brotli.fl.

png_ref.bin: 3x2 RGB PNG from Python zlib (independent producer), pixel
byte ((x*3+c)*60 + y*20) % 256, 86 bytes. png_pixels.bin: raw 2x2 RGB
(red, green, blue, white). brotli_ref.bin: reference `brotli` CLI
quality-9 stream of the quick-brown-fox sentence x64 (54 bytes -> 2880);
regenerated only when the CLI exists, else the committed file stands.
brotli_junk.bin: fixed 8 invalid bytes.
"""
import os
import struct
import subprocess
import zlib

out = os.path.dirname(os.path.abspath(__file__))


def chunk(typ, data):
    return (struct.pack(">I", len(data)) + typ + data +
            struct.pack(">I", zlib.crc32(typ + data) & 0xFFFFFFFF))


w, h = 3, 2
raw = b""
for y in range(h):
    raw += b"\x00"
    for x in range(w):
        for c in range(3):
            raw += bytes([((x * 3 + c) * 60 + y * 20) % 256])
png = b"\x89PNG\r\n\x1a\n"
png += chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
png += chunk(b"IDAT", zlib.compress(raw))
png += chunk(b"IEND", b"")
open(os.path.join(out, "png_ref.bin"), "wb").write(png)
print("gen png_ref.bin", len(png))

open(os.path.join(out, "png_pixels.bin"), "wb").write(
    bytes([255, 0, 0, 0, 255, 0, 0, 0, 255, 255, 255, 255]))
print("gen png_pixels.bin")

ref = os.path.join(out, "brotli_ref.bin")
text = b"The quick brown fox jumps over the lazy dog. " * 64
cli = subprocess.run(["brotli", "-q", "9", "-c"], input=text,
                     capture_output=True)
if cli.returncode == 0 and len(cli.stdout) == 54:
    open(ref, "wb").write(cli.stdout)
    print("gen brotli_ref.bin", len(cli.stdout))
else:
    print("skip brotli_ref.bin: brotli CLI unavailable or size mismatch")

open(os.path.join(out, "brotli_junk.bin"), "wb").write(
    bytes.fromhex("deadbeef00112233"))
print("gen brotli_junk.bin")
