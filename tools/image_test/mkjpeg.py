#!/usr/bin/env python3
"""Writes the JPEG test images in tools/image_test/samples/ - the cases the
public corpora miss: every chroma sampling layout (4:2:2, 4:4:0, 4:1:1,
mixed and odd factors, images narrower than the filter), restart
intervals in sequential and progressive files, successive approximation,
non-interleaved scans, Adobe RGB/CMYK/YCCK, and all eight EXIF
orientations.

A small encoder on the standard library only: float DCT, the T.81 Annex K
quantization tables at quality 75, Huffman tables optimized per scan
(K.2), libjpeg's progressive encoding (EOB runs, refinement correction
bits). Whatever it writes, the check is that Chrome and proc/lib/jpeg
decode the same pixels from it (compare.py makes Chrome's reference).

usage: python3 tools/image_test/mkjpeg.py [out dir]
"""
import math
import os
import struct
import sys

ZIGZAG = [0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14,
          21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60,
          61, 54, 47, 55, 62, 63]

LUMA_Q = [16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55, 14, 13, 16, 24, 40, 57, 69, 56, 14, 17, 22, 29,
          51, 87, 80, 62, 18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64, 81, 104, 113, 92, 49, 64, 78, 87, 103, 121,
          120, 101, 72, 92, 95, 98, 112, 100, 103, 99]
CHROMA_Q = [17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99, 99, 99, 47, 66, 99,
            99, 99, 99, 99, 99] + [99] * 32


