#!/usr/bin/env python3
"""Independent reference for gfx_check's PNG lines: decodes the asset PNGs
with Python's zlib and a straightforward defilter (8-bit truecolor and
truecolor+alpha, non-interlaced - what the assets use), lays pixels out
the way png_decode_into() does (uint32 0xAARRGGBB, little-endian in
memory) and prints the same "pixel hash" lines.

usage: python3 tools/gfx_test/png_reference.py
"""
import os
import struct
import zlib

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..")
FILES = [("wallpaper", "wallpaper.png"), ("icon", "icon.png"), ("cursor", "cursor.png"),
         ("linkedin", "linkedin_banner.png"), ("facebook", "facebook_banner.png")]


def fnv1a64(data):
    h = 0xcbf29ce484222325
    for b in data:
        h ^= b
        h = (h * 0x100000001b3) & 0xFFFFFFFFFFFFFFFF
    return h


def paeth(a, b, c):
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    return a if pa <= pb and pa <= pc else (b if pb <= pc else c)


def decode(path):
    data = open(path, "rb").read()
    at, idat, w = 8, b"", None
    while at < len(data):
        length, kind = struct.unpack(">I4s", data[at:at + 8])
        body = data[at + 8:at + 8 + length]
        if kind == b"IHDR":
            w, h, depth, color, _, _, interlace = struct.unpack(">IIBBBBB", body)
            assert depth == 8 and color in (2, 6) and interlace == 0
        elif kind == b"IDAT":
            idat += body
        at += 12 + length
    bpp = 3 if color == 2 else 4
    raw = zlib.decompress(idat)
    stride = w * bpp
    prev = bytearray(stride)
    out = bytearray()
    for y in range(h):
        f = raw[y * (stride + 1)]
        line = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for x in range(stride):
            a = line[x - bpp] if x >= bpp else 0
            b = prev[x]
            c = prev[x - bpp] if x >= bpp else 0
            line[x] = (line[x] + (0, a, b, (a + b) // 2, paeth(a, b, c))[f]) & 0xFF
        for x in range(w):
            r, g, bl = line[x * bpp:x * bpp + 3]
            al = line[x * bpp + 3] if bpp == 4 else 255
            out += bytes((bl, g, r, al))
        prev = line
    return w, h, fnv1a64(out)


for name, file in FILES:
    w, h, digest = decode(os.path.join(ROOT, "assets", file))
    print(f"gfx: {name} width=0x{w:x}")
    print(f"gfx: {name} height=0x{h:x}")
    print(f"gfx: {name} pixel hash=0x{digest:x}")
