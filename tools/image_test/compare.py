#!/usr/bin/env python3
"""Compares proc/lib's image decoders with Chrome's.

  compare.py <image_host_test> <ref dir> <image or dir>... [--chrome <chrome.exe>] [-v]

Every image is decoded by image_host_test and compared with
<ref dir>/<parent>__<file>.png - what Chrome decoded from the same file
(createImageBitmap with colorSpaceConversion 'none': no ICC profile
applied, EXIF orientation applied; drawn to a canvas and saved as PNG). A
<parent>__<name>.fail reference means Chrome refuses the file; then ours
must refuse it too. A reference over 64KB is kept as <name>.hash instead:
"<w>x<h> <sha256 of the RGBA bytes>" - the image then has to match
exactly.

A GIF's later frames are compared too: <name>.f<N>.png is Chrome's frame N
(WebCodecs ImageDecoder, composited), up to MAX_FRAMES.

With --chrome the references are (re)made in headless Chrome first: one
page per image holding it as a data: URL, the results dumped with
--dump-dom.

Prints one line per image and a summary; exits 1 if any image differs by
more than its tolerance (TOLERANCE below, default exact).
"""
import base64
import os
import re
import struct
import subprocess
import sys
import zlib

EXTS = (".jpg", ".jpeg", ".png", ".gif")
MIME = {".jpg": "image/jpeg", ".jpeg": "image/jpeg", ".png": "image/png", ".gif": "image/gif"}

# Images where Chrome's output is not reproducible bit for bit, with the
# largest per-sample difference accepted and why.
TOLERANCE = {}

# Damaged files where Chrome's result follows libjpeg's suspend/resume
# state more closely than this decoder models it. Ours must still decode
# or refuse them cleanly (the sanitizers watch); the line is printed, not
# counted as a failure.
TRUNCATED = "the data ends before EOI: ours refuses, Chrome shows what it had decoded"
KNOWN = {
    "images__subtract-with-overflow.jpg": TRUNCATED,
    "imagetestsuite__194531363df5b73f59c4c0517422f917.jpg": TRUNCATED,
    "imagetestsuite__32d08f4a5eb10332506ebedbb9bc7257.jpg": TRUNCATED,
    "imagetestsuite__46f5d9c1b0fe352353688f736e5617b6.jpg": TRUNCATED,
    "imagetestsuite__8e5e74dbf9b68a322fbb9512db837329.jpg": TRUNCATED,
    "imagetestsuite__b55977028a3a574336966b6536640fc9.jpg": TRUNCATED,
    "imagetestsuite__eecb78b937a7c5f04aae2f5b0f5b5acc.jpg": TRUNCATED,
    "images__dc-predictor-overflow.jpg": "corrupt entropy data: the DC predictor runs out of range",
    "imagetestsuite__7997b6b229f25315d33f5c7085e37500.jpg": "corrupt entropy data",
    "imagetestsuite__3ef05501315073d9d4e1c6b654d99ac0.jpg":
        "sequential frame with progressive scan parameters: Chrome refuses, ours decodes",
}

MAX_FRAMES = 16

PAGE = """<!DOCTYPE html><html><body><script>
const IMAGES = %s;
const USE_IMG = %s;
function viaImg(url) {
  return new Promise((ok, bad) => {
    const img = new Image();
    img.onload = () => ok(img);
    img.onerror = () => bad(new Error('img error'));
    img.src = url;
  });
}
(async () => {
  for (const [name, url] of IMAGES) {
    const pre = document.createElement('pre');
    pre.id = 'img-' + name;
    try {
      let bmp, bytes;
      if (USE_IMG) {
        bmp = await viaImg(url);
      } else {
      const comma = url.indexOf(',');
      const bin = atob(url.slice(comma + 1));
      bytes = new Uint8Array(bin.length);
      for (let i = 0; i < bin.length; i++) bytes[i] = bin.charCodeAt(i);
      const blob = new Blob([bytes], {type: url.slice(5, url.indexOf(';'))});
      // A PNG may be partly transparent, and a canvas keeps premultiplied
      // pixels: read the decoded frame itself (unless it has an EXIF
      // rotation or flip, which only the canvas path applies).
      if (url.startsWith('data:image/png')) {
        const dec = new ImageDecoder({data: bytes, type: 'image/png', premultiplyAlpha: 'none',
                                      colorSpaceConversion: 'none'});
        const f = (await dec.decode({frameIndex: 0})).image;
        if (!f.rotation && !f.flip) {
          const raw = new Uint8Array(f.allocationSize());
          await f.copyTo(raw);
          let s = '';
          for (let i = 0; i < raw.length; i += 8192) s += String.fromCharCode.apply(null, raw.subarray(i, i + 8192));
          pre.textContent = 'RAW ' + f.format + ' ' + f.codedWidth + ' ' + f.codedHeight + ' ' + btoa(s);
          f.close();
          document.body.appendChild(pre);
          continue;
        }
        f.close();
      }
      bmp = await createImageBitmap(blob, {colorSpaceConversion: 'none', premultiplyAlpha: 'none'});
      }
      const c = document.createElement('canvas');
      c.width = bmp.naturalWidth || bmp.width;
      c.height = bmp.naturalHeight || bmp.height;
      c.getContext('2d').drawImage(bmp, 0, 0);
      pre.textContent = c.toDataURL('image/png');
      if (url.startsWith('data:image/gif') && !USE_IMG) {
        const dec = new ImageDecoder({data: bytes, type: 'image/gif'});
        await dec.tracks.ready;
        const count = Math.min(dec.tracks.selectedTrack.frameCount, %d);
        for (let i = 1; i < count; i++) {
          const f = await dec.decode({frameIndex: i});
          const fc = document.createElement('canvas');
          fc.width = f.image.displayWidth;
          fc.height = f.image.displayHeight;
          fc.getContext('2d').drawImage(f.image, 0, 0);
          f.image.close();
          const fp = document.createElement('pre');
          fp.id = 'img-' + name + '.f' + i;
          fp.textContent = fc.toDataURL('image/png');
          document.body.appendChild(fp);
        }
      }
    } catch (e) {
      pre.textContent = 'FAIL ' + e;
    }
    document.body.appendChild(pre);
  }
  const done = document.createElement('pre');
  done.id = 'done';
  document.body.appendChild(done);
})();
</script></body></html>
"""


