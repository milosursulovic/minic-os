#!/usr/bin/env python3
"""Writes the GIF test images in tools/image_test/gifs/: the edge cases a
browser's GIF decoder meets - local and missing palettes, transparency,
interlacing, frames off or beyond the logical screen, indices past the
palette, every LZW minimum code size, a full code table (deferred clear),
bad codes, too much and too little pixel data, truncated files, odd
blocks, and animations with every disposal method.

Chrome decodes the same files for the reference (compare.py); this only
has to write them. Standard library only.

usage: python3 tools/image_test/mkgif.py [out dir]
"""
import os
import struct
import sys


def lzw(indices, min_size, clear_every=None, defer=False, bad_code_at=None):
    """GIF LZW. clear_every: emit a clear after that many codes; defer: never
    clear when the table fills (decoders must keep going at width 12);
    bad_code_at: replace the n-th code with one past the table."""
    clear, eoi = 1 << min_size, (1 << min_size) + 1
    out_codes = []  # (code, width)
    width = min_size + 1
    table = {}
    nxt = eoi + 1

    def reset():
        nonlocal table, nxt, width
        table = {(i,): i for i in range(clear)}
        nxt = eoi + 1
        width = min_size + 1

    reset()
    out_codes.append((clear, width))
    cur = ()
    count = 0
    for px in indices:
        cand = cur + (px,)
        if cand in table:
            cur = cand
            continue
        code = table[cur]
        if bad_code_at is not None and len(out_codes) == bad_code_at:
            code = nxt + 5
        out_codes.append((code, width))
        count += 1
        if nxt < 4096:
            # The decoder adds this entry one code later, so the width grows
            # only once the entry that needs it exists.
            table[cand] = nxt
            if nxt == (1 << width) and width < 12:
                width += 1
            nxt += 1
        elif not defer:
            out_codes.append((clear, width))
            reset()
        if clear_every and count % clear_every == 0:
            out_codes.append((clear, width))
            reset()
        cur = (px,)
    if cur:
        out_codes.append((table[cur], width))
        # The decoder adds an entry for this code too; mirror its width bump.
        if nxt < 4096 and nxt == (1 << width) and width < 12:
            width += 1
    out_codes.append((eoi, width))
    acc = n = 0
    data = bytearray()
    for code, w in out_codes:
        acc |= code << n
        n += w
        while n >= 8:
            data.append(acc & 0xFF)
            acc >>= 8
            n -= 8
    if n:
        data.append(acc & 0xFF)
    return bytes(data)


def sub_blocks(data, size=255):
    out = bytearray()
    for i in range(0, len(data), size):
        chunk = data[i:i + size]
        out.append(len(chunk))
        out += chunk
    out.append(0)
    return bytes(out)


def palette(n, seed=0):
    out = bytearray()
    for i in range(n):
        out += bytes(((i * 67 + seed * 31) % 256, (i * 151 + 40 + seed * 7) % 256, (255 - i * 29 + seed) % 256))
    return bytes(out)


def size_bits(n):
    b = 0
    while (2 << b) < n:
        b += 1
    return b


