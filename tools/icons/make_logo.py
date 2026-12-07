#!/usr/bin/env python3
"""Cuts the start button's logo out of assets/icon.png (512x512 RGB): the
chip with its pins, the navy background made transparent, box-filtered
down to 48x48 RGBA. Plain zlib PNG reading/writing - no imaging library.

usage: make_logo.py <icon.png> <out.png>
"""
import struct
import sys
import zlib


def read_png(path):
    data = open(path, 'rb').read()
    assert data[:8] == b'\x89PNG\r\n\x1a\n'
    pos = 8
    idat = b''
    while pos < len(data):
        length, kind = struct.unpack('>I4s', data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + length]
        if kind == b'IHDR':
            width, height, depth, ctype, _, _, interlace = struct.unpack('>IIBBBBB', body)
            assert depth == 8 and ctype in (2, 6) and interlace == 0
        elif kind == b'IDAT':
            idat += body
        pos += 12 + length
    bpp = 4 if ctype == 6 else 3
    raw = zlib.decompress(idat)
    stride = width * bpp
    rows = []
    prev = bytearray(stride)
    for y in range(height):
        f = raw[y * (stride + 1)]
        line = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for i in range(stride):
            a = line[i - bpp] if i >= bpp else 0
            b = prev[i]
            c = prev[i - bpp] if i >= bpp else 0
            if f == 1:
                line[i] = (line[i] + a) & 0xFF
            elif f == 2:
                line[i] = (line[i] + b) & 0xFF
            elif f == 3:
                line[i] = (line[i] + (a + b) // 2) & 0xFF
            elif f == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                pred = a if pa <= pb and pa <= pc else (b if pb <= pc else c)
                line[i] = (line[i] + pred) & 0xFF
        rows.append([tuple(line[x * bpp:x * bpp + 3]) for x in range(width)])
        prev = line
    return width, height, rows


def write_png(path, width, height, rgba):
    raw = b''.join(b'\x00' + bytes(v for px in rgba[y] for v in px) for y in range(height))

    def chunk(kind, body):
        return struct.pack('>I', len(body)) + kind + body + struct.pack('>I', zlib.crc32(kind + body) & 0xFFFFFFFF)

    with open(path, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n')
        f.write(chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 6, 0, 0, 0)))
        f.write(chunk(b'IDAT', zlib.compress(raw, 9)))
        f.write(chunk(b'IEND', b''))


def main():
    width, height, rows = read_png(sys.argv[1])
    bg = rows[4][256]  # the navy background, away from every feature
    # The chip body plus its pins: 84..428 on both axes (pins start ~88).
    x0, y0, size = 84, 84, 344
    out_size = 48

    trace = rows[60][40]  # the circuit traces' lighter navy

    def opaque(px):
        # Transparent: the background, the traces, and the anti-aliased
        # blends between the two - every color near the bg..trace line.
        # The chip's near-black sits off that line (it is darker than the
        # background), the pins and the green mark far from it.
        d = [trace[i] - bg[i] for i in range(3)]
        p = [px[i] - bg[i] for i in range(3)]
        t = sum(p[i] * d[i] for i in range(3)) / sum(v * v for v in d)
        t = 0 if t < 0 else (1 if t > 1 else t)
        dist = sum((p[i] - t * d[i]) ** 2 for i in range(3)) ** 0.5
        return dist > 10

    out = []
    for oy in range(out_size):
        line = []
        for ox in range(out_size):
            sx0 = x0 + ox * size // out_size
            sx1 = x0 + (ox + 1) * size // out_size
            sy0 = y0 + oy * size // out_size
            sy1 = y0 + (oy + 1) * size // out_size
            r = g = b = n = total = 0
            for sy in range(sy0, sy1):
                for sx in range(sx0, sx1):
                    total += 1
                    px = rows[sy][sx]
                    if opaque(px):
                        r += px[0]
                        g += px[1]
                        b += px[2]
                        n += 1
            if n == 0:
                line.append((0, 0, 0, 0))
            else:
                line.append((r // n, g // n, b // n, 255 * n // total))
        out.append(line)
    write_png(sys.argv[2], out_size, out_size, out)


if __name__ == '__main__':
    main()