def raw_to_png(body):
    """A VideoFrame's pixels ("RAW <format> <w> <h> <base64>") as an RGBA PNG."""
    _, fmt, w, h, data = body.split(" ", 4)
    w, h = int(w), int(h)
    px = base64.b64decode(data)
    order = {"BGRA": (2, 1, 0, 3), "BGRX": (2, 1, 0, None), "RGBA": (0, 1, 2, 3), "RGBX": (0, 1, 2, None)}[fmt]
    rows = bytearray()
    for y in range(h):
        rows.append(0)
        for x in range(w):
            p = px[(y * w + x) * 4:(y * w + x) * 4 + 4]
            rows += bytes((p[order[0]], p[order[1]], p[order[2]], 255 if order[3] is None else p[order[3]]))

    def chunk(kind, payload):
        return struct.pack(">I", len(payload)) + kind + payload + struct.pack(">I", zlib.crc32(kind + payload) & 0xFFFFFFFF)

    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(bytes(rows), 9)) + chunk(b"IEND", b""))


def win_path(p):
    return subprocess.run(["wslpath", "-m", os.path.abspath(p)], capture_output=True, text=True,
                          check=True).stdout.strip()


def ref_name(path):
    parent = os.path.basename(os.path.dirname(os.path.abspath(path)))
    return parent + "__" + os.path.basename(path)


BIG = 64 * 1024


def make_refs(chrome, images, ref_dir, tool):
    # One image per Chrome run, retried: with several, the page sometimes
    # runs out of virtual time before the last decode finishes.
    for path in images:
        for old in os.listdir(ref_dir) if os.path.isdir(ref_dir) else []:
            if re.fullmatch(re.escape(ref_name(path)) + r"\.f\d+\.png", old):
                os.remove(os.path.join(ref_dir, old))
        # Last try: an <img> drawn to the canvas decodes on the main thread,
        # which virtual time waits for (createImageBitmap of a big image may
        # not finish); it does apply an embedded ICC profile.
        for budget, use_img in ((30000, False), (120000, False), (30000, True)):
            if make_refs_batch(chrome, [path], ref_dir, budget, use_img):
                break
        else:
            sys.exit("Chrome did not finish the reference page for " + path)
        png = os.path.join(ref_dir, ref_name(path) + ".png")
        if os.path.exists(png) and os.path.getsize(png) > BIG:
            r = subprocess.run([tool, "hash", png], capture_output=True, text=True, check=True)
            with open(os.path.join(ref_dir, ref_name(path) + ".hash"), "w") as f:
                f.write(r.stdout)
            os.remove(png)


