#!/usr/bin/env python3
"""Hostile images for the decoders (make imagetest-host).

  stress.py <image_host_test> <work dir>

Writes files a hostile server could send - decompression bombs, absurd
dimensions, endless scans and frames - and decodes each with
image_host_test (ASan/UBSan) under a time limit. A caller accepts at most
64M pixels (image_host_test's MAX_PIXELS; the browser: 4M), so a header
past that must be refused before anything is allocated, and work must stay
proportional to the pixels accepted, never to what the file claims.
"""
import os
import struct
import subprocess
import sys
import time
import zlib

LIMIT = 20.0  # seconds, under ASan


def chunk(kind, data):
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))


def png(w, h, ctype, depth, raw, compress=True):
    ihdr = struct.pack(">IIBBBBB", w, h, depth, ctype, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw, 9) if compress else raw)
            + chunk(b"IEND", b""))


def png_bomb(w, h):
    # Zeros compress ~1000:1: a few KB that inflate to w * (4w + 1) bytes.
    z = zlib.compressobj(9)
    row = b"\0" * (w * 4 + 1)
    data = b"".join(z.compress(row) for _ in range(h)) + z.flush()
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0))
            + chunk(b"IDAT", data) + chunk(b"IEND", b""))


def jpeg_header(w, h, progressive=False):
    sof = bytes([0xFF, 0xC2 if progressive else 0xC0]) + struct.pack(">HBHHB", 11, 8, h, w, 1) + bytes([1, 0x11, 0])
    dqt = bytes([0xFF, 0xDB]) + struct.pack(">HB", 67, 0) + bytes([1] * 64)
    # One code of length 1 for symbol 0, in both DC and AC table 0.
    dht = bytes([0xFF, 0xC4]) + struct.pack(">H", 2 + 2 * 17 + 2)
    for cls in (0x00, 0x10):
        dht += bytes([cls, 1] + [0] * 15 + [0])
    return b"\xFF\xD8" + dqt + sof + dht


def jpeg_scans(w, h, scans):
    # A progressive image of DC scans, each all-zero data (every block
    # category 0) - work is per scan per block: MAX_SCANS bounds it.
    blocks = ((w + 7) // 8) * ((h + 7) // 8)
    sos = bytes([0xFF, 0xDA]) + struct.pack(">HB", 8, 1) + bytes([1, 0x00, 0, 0, 0])
    one = sos + b"\0" * ((blocks + 7) // 8)
    return jpeg_header(w, h, True) + one * scans + b"\xFF\xD9"


def gif(w, h, frames, fw, fh):
    out = b"GIF89a" + struct.pack("<HHBBB", w, h, 0x80, 0, 0) + b"\0\0\0\xff\xff\xff"
    for _ in range(frames):
        out += b"\x2C" + struct.pack("<HHHHB", 0, 0, fw, fh, 0) + b"\x02\x02\x44\x01\x00"
    return out + b";"


CASES = [
    # name, data, expected ("ok" / "fail")
    ("png_dims.png", png(65535, 65535, 6, 8, b"\0" * 10), "fail"),
    ("png_bomb_64m.png", png_bomb(8192, 8192), "ok"),     # exactly MAX_PIXELS: 256MB inflated from 260KB
    ("png_bomb_past.png", png_bomb(8193, 8192), "fail"),  # one column more: refused at the header
    ("png_short_idat.png", png(4096, 4096, 6, 8, zlib.compress(b"\0" * 1000)), "fail"),
    ("jpeg_dims.jpg", jpeg_header(65500, 65500) + b"\xFF\xD9", "fail"),
    ("jpeg_scans.jpg", jpeg_scans(1024, 1024, 5000), "ok"),
    ("gif_screen.gif", gif(65535, 65535, 1, 1, 1), "fail"),
    ("gif_frames.gif", gif(16, 16, 100000, 1, 1), "ok"),  # 100k frames: only the first is decoded
]


def main():
    tool, work = sys.argv[1], sys.argv[2]
    os.makedirs(work, exist_ok=True)
    bad = 0
    for name, data, want in CASES:
        path = os.path.join(work, name)
        with open(path, "wb") as f:
            f.write(data)
        t = time.time()
        r = subprocess.run([tool, "crash", path], capture_output=True, text=True, timeout=300)
        dt = time.time() - t
        got = r.stdout.split()[0] if r.returncode == 0 and r.stdout else "crash"
        ok = got == want and dt < LIMIT
        bad += not ok
        print("%-4s %-22s %9d bytes  %-5s (want %s)  %5.1fs" % ("ok" if ok else "FAIL", name, len(data), got, want, dt))
        if r.returncode != 0:
            print(r.stderr[-2000:])
    sys.exit(1 if bad else 0)


main()
