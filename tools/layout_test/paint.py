#!/usr/bin/env python3
"""Compares the browser's painting with Chrome's, pixel by pixel.

  paint.py <layout_host_test> <paint dir> <ref dir> [--chrome <chrome.exe>] [-v]

Every <paint dir>/*.html is painted by layout_host_test (render, 800x600,
cropped to the viewport) and compared with <ref dir>/<page>.png, Chrome's
screenshot of the same page at the same window size (--chrome makes them;
the references are checked in). Pages hold no text - the glyphs are
rasterized differently - so what is compared is boxes and images.

Prints per page: differing pixels, the largest channel difference and
the PSNR; fails below MIN_PSNR on any page.
"""
import math
import os
import struct
import subprocess
import sys
import zlib

W, H = 800, 600
MIN_PSNR = 40.0


def win_path(p):
    return subprocess.run(["wslpath", "-m", os.path.abspath(p)], capture_output=True, text=True,
                          check=True).stdout.strip()


def read_png(path):
    """8-bit RGB / RGBA, not interlaced (what Chrome's screenshots are): rows of (r, g, b)."""
    with open(path, "rb") as f:
        d = f.read()
    pos, idat = 8, b""
    while pos < len(d):
        n, kind = struct.unpack(">I4s", d[pos:pos + 8])
        body = d[pos + 8:pos + 8 + n]
        if kind == b"IHDR":
            w, h, depth, ctype, _, _, interlace = struct.unpack(">IIBBBBB", body)
            assert depth == 8 and ctype in (2, 6) and interlace == 0, "unsupported PNG " + path
        elif kind == b"IDAT":
            idat += body
        pos += 12 + n
    bpp = 3 if ctype == 2 else 4
    raw = zlib.decompress(idat)
    stride = w * bpp
    rows, prev = [], bytearray(stride)
    for y in range(h):
        ft = raw[y * (stride + 1)]
        line = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for i in range(stride):
            a = line[i - bpp] if i >= bpp else 0
            b = prev[i]
            c = prev[i - bpp] if i >= bpp else 0
            if ft == 1:
                line[i] = (line[i] + a) & 255
            elif ft == 2:
                line[i] = (line[i] + b) & 255
            elif ft == 3:
                line[i] = (line[i] + (a + b) // 2) & 255
            elif ft == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[i] = (line[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        rows.append(bytes(line[i] for k in range(w) for i in range(k * bpp, k * bpp + 3)))
        prev = line
    return w, h, rows


def read_ppm(path):
    with open(path, "rb") as f:
        d = f.read()
    parts = d.split(b"\n", 3)
    w, h = map(int, parts[1].split())
    px = parts[3]
    return w, h, [px[y * w * 3:(y + 1) * w * 3] for y in range(h)]


def main():
    args = [a for a in sys.argv[1:] if a != "-v"]
    verbose = "-v" in sys.argv
    chrome = None
    if "--chrome" in args:
        k = args.index("--chrome")
        chrome = args[k + 1]
        del args[k:k + 2]
    tool, pages_dir, ref_dir = args
    os.makedirs(ref_dir, exist_ok=True)
    work = os.path.join("build", "layout_test", "paint")
    os.makedirs(work, exist_ok=True)
    ok = True
    for p in sorted(x for x in os.listdir(pages_dir) if x.endswith(".html")):
        page = os.path.join(pages_dir, p)
        ref = os.path.join(ref_dir, p[:-5] + ".png")
        if chrome:
            subprocess.run([chrome, "--headless=new", "--disable-gpu", "--enable-blink-features=CSSGridLanesLayout", "--hide-scrollbars", "--force-color-profile=srgb",
                            "--window-size=%d,%d" % (W, H), "--virtual-time-budget=10000",
                            "--screenshot=" + win_path(ref), "file:///" + win_path(page)],
                           capture_output=True, timeout=120)
        ppm = os.path.join(work, p[:-5] + ".ppm")
        r = subprocess.run([tool, "render", page, str(W), str(H), ppm], capture_output=True, text=True)
        if r.returncode != 0:
            sys.exit("layout_host_test failed on %s: %s" % (page, r.stderr))
        rw, rh, theirs = read_png(ref)
        ow, oh, ours = read_ppm(ppm)
        assert (rw, rh) == (W, H) and ow >= W and oh >= H, "sizes: chrome %dx%d, ours %dx%d" % (rw, rh, ow, oh)
        diff = maxdiff = 0
        sq = 0
        first = []
        for y in range(H):
            a, b = ours[y][:W * 3], theirs[y]
            if a == b:
                continue
            for x in range(W):
                d = max(abs(a[x * 3 + i] - b[x * 3 + i]) for i in range(3))
                if d:
                    diff += 1
                    maxdiff = max(maxdiff, d)
                    sq += sum((a[x * 3 + i] - b[x * 3 + i]) ** 2 for i in range(3))
                    if len(first) < 8:
                        first.append("  (%d,%d) ours %s chrome %s" % (x, y, tuple(a[x * 3:x * 3 + 3]),
                                                                    tuple(b[x * 3:x * 3 + 3])))
        mse = sq / (W * H * 3)
        psnr = 10 * math.log10(255 * 255 / mse) if mse else float("inf")
        print("%-24s diff %6d px  maxdiff %3d  psnr %s" % (p, diff, maxdiff, "inf" if mse == 0 else "%.2f" % psnr))
        if verbose:
            print("\n".join(first))
        ok = ok and psnr >= MIN_PSNR
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