def make_refs_batch(chrome, images, ref_dir, budget, use_img):
    os.makedirs(ref_dir, exist_ok=True)
    entries = []
    for path in images:
        ext = os.path.splitext(path)[1].lower()
        with open(path, "rb") as f:
            data = base64.b64encode(f.read()).decode()
        entries.append('["%s","data:%s;base64,%s"]' % (ref_name(path), MIME[ext], data))
    work = os.path.join("build", "image_test", "refwork")
    os.makedirs(work, exist_ok=True)
    page = os.path.join(work, "refs.html")
    with open(page, "w") as f:
        f.write(PAGE % ("[" + ",".join(entries) + "]", "true" if use_img else "false", MAX_FRAMES))
    r = subprocess.run([chrome, "--headless=new", "--disable-gpu", "--force-color-profile=srgb",
                        "--virtual-time-budget=%d" % budget, "--dump-dom", "file:///" + win_path(page)],
                       capture_output=True, timeout=600)
    if b'<pre id="done">' not in r.stdout:
        return False
    for m in re.finditer(rb'<pre id="img-([^"]+)">(.*?)</pre>', r.stdout, re.S):
        name = m.group(1).decode()
        body = m.group(2).decode()
        for stale in (".png", ".fail", ".hash"):
            if os.path.exists(os.path.join(ref_dir, name + stale)):
                os.remove(os.path.join(ref_dir, name + stale))
        if body.startswith("data:image/png;base64,"):
            with open(os.path.join(ref_dir, name + ".png"), "wb") as f:
                f.write(base64.b64decode(body[len("data:image/png;base64,"):]))
        elif body.startswith("RAW "):
            with open(os.path.join(ref_dir, name + ".png"), "wb") as f:
                f.write(raw_to_png(body))
        else:
            with open(os.path.join(ref_dir, name + ".fail"), "w") as f:
                f.write(body + "\n")
    return True


def collect(args):
    out = []
    for a in args:
        if os.path.isdir(a):
            for n in sorted(os.listdir(a)):
                if n.lower().endswith(EXTS) and os.path.isfile(os.path.join(a, n)):
                    out.append(os.path.join(a, n))
        else:
            out.append(a)
    return out


def main():
    args = sys.argv[1:]
    verbose = "-v" in args
    if verbose:
        args.remove("-v")
    chrome = None
    if "--chrome" in args:
        k = args.index("--chrome")
        chrome = args[k + 1]
        del args[k:k + 2]
    tool, ref_dir, inputs = args[0], args[1], args[2:]
    images = collect(inputs)
    if chrome:
        make_refs(chrome, images, ref_dir, tool)
    exact = within = bad = known = 0
    items = []
    for path in images:
        items.append((path, ref_name(path), 0))
        frames = [n for n in os.listdir(ref_dir) if re.fullmatch(re.escape(ref_name(path)) + r"\.f\d+\.png", n)]
        for n in sorted(frames, key=lambda n: int(n.rsplit(".f", 1)[1][:-4])):
            items.append((path, n[:-4], int(n.rsplit(".f", 1)[1][:-4])))
    for path, name, frame in items:
        ref = os.path.join(ref_dir, name + ".png")
        if os.path.exists(os.path.join(ref_dir, name + ".fail")):
            r = subprocess.run([tool, "crash", path], capture_output=True, text=True)
            ok = r.returncode == 0 and r.stdout.startswith("fail")
            line = "refused by both" if ok else "Chrome refuses, ours: " + r.stdout.strip() + r.stderr[-500:]
            if ok:
                exact += 1
            elif name in KNOWN and r.returncode == 0:
                known += 1
                print("%-50s known: %s" % (name, KNOWN[name]))
                continue
            else:
                bad += 1
            if verbose or not ok:
                print("%-50s %s" % (name, line))
            continue
        hashed = os.path.join(ref_dir, name + ".hash")
        if os.path.exists(hashed):
            r = subprocess.run([tool, "hash", path], capture_output=True, text=True)
            want = open(hashed).read().strip()
            got = r.stdout.strip()
            if r.returncode == 0 and got == want:
                exact += 1
                if verbose:
                    print("%-50s %s identical" % (name, got.split()[0]))
            elif r.returncode == 0 and name in KNOWN:
                known += 1
                print("%-50s %s known: %s" % (name, got.split()[0], KNOWN[name]))
            else:
                bad += 1
                print("%-50s differs: ours %s, chrome %s %s" % (name, got, want, r.stderr[-2000:]))
            continue
        if not os.path.exists(ref):
            print("%-50s no reference" % name)
            bad += 1
            continue
        r = subprocess.run([tool, "compare", path, ref, str(frame)], capture_output=True, text=True)
        out = r.stdout.strip()
        if r.returncode != 0:
            print("%-50s tool failed (%d): %s %s" % (name, r.returncode, out, r.stderr[-2000:]))
            bad += 1
            continue
        m = re.search(r"maxdiff=(\d+)", out)
        maxdiff = int(m.group(1)) if m else None
        if maxdiff == 0:
            exact += 1
            if verbose:
                print("%-50s %s" % (name, out))
        elif maxdiff is not None and maxdiff <= TOLERANCE.get(name, 0):
            within += 1
            print("%-50s %s (tolerated)" % (name, out))
        elif name in KNOWN:
            known += 1
            print("%-50s %s known: %s" % (name, out, KNOWN[name]))
        else:
            bad += 1
            print("%-50s %s" % (name, out))
    print("images: %d exact, %d within tolerance, %d known, %d bad (of %d: %d files, %d later GIF frames)" % (
        exact, within, known, bad, len(items), len(images), len(items) - len(images)))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
