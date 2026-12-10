#!/usr/bin/env python3
"""Inputs for `apptest` (the Archive Manager and Image Viewer driven from
a ring3 program), made with Python's own zipfile/tarfile/gzip - archives
from an independent implementation. Written to build/app_samples/, which
ext2.img carries as /ext2/test:

  orig/hello.txt, orig/prose.txt, orig/noise.bin, orig/sub/nested.txt
  zipped.zip     the four files: hello stored, the rest deflated
  tarred.tar.gz  the same tree as a gzip'd tar
  single.gz      prose.txt alone

usage: python3 tools/app_test/make_samples.py
"""
import gzip
import io
import os
import random
import shutil
import tarfile
import zipfile

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..")
OUT = os.path.join(ROOT, "build", "app_samples")

rng = random.Random(77)
words = ["alpha", "beta", "gamma", "delta", "epsilon", "zeta", "eta", "theta", "iota", "kappa"]
files = {
    "hello.txt": b"hello from a zip made by Python\n",
    "prose.txt": " ".join(rng.choice(words) for _ in range(7000)).encode() + b"\n",
    "noise.bin": bytes(rng.randrange(256) for _ in range(20000)),
    "sub/nested.txt": b"nested file, one level down\n" * 50,
}

shutil.rmtree(OUT, ignore_errors=True)
os.makedirs(os.path.join(OUT, "orig", "sub"))
for name, data in files.items():
    with open(os.path.join(OUT, "orig", name), "wb") as f:
        f.write(data)

with zipfile.ZipFile(os.path.join(OUT, "zipped.zip"), "w") as z:
    for name, data in files.items():
        method = zipfile.ZIP_STORED if name == "hello.txt" else zipfile.ZIP_DEFLATED
        info = zipfile.ZipInfo(name, date_time=(2026, 12, 10, 12, 0, 0))
        info.compress_type = method
        z.writestr(info, data)

buf = io.BytesIO()
with tarfile.open(fileobj=buf, mode="w") as t:
    for name, data in files.items():
        info = tarfile.TarInfo(name)
        info.size = len(data)
        info.mtime = 1765368000
        t.addfile(info, io.BytesIO(data))
with open(os.path.join(OUT, "tarred.tar.gz"), "wb") as f:
    f.write(gzip.compress(buf.getvalue(), mtime=0))

with open(os.path.join(OUT, "single.gz"), "wb") as f:
    f.write(gzip.compress(files["prose.txt"], mtime=0))

print(f"wrote {OUT}")