def header(w, h, gpal=None, bg=0, version=b"89a"):
    flags = 0
    if gpal is not None:
        flags = 0x80 | (7 << 4) | size_bits(len(gpal) // 3)
    out = b"GIF" + version + struct.pack("<HHBBB", w, h, flags, bg, 0)
    if gpal is not None:
        out += gpal + bytes(3 * (2 << size_bits(len(gpal) // 3)) - len(gpal))
    return out


def gce(delay=0, transparent=None, disposal=0):
    flags = (disposal << 2) | (1 if transparent is not None else 0)
    return b"\x21\xF9\x04" + struct.pack("<BHB", flags, delay, transparent or 0) + b"\x00"


def frame(x, y, w, h, indices, min_size=8, lpal=None, interlace=False, data=None, **kw):
    flags = 0
    if lpal is not None:
        flags |= 0x80 | size_bits(len(lpal) // 3)
    if interlace:
        flags |= 0x40
    out = b"\x2C" + struct.pack("<HHHHB", x, y, w, h, flags)
    if lpal is not None:
        out += lpal + bytes(3 * (2 << size_bits(len(lpal) // 3)) - len(lpal))
    if interlace:
        rows = [indices[r * w:(r + 1) * w] for r in range(h)]
        order = list(range(0, h, 8)) + list(range(4, h, 8)) + list(range(2, h, 4)) + list(range(1, h, 2))
        indices = [p for r in order for p in rows[r]]
    if data is None:
        data = lzw(indices, min_size, **kw)
    return out + bytes([min_size]) + sub_blocks(data)


def pattern(w, h, colors, seed=1):
    out = []
    s = seed
    for y in range(h):
        for x in range(w):
            s = (s * 1103515245 + 12345) & 0x7FFFFFFF
            v = ((x // 2 + y // 3) + (s >> 20) % 3) % colors
            out.append(v)
    return out


def noise(w, h, colors, seed=7):
    out = []
    s = seed
    for _ in range(w * h):
        s = (s * 1103515245 + 12345) & 0x7FFFFFFF
        out.append((s >> 16) % colors)
    return out


TRAILER = b"\x3B"
NETSCAPE = b"\x21\xFF\x0BNETSCAPE2.0\x03\x01\x00\x00\x00"


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "gifs")
    os.makedirs(out, exist_ok=True)

    def write(name, data):
        with open(os.path.join(out, name), "wb") as f:
            f.write(data)

    P16 = palette(16)
    P256 = palette(256)
    write("basic.gif", header(13, 9, P16) + frame(0, 0, 13, 9, pattern(13, 9, 16)) + TRAILER)
    write("gif87a.gif", header(13, 9, P16, version=b"87a") + frame(0, 0, 13, 9, pattern(13, 9, 16)) + TRAILER)
    write("local_palette.gif", header(11, 7, P16) + frame(0, 0, 11, 7, pattern(11, 7, 8), lpal=palette(8, 5)) + TRAILER)
    write("no_palette.gif", header(11, 7) + frame(0, 0, 11, 7, pattern(11, 7, 4), min_size=2) + TRAILER)
    write("transparent.gif", header(12, 10, P16) + gce(transparent=3) + frame(0, 0, 12, 10, pattern(12, 10, 16)) + TRAILER)
    write("transparent_oob.gif", header(12, 10, P16) + gce(transparent=200) + frame(0, 0, 12, 10, pattern(12, 10, 16)) + TRAILER)
    for h in (1, 2, 3, 5, 8, 9, 17):
        write("interlace_h%d.gif" % h, header(6, h, P16) + frame(0, 0, 6, h, pattern(6, h, 16), interlace=True) + TRAILER)
    write("offset.gif", header(20, 16, P16, bg=5) + frame(4, 3, 9, 7, pattern(9, 7, 16)) + TRAILER)
    write("beyond_screen.gif", header(10, 8, P16) + frame(4, 3, 12, 9, pattern(12, 9, 16)) + TRAILER)
    write("screen_zero.gif", header(0, 0, P16) + frame(0, 0, 9, 6, pattern(9, 6, 16)) + TRAILER)
    write("frame_zero.gif", header(9, 6, P16) + frame(0, 0, 0, 0, [], min_size=2) + TRAILER)
    write("index_oob.gif", header(10, 6, palette(4)) + frame(0, 0, 10, 6, pattern(10, 6, 8), min_size=3) + TRAILER)
    for m in range(1, 9):
        colors = max(2, 1 << m)
        write("mincode%d.gif" % m, header(9, 7, palette(min(256, colors))) + frame(0, 0, 9, 7, pattern(9, 7, colors), min_size=m) + TRAILER)
    write("mincode9.gif", header(9, 7, P256) + frame(0, 0, 9, 7, pattern(9, 7, 16), min_size=9,
                                                     data=lzw(pattern(9, 7, 16), 8)) + TRAILER)
    write("mincode0.gif", header(9, 7, P16) + frame(0, 0, 9, 7, [0] * 63, min_size=0, data=lzw([0] * 63, 2)) + TRAILER)
    noisy = noise(96, 96, 256)
    write("table_full_clear.gif", header(96, 96, P256) + frame(0, 0, 96, 96, noisy) + TRAILER)
    write("table_full_defer.gif", header(96, 96, P256) + frame(0, 0, 96, 96, noisy, defer=True) + TRAILER)
    write("clears.gif", header(30, 20, P16) + frame(0, 0, 30, 20, pattern(30, 20, 16), clear_every=7) + TRAILER)
    write("bad_code.gif", header(30, 20, P16) + frame(0, 0, 30, 20, pattern(30, 20, 16), bad_code_at=40) + TRAILER)
    write("bad_first_code.gif", header(30, 20, P16) + frame(0, 0, 30, 20, pattern(30, 20, 16), bad_code_at=1) + TRAILER)
    write("too_little_data.gif", header(16, 12, P16) + frame(0, 0, 16, 12, pattern(16, 6, 16)) + TRAILER)
    write("too_much_data.gif", header(16, 6, P16) + frame(0, 0, 16, 6, pattern(16, 12, 16)) + TRAILER)
    full = header(24, 16, P16) + frame(0, 0, 24, 16, pattern(24, 16, 16)) + TRAILER
    write("truncated_data.gif", full[:len(full) * 2 // 3])
    write("truncated_header.gif", full[:20])
    write("no_trailer.gif", full[:-1])
    write("garbage_after.gif", full + b"garbage" * 5)
    write("small_subblocks.gif", header(16, 10, P16) + frame(0, 0, 16, 10, pattern(16, 10, 16))[:0] +
          b"\x2C" + struct.pack("<HHHHB", 0, 0, 16, 10, 0) + b"\x08" +
          sub_blocks(lzw(pattern(16, 10, 16), 8), 3) + TRAILER)
    write("extensions.gif", header(10, 6, P16) + NETSCAPE + b"\x21\xFE\x05hello\x00" +
          b"\x21\x01\x0C" + bytes(12) + b"\x02ab\x00" + b"\x21\x99\x02zz\x00" +
          frame(0, 0, 10, 6, pattern(10, 6, 16)) + TRAILER)
    write("unknown_block.gif", header(10, 6, P16) + b"\x99" + frame(0, 0, 10, 6, pattern(10, 6, 16)) + TRAILER)
    write("bg_index.gif", header(14, 10, P16, bg=9) + gce(transparent=0) + frame(2, 2, 6, 5, pattern(6, 5, 16)) + TRAILER)

    # Animations: frame 0 is what an <img>'s first paint and createImageBitmap
    # show; the rest are composited by the disposal of the frame before.
    def anim(name, disposals, transparent=None, w=16, h=12):
        data = header(w, h, P16) + NETSCAPE
        rects = [(0, 0, w, h), (3, 2, 8, 6), (6, 4, 9, 7), (1, 1, 5, 9)]
        for i, d in enumerate(disposals):
            x, y, fw, fh = rects[i % len(rects)]
            fw, fh = min(fw, w - x), min(fh, h - y)
            data += gce(delay=10, transparent=transparent, disposal=d)
            data += frame(x, y, fw, fh, pattern(fw, fh, 16, seed=i + 3))
        write(name, data + TRAILER)

    anim("anim_none.gif", [1, 1, 1, 1])
    anim("anim_background.gif", [2, 2, 2, 2])
    anim("anim_previous.gif", [1, 3, 3, 1])
    anim("anim_transparent.gif", [1, 1, 2, 3], transparent=2)
    anim("anim_disposal7.gif", [7, 5, 4, 0])


if __name__ == "__main__":
    main()