def scaled(table, quality=75):
    s = 5000 // quality if quality < 50 else 200 - quality * 2
    return [min(255, max(1, (v * s + 50) // 100)) for v in table]


# ---- the picture -------------------------------------------------------------

def picture(w, h, channels):
    """Smooth gradients, hard edges and a little noise, per channel."""
    seed = 12345
    out = []
    for c in range(channels):
        plane = []
        for y in range(h):
            row = []
            for x in range(w):
                seed = (seed * 1103515245 + 12345) & 0x7FFFFFFF
                v = (x * 255 // max(1, w - 1) * (c + 1) + y * 255 // max(1, h - 1) * (3 - c % 3)) // 3
                if ((x // 5) + (y // 4) + c) % 3 == 0:
                    v = 255 - v
                if (x - w // 2) ** 2 + (y - h // 2) ** 2 < (min(w, h) // 3) ** 2:
                    v = (v + 96 * (c + 1)) % 256
                v += (seed >> 16) % 17 - 8
                row.append(min(255, max(0, v)))
            plane.append(row)
        out.append(plane)
    return out


def rgb_to_ycc(planes):
    r, g, b = planes
    h, w = len(r), len(r[0])
    y = [[0] * w for _ in range(h)]
    cb = [[0] * w for _ in range(h)]
    cr = [[0] * w for _ in range(h)]
    for j in range(h):
        for i in range(w):
            R, G, B = r[j][i], g[j][i], b[j][i]
            y[j][i] = round(0.299 * R + 0.587 * G + 0.114 * B)
            cb[j][i] = min(255, max(0, round(-0.168736 * R - 0.331264 * G + 0.5 * B + 128)))
            cr[j][i] = min(255, max(0, round(0.5 * R - 0.418688 * G - 0.081312 * B + 128)))
    return [y, cb, cr]


# ---- DCT and blocks ----------------------------------------------------------

COS = [[math.cos((2 * x + 1) * u * math.pi / 16) for x in range(8)] for u in range(8)]


def fdct(block):
    out = [0.0] * 64
    for v in range(8):
        for u in range(8):
            s = 0.0
            for y in range(8):
                cy = COS[v][y]
                row = block[y * 8:y * 8 + 8]
                for x in range(8):
                    s += (row[x] - 128) * COS[u][x] * cy
            cu = 1 / math.sqrt(2) if u == 0 else 1
            cv = 1 / math.sqrt(2) if v == 0 else 1
            out[v * 8 + u] = s * cu * cv / 4
    return out


class Component:
    def __init__(self, cid, h, v, tq, samples, hmax, vmax, mcus_x, mcus_y):
        self.id, self.h, self.v, self.tq = cid, h, v, tq
        W, H = len(samples[0]), len(samples)
        # Box-filter down to this component's size, then pad by replication.
        sw = (W * h + hmax - 1) // hmax
        sh = (H * v + vmax - 1) // vmax
        fx, fy = hmax // h, vmax // v
        small = []
        for j in range(sh):
            row = []
            for i in range(sw):
                acc = n = 0
                for dy in range(fy):
                    for dx in range(fx):
                        yy, xx = min(H - 1, j * fy + dy), min(W - 1, i * fx + dx)
                        acc += samples[yy][xx]
                        n += 1
                row.append((acc + n // 2) // n)
            small.append(row)
        self.bw, self.bh = mcus_x * h, mcus_y * v
        self.real_bw, self.real_bh = (sw + 7) // 8, (sh + 7) // 8
        self.blocks = []
        for by in range(self.bh):
            line = []
            for bx in range(self.bw):
                blk = [small[min(sh - 1, by * 8 + y)][min(sw - 1, bx * 8 + x)] for y in range(8) for x in range(8)]
                line.append(blk)
            self.blocks.append(line)

    def quantize(self, q):
        for line in self.blocks:
            for i, blk in enumerate(line):
                d = fdct(blk)
                line[i] = [int(round(d[k] / q[k])) for k in range(64)]


# ---- Huffman -----------------------------------------------------------------

def build_table(freq):
    """T.81 Annex K.2: code lengths limited to 16, as (bits[16], values)."""
    freq = list(freq) + [1]  # reserved symbol 256 keeps codes from being all ones
    codesize = [0] * 257
    others = [-1] * 257
    while True:
        c1 = c2 = -1
        v1 = v2 = None
        for i in range(257):
            if freq[i] and (v1 is None or freq[i] <= v1):
                v1, c1 = freq[i], i
        for i in range(257):
            if freq[i] and i != c1 and (v2 is None or freq[i] <= v2):
                v2, c2 = freq[i], i
        if c2 < 0:
            break
        freq[c1] += freq[c2]
        freq[c2] = 0
        codesize[c1] += 1
        while others[c1] >= 0:
            c1 = others[c1]
            codesize[c1] += 1
        others[c1] = c2
        codesize[c2] += 1
        while others[c2] >= 0:
            c2 = others[c2]
            codesize[c2] += 1
    bits = [0] * 33
    for i in range(257):
        if codesize[i]:
            bits[codesize[i]] += 1
    for i in range(32, 16, -1):
        while bits[i] > 0:
            j = i - 2
            while bits[j] == 0:
                j -= 1
            bits[i] -= 2
            bits[i - 1] += 1
            bits[j + 1] += 2
            bits[j] -= 1
    i = 16
    while bits[i] == 0:
        i -= 1
    bits[i] -= 1
    vals = [s for size in range(1, 33) for s in range(256) if codesize[s] == size]
    return bits[1:17], vals


def codes(bits, vals):
    table, code, k = {}, 0, 0
    for length in range(1, 17):
        for _ in range(bits[length - 1]):
            table[vals[k]] = (code, length)
            code += 1
            k += 1
        code <<= 1
    return table


class Writer:
    """Collects symbol counts (tables None) or writes the entropy-coded bits."""

    def __init__(self, tables=None):
        self.tables = tables
        self.counts = {}
        self.out = bytearray()
        self.acc = 0
        self.n = 0

    def symbol(self, table_id, s):
        if self.tables is None:
            self.counts.setdefault(table_id, [0] * 256)[s] += 1
        else:
            code, length = self.tables[table_id][s]
            self.bits(code, length)

    def bits(self, value, n):
        if self.tables is None or n == 0:
            return
        self.acc = (self.acc << n) | (value & ((1 << n) - 1))
        self.n += n
        while self.n >= 8:
            b = (self.acc >> (self.n - 8)) & 0xFF
            self.out.append(b)
            if b == 0xFF:
                self.out.append(0)
            self.n -= 8
        self.acc &= (1 << self.n) - 1

    def flush(self):
        if self.tables is not None and self.n:
            self.bits((1 << (8 - self.n)) - 1, 8 - self.n)

    def restart(self, k):
        self.flush()
        if self.tables is not None:
            self.out += bytes((0xFF, 0xD0 + (k & 7)))


def nbits(v):
    v = abs(v)
    return v.bit_length()


def value_bits(v, n):
    return v if v >= 0 else v + (1 << n) - 1


# ---- scans -------------------------------------------------------------------

class Scan:
    def __init__(self, comps, ss=0, se=63, ah=0, al=0):
        self.comps, self.ss, self.se, self.ah, self.al = comps, ss, se, ah, al


def mcu_blocks(scan, comps, mcus_x, mcus_y):
    """(component index, block) in decoding order, with a flag before each MCU."""
    if len(scan.comps) == 1:
        c = comps[scan.comps[0]]
        for by in range(c.real_bh):
            for bx in range(c.real_bw):
                yield True, scan.comps[0], c.blocks[by][bx]
    else:
        for my in range(mcus_y):
            for mx in range(mcus_x):
                first = True
                for ci in scan.comps:
                    c = comps[ci]
                    for v in range(c.v):
                        for h in range(c.h):
                            yield first, ci, c.blocks[my * c.v + v][mx * c.h + h]
                            first = False


def encode_scan(w, scan, comps, mcus_x, mcus_y, restart, progressive):
    pred = {}
    state = {"eobrun": 0, "be": []}
    mcu = 0
    rst = 0
    dc_id = lambda ci: ("dc", ci)
    ac_id = lambda ci: ("ac", ci)

    def emit_eobrun(ci):
        if state["eobrun"]:
            t = state["eobrun"]
            n = t.bit_length() - 1
            w.symbol(ac_id(ci), n << 4)
            w.bits(t, n)
            state["eobrun"] = 0
            for b in state["be"]:
                w.bits(b, 1)
            state["be"] = []

    for first, ci, blk in mcu_blocks(scan, comps, mcus_x, mcus_y):
        if first:
            if restart and mcu and mcu % restart == 0:
                emit_eobrun(scan.comps[0])
                w.restart(rst)
                rst += 1
                pred = {}
            mcu += 1
        coef = [blk[ZIGZAG[k]] for k in range(64)]  # zigzag order
        if not progressive:
            diff = coef[0] - pred.get(ci, 0)
            pred[ci] = coef[0]
            n = nbits(diff)
            w.symbol(dc_id(ci), n)
            w.bits(value_bits(diff, n), n)
            r = 0
            for k in range(1, 64):
                if coef[k] == 0:
                    r += 1
                    continue
                while r > 15:
                    w.symbol(ac_id(ci), 0xF0)
                    r -= 16
                n = nbits(coef[k])
                w.symbol(ac_id(ci), (r << 4) | n)
                w.bits(value_bits(coef[k], n), n)
                r = 0
            if r:
                w.symbol(ac_id(ci), 0)
        elif scan.ss == 0 and scan.ah == 0:
            v = coef[0] >> scan.al
            diff = v - pred.get(ci, 0)
            pred[ci] = v
            n = nbits(diff)
            w.symbol(dc_id(ci), n)
            w.bits(value_bits(diff, n), n)
        elif scan.ss == 0:
            w.bits((coef[0] >> scan.al) & 1, 1)
        elif scan.ah == 0:
            r = 0
            for k in range(scan.ss, scan.se + 1):
                t = coef[k]
                a = abs(t) >> scan.al
                if a == 0:
                    r += 1
                    continue
                emit_eobrun(ci)
                while r > 15:
                    w.symbol(ac_id(ci), 0xF0)
                    r -= 16
                n = a.bit_length()
                w.symbol(ac_id(ci), (r << 4) | n)
                w.bits(a if t > 0 else (~a) & ((1 << n) - 1), n)
                r = 0
            if r:
                state["eobrun"] += 1
                if state["eobrun"] == 0x7FFF:
                    emit_eobrun(ci)
        else:
            absv = [abs(coef[k]) >> scan.al for k in range(64)]
            eob = 0
            for k in range(scan.ss, scan.se + 1):
                if absv[k] == 1:
                    eob = k
            r = 0
            br = []
            for k in range(scan.ss, scan.se + 1):
                a = absv[k]
                if a == 0:
                    r += 1
                    continue
                while r > 15 and k <= eob:
                    emit_eobrun(ci)
                    w.symbol(ac_id(ci), 0xF0)
                    r -= 16
                    for b in br:
                        w.bits(b, 1)
                    br = []
                if a > 1:
                    br.append(a & 1)
                    continue
                emit_eobrun(ci)
                w.symbol(ac_id(ci), (r << 4) | 1)
                w.bits(1 if coef[k] > 0 else 0, 1)
                for b in br:
                    w.bits(b, 1)
                br = []
                r = 0
            if r > 0 or br:
                state["eobrun"] += 1
                state["be"] += br
                if state["eobrun"] == 0x7FFF or len(state["be"]) > 1000 - 64 + 1:
                    emit_eobrun(ci)
    emit_eobrun(scan.comps[0])
    w.flush()


# ---- file --------------------------------------------------------------------

def segment(marker, body):
    return bytes((0xFF, marker)) + struct.pack(">H", len(body) + 2) + body


def exif(orientation):
    ifd = struct.pack("<HHHIHH", 1, 0x0112, 3, 1, orientation, 0) + struct.pack("<I", 0)
    return segment(0xE1, b"Exif\0\0" + b"II*\0" + struct.pack("<I", 8) + ifd)


def encode(path, w, h, sampling, color="ycc", progressive=None, restart=0, separate=False, orientation=None):
    """sampling: (h, v) per component. color: ycc, gray, rgb, cmyk, ycck."""
    channels = len(sampling)
    planes = picture(w, h, 3 if color in ("ycc", "rgb") else channels)
    if color == "ycc":
        planes = rgb_to_ycc(planes)
    hmax = max(s[0] for s in sampling)
    vmax = max(s[1] for s in sampling)
    mcus_x = (w + 8 * hmax - 1) // (8 * hmax)
    mcus_y = (h + 8 * vmax - 1) // (8 * vmax)
    qt = [scaled(LUMA_Q), scaled(CHROMA_Q)]
    comps = []
    for i, (sh, sv) in enumerate(sampling):
        tq = 1 if (color in ("ycc", "ycck") and i in (1, 2)) else 0
        c = Component(i + 1, sh, sv, tq, planes[i], hmax, vmax, mcus_x, mcus_y)
        c.quantize(qt[tq])
        comps.append(c)

    out = bytearray(b"\xFF\xD8")
    if color in ("ycc", "gray"):
        out += segment(0xE0, b"JFIF\0\x01\x01\0\0\x01\0\x01\0\0")
    if orientation:
        out += exif(orientation)
    if color in ("rgb", "cmyk", "ycck"):
        transform = {"rgb": 0, "cmyk": 0, "ycck": 2}[color]
        out += segment(0xEE, b"Adobe" + struct.pack(">HHHB", 100, 0, 0, transform))
    for t in range(2):
        out += segment(0xDB, bytes([t]) + bytes(qt[t][ZIGZAG[k]] for k in range(64)))
    sof = struct.pack(">BHHB", 8, h, w, channels)
    for c in comps:
        sof += bytes((c.id, (c.h << 4) | c.v, c.tq))
    out += segment(0xC2 if progressive else 0xC0, sof)
    if restart:
        out += segment(0xDD, struct.pack(">H", restart))

    all_comps = list(range(channels))
    if progressive:
        scans = progressive(all_comps)
    elif separate:
        scans = [Scan([i]) for i in all_comps]
    else:
        scans = [Scan(all_comps)]
    for scan in scans:
        counter = Writer()
        encode_scan(counter, scan, comps, mcus_x, mcus_y, restart, bool(progressive))
        tables, dht = {}, bytearray()
        for slot, ci in enumerate(scan.comps):
            for kind, cls in (("dc", 0), ("ac", 1)):
                key = (kind, ci)
                if key not in counter.counts:
                    continue
                bits, vals = build_table(counter.counts[key])
                tables[key] = codes(bits, vals)
                dht += bytes([(cls << 4) | slot]) + bytes(bits) + bytes(vals)
        if dht:
            out += segment(0xC4, bytes(dht))
        sos = bytes([len(scan.comps)])
        for slot, ci in enumerate(scan.comps):
            sos += bytes((comps[ci].id, (slot << 4) | slot))
        sos += bytes((scan.ss, scan.se, (scan.ah << 4) | scan.al))
        out += segment(0xDA, sos)
        writer = Writer(tables)
        encode_scan(writer, scan, comps, mcus_x, mcus_y, restart, bool(progressive))
        out += writer.out
    out += b"\xFF\xD9"
    with open(path, "wb") as f:
        f.write(out)


def full_progression(comps):
    """libjpeg's default progressive script, generalized to any components."""
    s = [Scan(comps, 0, 0, 0, 1)]
    for c in comps:
        s.append(Scan([c], 1, 5, 0, 2))
    for c in comps:
        s.append(Scan([c], 6, 63, 0, 2))
    for c in comps:
        s.append(Scan([c], 1, 63, 2, 1))
    s.append(Scan(comps, 0, 0, 1, 0))
    for c in comps:
        s.append(Scan([c], 1, 63, 1, 0))
    return s


def spectral_only(comps):
    s = [Scan(comps, 0, 0, 0, 0)]
    for c in comps:
        s.append(Scan([c], 1, 9, 0, 0))
        s.append(Scan([c], 10, 63, 0, 0))
    return s


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "samples")
    os.makedirs(out, exist_ok=True)
    p = lambda n: os.path.join(out, n)
    S420 = [(2, 2), (1, 1), (1, 1)]
    encode(p("s444.jpg"), 37, 29, [(1, 1)] * 3)
    encode(p("s422.jpg"), 37, 29, [(2, 1), (1, 1), (1, 1)])
    encode(p("s440.jpg"), 37, 29, [(1, 2), (1, 1), (1, 1)])
    encode(p("s420.jpg"), 37, 29, S420)
    encode(p("s411.jpg"), 41, 23, [(4, 1), (1, 1), (1, 1)])
    encode(p("s410.jpg"), 41, 23, [(4, 2), (1, 1), (1, 1)])
    encode(p("s311.jpg"), 40, 19, [(3, 1), (1, 1), (1, 1)])
    encode(p("mixed.jpg"), 35, 27, [(2, 2), (1, 2), (2, 1)])
    encode(p("mcu12blocks.jpg"), 21, 18, [(2, 2)] * 3)
    encode(p("narrow420.jpg"), 2, 9, S420)
    encode(p("narrow422.jpg"), 3, 5, [(2, 1), (1, 1), (1, 1)])
    encode(p("tiny420.jpg"), 1, 1, S420)
    encode(p("restart420.jpg"), 53, 37, S420, restart=3)
    encode(p("restart1.jpg"), 30, 20, [(1, 1)] * 3, restart=1)
    encode(p("separate420.jpg"), 37, 29, S420, separate=True)
    encode(p("gray22.jpg"), 27, 21, [(2, 2)], color="gray")
    encode(p("rgb21.jpg"), 31, 17, [(2, 1), (1, 1), (1, 1)], color="rgb")
    encode(p("cmyk.jpg"), 29, 23, [(1, 1)] * 4, color="cmyk")
    encode(p("ycck.jpg"), 29, 23, [(2, 2), (1, 1), (1, 1), (2, 2)], color="ycck")
    encode(p("prog420.jpg"), 45, 33, S420, progressive=full_progression)
    encode(p("prog420_restart.jpg"), 45, 33, S420, progressive=full_progression, restart=2)
    encode(p("prog422_spectral.jpg"), 37, 29, [(2, 1), (1, 1), (1, 1)], progressive=spectral_only)
    encode(p("prog_gray.jpg"), 33, 17, [(1, 1)], color="gray", progressive=full_progression)
    encode(p("prog_tiny.jpg"), 1, 1, S420, progressive=full_progression)
    for o in range(1, 9):
        encode(p("orient%d.jpg" % o), 23, 13, S420, orientation=o)


if __name__ == "__main__":
    main()
